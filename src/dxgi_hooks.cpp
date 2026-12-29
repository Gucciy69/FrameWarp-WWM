// SPDX-License-Identifier: MIT
#include "dxgi_hooks.hpp"

#include <atomic>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wrl/client.h>

#include "dxgi_proxy.hpp"
#include "fw_common.hpp"
#include "fw_core_iface.hpp"
#include "fw_hook.hpp"
#include "fw_log.hpp"
#include "streamline_ngx_hooks.hpp"

namespace fw::dxgi_hooks {
namespace {

using Microsoft::WRL::ComPtr;
using Queue = ComPtr<ID3D12CommandQueue>;

std::atomic<bool> g_has_d3d12_swap_chain{false};

bool InSystemDxgi(const void* address) {
  MEMORY_BASIC_INFORMATION info{};
  return address && VirtualQuery(address, &info, sizeof(info)) && info.Type == MEM_IMAGE &&
         info.State == MEM_COMMIT && info.AllocationBase == proxy::SystemDxgi() &&
         (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

// Different native classes may share only some methods. Each distinct address gets
// its own typed entry and trampoline. Never dispatch via a possibly destroyed this.
struct Binding {
  void* target = nullptr;
  void* trampoline = nullptr;
};

template <auto Handler, class Signature = decltype(Handler)>
struct Method;

template <auto Handler, class R, class Fn, class... Args>
struct Method<Handler, R (*)(Fn, Args...)> {
  static_assert(std::is_same_v<Fn, R (STDMETHODCALLTYPE*)(Args...)>);
  static inline Binding bindings[4]{};

  template <size_t I>
  static R STDMETHODCALLTYPE Entry(Args... args) {
    return Handler(reinterpret_cast<Fn>(bindings[I].trampoline), args...);
  }
  static constexpr Fn entries[] = {Entry<0>, Entry<1>, Entry<2>, Entry<3>};
};

std::mutex g_install_mutex;

// Both Batch callers hold g_install_mutex. Share the keys across all handlers
// and stop logging when full rather than evicting and repeating old messages.
void LogSkipOnce(size_t slot, void* target, const char* reason) {
  struct Key {
    size_t slot;
    void* target;
  };
  static Key seen[128]{};
  static size_t count = 0;
  if (count == std::size(seen)) return;
  for (size_t i = 0; i < count; ++i)
    if (seen[i].slot == slot && seen[i].target == target) return;
  seen[count++] = {slot, target};
  log::Printf(log::Level::kDebug, "DXGI: skipping slot %zu at %p (%s)", slot, target, reason);
}

class Batch {
 public:
  explicit Batch(IUnknown* object) : table_(*reinterpret_cast<void***>(object)) {}

  template <auto Handler>
  bool Add(size_t slot) {
    using M = Method<Handler>;
    void* target = table_[slot];
    const auto skip = [&](const char* reason, bool already_bound = false) {
      LogSkipOnce(slot, target, reason);
      return already_bound;
    };
    if (!InSystemDxgi(target)) return skip("outside System32 DXGI");
    for (const auto& binding : M::bindings)
      if (binding.target == target) return skip("already bound", true);
    if (hook::JumpsIntoSelf(target)) return skip("jumps into FrameWarp");
    // A native entry may already jump to an overlay. Chain at the original
    // address and use the resolved destination only to detect aliases.
    const auto* resolved = hook::FollowJumps(static_cast<const uint8_t*>(target));
    for (const auto& item : pending_)
      if (item.resolved == resolved) return skip("duplicate destination in batch");

    for (size_t i = 0; i < std::size(M::bindings); ++i) {
      auto& binding = M::bindings[i];
      if (binding.target) continue;
      binding.trampoline = target;
      pending_.push_back({&binding, target, resolved});
      hooks_.emplace_back(&binding.trampoline, reinterpret_cast<void*>(M::entries[i]));
      return true;
    }
    return skip("no free method binding");
  }

  bool Commit(const char* label) {
    if (hooks_.empty()) return true;
    if (!hook::InstallBatch(hooks_, label)) return false;
    for (const auto& item : pending_) item.binding->target = item.target;
    return true;
  }

 private:
  struct Pending {
    Binding* binding;
    void* target;
    const void* resolved;
  };
  void** table_;
  std::vector<Pending> pending_;
  std::vector<std::pair<void**, void*>> hooks_;
};

Queue DirectQueue(IUnknown* device) {
  Queue queue;
  if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) || !queue ||
      queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
  return queue;
}

struct Context {
  IDXGISwapChain* key = nullptr;  // Identity only, never dereferenced.
  Queue queue;
  HWND hwnd = nullptr;
  bool eligible = false;
  unsigned resizing = 0;
};

using Record = std::shared_ptr<Context>;

// The core owns a single host and queue. Do not let a secondary window
// consume its frame records or tear it down when that window closes.
std::recursive_mutex g_callback_mutex;
std::weak_ptr<Context> g_primary;

bool SelectPrimary(const Record& candidate) {
  const auto current = g_primary.lock();
  if (current == candidate) return true;
  if (current) {
    if (current->resizing) return false;
    if (current->eligible && current->queue) {
      const HWND front = GetForegroundWindow();
      if (!front || !candidate->hwnd) return false;
      const HWND root = GetAncestor(front, GA_ROOT);
      if (!root || GetAncestor(candidate->hwnd, GA_ROOT) != root ||
          (current->hwnd && GetAncestor(current->hwnd, GA_ROOT) == root)) return false;
    }
    // Retire the previous host before changing windows/queues.
    OnDestroySwapchain(current->key, false);
  }
  g_primary = candidate;
  return true;
}

class SwapChainTable {
  struct TableLock {
    SRWLOCK srw = SRWLOCK_INIT;
    void lock() noexcept { AcquireSRWLockExclusive(&srw); }
    void unlock() noexcept { ReleaseSRWLockExclusive(&srw); }
    void lock_shared() noexcept { AcquireSRWLockShared(&srw); }
    void unlock_shared() noexcept { ReleaseSRWLockShared(&srw); }
  };

 public:
  Record Find(IDXGISwapChain* chain) {
    std::shared_lock lock(mutex_);
    const auto it = chains_.find(chain);
    return it == chains_.end() ? nullptr : it->second;
  }

  void Track(IDXGISwapChain* chain, Record record) {
    // A new chain can reuse an address while an old Release is returning.
    std::lock_guard lock(mutex_);
    chains_[chain].swap(record);
  }

  bool Remove(IDXGISwapChain* chain, const Record& expected) {
    std::lock_guard lock(mutex_);
    const auto it = chains_.find(chain);
    if (it == chains_.end() || it->second != expected) return false;
    chains_.erase(it);
    return true;
  }

 private:
  TableLock mutex_;
  std::unordered_map<IDXGISwapChain*, Record> chains_;  // Weak keys, no swap chain references.
};

SwapChainTable& Chains() {
  // Never run COM destructors under the loader lock for outstanding chains at exit.
  static auto* table = new SwapChainTable;
  return *table;
}

bool Eligible(const DXGI_SWAP_CHAIN_DESC& desc) {
  constexpr UINT excluded = DXGI_SWAP_CHAIN_FLAG_HW_PROTECTED | DXGI_SWAP_CHAIN_FLAG_RESTRICTED_CONTENT |
                            DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO;
  return desc.BufferDesc.Width >= 320 && desc.BufferDesc.Height >= 240 && !(desc.Flags & excluded);
}

using ReleaseFn = ULONG (STDMETHODCALLTYPE*)(IDXGISwapChain*);
ULONG Release(ReleaseFn real, IDXGISwapChain* chain) {
  if (t_background || g_process_terminating.load(std::memory_order_acquire)) return real(chain);
  Record record;
  proxy::Observe([&] { record = Chains().Find(chain); });
  const ULONG count = real(chain);
  if (record) {
    // At count zero the object is dead. Only compare its address as a key. The core must use
    // its saved queue, never QI, GetDesc, AddRef or Release this address.
    proxy::Observe([&] {
      if (count == 0 && Chains().Remove(chain, record)) {
        std::lock_guard lock(g_callback_mutex);
        const auto primary = g_primary.lock();
        if (primary == record || (!primary && record->eligible)) {
          g_primary.reset();
          OnDestroySwapchain(chain, false);
        }
      }
      record.reset();
    });
  }
  return count;
}

thread_local bool t_in_present = false;
thread_local bool t_in_resize = false;

struct ScopeFlag {
  bool& flag;
  explicit ScopeFlag(bool& value) : flag(value) { flag = true; }
  ~ScopeFlag() { flag = false; }
};

template <class Forward>
HRESULT PresentImpl(IDXGISwapChain* chain, UINT flags, const DXGI_PRESENT_PARAMETERS* params, Forward forward) {
  if (t_background || t_in_present || g_process_terminating.load(std::memory_order_acquire)) return forward();
  ScopeFlag guard(t_in_present);
  const bool partial = params && (params->DirtyRectsCount || params->pScrollRect || params->pScrollOffset);
  if (!(flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)) && !partial) {
    proxy::Observe([&] {
      if (auto ctx = Chains().Find(chain)) {
        std::unique_lock lock(g_callback_mutex, std::try_to_lock);
        if (lock && ctx->eligible && ctx->queue && !ctx->resizing && SelectPrimary(ctx))
          OnPresent(ctx->queue.Get(), chain, ctx->hwnd);
      }
    });
  }
  if (!std::exchange(t_time_forward, false)) return forward();
  const double begin = ClockMs();
  const HRESULT result = forward();
  const DWORD saved = GetLastError();
  log::Defer([elapsed = ClockMs() - begin, tid = GetCurrentThreadId()] {
    log::Printf(log::Level::kInfo, "FrameWarp: tid=%lu native_present_ms=%.3f", tid, elapsed);
  });
  SetLastError(saved);
  return result;
}

using PresentFn = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
HRESULT Present(PresentFn real, IDXGISwapChain* chain, UINT sync, UINT flags) {
  return PresentImpl(chain, flags, nullptr, [&] { return real(chain, sync, flags); });
}

using Present1Fn = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
HRESULT Present1(Present1Fn real, IDXGISwapChain1* chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
  return PresentImpl(chain, flags, params, [&] { return real(chain, sync, flags, params); });
}

// A D3D12 ResizeBuffers1 array has one element per buffer, not per node.
// Accept only one DIRECT queue and one node shared by all buffers.
Queue ReplacementQueue(UINT count, const UINT* masks, IUnknown* const* queues) {
  if (!count || count > DXGI_MAX_SWAP_CHAIN_BUFFERS || !queues || !queues[0]) return {};
  const UINT mask = masks ? masks[0] : 0;
  if (mask & (mask - 1)) return {};
  for (UINT i = 1; i < count; ++i)
    if (queues[i] != queues[0] || (masks && masks[i] != mask)) return {};
  return DirectQueue(queues[0]);
}

// Construct under g_callback_mutex. The original DXGI call runs unlocked.
struct ResizeGuard {
  Context& ctx;
  explicit ResizeGuard(Context& context) : ctx(context) { ++ctx.resizing; }
  ~ResizeGuard() {
    std::lock_guard lock(g_callback_mutex);
    --ctx.resizing;
  }
  ResizeGuard(const ResizeGuard&) = delete;
  ResizeGuard& operator=(const ResizeGuard&) = delete;
};

template <class Forward>
HRESULT ResizeImpl(IDXGISwapChain* chain, const UINT* masks, IUnknown* const* queues, Forward forward) {
  if (t_background || t_in_resize || g_process_terminating.load(std::memory_order_acquire)) return forward();
  ScopeFlag guard(t_in_resize);
  Record ctx;
  std::optional<ResizeGuard> resizing;
  proxy::Observe([&] {
    ctx = Chains().Find(chain);
    if (!ctx) return;
    std::lock_guard lock(g_callback_mutex);
    resizing.emplace(*ctx);
    const auto primary = g_primary.lock();
    if (ctx->resizing == 1 && (primary == ctx || (!primary && ctx->eligible)))
      OnDestroySwapchain(chain, true);
  });

  // No table/context lock across DXGI. A failed resize retains its old binding.
  const HRESULT hr = forward();
  if (ctx) {
    proxy::Observe([&] {
      DXGI_SWAP_CHAIN_DESC desc{};
      const bool valid = SUCCEEDED(hr) && SUCCEEDED(chain->GetDesc(&desc));
      Queue replacement;
      if (valid && queues) replacement = ReplacementQueue(desc.BufferCount, masks, queues);
      std::lock_guard lock(g_callback_mutex);
      if (SUCCEEDED(hr)) {
        if (queues) ctx->queue.Swap(replacement);
        ctx->eligible = valid && Eligible(desc);
        if (desc.OutputWindow) ctx->hwnd = desc.OutputWindow;
      }
    });
  }
  return hr;
}

using ResizeFn = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
HRESULT ResizeBuffers(ResizeFn real, IDXGISwapChain* chain, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
  return ResizeImpl(chain, nullptr, nullptr, [&] { return real(chain, count, w, h, fmt, flags); });
}

using Resize1Fn = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                               const UINT*, IUnknown* const*);
HRESULT ResizeBuffers1(Resize1Fn real, IDXGISwapChain3* chain, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                       UINT flags, const UINT* masks, IUnknown* const* queues) {
  return ResizeImpl(chain, masks, queues, [&] { return real(chain, count, w, h, fmt, flags, masks, queues); });
}

void TrackSwapChain(IUnknown* device, IDXGISwapChain* chain, HWND hwnd) {
  Queue queue = DirectQueue(device);
  if (!queue) return;
  g_has_d3d12_swap_chain.store(true, std::memory_order_release);

  // A scoped QI proves slots 22 and 39 exist. Only accept the same native
  // interface address, and balance QI before registration. No retained AddRef.
  ComPtr<IDXGISwapChain3> v3;
  if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&v3))) || v3.Get() != chain) return;
  v3.Reset();
  DXGI_SWAP_CHAIN_DESC desc{};
  if (FAILED(chain->GetDesc(&desc))) return;
  auto ctx = std::make_shared<Context>();
  ctx->key = chain;
  ctx->queue = std::move(queue);
  ctx->hwnd = hwnd ? hwnd : desc.OutputWindow;
  ctx->eligible = Eligible(desc);
  {
    std::lock_guard lock(g_install_mutex);
    Batch batch(chain);
    if (!batch.Add<Release>(2) || !batch.Add<Present>(8) || !batch.Add<ResizeBuffers>(13) ||
        !batch.Add<Present1>(22) || !batch.Add<ResizeBuffers1>(39) || !batch.Commit("DXGI swap chain")) return;
  }
  const HWND window = ctx->hwnd;
  Chains().Track(chain, std::move(ctx));
  log::Printf(log::Level::kInfo, "DXGI: DIRECT chain=%p hwnd=%p size=%ux%u eligible=%d",
              chain, window, desc.BufferDesc.Width, desc.BufferDesc.Height, Eligible(desc));
}

template <class Chain>
HRESULT AfterCreate(HRESULT hr, IUnknown* device, Chain** out, HWND hwnd = nullptr) {
  if (!t_background && SUCCEEDED(hr) && out && *out && !g_process_terminating.load(std::memory_order_acquire)) {
    proxy::Observe([] { TryAttachStreamlineAndNgx(); });
    proxy::Observe([&] { TrackSwapChain(device, *out, hwnd); });
  }
  return hr;
}

using CreateFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
HRESULT CreateSwapChain(CreateFn real, IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                        IDXGISwapChain** out) {
  const HRESULT hr = real(factory, device, desc, out);
  return AfterCreate(hr, device, out);
}

using HwndFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
HRESULT CreateSwapChainForHwnd(HwndFn real, IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
                               const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                               IDXGIOutput* output, IDXGISwapChain1** out) {
  const HRESULT hr = real(factory, device, hwnd, desc, fullscreen, output, out);
  return AfterCreate(hr, device, out, hwnd);
}

using CoreWindowFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                 IDXGIOutput*, IDXGISwapChain1**);
HRESULT CreateSwapChainForCoreWindow(CoreWindowFn real, IDXGIFactory2* factory, IUnknown* device, IUnknown* window,
                                     const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output, IDXGISwapChain1** out) {
  const HRESULT hr = real(factory, device, window, desc, output, out);
  return AfterCreate(hr, device, out);
}

using CompositionFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                  IDXGIOutput*, IDXGISwapChain1**);
HRESULT CreateSwapChainForComposition(CompositionFn real, IDXGIFactory2* factory, IUnknown* device,
                                      const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output, IDXGISwapChain1** out) {
  const HRESULT hr = real(factory, device, desc, output, out);
  return AfterCreate(hr, device, out);
}

}  // namespace

bool HasD3D12SwapChain() noexcept {
  return g_has_d3d12_swap_chain.load(std::memory_order_acquire);
}

void ObserveFactory(IUnknown* factory) {
  ComPtr<IDXGIFactory2> v2;
  if (!factory || FAILED(factory->QueryInterface(IID_PPV_ARGS(&v2))) || !v2) return;
  std::lock_guard lock(g_install_mutex);
  Batch batch(v2.Get());
  if (batch.Add<CreateSwapChain>(10) && batch.Add<CreateSwapChainForHwnd>(15) &&
      batch.Add<CreateSwapChainForCoreWindow>(16) && batch.Add<CreateSwapChainForComposition>(24))
    batch.Commit("DXGI factory");
}

}  // namespace fw::dxgi_hooks

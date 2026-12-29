// SPDX-License-Identifier: MIT
#include "streamline_ngx_hooks.hpp"

#include <atomic>
#include <cstring>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dxgi_proxy.hpp"
#include "fw_common.hpp"
#include "fw_core_iface.hpp"
#include "fw_hook.hpp"

#include <nvsdk_ngx.h>
#include <sl_pcl.h>

namespace fw {
namespace {

bool Stopping() {
  return t_background || g_process_terminating.load(std::memory_order_acquire);
}

PFun_slSetConstants* g_constants = nullptr;
PFun_slSetTag* g_tag = nullptr;
PFun_slSetTagForFrame* g_tag_frame = nullptr;
PFun_slGetFeatureFunction* g_feature_function = nullptr;
PFun_slShutdown* g_shutdown = nullptr;
std::atomic<PFun_slPCLSetMarker*> g_marker{nullptr};
std::atomic<bool> g_seen_d3d12_ngx{false};

sl::Result SetConstants(const sl::Constants& values, const sl::FrameToken& frame,
                        const sl::ViewportHandle& viewport) {
  const auto result = g_constants(values, frame, viewport);
  if (result == sl::Result::eOk && !Stopping())
    proxy::Observe([&] { OnConstants(values, static_cast<uint32_t>(frame)); });
  return result;
}

// A Vulkan command buffer is not an IUnknown. Never probe an unconfirmed
// buffer with QueryInterface. Also reject Vulkan resources in mixed-API hosts.
bool CanObserveTags(const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* cmd) {
  if (Stopping() || !cmd || !tags || !count) return false;
  if (!dxgi_hooks::HasD3D12SwapChain() && !g_seen_d3d12_ngx.load(std::memory_order_acquire)) return false;
  bool has_state = false;
  for (uint32_t i = 0; i < count && i < 64; ++i) {
    const auto* resource = tags[i].resource;
    if (!resource || !resource->native) continue;
    if (resource->memory || resource->view) return false;
    if (resource->state != UINT_MAX) has_state = true;
  }
  return has_state;
}

// Capture while the host command buffer is still recording. Always forward
// the exact tag array, including null resources and lifecycle information.
sl::Result SetTag(const sl::ViewportHandle& viewport, const sl::ResourceTag* tags,
                  uint32_t count, sl::CommandBuffer* cmd) {
  if (CanObserveTags(tags, count, cmd)) proxy::Observe([&] { OnTags(tags, count, cmd, -1); });
  return g_tag(viewport, tags, count, cmd);
}

sl::Result SetTagForFrame(const sl::FrameToken& frame, const sl::ViewportHandle& viewport,
                          const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* cmd) {
  if (CanObserveTags(tags, count, cmd))
    proxy::Observe([&] { OnTags(tags, count, cmd, static_cast<int64_t>(static_cast<uint32_t>(frame))); });
  return g_tag_frame(frame, viewport, tags, count, cmd);
}

sl::Result SetMarker(sl::PCLMarker marker, const sl::FrameToken& frame) {
  auto real = g_marker.load(std::memory_order_acquire);
  if (!real) return sl::Result::eErrorNotInitialized;
  if (marker == sl::PCLMarker::ePresentStart && !Stopping())
    proxy::Observe([&] { OnPresentMarker(static_cast<uint32_t>(frame)); });
  return real(marker, frame);
}

sl::Result GetFeatureFunction(sl::Feature feature, const char* name, void*& function) {
  const auto result = g_feature_function(feature, name, function);
  if (result == sl::Result::eOk && feature == sl::kFeaturePCL && name && function &&
      std::strcmp(name, "slPCLSetMarker") == 0 && function != reinterpret_cast<void*>(&SetMarker) && !Stopping()) {
    const auto target = reinterpret_cast<PFun_slPCLSetMarker*>(function);
    // Never redirect previously cached wrappers to a different downstream target.
    PFun_slPCLSetMarker* expected = nullptr;
    if (g_marker.compare_exchange_strong(expected, target) || expected == target)
      function = reinterpret_cast<void*>(&SetMarker);
  }
  return result;
}

sl::Result Shutdown() {
  const auto previous = g_marker.exchange(nullptr, std::memory_order_acq_rel);
  if (!g_process_terminating.load()) proxy::Observe([] { OnSlShutdown(); });
  const auto result = g_shutdown();
  if (result != sl::Result::eOk && previous) {
    PFun_slPCLSetMarker* empty = nullptr;
    g_marker.compare_exchange_strong(empty, previous, std::memory_order_release);
  }
  return result;
}

template <typename Fn>
hook::HookItem Export(const char* name, Fn*& real, Fn* replacement) {
  return {name, reinterpret_cast<void**>(&real), reinterpret_cast<void*>(replacement)};
}

// Hold a reference while resolving exports and for the lifetime of live
// trampolines. A failed attempt releases only the reference we just acquired.
struct LoadedModule {
  HMODULE handle = nullptr;
  explicit LoadedModule(const wchar_t* name) { GetModuleHandleExW(0, name, &handle); }
  ~LoadedModule() { if (handle) FreeLibrary(handle); }
  LoadedModule(const LoadedModule&) = delete;
  LoadedModule& operator=(const LoadedModule&) = delete;

  bool Owns(const char* name) const {
    const auto address = GetProcAddress(handle, name);
    MEMORY_BASIC_INFORMATION info{};
    return address && VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) &&
           info.AllocationBase == handle && info.Type == MEM_IMAGE;
  }
};

void AttachStreamline() {
  static HMODULE installed = nullptr;
  if (installed) return;
  LoadedModule module(L"sl.interposer.dll");
  if (!module.handle) return;
  std::vector<hook::HookItem> items{
      Export("slSetConstants", g_constants, SetConstants),
      Export("slGetFeatureFunction", g_feature_function, GetFeatureFunction),
      Export("slShutdown", g_shutdown, Shutdown),
  };
  for (const auto& item : items)
    if (!module.Owns(std::get<0>(item))) return;
  const bool has_tag = module.Owns("slSetTag");
  const bool has_frame_tag = module.Owns("slSetTagForFrame");
  if (!has_tag && !has_frame_tag) return;
  if (has_tag) items.push_back(Export("slSetTag", g_tag, SetTag));
  if (has_frame_tag) items.push_back(Export("slSetTagForFrame", g_tag_frame, SetTagForFrame));
  if (hook::Install(module.handle, items, "sl.interposer.dll"))
    installed = std::exchange(module.handle, nullptr);
}

class FgHandles {
 public:
  void Insert(const NVSDK_NGX_Handle* handle) {
    Exclusive guard(lock_);
    handles_.insert(handle);
  }

  void Erase(const NVSDK_NGX_Handle* handle) {
    Exclusive guard(lock_);
    handles_.erase(handle);
  }

  bool Contains(const NVSDK_NGX_Handle* handle) {
    AcquireSRWLockShared(&lock_);
    const bool found = handles_.contains(handle);
    ReleaseSRWLockShared(&lock_);
    return found;
  }

 private:
  struct Exclusive {
    SRWLOCK& lock;
    explicit Exclusive(SRWLOCK& l) : lock(l) { AcquireSRWLockExclusive(&lock); }
    ~Exclusive() { ReleaseSRWLockExclusive(&lock); }
  };
  SRWLOCK lock_ = SRWLOCK_INIT;
  std::unordered_set<const NVSDK_NGX_Handle*> handles_;
};

FgHandles& Handles() {
  static auto* handles = new FgHandles;
  return *handles;
}

// A loader may call into the driver DLL. Keep separate trampoline generations
// per module, but report each logical operation only at its outermost boundary.
thread_local int t_create = 0;
thread_local int t_evaluate = 0;
thread_local int t_release = 0;

void ObserveD3D12Ngx() noexcept {
  if (!g_seen_d3d12_ngx.load(std::memory_order_relaxed))
    g_seen_d3d12_ngx.store(true, std::memory_order_release);
}

template <typename Fn>
hook::Rehookable Bind(const char* name, Fn first, Fn second, Fn third, Fn fourth) {
  static_assert(hook::kMaxGenerations == 4);
  return {name, {reinterpret_cast<void*>(first), reinterpret_cast<void*>(second),
                 reinterpret_cast<void*>(third), reinterpret_cast<void*>(fourth)}};
}

template <int Id>
struct Ngx {
  using CreateFn = decltype(&NVSDK_NGX_D3D12_CreateFeature);
  using EvaluateFn = decltype(&NVSDK_NGX_D3D12_EvaluateFeature);
  using ReleaseFn = decltype(&NVSDK_NGX_D3D12_ReleaseFeature);

  // Each installed entry owns its immutable downstream slot. Nesting only
  // suppresses duplicate observations across layers, never selects a target.
  template <int Gen>
  struct Entry {
    static NVSDK_NGX_Result NVSDK_CONV Create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature feature,
                                             NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) {
      const auto real = reinterpret_cast<CreateFn>(create.slots[Gen].load(std::memory_order_acquire));
      if (!real) return NVSDK_NGX_Result_Fail;
      if (list && !Stopping()) ObserveD3D12Ngx();
      hook::Nesting outer(t_create);
      const auto result = real(list, feature, params, out);
      if (!outer.level && NVSDK_NGX_SUCCEED(result) && feature == NVSDK_NGX_Feature_FrameGeneration &&
          out && *out && !Stopping())
        proxy::Observe([&] { Handles().Insert(*out); });
      return result;
    }

    static NVSDK_NGX_Result NVSDK_CONV Evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle,
                                               const NVSDK_NGX_Parameter* params,
                                               PFN_NVSDK_NGX_ProgressCallback callback) {
      const auto real = reinterpret_cast<EvaluateFn>(evaluate.slots[Gen].load(std::memory_order_acquire));
      if (!real) return NVSDK_NGX_Result_Fail;
      if (list && !Stopping()) ObserveD3D12Ngx();
      hook::Nesting outer(t_evaluate);
      const auto result = real(list, handle, params, callback);
      if (!outer.level && NVSDK_NGX_SUCCEED(result) && handle && !Stopping()) {
        proxy::Observe([&] {
          // The shared callback borrows the SDK parameter block for const Get calls only.
          if (Handles().Contains(handle)) OnFrameGeneration(list, const_cast<NVSDK_NGX_Parameter*>(params));
        });
      }
      return result;
    }

    static NVSDK_NGX_Result NVSDK_CONV Release(NVSDK_NGX_Handle* handle) {
      const auto real = reinterpret_cast<ReleaseFn>(release.slots[Gen].load(std::memory_order_acquire));
      if (!real) return NVSDK_NGX_Result_Fail;
      if (handle && !Stopping()) ObserveD3D12Ngx();
      hook::Nesting outer(t_release);
      if (!outer.level && handle && !Stopping()) proxy::Observe([&] { Handles().Erase(handle); });
      return real(handle);
    }
  };

  static inline hook::Rehookable create = Bind<CreateFn>(
      "NVSDK_NGX_D3D12_CreateFeature", Entry<0>::Create, Entry<1>::Create, Entry<2>::Create, Entry<3>::Create);
  static inline hook::Rehookable evaluate = Bind<EvaluateFn>(
      "NVSDK_NGX_D3D12_EvaluateFeature", Entry<0>::Evaluate, Entry<1>::Evaluate, Entry<2>::Evaluate, Entry<3>::Evaluate);
  static inline hook::Rehookable release = Bind<ReleaseFn>(
      "NVSDK_NGX_D3D12_ReleaseFeature", Entry<0>::Release, Entry<1>::Release, Entry<2>::Release, Entry<3>::Release);
  static inline HMODULE installed = nullptr;
  static inline ULONGLONG last_check = 0;

  static void Attach(const wchar_t* name, const char* label, ULONGLONG now) {
    if (!installed) {
      LoadedModule module(name);
      if (!module.handle || !module.Owns(create.name) || !module.Owns(evaluate.name) ||
          !module.Owns(release.name)) return;
      if (hook::InstallGeneration(module.handle, {&create, &evaluate, &release}, label)) {
        installed = std::exchange(module.handle, nullptr);
        last_check = now;
      }
      return;
    }

    if (now - last_check < 1000) return;
    last_check = now;
    // Independent checks avoid reattaching unaffected exports when only one
    // entry changed. Reinstall also enforces the generation budget internally.
    for (auto* item : {&create, &evaluate, &release}) {
      if (item->generations.load(std::memory_order_acquire) < hook::kMaxGenerations)
        hook::Reinstall(installed, {item}, label);
    }
  }
};

void Scan(bool immediate) {
  if (g_process_terminating.load() || !IsEnabled()) return;
  static std::atomic_flag scanning = ATOMIC_FLAG_INIT;
  if (scanning.test_and_set(std::memory_order_acquire)) return;
  struct EndScan {
    ~EndScan() { scanning.clear(std::memory_order_release); }
  } guard;

  static ULONGLONG last_scan = 0;
  const auto now = GetTickCount64();
  if (!immediate && now - last_scan < 250) return;
  last_scan = now;
  AttachStreamline();
  Ngx<0>::Attach(L"_nvngx.dll", "_nvngx.dll", now);
  Ngx<1>::Attach(L"nvngx.dll", "nvngx.dll", now);
}

}  // namespace

void TryAttachStreamlineAndNgx() {
  proxy::Observe([] { Scan(true); });
}

void InstallStreamlineAndNgxHooks() {
  TryAttachStreamlineAndNgx();
}

void PollExternalHooks() {
  proxy::Observe([] { Scan(false); });
}

}  // namespace fw

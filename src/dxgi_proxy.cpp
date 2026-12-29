// SPDX-License-Identifier: MIT
#include "dxgi_proxy.hpp"

#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <type_traits>

#include "dxgi_hooks.hpp"
#include "fw_common.hpp"
#include "fw_core_iface.hpp"
#include "fw_log.hpp"
#include "streamline_ngx_hooks.hpp"

extern "C" {
void* g_dxgi_procs[20]{};
}

namespace {

// Zero-based indices are shared with dxgi.def (ordinal - 1) and dxgi_thunks.asm.
constexpr const char* kNames[] = {
    "ApplyCompatResolutionQuirking", "CompatString", "CompatValue", "DXGIDumpJournal",
    "PIXBeginCapture", "PIXEndCapture", "PIXGetCaptureState", "SetAppCompatStringPointer",
    "UpdateHMDEmulationStatus", "CreateDXGIFactory", "CreateDXGIFactory1", "CreateDXGIFactory2",
    "DXGID3D10CreateDevice", "DXGID3D10CreateLayeredDevice", "DXGID3D10GetLayeredDeviceSize",
    "DXGID3D10RegisterLayers", "DXGIDeclareAdapterRemovalSupport", "DXGIDisableVBlankVirtualization",
    "DXGIGetDebugInterface1", "DXGIReportAdapterConfiguration",
};
static_assert(std::size(kNames) == std::size(g_dxgi_procs));
static_assert(std::is_same_v<decltype(fw_CreateDXGIFactory), decltype(CreateDXGIFactory)>);
static_assert(std::is_same_v<decltype(fw_CreateDXGIFactory1), decltype(CreateDXGIFactory1)>);
static_assert(std::is_same_v<decltype(fw_CreateDXGIFactory2), decltype(CreateDXGIFactory2)>);

INIT_ONCE g_load_once = INIT_ONCE_STATIC_INIT;
thread_local bool t_loading = false;
HMODULE g_system_dxgi = nullptr;

BOOL CALLBACK LoadSystemDxgi(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t path[MAX_PATH + 16]{};
  constexpr wchar_t suffix[] = L"\\dxgi.dll";
  const UINT n = GetSystemDirectoryW(path, static_cast<UINT>(std::size(path)));
  if (!n || n + std::size(suffix) > std::size(path)) return FALSE;
  std::memcpy(path + n, suffix, sizeof(suffix));

  HMODULE module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) return FALSE;
  wchar_t actual[std::size(path)]{};
  const DWORD len = GetModuleFileNameW(module, actual, static_cast<DWORD>(std::size(actual)));
  if (module == fw::g_self_module || !len || len >= std::size(actual) ||
      CompareStringOrdinal(path, -1, actual, -1, TRUE) != CSTR_EQUAL) {
    FreeLibrary(module);
    return FALSE;
  }

  void* resolved[std::size(kNames)]{};
  for (size_t i = 0; i < std::size(kNames); ++i)
    resolved[i] = reinterpret_cast<void*>(GetProcAddress(module, kNames[i]));

  // Older Windows versions omit some optional exports. Their thunks return E_FAIL.
  if (!resolved[9] || !resolved[10] || !resolved[11]) {
    OutputDebugStringA("[FrameWarp] Missing System32 DXGI factory export.\n");
    FreeLibrary(module);
    return FALSE;
  }

  // MASM's fast path reads aligned pointers without entering InitOnce.
  g_system_dxgi = module;
  for (size_t i = 0; i < std::size(resolved); ++i)
    InterlockedExchangePointer(&g_dxgi_procs[i], resolved[i]);
  return TRUE;
}

std::once_flag g_core_once;
thread_local bool t_initializing = false;
bool g_observe = false;

void InitializeObservers() {
  // InitCore or a dependency may itself request a factory on this thread.
  t_initializing = true;
  fw::proxy::Observe([] {
    fw::InitCore(fw::g_self_module);
    if (!fw::IsEnabled()) return;

    // Detours and cached PCL callbacks can outlive the caller's LoadLibrary reference.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(fw::g_self_module), &pinned)) {
      fw::log::Warn("DXGI: cannot keep callbacks resident; forwarding only");
      return;
    }
    if (!fw::StartObservers()) return;
    g_observe = true;
    fw::InstallStreamlineAndNgxHooks();
  });
  t_initializing = false;
}

template <size_t Index, typename FactoryFn, typename... Args>
HRESULT CreateFactory(REFIID iid, void** out, Args... args) {
  fw_EnsureDxgiLoaded();
  if (t_loading || !g_dxgi_procs[Index]) {
    if (out) *out = nullptr;
    return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
  }
  const auto real = reinterpret_cast<FactoryFn>(g_dxgi_procs[Index]);
  if (t_initializing || fw::t_background || fw::g_process_terminating.load(std::memory_order_acquire))
    return real(args..., iid, out);

  fw::proxy::Observe([] { std::call_once(g_core_once, InitializeObservers); });
  const HRESULT hr = real(args..., iid, out);
  if (SUCCEEDED(hr) && out && *out && g_observe) {
    fw::proxy::Observe([&] {
      if (fw::IsEnabled()) fw::dxgi_hooks::ObserveFactory(static_cast<IUnknown*>(*out));
    });
  }
  return hr;
}

}  // namespace

HMODULE fw::proxy::SystemDxgi() noexcept {
  return g_system_dxgi;
}

extern "C" void fw_EnsureDxgiLoaded() {
  if (t_loading) return;
  const DWORD saved = GetLastError();
  t_loading = true;
  InitOnceExecuteOnce(&g_load_once, LoadSystemDxgi, nullptr, nullptr);
  t_loading = false;
  SetLastError(saved);
}

extern "C" HRESULT WINAPI fw_CreateDXGIFactory(REFIID riid, void** ppFactory) {
  return CreateFactory<9, decltype(&CreateDXGIFactory)>(riid, ppFactory);
}

extern "C" HRESULT WINAPI fw_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
  return CreateFactory<10, decltype(&CreateDXGIFactory1)>(riid, ppFactory);
}

extern "C" HRESULT WINAPI fw_CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
  return CreateFactory<11, decltype(&CreateDXGIFactory2)>(riid, ppFactory, Flags);
}

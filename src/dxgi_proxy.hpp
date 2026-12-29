// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>
#include <dxgi1_4.h>

extern "C" {
extern void* g_dxgi_procs[20];
void fw_EnsureDxgiLoaded();
HRESULT WINAPI fw_CreateDXGIFactory(REFIID riid, void** ppFactory);
HRESULT WINAPI fw_CreateDXGIFactory1(REFIID riid, void** ppFactory);
HRESULT WINAPI fw_CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory);
}

namespace fw::proxy {

// Valid after a successful fw_EnsureDxgiLoaded. The system module stays resident.
HMODULE SystemDxgi() noexcept;

// Keep observer failures and Win32 diagnostics out of the host's ABI.
// Only pass our own work here, never the call to the original implementation.
template <typename F>
void Observe(F&& action) noexcept {
  const DWORD saved = GetLastError();
  try {
    action();
  } catch (...) {
    OutputDebugStringA("[FrameWarp] Observer failed; forwarding unchanged.\n");
  }
  SetLastError(saved);
}

}  // namespace fw::proxy

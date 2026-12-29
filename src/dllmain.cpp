// SPDX-License-Identifier: MIT
#include "fw_common.hpp"
#include "fw_core_iface.hpp"

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    fw::g_self_module = module;
    DisableThreadLibraryCalls(module);
  } else if (reason == DLL_PROCESS_DETACH) {
    // Both process exit and explicit unload run under the loader lock.
    fw::g_process_terminating.store(true, std::memory_order_release);
    fw::ShutdownCore(true);
  }
  return TRUE;
}

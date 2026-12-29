// SPDX-License-Identifier: MIT
// Minimal call-forwarding shim built as fw_nvngx.dll (filename contains "nvngx.dll").
// Must be compiled with /Ob0 so calls are never tail-call optimized.
#include <windows.h>

using InitExtFn = int(__cdecl*)(unsigned long long, const wchar_t*, void*, int, const void*);
using CreateFn = int(__cdecl*)(void*, int, void*, void**);
using EvaluateFn = int(__cdecl*)(void*, const void*, const void*, void*);
using ReleaseFn = int(__cdecl*)(void*);
using ShutdownFn = int(__cdecl*)();

#define FW_SHIM extern "C" __declspec(dllexport) __declspec(noinline)

FW_SHIM int FwShim_Init(void* fn, unsigned long long app_id, const wchar_t* data_path, void* device, int sdk,
                        const void* info) {
  volatile int result = reinterpret_cast<InitExtFn>(fn)(app_id, data_path, device, sdk, info);
  return result;
}
FW_SHIM int FwShim_Create(void* fn, void* list, int feature, void* parameters, void** handle) {
  volatile int result = reinterpret_cast<CreateFn>(fn)(list, feature, parameters, handle);
  return result;
}
FW_SHIM int FwShim_Evaluate(void* fn, void* list, const void* handle, const void* parameters, void* callback) {
  volatile int result = reinterpret_cast<EvaluateFn>(fn)(list, handle, parameters, callback);
  return result;
}
FW_SHIM int FwShim_Release(void* fn, void* handle) {
  volatile int result = reinterpret_cast<ReleaseFn>(fn)(handle);
  return result;
}
FW_SHIM int FwShim_Shutdown(void* fn) {
  volatile int result = reinterpret_cast<ShutdownFn>(fn)();
  return result;
}
FW_SHIM int FwShim_ShutdownDevice(void* fn, void* device) {
  volatile int result = reinterpret_cast<int(__cdecl*)(void*)>(fn)(device);
  return result;
}
FW_SHIM int FwShim_AbiVersion() { return 1; }

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }

// SPDX-License-Identifier: MIT
// Shared contract between the DXGI/Streamline/NGX hook layer and the Frame Warp core engine.
#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>

#include <sl.h>
#include <sl_consts.h>
#include <sl_core_types.h>
#include <nvsdk_ngx_params.h>

#include "fw_config.hpp"

namespace fw {

// Called once outside DllMain loader lock (e.g., on first DXGI factory call).
void InitCore(HMODULE self_module);
bool StartObservers();

// Called on process exit or explicit teardown.
// If process_terminating is true (any DLL_PROCESS_DETACH),
// only set atomic stop flags. No waiting, release, logging, or flushing.
void ShutdownCore(bool process_terminating);

// Returns the loaded configuration (immutable after InitCore).
const FrameWarpConfig& Config();

// True if [FrameWarp] Enabled=1 after InitCore.
bool IsEnabled();

// Streamline hooks (read-only observers)
void OnConstants(const sl::Constants& values, uint32_t frame);
void OnTags(const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* cmd_buffer, int64_t frame);
void OnPresentMarker(uint32_t frame);
void OnSlShutdown();

// NGX Frame Generation read-only observer (called after EvaluateFeature returns success for DLSS-G feature 11)
void OnFrameGeneration(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params);

// Native DXGI SwapChain hooks
namespace dxgi_hooks {
bool HasD3D12SwapChain() noexcept;
}
void OnPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, HWND hwnd);
void OnDestroySwapchain(IDXGISwapChain* swapchain, bool resize);

// Periodic hook health check hook point called from OnPresent (implemented by streamline_ngx_hooks)
void PollExternalHooks();

}  // namespace fw

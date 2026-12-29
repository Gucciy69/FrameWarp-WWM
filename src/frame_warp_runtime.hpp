// SPDX-License-Identifier: MIT
#pragma once
// Standalone Reflex 2 Frame Warp runtime host (nvngx_latewarp.dll, NGX feature 15) for D3D12.
//
// Calls into nvngx_latewarp_fw.dll go through companion shim fw_nvngx.dll (whose filename contains
// "nvngx.dll") using a self-owned NVSDK_NGX_Parameter block so the game's NGX instance is never touched.
// Each warp runs on a private command list submitted to the swapchain's command queue before Present:
//   back buffer -> copy -> HUD/Hold/Layer/Background passes -> Latewarp runtime -> EdgeFix/Debug -> back buffer.
#include <windows.h>
#include <winreg.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "frame_warp_math.hpp"
#include "fw_log.hpp"
#include "latewarp_utils.hpp"
#include "nr_parameters.hpp"

namespace fw::runtime {

namespace math = fw::math;

enum class WaitResult { kCompleted, kTimedOut, kDeviceRemoved, kFailed };

inline const char* WaitResultName(WaitResult r) {
  switch (r) {
    case WaitResult::kCompleted: return "completed";
    case WaitResult::kTimedOut: return "timed out";
    case WaitResult::kDeviceRemoved: return "device removed";
    case WaitResult::kFailed: return "failed";
  }
  return "unknown";
}

enum class State : int {
  kOff = 0,        // not looked for yet
  kNoRuntime,      // nvngx_latewarp.dll not found
  kUnsigned,       // found, without NVIDIA's signature
  kNoShim,         // fw_nvngx.dll could not be written or found
  kRefused,        // the runtime refused this GPU or driver
  kFailed,         // a call failed; not tried again this session
  kFaulted,        // GPU timeout, device removed, or SEH fault; retain in-flight resources
  kReady,          // ready to warp
};

inline const char* StateName(State s) {
  static const char* kNames[] = {"not started",
                                 "nvngx_latewarp.dll not found",
                                 "nvngx_latewarp.dll is not NVIDIA's",
                                 "fw_nvngx.dll missing",
                                 "refused by the runtime",
                                 "failed",
                                 "faulted",
                                 "ready"};
  const int idx = static_cast<int>(s);
  return (idx >= 0 && idx < static_cast<int>(std::size(kNames))) ? kNames[idx] : "unknown";
}

// One warp's inputs. Every texture the runtime reads is in NON_PIXEL_SHADER_RESOURCE.
struct Inputs {
  ID3D12Resource* backbuffer = nullptr;  // in PRESENT before and after
  ID3D12Resource* depth = nullptr;
  uint32_t depth_w = 0, depth_h = 0;  // the part of the depth texture that holds the frame
  bool depth_inverted = false;
  ID3D12Resource* hudless = nullptr;  // optional, both or neither, the back buffer's size
  ID3D12Resource* ui = nullptr;
  // Without the game's HUD layer: its picture without the HUD for this frame (the back buffer's size). The HUD is
  // then where the back buffer differs from it (HudMask). On a generated frame, `last_hud` keeps the newest real
  // frame's HUD in place (generated frames carry that HUD).
  ID3D12Resource* scene = nullptr;
  bool last_hud = false;
  // With `last_hud`: the newest real frame's picture without the HUD, put under the HUD of the generated picture
  // (Compose).
  ID3D12Resource* last_scene = nullptr;
  // With `last_hud`: the game's own HUD layer of the newest real frame (the back buffer's size), when it tags one:
  // kept exactly on the generated frame, rather than the HUD found from the pictures.
  ID3D12Resource* last_ui = nullptr;
  // The HUD must stay (the game tags its picture without it): no warp when it cannot be kept, rather than a frame
  // whose HUD jumps with the scene.
  bool hud_required = false;
  // What is nearer than this (metres, from the depth) stays where it is (Latewarp.NoWarpMask).
  float hold_near_m = 0;
  // [FrameWarp] HoldGrowPx: what is held, grown by that many pixels around.
  uint32_t hold_grow_px = 0;
  // [FrameWarp] HoldMoving: what moves with the camera is held too using motion vectors against clipToPrevClip.
  ID3D12Resource* mvec = nullptr;
  uint32_t mvec_w = 0, mvec_h = 0;
  float mvec_scale[2]{};
  bool camera_motion_included = true;
  math::Mat4 clip_to_prev{};
  float hold_reach = 0;
  // What moved with the camera is remembered, the memory times this a present (0 forgets it, 1 keeps it).
  float memory_decay = 0;
  // HoldMoving by colour: the depth's frame's picture without the HUD and the one before's (the back buffer's size).
  ID3D12Resource *colour_now = nullptr, *colour_was = nullptr;
  // [FrameWarp] Background: the scene behind what is held, kept from the frames before.
  ID3D12Resource* bg_scene = nullptr;
  uint32_t bg_frame = 0;
  bool bg_is_newer = false;
  // The real frame before's depth, on a generated frame: its weapon lies between the two frames' places.
  ID3D12Resource* depth_before = nullptr;
  // [FrameWarp] Debug: what is held tinted green, the HUD found magenta, on the warped picture.
  bool debug = false;
  math::Mat4 drawn_view{}, drawn_proj{}, target_view{}, target_proj{};
  // A newer frame's picture without the HUD (the back buffer's size) and its camera (EdgeFix).
  ID3D12Resource* newer = nullptr;
  math::Mat4 newer_view{}, newer_proj{};
  // The older real frame's picture without the HUD and its camera, plus both frames' depths for hole filling.
  ID3D12Resource* older = nullptr;
  math::Mat4 older_view{}, older_proj{};
  ID3D12Resource *newer_depth = nullptr, *older_depth = nullptr;
  bool fill_holes = true;
  // With hold_near_m: weapon laid over the warped picture as a separate layer (Layer).
  bool viewmodel_layer = false;
};

class Host {
 public:
  // Once: locate nvngx_latewarp.dll and extract companion shim fw_nvngx.dll.
  State Locate(const std::wstring& runtime_path, const std::filesystem::path& self_dir,
               const std::filesystem::path& exe_dir) {
    std::lock_guard guard(lock_);
    if (state_ != State::kOff) return state_;
    std::vector<std::filesystem::path> candidates;
    std::error_code error;
    if (!runtime_path.empty()) {
      std::filesystem::path c(runtime_path);
      candidates.push_back(std::filesystem::is_directory(c, error) ? c / L"nvngx_latewarp.dll" : c);
    }
    if (!exe_dir.empty()) {
      candidates.push_back(exe_dir / L"Streamline" / L"nvngx_latewarp.dll");
    }
    if (!self_dir.empty()) {
      candidates.push_back(self_dir / L"Streamline" / L"nvngx_latewarp.dll");
    }
    if (!exe_dir.empty()) {
      candidates.push_back(exe_dir / L"Engine" / L"Plugins" / L"Runtime" / L"Nvidia" / L"StreamlineCore" /
                           L"Binaries" / L"ThirdParty" / L"Win64" / L"nvngx_latewarp.dll");
    }
    if (!self_dir.empty()) {
      candidates.push_back(self_dir / L"nvngx_latewarp.dll");
    }
    if (!exe_dir.empty()) {
      candidates.push_back(exe_dir / L"nvngx_latewarp.dll");
    }
    for (const auto& finals : FinalsCopies()) candidates.push_back(finals);

    for (const auto& c : candidates) {
      if (!c.empty() && std::filesystem::is_regular_file(c, error)) {
        path_ = c.wstring();
        break;
      }
    }
    if (path_.empty()) {
      return Set(State::kNoRuntime,
                 "nvngx_latewarp.dll was not found at [FrameWarp] RuntimePath, in Streamline\\, beside the DLL/game, "
                 "or in Steam THE FINALS.");
    }
    version_ = fw::latewarp::FileVersion(path_);
    fw::log::Printf(fw::log::Level::kInfo, "FrameWarp: runtime %ls, version %s", path_.c_str(),
                    version_.empty() ? "unknown" : version_.c_str());
    if (!fw::latewarp::SignedByNvidia(path_)) {
      return Set(State::kUnsigned, "nvngx_latewarp.dll does not carry NVIDIA's signature; not loaded.");
    }
    shim_ = fw::latewarp::ExtractShim();
    if (shim_.empty()) {
      return Set(State::kNoShim, "fw_nvngx.dll could not be extracted or verified.");
    }
    located_ = true;
    return state_ = State::kOff;
  }

  State state() const { return state_; }
  bool located() const { return located_; }
  bool unavailable() const { return state_ != State::kOff && state_ != State::kReady; }
  bool faulted() const { return state_ == State::kFaulted; }
  const std::wstring& path() const { return path_; }
  const std::string& version() const { return version_; }
  const std::string& why() const { return why_; }
  uint64_t warps() const { return warps_.load(std::memory_order_relaxed); }

  // Records the warp of `in.backbuffer` and submits it on `queue`, ahead of the present. False when nothing was
  // submitted (the frame goes out as it is). Never blocks indefinitely for the GPU.
  bool Warp(ID3D12CommandQueue* queue, const Inputs& given) {
    Inputs in = given;  // its depth may be swapped for one turned into R32_FLOAT (DepthAsFloat)
    if (queue == nullptr || in.backbuffer == nullptr || in.depth == nullptr) return false;
    std::lock_guard guard(lock_);
    if (!located_ || (state_ != State::kOff && state_ != State::kReady)) return false;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return false;
    Step("start");
    if (state_ == State::kOff && !Start(device.Get())) return false;
    if (device.Get() != device_.Get()) return false;  // another device than the one the runtime was started on
    Step("back buffer description");
    const D3D12_RESOURCE_DESC bd = in.backbuffer->GetDesc();
    Step("pictures");
    if (!Pictures(bd)) return false;
    const uint32_t slot_index = static_cast<uint32_t>(next_ % kSlots);
    Slot& slot = slots_[slot_index];
    const uint64_t completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) return Fault("D3D12 device removed");
    if (completed < slot.done) {
      HANDLE event = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
      if (event != nullptr && SUCCEEDED(fence_->SetEventOnCompletion(slot.done, event))) WaitForSingleObject(event, 3);
      if (event != nullptr) CloseHandle(event);
      const uint64_t after = fence_->GetCompletedValue();
      if (after == UINT64_MAX) return Fault("D3D12 device removed");
      if (after < slot.done) {
        busy_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
    }
    if (slot.masked) {
      slot.masked = false;
      Measure(slot_index);
    }
    if (slot.held) {
      slot.held = false;
      if (mask_counts_ != nullptr && hold_samples_ != 0)
        held_permille_.store(static_cast<uint32_t>(1000.0 * mask_counts_[kSlots + slot_index] / double(hold_samples_)),
                             std::memory_order_relaxed);
    }
    Step("command list reset");
    if (FAILED(slot.allocator->Reset()) || FAILED(list_->Reset(slot.allocator.Get(), nullptr)))
      return Fail("command list reset");
    ID3D12GraphicsCommandList* l = list_.Get();
    // A depth of 24 bits with stencil comes as its bits (R32_UINT): into R32_FLOAT first.
    if (in.depth->GetDesc().Format == DXGI_FORMAT_R32_UINT) {
      if (!DepthAsFloat(l, in.depth, slot_index)) {
        l->Close();
        return false;
      }
      if (in.newer_depth == in.depth) in.newer_depth = depth_float_.Get();
      in.depth = depth_float_.Get();
      in.depth_before = nullptr;
      in.older_depth = nullptr;
    }
    // The feature, for this size.
    if (!feature_ || width_ != bd.Width || height_ != bd.Height) {
      if (feature_) {
        const WaitResult wr = WaitIdle(queue);
        if (wr != WaitResult::kCompleted) {
          l->Close();
          return Fault(WaitResultName(wr));
        }
        ReleaseFeature();
      }
      P()->Set("Latewarp.Output.Width", static_cast<unsigned>(bd.Width));
      P()->Set("Latewarp.Output.Height", static_cast<unsigned>(bd.Height));
      P()->Set("CreationNodeMask", 1u);
      P()->Set("VisibilityNodeMask", 1u);
      Step("CreateFeature");
      const int r = create_(create_fn_, l, kFeature, &params_, reinterpret_cast<void**>(&feature_));
      if (r != 1 || feature_ == nullptr) {
        feature_ = nullptr;
        l->Close();
        return Fail(("CreateFeature 0x" + Hex(r)).c_str());
      }
      width_ = static_cast<uint32_t>(bd.Width);
      height_ = bd.Height;
      char text[96];
      std::snprintf(text, sizeof(text), "NVIDIA's feature (NGX 15) created for %ux%u.", width_, height_);
      Log(text);
    }
    // The picture as it is, read by the runtime.
    Step("copy of the back buffer");
    Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(l, colour_.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(colour_.Get(), in.backbuffer);
    Barrier(l, colour_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    // The two cameras, also where the card reads them when it runs the warp.
    float buffer[32];
    if (!math::MatrixBuffer(in.target_view.data(), in.target_proj.data(), in.drawn_view.data(), in.drawn_proj.data(),
                            buffer)) {
      Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
      l->Close();
      return false;
    }
    std::memcpy(slot.mapped, buffer, sizeof(buffer));
    std::memcpy(mats_[0], in.target_view.data(), 64);
    std::memcpy(mats_[1], in.target_proj.data(), 64);
    std::memcpy(mats_[2], in.drawn_view.data(), 64);
    std::memcpy(mats_[3], in.drawn_proj.data(), 64);
    // The HUD: the game's layers; else one found from its picture without the HUD; else, on a generated frame, the
    // newest one found (over the generated picture itself, which carries that HUD).
    ID3D12Resource *hudless = nullptr, *ui = nullptr;
    const uint64_t now = GetTickCount64();
    if (in.hudless != nullptr && in.ui != nullptr) {
      hudless = in.hudless;
      ui = in.ui;
      if (HudMask(l, in.hudless, slot_index)) {
        slot.masked = true;
        mask_tick_ = now;
      }
    } else if (in.scene != nullptr && HudMask(l, in.scene, slot_index)) {
      slot.masked = true;
      mask_tick_ = now;
      hudless = in.scene;
      ui = ui_.Get();
      found_.fetch_add(1, std::memory_order_relaxed);
    } else if (in.last_hud && in.last_ui != nullptr && MaskReady()) {
      hudless =
          in.last_scene != nullptr && Compose(l, in.last_scene, slot_index, in.last_ui) ? scene_.Get() : colour_.Get();
      ui = in.last_ui;
      reused_.fetch_add(1, std::memory_order_relaxed);
    } else if ((in.last_hud || in.last_scene != nullptr) && ui_ && mask_tick_ != 0 && now - mask_tick_ < 3000 &&
               !mask_off_) {
      hudless = in.last_scene != nullptr && Compose(l, in.last_scene, slot_index) ? scene_.Get() : colour_.Get();
      ui = ui_.Get();
      reused_.fetch_add(1, std::memory_order_relaxed);
    }
    bool hud = hudless != nullptr && ui != nullptr;
    if (!hud && in.hud_required && !mask_off_) {
      l->Close();
      no_hud_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    // What is near stays: the weapon in the hands.
    const bool held = in.hold_near_m > 0 && Hold(l, in, slot_index);
    if (held) slot.held = true;
    // The weapon as a layer over the warp, rather than held by the runtime.
    const bool layered =
        held && in.viewmodel_layer && Layer(l, in, hud ? hudless : colour_.Get(), hud ? ui : nullptr, slot_index);
    if (layered) {
      hudless = layer_scene_.Get();
      ui = layer_ui_.Get();
      hud = true;
    }
    // The scene behind what is held, kept from the frames before (EdgeFix shows it where the turn brings it out).
    bg_ready_ = held && !layered && KeepBackground(l, in, slot_index);
    P()->Set("Latewarp.NoWarpMask", held && !layered ? nowarp_.Get() : static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Latewarp.HudlessColor", hud ? hudless : colour_.Get());
    P()->Set("Latewarp.Backbuffer", hud ? colour_.Get() : static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Latewarp.UIColorAlpha", hud ? ui : static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Depth", in.depth);
    P()->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Output", output_.Get());
    for (const char* key :
         {"Latewarp.HudlessColor", "Latewarp.Output", "Latewarp.Backbuffer", "Latewarp.UIColorAlpha"})
      Subrect(key, width_, height_);
    Subrect("Latewarp.Depth", in.depth_w ? in.depth_w : width_, in.depth_h ? in.depth_h : height_);
    Subrect("Latewarp.NoWarpMask", held && !layered ? width_ : 0, held && !layered ? height_ : 0);
    P()->Set("Latewarp.MatrixBuffer", static_cast<void*>(slot.matrices.Get()));
    P()->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(mats_[0]));
    P()->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(mats_[1]));
    P()->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(mats_[2]));
    P()->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(mats_[3]));
    P()->Set("Latewarp.DepthInverted", in.depth_inverted ? 1u : 0u);
    P()->Set("Latewarp.EvalFlags", 0u);
    P()->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    P()->Set("Latewarp.IsRenderedFrame", 0u);
    P()->Set("Latewarp.FrameID", ++frame_id_);
    Step("EvaluateFeature");
    const int r = evaluate_(evaluate_fn_, l, feature_, &params_, nullptr);
    if (r != 1) {
      l->Close();
      const WaitResult wr = WaitIdle(queue);
      if (wr != WaitResult::kCompleted) {
        return Fault(WaitResultName(wr));
      }
      ReleaseFeature();
      return Fail(r == kPlatformError
                      ? "EvaluateFeature 0xBAD00002: NVIDIA's runtime could not launch its shaders "
                        "(NvAPI_D3D12_LaunchCubinShader; check sl.log)"
                      : ("EvaluateFeature 0x" + Hex(r)).c_str());
    }
    EdgeFix(l, in, hud ? hudless : colour_.Get(), hud ? ui : nullptr, buffer, slot_index);
    if (in.debug) Tint(l, held, hud && ui == ui_.Get(), slot_index);
    // The warped picture back in place.
    Step("copy back to the back buffer");
    Barrier(l, output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(in.backbuffer, output_.Get());
    Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    Barrier(l, output_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(l->Close())) return Fail("command list close");
    ID3D12CommandList* lists[] = {l};
    Step("ExecuteCommandLists");
    queue->ExecuteCommandLists(1, lists);
    const uint64_t target = fence_value_ + 1;
    if (FAILED(queue->Signal(fence_.Get(), target))) {
      return Fault("queue->Signal failed");
    }
    fence_value_ = target;
    slot.done = target;
    ++next_;
    warps_.fetch_add(1, std::memory_order_relaxed);
    Step("");
    return true;
  }

  // Where the last warp was (for SEH fault diagnostics).
  const char* step() const { return step_.load(std::memory_order_relaxed); }
  // A fault inside Warp: off for the session. No lock: the faulting call may still hold it.
  void Crashed(unsigned long code) {
    char text[160];
    std::snprintf(text, sizeof(text), "a fault (0x%08lX) during \"%s\"; Frame Warp is off for this session.", code,
                  step());
    state_ = State::kFaulted;
    why_ = text;
    fw::log::Printf(fw::log::Level::kError, "FrameWarp: %s", text);
  }
  bool crashed() const { return state_ == State::kFaulted && why_.rfind("a fault", 0) == 0; }

  uint64_t busy() const { return busy_.load(std::memory_order_relaxed); }
  uint64_t edges_newer() const { return edges_newer_.load(std::memory_order_relaxed); }
  uint64_t edges_older() const { return edges_older_.load(std::memory_order_relaxed); }
  uint64_t holes() const { return holes_.load(std::memory_order_relaxed); }
  uint64_t layered() const { return layered_.load(std::memory_order_relaxed); }
  uint64_t by_colour() const { return by_colour_.load(std::memory_order_relaxed); }
  uint64_t background() const { return bg_used_.load(std::memory_order_relaxed); }
  uint64_t hud_found() const { return found_.load(std::memory_order_relaxed); }
  uint64_t hud_reused() const { return reused_.load(std::memory_order_relaxed); }
  uint32_t held_permille() const { return held_permille_.load(std::memory_order_relaxed); }
  uint64_t no_hud() const { return no_hud_.load(std::memory_order_relaxed); }
  uint64_t hud_composed() const { return composed_.load(std::memory_order_relaxed); }
  uint32_t hud_share_permille() const { return share_permille_.load(std::memory_order_relaxed); }

  // Before the game's Streamline shuts down, or its device goes: the feature released, the runtime shut down and
  // unloaded while the log sinks it was given still exist. Frame Warp stays off afterwards.
  // Only releases feature, internal textures, and snippet module if GPU wait strictly completes.
  WaitResult Shutdown(ID3D12CommandQueue* queue) {
    std::lock_guard guard(lock_);
    if (state_ == State::kFaulted) return WaitResult::kFailed;
    if (feature_ != nullptr || fence_value_ > 0) {
      const WaitResult wr = queue != nullptr ? WaitIdle(queue) : WaitIdleAll();
      if (wr != WaitResult::kCompleted) {
        Fault(WaitResultName(wr));
        return wr;
      }
      ReleaseFeature();
    }
    colour_.Reset();
    output_.Reset();
    ui_.Reset();
    scene_.Reset();
    nowarp_.Reset();
    memory_.Reset();
    hud_history_.Reset();
    layer_scene_.Reset();
    layer_ui_.Reset();
    depth_float_.Reset();
    ResetBackground();
    mask_tick_ = 0;
    picture_ = {};
    if (snippet_ != nullptr) {
      if (shutdown_device_ != nullptr && shutdown1_fn_ != nullptr && device_) {
        shutdown_device_(shutdown1_fn_, device_.Get());
      } else if (shutdown_ != nullptr && shutdown_fn_ != nullptr) {
        shutdown_(shutdown_fn_);
      }
      FreeLibrary(snippet_);
      snippet_ = nullptr;
      Log("NVIDIA's runtime shut down and unloaded, before the game's Streamline.");
    }
    if (located_ && state_ != State::kFailed && state_ != State::kFaulted) {
      state_ = State::kFailed;
      why_ = "the game's Streamline shut down";
    }
    return WaitResult::kCompleted;
  }

  // Before the device or the swap chain goes (or resizes): the GPU is waited for, the feature released.
  // Only releases feature and internal textures if GPU wait strictly completes.
  WaitResult Release(ID3D12CommandQueue* queue) {
    std::lock_guard guard(lock_);
    if (state_ == State::kFaulted) return WaitResult::kFailed;
    if (feature_ != nullptr || fence_value_ > 0) {
      const WaitResult wr = queue != nullptr ? WaitIdle(queue) : WaitIdleAll();
      if (wr != WaitResult::kCompleted) {
        Fault(WaitResultName(wr));
        return wr;
      }
      ReleaseFeature();
    }
    colour_.Reset();
    output_.Reset();
    ui_.Reset();
    scene_.Reset();
    nowarp_.Reset();
    memory_.Reset();
    hud_history_.Reset();
    layer_scene_.Reset();
    layer_ui_.Reset();
    depth_float_.Reset();
    ResetBackground();
    mask_tick_ = 0;
    picture_ = {};
    width_ = height_ = 0;
    return WaitResult::kCompleted;
  }

  // The names the runtime asked for, for diagnostics.
  std::string Asked() const {
    std::string text;
    for (const auto& [name, found] : params_.Asked())
      if (!found) text += (text.empty() ? "" : ", ") + name;
    return text;
  }

 private:
  static constexpr int kFeature = 15, kSnippetSdk = 0x15, kSlots = 8, kPlatformError = int(0xBAD00002);

  static constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  using ShimInit = int(__cdecl*)(void*, unsigned long long, const wchar_t*, void*, int, const void*);
  using ShimCreate = int(__cdecl*)(void*, void*, int, void*, void**);
  using ShimEvaluate = int(__cdecl*)(void*, void*, const void*, const void*, void*);
  using ShimRelease = int(__cdecl*)(void*, void*);
  using ShimShutdown = int(__cdecl*)(void*);
  using ShimShutdownDevice = int(__cdecl*)(void*, void*);
  using ShimAbiVersion = int(__cdecl*)();
  struct Slot {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12Resource> matrices;  // 256 bytes, upload heap, mapped for good
    float* mapped = nullptr;
    uint64_t done = 0;
    bool masked = false;  // its list found the HUD; its count is read when the slot comes round again
    bool held = false;    // its list held what is near; likewise
  };

  // ---- 1. HUD mask extraction shader
  static constexpr char kMaskShader[] = R"(
Texture2D<float4> Real : register(t0);
Texture2D<float4> Hudless : register(t1);
RWTexture2D<float4> Ui : register(u0);
RWByteAddressBuffer Count : register(u1);
RWTexture2D<float> History : register(u2);
cbuffer Params : register(b0) { uint2 size; float tolerance; uint slot; };
bool Hud(int2 p) {
  const float3 d = abs(Real[p].rgb - Hudless[p].rgb);
  return max(d.r, max(d.g, d.b)) > tolerance;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const bool centre = Hud(int2(id.xy));
  bool hud = centre;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
      hud = hud || Hud(clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(size) - 1));
  if (hud && (id.x & 3) == 0 && (id.y & 3) == 0) Count.InterlockedAdd(slot * 4, 1);
  float a = centre ? 1.0 : (hud ? 0.5 : 0.0);
  a = max(a, History[id.xy] * 0.5);
  if (a < 0.2) a = 0;
  History[id.xy] = a;
  Ui[id.xy] = a > 0 ? float4(Real[id.xy].rgb, a) : float4(0, 0, 0, 0);
}
)";

  // ---- 2. HUD compose shader for generated frames
  static constexpr char kComposeShader[] = R"(
Texture2D<float4> Real : register(t0);
Texture2D<float4> Scene : register(t1);
Texture2D<float4> Ui : register(t2);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  Out[id.xy] = Ui[id.xy].a > 0.5 ? float4(Scene[id.xy].rgb, 1) : Real[id.xy];
}
)";

  // ---- 3. Edges & holes repair shader
  static constexpr char kEdgeShader[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float4> Newer : register(t1);
Texture2D<float4> Ui : register(t2);
Texture2D<float4> Older : register(t3);
Texture2D<float> Depth : register(t4);
Texture2D<float> NewerDepth : register(t5);
Texture2D<float> OlderDepth : register(t6);
Texture2D<float> Held : register(t7);
Texture2D<float4> BgColour : register(t8);
Texture2D<float> BgDepth : register(t9);
RWTexture2D<float4> Out : register(u0);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) {
  row_major float4x4 to_drawn;
  row_major float4x4 to_newer;
  row_major float4x4 to_older;
  uint2 size;
  uint2 depth_size;
  float far_z;
  uint flags;
  float hold;  // HoldNearCm in metres: what is nearer stays in place, 0 none
  float4 lin;  // the projection's [10], [11], [14], [15]: a depth's distance
};
float2 Uv(float4x4 m, float4 c, out bool inside, out float z) {
  const float4 p = mul(c, m);
  const float3 n = p.xyz / p.w;
  const float2 uv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
  const float2 margin = 0.5 / float2(size);
  inside = p.w > 0 && all(uv >= margin) && all(uv <= 1 - margin);
  z = n.z;
  return uv;
}
float DepthAt(Texture2D<float> t, float2 uv) {
  const int2 q = clamp(int2(uv * float2(depth_size)), int2(0, 0), int2(depth_size) - 1);
  return t.Load(int3(q, 0));
}
float Dist(float d) { return min(abs((lin.z - d * lin.w) / (d * lin.y - lin.x)), 1e6); }
bool Same(float a, float b) {
  const float da = Dist(a), db = Dist(b);
  return abs(da - db) <= 0.04 * max(da, db);
}
void Put(uint2 at, float3 c, float3 tint) {
  Out[at] = float4((flags & 64) != 0 ? lerp(c, tint, 0.6) : c, 1);
}
int2 Texel(float2 uv) { return clamp(int2(uv * float2(size)), int2(0, 0), int2(size) - 1); }
bool Background(uint2 at, float2 ndc) {
  const float4x4 to_bg = (flags & 256) != 0 ? to_newer : to_drawn;
  bool inside, shown;
  float z;
  if (hold > 0) {
    float own = DepthAt(Depth, Uv(to_drawn, float4(ndc, far_z, 1), shown, z));
    [unroll] for (int i = 0; i < 3; ++i) own = DepthAt(Depth, Uv(to_drawn, float4(ndc, own, 1), shown, z));
    if (Dist(own) < 1.5 * hold) return false;
  }
  float2 b = Uv(to_bg, float4(ndc, far_z, 1), inside, z);
  float d = BgDepth[Texel(b)];
  [unroll] for (int i = 0; i < 3; ++i) {
    if (!(d >= 0) || !inside) return false;
    b = Uv(to_bg, float4(ndc, d, 1), inside, z);
    d = BgDepth[Texel(b)];
  }
  if (!(d >= 0) || !inside) return false;
  const float2 drawn = Uv(to_drawn, float4(ndc, d, 1), shown, z);
  if (!shown || Held[Texel(drawn)] < 0.5) return false;
  Put(at, BgColour[Texel(b)].rgb, float3(1, 1, 0));
  return true;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  if ((flags & 2) != 0 && Ui[id.xy].a > 0.5) return;
  const float2 uv = (float2(id.xy) + 0.5) / float2(size);
  const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
  bool inside, shown;
  float z;
  const float2 drawn = Uv(to_drawn, float4(ndc, far_z, 1), inside, z);
  if (!inside) {
    if ((flags & 1) != 0) {
      const float2 p = Uv(to_newer, float4(ndc, far_z, 1), shown, z);
      if (shown) {
        Put(id.xy, Newer.SampleLevel(Linear, p, 0).rgb, float3(1, 0.5, 0));
        return;
      }
    }
    if ((flags & 4) != 0) {
      const float2 p = Uv(to_older, float4(ndc, far_z, 1), shown, z);
      if (shown) {
        Put(id.xy, Older.SampleLevel(Linear, p, 0).rgb, float3(1, 0.5, 0));
        return;
      }
    }
    Put(id.xy, Source.SampleLevel(Linear, saturate(drawn), 0).rgb, float3(1, 0.5, 0));
    return;
  }
  if ((flags & 128) != 0 && Held[id.xy] < 0.5 && Background(id.xy, ndc)) return;
  if ((flags & 8) == 0) return;
  float d = DepthAt(Depth, drawn);
  [unroll] for (int i = 0; i < 3; ++i) d = DepthAt(Depth, Uv(to_drawn, float4(ndc, d, 1), shown, z));
  const float d2 = DepthAt(Depth, Uv(to_drawn, float4(ndc, d, 1), shown, z));
  if (Same(d, d2)) return;
  const bool first_far = Dist(d) > Dist(d2);
  const float back = first_far ? d : d2, front = first_far ? d2 : d;
  if (Dist(back) < 1.3 * Dist(front)) return;
  if (hold > 0 && Dist(front) < hold) return;
  if ((flags & 1) != 0) {
    const float2 p = Uv(to_newer, float4(ndc, back, 1), shown, z);
    if (shown && ((flags & 16) == 0 || Same(DepthAt(NewerDepth, p), z))) {
      Put(id.xy, Newer.SampleLevel(Linear, p, 0).rgb, float3(0, 0.3, 1));
      return;
    }
  }
  if ((flags & 4) != 0 && (flags & 32) != 0) {
    const float2 p = Uv(to_older, float4(ndc, back, 1), shown, z);
    if (shown && Same(DepthAt(OlderDepth, p), z)) Put(id.xy, Older.SampleLevel(Linear, p, 0).rgb, float3(0, 1, 1));
  }
}
)";

  // ---- 4. Weapon layer separation shader
  static constexpr char kLayerShader[] = R"(
Texture2D<float4> Scene : register(t0);
Texture2D<float4> Real : register(t1);
Texture2D<float> Held : register(t2);
Texture2D<float4> Ui : register(t3);
Texture2D<float4> Newer : register(t4);
RWTexture2D<float4> OutScene : register(u0);
RWTexture2D<float4> OutUi : register(u1);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) { row_major float4x4 to_newer; uint2 size; float far_z; uint flags; };
bool Inside(int2 p) { return all(p >= 0) && all(p < int2(size)); }
static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
bool HeldNear(int2 p, int r) {
  if (Held[p] >= 0.5) return true;
  [unroll] for (int i = 0; i < 8; ++i) {
    const int2 a = p + kDirs[i] * r, b = p + kDirs[i] * (r / 2);
    if ((Inside(a) && Held[a] >= 0.5) || (Inside(b) && Held[b] >= 0.5)) return true;
  }
  return false;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const int2 p = int2(id.xy);
  const float4 ui = (flags & 2) != 0 ? Ui[p] : float4(0, 0, 0, 0);
  const bool held = Held[p] >= 0.5;
  if (!held && !HeldNear(p, 24)) {
    OutScene[p] = Scene[p];
    OutUi[p] = ui;
    return;
  }
  OutUi[p] = !held ? ui : (ui.a > 0.5 ? ui : float4(Real[p].rgb, 1));
  if ((flags & 1) != 0) {
    const float2 uv = (float2(p) + 0.5) / float2(size);
    const float4 c = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, far_z, 1), to_newer);
    if (c.w > 0) {
      const float2 n = c.xy / c.w;
      const float2 nuv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
      const int2 q = int2(nuv * float2(size));
      if (all(nuv >= 0) && all(nuv <= 1) && Inside(q) && !HeldNear(q, 64)) {
        OutScene[p] = float4(Newer.SampleLevel(Linear, nuv, 0).rgb, 1);
        return;
      }
    }
  }
  float3 sum = 0;
  float found = 0;
  [unroll] for (int i = 0; i < 8; ++i) {
    [loop] for (int step = 16; step <= 512; step *= 2) {
      const int2 q = p + kDirs[i] * step;
      if (!Inside(q)) break;
      if (!HeldNear(q, 24)) {
        sum += Scene[q].rgb;
        found += 1;
        break;
      }
    }
  }
  OutScene[p] = found > 0 ? float4(sum / found, 1) : Scene[p];
}
)";

  // ---- 5. 24-bit depth unpack shader
  static constexpr char kDepthShader[] = R"(
Texture2D<uint> Bits : register(t0);
RWTexture2D<float> Depth : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  Depth[id.xy] = float(Bits[id.xy] & 0xFFFFFF) / 16777215.0;
}
)";

  // ---- 6. Near / moving / colour hold mask shader
  static constexpr char kHoldShader[] = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float> Before : register(t1);
Texture2D<float2> Motion : register(t2);
RWTexture2D<float> Mask : register(u0);
RWByteAddressBuffer Count : register(u1);
RWTexture2D<float> Memory : register(u2);
Texture2D<float4> Now : register(t3);
Texture2D<float4> Was : register(t4);
cbuffer Params : register(b0) {
  uint2 size; uint2 depth_size;
  float a; float b; float c; float limit;
  uint slot; uint grow; uint moving; uint camera_included;
  float2 mv_scale; uint2 mv_size;
  float reach; float min_uv; float decay; uint remember;
  row_major float4x4 to_prev;
};
float DistanceAt(float d) {
  const float den = c * d - a;
  return abs(den) > 1e-12 ? abs(b / den) : 1e30;
}
bool NearAt(float d) { return DistanceAt(d) < limit; }
bool CameraMotion(float2 uv, float d, out float2 cam) {
  const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), to_prev);
  cam = float2(0, 0);
  if (!(prev.w > 1e-6)) return false;
  cam = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv;
  return true;
}
float3 Tone(float3 c) { c = max(c, 0); return c / (1 + c); }
float Differ(float3 x, float3 y) { const float3 d = abs(Tone(x) - Tone(y)); return max(d.r, max(d.g, d.b)); }
bool Inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
bool StaysByColour(uint2 at, int2 q) {
  const float2 uv = (float2(at) + 0.5) / float2(size);
  float2 cam;
  if (!CameraMotion(uv, Depth[q], cam) || length(cam) < 1.5 * min_uv || !Inside(uv + cam)) return false;
  const int2 from = int2((uv + cam) * float2(size));
  float still = 0, world = 0;
  [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x) {
      const int2 o = int2(x, y);
      const int2 a = clamp(int2(at) + o, int2(0, 0), int2(size) - 1);
      const float3 now = Now[a].rgb;
      still += Differ(now, Was[a].rgb);
      world += Differ(now, Was[clamp(from + o, int2(0, 0), int2(size) - 1)].rgb);
    }
  return world > 2.0 && still < 0.25 * world;
}
bool BesideNear(int2 q) {
  static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
  const float scale = float(depth_size.x) / float(size.x);
  [unroll] for (int k = 1; k <= 3; ++k) {
    const int step = max(1, int(8.0 * k * scale));
    [unroll] for (int i = 0; i < 8; ++i) {
      const int2 p = clamp(q + kDirs[i] * step, int2(0, 0), int2(depth_size) - 1);
      if (NearAt(Depth[p])) return true;
    }
  }
  return false;
}
bool Moving(int2 p) {
  const float d = Depth[p];
  if (DistanceAt(d) >= reach) return false;
  const float2 uv = (float2(p) + 0.5) / float2(depth_size);
  float2 cam;
  if (!CameraMotion(uv, d, cam)) return false;
  const float moved = length(cam);
  if (!(moved >= min_uv)) return false;
  const int2 m = clamp(int2(uv * float2(mv_size)), int2(0, 0), int2(mv_size) - 1);
  const float2 mv = Motion[m] * mv_scale;
  const float2 total = camera_included != 0 ? mv : mv + cam;
  return length(total) < 0.3 * moved;
}
bool NearDepth(int2 p) { return NearAt(Depth[p]) || NearAt(Before[p]); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const int2 q = int2((float2(id.xy) + 0.5) * float2(depth_size) / float2(size));
  const int r = 2 + int(grow), s = max(1, (2 * r + 5) / 6), n = (2 * r + s - 1) / s;
  bool near = false, moved = false;
  [loop] for (int i = 0; i <= n && !near && !moved; ++i)
    [loop] for (int j = 0; j <= n && !near && !moved; ++j) {
      const int2 p = clamp(q + int2(min(j * s, 2 * r) - r, min(i * s, 2 * r) - r), int2(0, 0), int2(depth_size) - 1);
      near = NearDepth(p);
      if (!near && (moving & 1) != 0) moved = Moving(p);
    }
  const bool by_colour = !near && !moved && (moving & 2) != 0 && BesideNear(q) && StaysByColour(id.xy, q);
  float kept = 0;
  if (remember != 0) {
    const float was = Memory[id.xy];
    kept = max(moved ? 1.0 : 0.0, (was == was ? was : 0.0) * decay);
    Memory[id.xy] = kept;
  }
  const bool held = near || moved || by_colour || kept >= 0.5;
  if (held && (id.x & 3) == 0 && (id.y & 3) == 0) Count.InterlockedAdd(slot * 4, 1);
  Mask[id.xy] = held ? 1.0 : 0.0;
}
)";

  // ---- 7. Debug overlay tint shader
  static constexpr char kDebugShader[] = R"(
Texture2D<float> Held : register(t0);
Texture2D<float4> Ui : register(t1);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) { uint2 size; uint held; uint hud; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  float4 c = Out[id.xy];
  if (held != 0 && Held[id.xy] > 0.5) c.rgb = lerp(c.rgb, float3(0, 1, 0), 0.4);
  if (hud != 0 && Ui[id.xy].a > 0.5) c.rgb = lerp(c.rgb, float3(1, 0, 1), 0.4);
  Out[id.xy] = c;
}
)";

  // ---- 8. Historical background buffer shader
  static constexpr char kBackgroundShader[] = R"(
Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float> Held : register(t2);
Texture2D<float4> OldColour : register(t3);
Texture2D<float> OldDepth : register(t4);
RWTexture2D<float4> NewColour : register(u0);
RWTexture2D<float> NewDepth : register(u1);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) { uint2 size; uint2 depth_size; uint keep; uint3 pad; row_major float4x4 to_prev; };
bool HeldNear(int2 p) {
  static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
  if (Held[p] >= 0.5) return true;
  [unroll] for (int i = 0; i < 8; ++i)
    [unroll] for (int r = 3; r <= 6; r += 3) {
      const int2 q = clamp(p + kDirs[i] * r, int2(0, 0), int2(size) - 1);
      if (Held[q] >= 0.5) return true;
    }
  return false;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  if (!HeldNear(int2(id.xy))) {
    const int2 q = clamp(int2((float2(id.xy) + 0.5) * float2(depth_size) / float2(size)), int2(0, 0), int2(depth_size) - 1);
    NewColour[id.xy] = float4(Scene[id.xy].rgb, 1);
    NewDepth[id.xy] = Depth[q];
    return;
  }
  NewColour[id.xy] = float4(0, 0, 0, 0);
  NewDepth[id.xy] = -1;
  if (keep == 0) return;
  const float2 uv = (float2(id.xy) + 0.5) / float2(size);
  float d = OldDepth[id.xy];
  float2 p = uv;
  [unroll] for (int i = 0; i < 3; ++i) {
    if (!(d >= 0)) return;
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), to_prev);
    if (!(prev.w > 1e-6)) return;
    p = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5);
    if (any(p < 0) || any(p > 1)) return;
    d = OldDepth[clamp(int2(p * float2(size)), int2(0, 0), int2(size) - 1)];
  }
  if (!(d >= 0)) return;
  const float4 c = OldColour.SampleLevel(Linear, p, 0);
  if (c.a < 0.75) return;
  NewColour[id.xy] = float4(c.rgb / c.a, 1);
  NewDepth[id.xy] = d;
}
)";

  static constexpr UINT kPerSlot = 52;
  static constexpr UINT kEdgeAt = 34;
  static constexpr UINT kBackgroundAt = 45;
  static constexpr UINT kHoldConstants = 36;
  static constexpr UINT kEdgeConstants = 60;
  static constexpr UINT kMaskAt = 20;
  static constexpr float kMaskTolerance = 3.0f / 255.0f;
  static constexpr double kMaskMostShare = 0.5;
  static constexpr int kMaskStrikes = 30;

  static DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
      default: return f;
    }
  }

  bool MaskFail(const char* what) {
    mask_off_ = true;
    Log((std::string("the HUD cannot be found from the game's picture without it (") + what +
         "); it moves with the warp.")
            .c_str());
    return false;
  }

  bool MaskReady() {
    if (mask_pipeline_) return true;
    if (mask_off_) return false;
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (compile == nullptr) return MaskFail("d3dcompiler_47.dll is missing");
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(compile(kMaskShader, sizeof(kMaskShader) - 1, "framewarp_hud_mask", nullptr, nullptr, "main", "cs_5_0",
                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
      return MaskFail("shader");
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 2};
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, 4};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable = {2, ranges};
    D3D12_ROOT_SIGNATURE_DESC desc{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    if (serialize == nullptr || FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                            IID_PPV_ARGS(&mask_root_))))
      return MaskFail("root signature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = mask_root_.Get();
    pso.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kPerSlot,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&mask_heap_)))) return MaskFail("descriptor heap");
    mask_increment_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
      D3D12_HEAP_PROPERTIES props{type};
      D3D12_RESOURCE_DESC d{};
      d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      d.Width = 2 * kSlots * sizeof(uint32_t);  // the HUD's counts, then the hold's
      d.Height = d.DepthOrArraySize = d.MipLevels = 1;
      d.SampleDesc.Count = 1;
      d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      d.Flags = flags;
      return SUCCEEDED(
          device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)));
    };
    void* mask_mapped = nullptr;
    if (!buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST,
                mask_counter_) ||
        !buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, mask_readback_) ||
        FAILED(mask_readback_->Map(0, nullptr, &mask_mapped)) || FAILED(list_.As(&list2_)))
      return MaskFail("counter");
    mask_counts_ = static_cast<const volatile uint32_t*>(mask_mapped);
    if (FAILED(device_->CreateComputePipelineState(&pso, IID_PPV_ARGS(&mask_pipeline_)))) return MaskFail("pipeline");

    // Composition shader for generated frames
    Microsoft::WRL::ComPtr<ID3DBlob> compose_code, compose_blob;
    D3D12_DESCRIPTOR_RANGE compose_ranges[2]{};
    compose_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    compose_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3};
    parameters[0].Constants = {0, 0, 2};
    parameters[1].DescriptorTable = {2, compose_ranges};
    if (SUCCEEDED(compile(kComposeShader, sizeof(kComposeShader) - 1, "framewarp_hud_compose", nullptr, nullptr, "main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compose_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &compose_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, compose_blob->GetBufferPointer(), compose_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&compose_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC compose{};
      compose.pRootSignature = compose_root_.Get();
      compose.CS = {compose_code->GetBufferPointer(), compose_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&compose, IID_PPV_ARGS(&compose_pipeline_)))) compose_root_.Reset();
    }

    // Hold shader
    Microsoft::WRL::ComPtr<ID3DBlob> hold_code, hold_blob;
    D3D12_DESCRIPTOR_RANGE hold_ranges[5]{};
    hold_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    hold_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2};
    hold_ranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 7};  // motion vectors, at 15
    hold_ranges[3] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 0, 8};  // memory, at 16
    hold_ranges[4] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 3, 0, 9};  // two pictures for colour, at 17 and 18
    parameters[0].Constants = {0, 0, kHoldConstants};
    parameters[1].DescriptorTable = {5, hold_ranges};
    if (SUCCEEDED(compile(kHoldShader, sizeof(kHoldShader) - 1, "framewarp_hold", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &hold_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &hold_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, hold_blob->GetBufferPointer(), hold_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&hold_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC hold{};
      hold.pRootSignature = hold_root_.Get();
      hold.CS = {hold_code->GetBufferPointer(), hold_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&hold, IID_PPV_ARGS(&hold_pipeline_)))) hold_root_.Reset();
    }
    if (!hold_pipeline_) Log("what is near cannot be held (the shader); it moves with the warp.");

    // Debug tint shader
    Microsoft::WRL::ComPtr<ID3DBlob> debug_code, debug_blob;
    D3D12_DESCRIPTOR_RANGE debug_ranges[2]{};
    debug_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    debug_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2};
    parameters[0].Constants = {0, 0, 4};
    parameters[1].DescriptorTable = {2, debug_ranges};
    if (SUCCEEDED(compile(kDebugShader, sizeof(kDebugShader) - 1, "framewarp_debug", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &debug_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &debug_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, debug_blob->GetBufferPointer(), debug_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&debug_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC dbg{};
      dbg.pRootSignature = debug_root_.Get();
      dbg.CS = {debug_code->GetBufferPointer(), debug_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&dbg, IID_PPV_ARGS(&debug_pipeline_)))) debug_root_.Reset();
    }

    // EdgeFix shader (with static linear sampler)
    Microsoft::WRL::ComPtr<ID3DBlob> edge_code, edge_blob;
    D3D12_DESCRIPTOR_RANGE edge_ranges[2]{};
    edge_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 10, 0, 0, 0};
    edge_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 10};
    parameters[0].Constants = {0, 0, kEdgeConstants};
    parameters[1].DescriptorTable = {2, edge_ranges};
    D3D12_STATIC_SAMPLER_DESC linear{};
    linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linear.MaxLOD = D3D12_FLOAT32_MAX;
    linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC edge_desc{2, parameters, 1, &linear, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (SUCCEEDED(compile(kEdgeShader, sizeof(kEdgeShader) - 1, "framewarp_edges", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &edge_code, &errors)) &&
        SUCCEEDED(serialize(&edge_desc, D3D_ROOT_SIGNATURE_VERSION_1, &edge_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, edge_blob->GetBufferPointer(), edge_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&edge_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC edge{};
      edge.pRootSignature = edge_root_.Get();
      edge.CS = {edge_code->GetBufferPointer(), edge_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&edge, IID_PPV_ARGS(&edge_pipeline_)))) edge_root_.Reset();
    }
    if (!edge_pipeline_) Log("the picture's edges are left to NVIDIA's runtime (the edge shader).");

    // Background buffer shader
    Microsoft::WRL::ComPtr<ID3DBlob> bg_code, bg_blob;
    D3D12_DESCRIPTOR_RANGE bg_ranges[2]{};
    bg_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
    bg_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 5};
    parameters[0].Constants = {0, 0, 24};
    parameters[1].DescriptorTable = {2, bg_ranges};
    if (SUCCEEDED(compile(kBackgroundShader, sizeof(kBackgroundShader) - 1, "framewarp_background", nullptr, nullptr,
                          "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bg_code, &errors)) &&
        SUCCEEDED(serialize(&edge_desc, D3D_ROOT_SIGNATURE_VERSION_1, &bg_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, bg_blob->GetBufferPointer(), bg_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&bg_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC bp{};
      bp.pRootSignature = bg_root_.Get();
      bp.CS = {bg_code->GetBufferPointer(), bg_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&bp, IID_PPV_ARGS(&bg_pipeline_)))) bg_root_.Reset();
    }
    if (!bg_pipeline_) Log("the scene behind what is held is left to NVIDIA's runtime (the background shader).");

    // Depth24 unpack shader
    Microsoft::WRL::ComPtr<ID3DBlob> depth_code, depth_blob;
    D3D12_DESCRIPTOR_RANGE depth_ranges[2]{};
    depth_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    depth_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
    parameters[0].Constants = {0, 0, 2};
    parameters[1].DescriptorTable = {2, depth_ranges};
    if (SUCCEEDED(compile(kDepthShader, sizeof(kDepthShader) - 1, "framewarp_depth24", nullptr, nullptr, "main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &depth_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &depth_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, depth_blob->GetBufferPointer(), depth_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&depth_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC dp{};
      dp.pRootSignature = depth_root_.Get();
      dp.CS = {depth_code->GetBufferPointer(), depth_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&dp, IID_PPV_ARGS(&depth_pipeline_)))) depth_root_.Reset();
    }

    // Weapon layer shader
    Microsoft::WRL::ComPtr<ID3DBlob> layer_code, layer_blob;
    D3D12_DESCRIPTOR_RANGE layer_ranges[2]{};
    layer_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
    layer_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 5};
    parameters[0].Constants = {0, 0, 20};
    parameters[1].DescriptorTable = {2, layer_ranges};
    if (SUCCEEDED(compile(kLayerShader, sizeof(kLayerShader) - 1, "framewarp_weapon_layer", nullptr, nullptr, "main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &layer_code, &errors)) &&
        SUCCEEDED(serialize(&edge_desc, D3D_ROOT_SIGNATURE_VERSION_1, &layer_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, layer_blob->GetBufferPointer(), layer_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&layer_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC lp{};
      lp.pRootSignature = layer_root_.Get();
      lp.CS = {layer_code->GetBufferPointer(), layer_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&lp, IID_PPV_ARGS(&layer_pipeline_)))) layer_root_.Reset();
    }

    Log(compose_pipeline_ ? "the HUD is found from the game's picture without it."
                          : "the HUD is found from the game's picture without it (not under generated frames' HUD).");
    return true;
  }

  bool HudMask(ID3D12GraphicsCommandList* l, ID3D12Resource* scene, uint32_t slot) {
    if (mask_off_ || !ui_ || !MaskReady()) return false;
    const D3D12_RESOURCE_DESC sd = scene->GetDesc(), bd = colour_->GetDesc();
    if (sd.Width != bd.Width || sd.Height != bd.Height) return false;
    if (!hud_history_) return false;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + kMaskAt) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + kMaskAt) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = Typed(bd.Format);
    device_->CreateShaderResourceView(colour_.Get(), &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = Typed(sd.Format);
    device_->CreateShaderResourceView(scene, &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(bd.Format);
    device_->CreateUnorderedAccessView(ui_.Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.NumElements = kSlots;
    raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(mask_counter_.Get(), nullptr, &raw, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC history{};
    history.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    history.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(hud_history_.Get(), nullptr, &history, cpu);
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER zero{mask_counter_->GetGPUVirtualAddress() + slot * sizeof(uint32_t), 0};
    list2_->WriteBufferImmediate(1, &zero, nullptr);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, ui_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(mask_root_.Get());
    l->SetPipelineState(mask_pipeline_.Get());
    const uint32_t width = static_cast<uint32_t>(bd.Width), height = bd.Height;
    uint32_t constants[4] = {width, height, 0, slot};
    std::memcpy(&constants[2], &kMaskTolerance, sizeof(float));
    l->SetComputeRoot32BitConstants(0, 4, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    Barrier(l, ui_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(mask_readback_.Get(), slot * sizeof(uint32_t), mask_counter_.Get(), slot * sizeof(uint32_t),
                        sizeof(uint32_t));
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    mask_samples_ = uint64_t{(width + 3) / 4} * ((height + 3) / 4);
    return true;
  }

  bool Compose(ID3D12GraphicsCommandList* l, ID3D12Resource* scene, uint32_t slot, ID3D12Resource* alpha = nullptr) {
    if (alpha == nullptr) alpha = ui_.Get();
    if (!compose_pipeline_ || alpha == nullptr || !scene_) return false;
    const D3D12_RESOURCE_DESC sd = scene->GetDesc(), bd = colour_->GetDesc();
    if (sd.Width != bd.Width || sd.Height != bd.Height) return false;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 4) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 4) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    for (ID3D12Resource* r : {colour_.Get(), scene, alpha}) {
      srv.Format = Typed(r->GetDesc().Format);
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(bd.Format);
    device_->CreateUnorderedAccessView(scene_.Get(), nullptr, &uav, cpu);
    Barrier(l, scene_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(compose_root_.Get());
    l->SetPipelineState(compose_pipeline_.Get());
    const uint32_t constants[2] = {static_cast<uint32_t>(bd.Width), bd.Height};
    l->SetComputeRoot32BitConstants(0, 2, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((constants[0] + 7) / 8, (constants[1] + 7) / 8, 1);
    Barrier(l, scene_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    composed_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool Hold(ID3D12GraphicsCommandList* l, const Inputs& in, uint32_t slot) {
    if (!nowarp_ || !MaskReady() || !hold_pipeline_) return false;
    const D3D12_RESOURCE_DESC dd = in.depth->GetDesc();
    const DXGI_FORMAT format = dd.Format == DXGI_FORMAT_R32_TYPELESS || dd.Format == DXGI_FORMAT_D32_FLOAT
                                   ? DXGI_FORMAT_R32_FLOAT
                                   : dd.Format == DXGI_FORMAT_R16_TYPELESS || dd.Format == DXGI_FORMAT_D16_UNORM
                                         ? DXGI_FORMAT_R16_UNORM
                                         : dd.Format;
    if (format != DXGI_FORMAT_R32_FLOAT && format != DXGI_FORMAT_R16_UNORM && format != DXGI_FORMAT_R16_FLOAT)
      return false;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 8) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 8) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = format;
    device_->CreateShaderResourceView(in.depth, &srv, cpu);
    cpu.ptr += mask_increment_;
    ID3D12Resource* before = in.depth;
    if (in.depth_before != nullptr) {
      const D3D12_RESOURCE_DESC bd2 = in.depth_before->GetDesc();
      if (bd2.Width == dd.Width && bd2.Height == dd.Height && bd2.Format == dd.Format) before = in.depth_before;
    }
    device_->CreateShaderResourceView(before, &srv, cpu);
    cpu.ptr += mask_increment_;
    const auto fits = [&](ID3D12Resource* r) {
      if (r == nullptr) return false;
      const D3D12_RESOURCE_DESC d = r->GetDesc();
      return d.Width == width_ && d.Height == height_;
    };
    bool camera = false;
    for (float v : in.clip_to_prev) camera = camera || v != 0;
    ID3D12Resource* colour =
        camera && in.hold_reach > 0 && fits(in.colour_now) && fits(in.colour_was) ? in.colour_now : nullptr;
    {
      auto at = mask_heap_->GetCPUDescriptorHandleForHeapStart();
      at.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 15) * mask_increment_;
      D3D12_SHADER_RESOURCE_VIEW_DESC mv = srv;
      mv.Format = in.mvec != nullptr ? in.mvec->GetDesc().Format : DXGI_FORMAT_R16G16_FLOAT;
      device_->CreateShaderResourceView(in.mvec, &mv, at);
      at.ptr += mask_increment_;
      D3D12_UNORDERED_ACCESS_VIEW_DESC mem{};
      mem.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      mem.Format = DXGI_FORMAT_R32_FLOAT;
      device_->CreateUnorderedAccessView(memory_.Get(), nullptr, &mem, at);
      for (ID3D12Resource* r : {colour, colour ? in.colour_was : nullptr}) {
        at.ptr += mask_increment_;
        D3D12_SHADER_RESOURCE_VIEW_DESC cv = srv;
        cv.Format = r != nullptr ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
        device_->CreateShaderResourceView(r, &cv, at);
      }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R8_UNORM;
    device_->CreateUnorderedAccessView(nowarp_.Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.FirstElement = kSlots;
    raw.Buffer.NumElements = kSlots;
    raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(mask_counter_.Get(), nullptr, &raw, cpu);
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER zero{
        mask_counter_->GetGPUVirtualAddress() + (kSlots + slot) * sizeof(uint32_t), 0};
    list2_->WriteBufferImmediate(1, &zero, nullptr);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, nowarp_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(hold_root_.Get());
    l->SetPipelineState(hold_pipeline_.Get());
    const float* p = in.drawn_proj.data();
    const uint32_t depth_w = in.depth_w ? in.depth_w : static_cast<uint32_t>(dd.Width);
    const uint32_t grow = width_ != 0 ? static_cast<uint32_t>(uint64_t(in.hold_grow_px) * depth_w / width_) : 0;
    uint32_t constants[kHoldConstants]{
        width_, height_, depth_w, in.depth_h ? in.depth_h : dd.Height, 0, 0, 0, 0, slot, grow};
    const float values[4] = {p[10], p[14], p[11], in.hold_near_m};
    std::memcpy(&constants[4], values, sizeof(values));
    const bool moving = in.mvec != nullptr && in.mvec_w != 0 && in.mvec_h != 0 && in.hold_reach > 0;
    constants[10] = (moving ? 1u : 0u) | (colour != nullptr ? 2u : 0u);
    constants[11] = in.camera_motion_included ? 1u : 0u;
    std::memcpy(&constants[12], in.mvec_scale, 8);
    constants[14] = in.mvec_w;
    constants[15] = in.mvec_h;
    const float motion[3] = {in.hold_reach, width_ != 0 ? 2.0f / float(width_) : 0.0f, in.memory_decay};
    std::memcpy(&constants[16], motion, sizeof(motion));
    constants[19] = constants[10] != 0 && memory_ ? 1u : 0u;
    if (colour != nullptr) by_colour_.fetch_add(1, std::memory_order_relaxed);
    std::memcpy(&constants[20], in.clip_to_prev.data(), 64);
    l->SetComputeRoot32BitConstants(0, kHoldConstants, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    Barrier(l, nowarp_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(mask_readback_.Get(), (kSlots + slot) * sizeof(uint32_t), mask_counter_.Get(),
                        (kSlots + slot) * sizeof(uint32_t), sizeof(uint32_t));
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    hold_samples_ = uint64_t{(width_ + 3) / 4} * ((height_ + 3) / 4);
    return true;
  }

  bool Layer(ID3D12GraphicsCommandList* l, const Inputs& in, ID3D12Resource* scene, ID3D12Resource* ui,
             uint32_t slot) {
    if (!layer_pipeline_ || !layer_scene_ || !layer_ui_ || !nowarp_) return false;
    float to_newer[32]{};
    bool newer = false;
    if (in.newer != nullptr) {
      const D3D12_RESOURCE_DESC nd = in.newer->GetDesc();
      newer = nd.Width == width_ && nd.Height == height_ &&
              math::MatrixBuffer(in.drawn_view.data(), in.drawn_proj.data(), in.newer_view.data(), in.newer_proj.data(),
                                 to_newer);
    }
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 27) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 27) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ID3D12Resource* views[5] = {scene, colour_.Get(), nowarp_.Get(), ui, newer ? in.newer : scene};
    for (int i = 0; i < 5; ++i) {
      ID3D12Resource* r = views[i];
      srv.Format =
          i == 2 ? DXGI_FORMAT_R8_UNORM : r != nullptr ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(colour_->GetDesc().Format);
    device_->CreateUnorderedAccessView(layer_scene_.Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    device_->CreateUnorderedAccessView(layer_ui_.Get(), nullptr, &uav, cpu);
    Barrier(l, layer_scene_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, layer_ui_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(layer_root_.Get());
    l->SetPipelineState(layer_pipeline_.Get());
    uint32_t constants[20]{};
    std::memcpy(constants, to_newer, 64);
    constants[16] = width_;
    constants[17] = height_;
    const float far_z = in.depth_inverted ? 0.001f : 0.999f;
    std::memcpy(&constants[18], &far_z, 4);
    constants[19] = (newer ? 1u : 0u) | (ui != nullptr ? 2u : 0u);
    l->SetComputeRoot32BitConstants(0, 20, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    Barrier(l, layer_scene_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, layer_ui_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    layered_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool DepthAsFloat(ID3D12GraphicsCommandList* l, ID3D12Resource* bits, uint32_t slot) {
    if (!MaskReady() || !depth_pipeline_) return false;
    const D3D12_RESOURCE_DESC bd = bits->GetDesc();
    if (depth_float_) {
      const D3D12_RESOURCE_DESC fd = depth_float_->GetDesc();
      if (fd.Width != bd.Width || fd.Height != bd.Height) {
        const WaitResult wr = WaitIdleAll();
        if (wr != WaitResult::kCompleted) return Fault(WaitResultName(wr));
        depth_float_.Reset();
      }
    }
    if (!depth_float_) {
      D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC d = bd;
      d.Format = DXGI_FORMAT_R32_FLOAT;
      d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr,
                                                  IID_PPV_ARGS(&depth_float_))))
        return false;
      depth_float_->SetName(L"FrameWarp depth24 float");
    }
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 25) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 25) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R32_UINT;
    device_->CreateShaderResourceView(bits, &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(depth_float_.Get(), nullptr, &uav, cpu);
    Barrier(l, depth_float_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(depth_root_.Get());
    l->SetPipelineState(depth_pipeline_.Get());
    const uint32_t constants[2] = {static_cast<uint32_t>(bd.Width), bd.Height};
    l->SetComputeRoot32BitConstants(0, 2, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((constants[0] + 7) / 8, (constants[1] + 7) / 8, 1);
    Barrier(l, depth_float_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    return true;
  }

  static DXGI_FORMAT DepthView(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT:
      case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
      case DXGI_FORMAT_R16_TYPELESS:
      case DXGI_FORMAT_D16_UNORM:
      case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
      case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
      default: return DXGI_FORMAT_UNKNOWN;
    }
  }

  void EdgeFix(ID3D12GraphicsCommandList* l, const Inputs& in, ID3D12Resource* source, ID3D12Resource* ui,
               const float* to_drawn, uint32_t slot) {
    if (!MaskReady() || !edge_pipeline_) return;
    const auto fits = [&](ID3D12Resource* r) {
      if (r == nullptr) return false;
      const D3D12_RESOURCE_DESC d = r->GetDesc();
      return d.Width == width_ && d.Height == height_;
    };
    float to_newer[32]{}, to_older[32]{};
    const bool newer = fits(in.newer) && math::MatrixBuffer(in.target_view.data(), in.target_proj.data(),
                                                            in.newer_view.data(), in.newer_proj.data(), to_newer);
    const bool older = fits(in.older) && math::MatrixBuffer(in.target_view.data(), in.target_proj.data(),
                                                            in.older_view.data(), in.older_proj.data(), to_older);
    const D3D12_RESOURCE_DESC dd = in.depth->GetDesc();
    const DXGI_FORMAT depth_format = DepthView(dd.Format);
    const auto same_depth = [&](ID3D12Resource* r) {
      if (r == nullptr || depth_format == DXGI_FORMAT_UNKNOWN) return false;
      const D3D12_RESOURCE_DESC d = r->GetDesc();
      return d.Width == dd.Width && d.Height == dd.Height && DepthView(d.Format) == depth_format;
    };
    const bool holes = in.fill_holes && depth_format != DXGI_FORMAT_UNKNOWN && (newer || older);
    const bool newer_depth = holes && newer && same_depth(in.newer_depth);
    const bool older_depth = holes && older && same_depth(in.older_depth);
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + kEdgeAt) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + kEdgeAt) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ID3D12Resource* views[4] = {source, newer ? in.newer : source, ui, older ? in.older : source};
    for (ID3D12Resource* r : views) {
      srv.Format = r != nullptr ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    ID3D12Resource* depths[3] = {in.depth, newer_depth ? in.newer_depth : in.depth,
                                 older_depth ? in.older_depth : in.depth};
    for (ID3D12Resource* r : depths) {
      srv.Format = depth_format != DXGI_FORMAT_UNKNOWN ? depth_format : DXGI_FORMAT_R32_FLOAT;
      device_->CreateShaderResourceView(depth_format != DXGI_FORMAT_UNKNOWN ? r : nullptr, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    const bool background = bg_ready_ && (!in.bg_is_newer || newer);
    srv.Format = DXGI_FORMAT_R8_UNORM;
    device_->CreateShaderResourceView(background ? nowarp_.Get() : nullptr, &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = background ? Typed(bg_colour_[bg_cur_]->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
    device_->CreateShaderResourceView(background ? bg_colour_[bg_cur_].Get() : nullptr, &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateShaderResourceView(background ? bg_depth_[bg_cur_].Get() : nullptr, &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(output_->GetDesc().Format);
    device_->CreateUnorderedAccessView(output_.Get(), nullptr, &uav, cpu);
    D3D12_RESOURCE_BARRIER after_runtime{};
    after_runtime.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after_runtime.UAV.pResource = output_.Get();
    l->ResourceBarrier(1, &after_runtime);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(edge_root_.Get());
    l->SetPipelineState(edge_pipeline_.Get());
    uint32_t constants[kEdgeConstants]{};
    std::memcpy(constants, to_drawn, 64);
    std::memcpy(constants + 16, to_newer, 64);
    std::memcpy(constants + 32, to_older, 64);
    constants[48] = width_;
    constants[49] = height_;
    constants[50] = in.depth_w ? in.depth_w : static_cast<uint32_t>(dd.Width);
    constants[51] = in.depth_h ? in.depth_h : dd.Height;
    const float far_z = in.depth_inverted ? 0.001f : 0.999f;
    std::memcpy(&constants[52], &far_z, 4);
    constants[53] = (newer ? 1u : 0u) | (ui != nullptr ? 2u : 0u) | (older ? 4u : 0u) | (holes ? 8u : 0u) |
                    (newer_depth ? 16u : 0u) | (older_depth ? 32u : 0u) | (in.debug ? 64u : 0u) |
                    (background ? 128u : 0u) | (background && in.bg_is_newer ? 256u : 0u);
    const float* p = in.drawn_proj.data();
    const float lin[4] = {p[10], p[11], p[14], p[15]};
    std::memcpy(&constants[56], lin, sizeof(lin));
    std::memcpy(&constants[54], &in.hold_near_m, 4);
    l->SetComputeRoot32BitConstants(0, kEdgeConstants, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    l->ResourceBarrier(1, &after_runtime);
    if (newer) edges_newer_.fetch_add(1, std::memory_order_relaxed);
    if (older) edges_older_.fetch_add(1, std::memory_order_relaxed);
    if (holes) holes_.fetch_add(1, std::memory_order_relaxed);
    if (background) bg_used_.fetch_add(1, std::memory_order_relaxed);
  }

  bool KeepBackground(ID3D12GraphicsCommandList* l, const Inputs& in, uint32_t slot) {
    if (!bg_pipeline_ || !nowarp_ || in.bg_scene == nullptr) return false;
    for (int i = 0; i < 2; ++i)
      if (!bg_colour_[i] || !bg_depth_[i]) return false;
    const D3D12_RESOURCE_DESC sd = in.bg_scene->GetDesc(), dd = in.depth->GetDesc();
    if (sd.Width != width_ || sd.Height != height_) return false;
    const DXGI_FORMAT depth_format = DepthView(dd.Format);
    if (depth_format == DXGI_FORMAT_UNKNOWN) return false;
    if (bg_valid_ && in.bg_frame == bg_frame_) return true;
    const bool keep = bg_valid_ && in.bg_frame == bg_frame_ + 1;
    const int from = bg_cur_, to = 1 - bg_cur_;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + kBackgroundAt) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + kBackgroundAt) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    const DXGI_FORMAT colour_format = Typed(bg_colour_[0]->GetDesc().Format);
    const std::pair<ID3D12Resource*, DXGI_FORMAT> views[5] = {{in.bg_scene, Typed(sd.Format)},
                                                              {in.depth, depth_format},
                                                              {nowarp_.Get(), DXGI_FORMAT_R8_UNORM},
                                                              {bg_colour_[from].Get(), colour_format},
                                                              {bg_depth_[from].Get(), DXGI_FORMAT_R32_FLOAT}};
    for (const auto& [r, format] : views) {
      srv.Format = format;
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = colour_format;
    device_->CreateUnorderedAccessView(bg_colour_[to].Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(bg_depth_[to].Get(), nullptr, &uav, cpu);
    Barrier(l, bg_colour_[to].Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, bg_depth_[to].Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(bg_root_.Get());
    l->SetPipelineState(bg_pipeline_.Get());
    uint32_t constants[24]{width_, height_, in.depth_w ? in.depth_w : static_cast<uint32_t>(dd.Width),
                           in.depth_h ? in.depth_h : dd.Height, keep ? 1u : 0u};
    std::memcpy(&constants[8], in.clip_to_prev.data(), 64);
    l->SetComputeRoot32BitConstants(0, 24, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    Barrier(l, bg_colour_[to].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, bg_depth_[to].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    bg_cur_ = to;
    bg_frame_ = in.bg_frame;
    bg_valid_ = true;
    return true;
  }

  void Tint(ID3D12GraphicsCommandList* l, bool held, bool hud, uint32_t slot) {
    if (!MaskReady() || !debug_pipeline_ || !nowarp_ || !ui_) return;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 12) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 12) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R8_UNORM;
    device_->CreateShaderResourceView(nowarp_.Get(), &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = Typed(ui_->GetDesc().Format);
    device_->CreateShaderResourceView(ui_.Get(), &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(output_->GetDesc().Format);
    device_->CreateUnorderedAccessView(output_.Get(), nullptr, &uav, cpu);
    D3D12_RESOURCE_BARRIER after_runtime{};
    after_runtime.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after_runtime.UAV.pResource = output_.Get();
    l->ResourceBarrier(1, &after_runtime);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(debug_root_.Get());
    l->SetPipelineState(debug_pipeline_.Get());
    const uint32_t constants[4] = {width_, height_, held ? 1u : 0u, hud ? 1u : 0u};
    l->SetComputeRoot32BitConstants(0, 4, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    l->ResourceBarrier(1, &after_runtime);
  }

  void Measure(uint32_t slot) {
    if (mask_counts_ == nullptr || mask_samples_ == 0) return;
    const double share = double(mask_counts_[slot]) / double(mask_samples_);
    share_permille_.store(static_cast<uint32_t>(share * 1000), std::memory_order_relaxed);
    strikes_ = share > kMaskMostShare ? strikes_ + 1 : 0;
    if (strikes_ >= kMaskStrikes && !mask_off_) {
      char text[64];
      std::snprintf(text, sizeof(text), "%.0f%% of the picture differs", share * 100);
      MaskFail(text);
    }
  }

  void Step(const char* name) {
    step_.store(name, std::memory_order_relaxed);
    if (*name != 0 && warps_.load(std::memory_order_relaxed) < 2) Log((std::string("step: ") + name).c_str());
  }

  static void Log(const char* text) { fw::log::Printf(fw::log::Level::kInfo, "FrameWarp: %s", text); }

  static std::string Hex(int v) {
    char t[16];
    std::snprintf(t, sizeof(t), "%08X", static_cast<unsigned>(v));
    return t;
  }

  State Set(State s, const char* why) {
    state_ = s;
    why_ = why;
    fw::log::Printf(fw::log::Level::kWarn, "FrameWarp: %s", why);
    return s;
  }

  bool Fail(const char* what) {
    Set(State::kFailed, (std::string("NVIDIA's runtime: ") + what + "; Frame Warp is off for this session.").c_str());
    return false;
  }

  bool Fault(const char* what) {
    Set(State::kFaulted, (std::string("NVIDIA's runtime faulted (") + what +
                          "); stopping GPU submissions and retaining in-flight resources.")
                             .c_str());
    return false;
  }

  // THE FINALS' copy in each Steam library (libraryfolders.vdf), as fallback.
  static std::vector<std::filesystem::path> FinalsCopies() {
    std::vector<std::filesystem::path> found;
    wchar_t steam[MAX_PATH]{};
    DWORD size = sizeof(steam);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, steam, &size) !=
        ERROR_SUCCESS)
      return found;
    std::vector<std::filesystem::path> libraries{std::filesystem::path(steam)};
    std::ifstream vdf(std::filesystem::path(steam) / L"steamapps" / L"libraryfolders.vdf");
    for (std::string line; std::getline(vdf, line);) {
      const auto key = line.find("\"path\"");
      if (key == std::string::npos) continue;
      const auto open = line.find('"', key + 6), close = open == std::string::npos ? open : line.find('"', open + 1);
      if (open == std::string::npos || close == std::string::npos) continue;
      std::string value = line.substr(open + 1, close - open - 1);
      std::string unescaped;
      for (size_t i = 0; i < value.size(); ++i)
        unescaped += value[i] == '\\' && i + 1 < value.size() && value[i + 1] == '\\' ? value[++i] : value[i];
      wchar_t wide[MAX_PATH]{};
      MultiByteToWideChar(CP_UTF8, 0, unescaped.c_str(), -1, wide, MAX_PATH);
      libraries.emplace_back(wide);
    }
    for (const auto& library : libraries)
      found.push_back(library / L"steamapps" / L"common" / L"THE FINALS" / L"Engine" / L"Plugins" / L"Runtime" /
                      L"Nvidia" / L"StreamlineCore" / L"Binaries" / L"ThirdParty" / L"Win64" / L"nvngx_latewarp.dll");
    return found;
  }

  // Copies nvngx_latewarp.dll beside the shim as nvngx_latewarp_fw.dll (re-copied if source changed).
  std::wstring OwnCopy() const {
    std::error_code error;
    const auto target = std::filesystem::path(shim_).parent_path() / L"nvngx_latewarp_fw.dll";
    const auto source_size = std::filesystem::file_size(path_, error);
    if (error) return {};
    const auto source_time = std::filesystem::last_write_time(path_, error);
    if (error) return {};
    std::error_code e2;
    const bool same = std::filesystem::exists(target, e2) && std::filesystem::file_size(target, e2) == source_size &&
                      std::filesystem::last_write_time(target, e2) == source_time;
    if (!same) {
      if (!std::filesystem::copy_file(path_, target, std::filesystem::copy_options::overwrite_existing, e2)) return {};
      std::filesystem::last_write_time(target, source_time, e2);
    }
    return target.wstring();
  }

  bool Start(ID3D12Device* device) {
    const HMODULE shim = LoadLibraryW(shim_.c_str());
    if (!shim) return Fail("fw_nvngx.dll did not load");

    const auto abi_fn = reinterpret_cast<ShimAbiVersion>(GetProcAddress(shim, "FwShim_AbiVersion"));
    const auto init = reinterpret_cast<ShimInit>(GetProcAddress(shim, "FwShim_Init"));
    create_ = reinterpret_cast<ShimCreate>(GetProcAddress(shim, "FwShim_Create"));
    evaluate_ = reinterpret_cast<ShimEvaluate>(GetProcAddress(shim, "FwShim_Evaluate"));
    release_ = reinterpret_cast<ShimRelease>(GetProcAddress(shim, "FwShim_Release"));
    shutdown_ = reinterpret_cast<ShimShutdown>(GetProcAddress(shim, "FwShim_Shutdown"));
    shutdown_device_ = reinterpret_cast<ShimShutdownDevice>(GetProcAddress(shim, "FwShim_ShutdownDevice"));
    if (!abi_fn || !init || !create_ || !evaluate_ || !release_ || !shutdown_ || !shutdown_device_) {
      FreeLibrary(shim);
      create_ = nullptr;
      evaluate_ = nullptr;
      release_ = nullptr;
      shutdown_ = nullptr;
      shutdown_device_ = nullptr;
      return Fail("fw_nvngx.dll missing required exports");
    }
    if (abi_fn() != 1) {
      FreeLibrary(shim);
      create_ = nullptr;
      evaluate_ = nullptr;
      release_ = nullptr;
      shutdown_ = nullptr;
      shutdown_device_ = nullptr;
      return Fail("fw_nvngx.dll ABI version mismatch");
    }

    const std::wstring own = OwnCopy();
    if (own.empty()) return Fail("its own copy of nvngx_latewarp.dll could not be written");
    if (!fw::latewarp::SignedByNvidia(own)) return Fail("its own copy of nvngx_latewarp.dll is not NVIDIA's");
    const HMODULE snippet = LoadLibraryExW(own.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!snippet) return Fail("nvngx_latewarp_fw.dll did not load");
    snippet_ = snippet;

    void* init_fn = GetProcAddress(snippet, "NVSDK_NGX_D3D12_Init_Ext");
    create_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_CreateFeature");
    evaluate_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_EvaluateFeature");
    release_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_ReleaseFeature");
    shutdown_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_Shutdown");
    shutdown1_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_Shutdown1");
    if (!init_fn || !create_fn_ || !evaluate_fn_ || !release_fn_) {
      FreeLibrary(snippet);
      snippet_ = nullptr;
      return Fail("missing exports");
    }
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const int r = init(init_fn, 0x1000000ull, temp, device, kSnippetSdk, nullptr);
    if (r != 1) {
      Set(State::kRefused, ("the runtime refused this GPU or driver (Init 0x" + Hex(r) + ").").c_str());
      return false;
    }
    device_ = device;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return Fail("fence");
    D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (Slot& s : slots_) {
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
          FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&s.matrices))) ||
          FAILED(s.matrices->Map(0, nullptr, reinterpret_cast<void**>(&s.mapped))))
        return Fail("command allocators");
      s.matrices->SetName(L"FrameWarp matrices");
    }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots_[0].allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&list_))) ||
        FAILED(list_->Close()))
      return Fail("command list");
    state_ = State::kReady;
    Log("NVIDIA's runtime started for the game's device.");
    return true;
  }

  bool Pictures(const D3D12_RESOURCE_DESC& bd) {
    if (colour_ && picture_.Width == bd.Width && picture_.Height == bd.Height && picture_.Format == bd.Format)
      return true;
    if (bd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || bd.SampleDesc.Count != 1) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{bd.Format};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
      if (!format_said_) {
        format_said_ = true;
        char text[128];
        std::snprintf(text, sizeof(text), "the swap chain's format %d cannot be written by the warp; no warp.",
                      int(bd.Format));
        Log(text);
      }
      return false;
    }
    if (colour_) {
      const uint64_t completed = fence_->GetCompletedValue();
      if (completed == UINT64_MAX) return Fault("D3D12 device removed");
      for (const Slot& s : slots_)
        if (completed < s.done) return false;
    }
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = bd.Width;
    d.Height = bd.Height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = bd.Format;
    d.SampleDesc.Count = 1;
    colour_.Reset();
    output_.Reset();
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr,
                                                IID_PPV_ARGS(&colour_))))
      return false;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                IID_PPV_ARGS(&output_)))) {
      colour_.Reset();
      return false;
    }
    ui_.Reset();
    mask_tick_ = 0;
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&ui_))))
      ui_->SetName(L"FrameWarp HUD found");
    layer_scene_.Reset();
    layer_ui_.Reset();
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr,
                                                   IID_PPV_ARGS(&layer_scene_))))
      layer_scene_->SetName(L"FrameWarp scene behind weapon");
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr,
                                                   IID_PPV_ARGS(&layer_ui_))))
      layer_ui_->SetName(L"FrameWarp weapon and HUD layer");
    hud_history_.Reset();
    {
      D3D12_RESOURCE_DESC hd = d;
      hd.Format = DXGI_FORMAT_R32_FLOAT;
      hd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &hd,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                     IID_PPV_ARGS(&hud_history_))))
        hud_history_->SetName(L"FrameWarp HUD history");
    }
    scene_.Reset();
    if (SUCCEEDED(
            device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&scene_))))
      scene_->SetName(L"FrameWarp scene under HUD");
    nowarp_.Reset();
    D3D12_RESOURCE_DESC m = d;
    m.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(
            device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &m, kRead, nullptr, IID_PPV_ARGS(&nowarp_))))
      nowarp_->SetName(L"FrameWarp hold mask");
    memory_.Reset();
    {
      D3D12_RESOURCE_DESC md = d;
      md.Format = DXGI_FORMAT_R32_FLOAT;
      md.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &md,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                     IID_PPV_ARGS(&memory_))))
        memory_->SetName(L"FrameWarp motion hold memory");
    }
    ResetBackground();
    {
      D3D12_RESOURCE_DESC cd = d;
      D3D12_RESOURCE_DESC zd = d;
      zd.Format = DXGI_FORMAT_R32_FLOAT;
      bool made = true;
      for (int i = 0; i < 2 && made; ++i) {
        made = SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &cd, kRead, nullptr,
                                                          IID_PPV_ARGS(&bg_colour_[i]))) &&
               SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &zd, kRead, nullptr,
                                                          IID_PPV_ARGS(&bg_depth_[i])));
        if (made) {
          bg_colour_[i]->SetName(L"FrameWarp background colour");
          bg_depth_[i]->SetName(L"FrameWarp background depth");
        }
      }
      if (!made) ResetBackground();
    }
    colour_->SetName(L"FrameWarp colour");
    output_->SetName(L"FrameWarp output");
    picture_ = bd;
    return true;
  }

  NVSDK_NGX_Parameter* P() { return &params_; }

  void ReleaseFeature() {
    if (feature_ == nullptr) return;
    release_(release_fn_, feature_);
    feature_ = nullptr;
    width_ = height_ = 0;
  }

  void Subrect(const char* key, uint32_t w, uint32_t h) {
    char name[96];
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
    P()->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
    P()->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
    P()->Set(name, w);
    std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
    P()->Set(name, h);
  }

  static void Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                      D3D12_RESOURCE_STATES to) {
    if (from == to || r == nullptr) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition.pResource = r;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    l->ResourceBarrier(1, &b);
  }

  WaitResult WaitIdleAll() {
    if (!fence_) return (feature_ == nullptr && fence_value_ == 0) ? WaitResult::kCompleted : WaitResult::kFailed;
    const uint64_t cur = fence_->GetCompletedValue();
    if (cur == UINT64_MAX) return WaitResult::kDeviceRemoved;
    if (cur >= fence_value_) return WaitResult::kCompleted;
    HANDLE ev = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (ev == nullptr) return WaitResult::kFailed;
    if (FAILED(fence_->SetEventOnCompletion(fence_value_, ev))) {
      CloseHandle(ev);
      return WaitResult::kFailed;
    }
    WaitForSingleObject(ev, 2000);
    CloseHandle(ev);
    const uint64_t done = fence_->GetCompletedValue();
    if (done == UINT64_MAX) return WaitResult::kDeviceRemoved;
    if (done < fence_value_) return WaitResult::kTimedOut;
    return WaitResult::kCompleted;
  }

  WaitResult WaitIdle(ID3D12CommandQueue* queue) {
    if (!fence_) return (feature_ == nullptr && fence_value_ == 0) ? WaitResult::kCompleted : WaitResult::kFailed;
    if (fence_->GetCompletedValue() == UINT64_MAX) return WaitResult::kDeviceRemoved;
    if (queue == nullptr) return WaitIdleAll();
    const uint64_t target = fence_value_ + 1;
    if (FAILED(queue->Signal(fence_.Get(), target))) return WaitResult::kFailed;
    fence_value_ = target;
    const uint64_t cur = fence_->GetCompletedValue();
    if (cur == UINT64_MAX) return WaitResult::kDeviceRemoved;
    if (cur >= target) return WaitResult::kCompleted;
    HANDLE ev = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (ev == nullptr) return WaitResult::kFailed;
    if (FAILED(fence_->SetEventOnCompletion(target, ev))) {
      CloseHandle(ev);
      return WaitResult::kFailed;
    }
    WaitForSingleObject(ev, 2000);
    CloseHandle(ev);
    const uint64_t done = fence_->GetCompletedValue();
    if (done == UINT64_MAX) return WaitResult::kDeviceRemoved;
    if (done < target) return WaitResult::kTimedOut;
    return WaitResult::kCompleted;
  }

  std::mutex lock_;
  State state_ = State::kOff;
  bool located_ = false, format_said_ = false;
  std::wstring path_, shim_;
  std::string version_, why_;
  ShimCreate create_ = nullptr;
  ShimEvaluate evaluate_ = nullptr;
  ShimRelease release_ = nullptr;
  ShimShutdown shutdown_ = nullptr;
  ShimShutdownDevice shutdown_device_ = nullptr;
  void *create_fn_ = nullptr, *evaluate_fn_ = nullptr, *release_fn_ = nullptr;
  void *shutdown_fn_ = nullptr, *shutdown1_fn_ = nullptr;
  Microsoft::WRL::ComPtr<ID3D12Device> device_;
  Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
  Microsoft::WRL::ComPtr<ID3D12Resource> colour_, output_;
  D3D12_RESOURCE_DESC picture_{};
  Slot slots_[kSlots];
  uint64_t fence_value_ = 0, next_ = 0;
  uint32_t width_ = 0, height_ = 0, frame_id_ = 0;
  NVSDK_NGX_Handle* feature_ = nullptr;
  fw::nr::Parameters params_;
  HMODULE snippet_ = nullptr;
  float mats_[4][16] = {};
  std::atomic<uint64_t> warps_{0}, busy_{0}, found_{0}, reused_{0};
  Microsoft::WRL::ComPtr<ID3D12Resource> ui_, scene_, nowarp_, mask_counter_, mask_readback_;
  Microsoft::WRL::ComPtr<ID3D12Resource> memory_;
  Microsoft::WRL::ComPtr<ID3D12Resource> bg_colour_[2], bg_depth_[2];
  Microsoft::WRL::ComPtr<ID3D12RootSignature> bg_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> bg_pipeline_;
  int bg_cur_ = 0;
  uint32_t bg_frame_ = 0;
  bool bg_valid_ = false, bg_ready_ = false;
  std::atomic<uint64_t> by_colour_{0}, bg_used_{0};
  void ResetBackground() {
    for (int i = 0; i < 2; ++i) {
      bg_colour_[i].Reset();
      bg_depth_[i].Reset();
    }
    bg_valid_ = bg_ready_ = false;
  }
  Microsoft::WRL::ComPtr<ID3D12RootSignature> hold_root_, debug_root_, edge_root_;
  Microsoft::WRL::ComPtr<ID3D12Resource> hud_history_;
  Microsoft::WRL::ComPtr<ID3D12RootSignature> depth_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> depth_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12Resource> depth_float_;
  Microsoft::WRL::ComPtr<ID3D12RootSignature> layer_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> layer_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12Resource> layer_scene_, layer_ui_;
  std::atomic<uint64_t> layered_{0};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> edge_pipeline_;
  std::atomic<uint64_t> edges_newer_{0}, edges_older_{0}, holes_{0};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> hold_pipeline_, debug_pipeline_;
  uint64_t hold_samples_ = 0;
  std::atomic<uint32_t> held_permille_{0};
  std::atomic<uint64_t> no_hud_{0};
  Microsoft::WRL::ComPtr<ID3D12RootSignature> compose_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> compose_pipeline_;
  std::atomic<uint64_t> composed_{0};
  Microsoft::WRL::ComPtr<ID3D12RootSignature> mask_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> mask_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mask_heap_;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> list2_;
  const volatile uint32_t* mask_counts_ = nullptr;
  UINT mask_increment_ = 0;
  uint64_t mask_tick_ = 0, mask_samples_ = 0;
  int strikes_ = 0;
  bool mask_off_ = false;
  std::atomic<uint32_t> share_permille_{0};
  std::atomic<const char*> step_{""};
};

}  // namespace fw::runtime

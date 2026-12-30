// SPDX-License-Identifier: MIT
// Frame Warp core engine: camera learning, Streamline tag capture, DLSS-G frame matching,
// burst timing smoothing, SEH-guarded warp submission, failure pause, CSV trace, and periodic logging.
#include "fw_core_iface.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "fw_lifecycle.hpp"
#include "frame_warp_input.hpp"
#include "frame_warp_math.hpp"
#include "frame_warp_runtime.hpp"
#include "fw_common.hpp"
#include "fw_config.hpp"
#include "fw_log.hpp"

namespace fw {

namespace {

namespace math = fw::math;

// ---- Configuration & lifecycle state
FrameWarpConfig g_config;
std::once_flag g_init_once;
std::atomic_bool g_enabled{false};
using Microsoft::WRL::ComPtr;
using runtime::WarpOutcome;
WarmupSlot g_slot;
struct Control {
  HANDLE wake = nullptr, coordinator = nullptr, maintenance = nullptr, service_event = nullptr;
  std::atomic_bool finish{false}, scan{false}, stop_service{false};
  ComPtr<ID3D12Device> device;
  ComPtr<IUnknown> identity;
  ComPtr<ID3D12CommandQueue> queue;
  runtime::Host* host = nullptr;
  uint64_t epoch = 0;
  runtime::WarmupTiming timing{};
  bool reported = false;  // coordinator only between dispatch and recycle
};
Control* g_control = nullptr;  // Process lifetime. DllMain never touches it.
std::atomic<IUnknown*> g_tag_device{nullptr};  // Comparison only. Never dereferenced.
std::atomic<uint64_t> g_copy_epoch{1};
std::atomic_bool g_invalid_batch{false};
enum class StopPhase { Open, Draining, Done };
std::atomic<StopPhase> g_stop{StopPhase::Open};
std::atomic_bool g_cleanup_requested{false}, g_cleanup_safe{true};
std::once_flag g_cleanup_once;
thread_local bool t_stopping = false;

std::atomic<uint64_t> g_generation{1};
std::atomic<uint64_t> g_last_hook_poll{0};

// ---- Inline resource copy format & barrier helpers (from nr_sl_guides.hpp)
DXGI_FORMAT CopyFormat(DXGI_FORMAT f, bool depth, bool color = false) {
  if (color) {
    switch (f) {
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
      case DXGI_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
      default: return DXGI_FORMAT_UNKNOWN;
    }
  }
  if (depth) {
    switch (f) {
      case DXGI_FORMAT_D32_FLOAT:
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
      case DXGI_FORMAT_D16_UNORM:
      case DXGI_FORMAT_R16_TYPELESS:
      case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
      default: return DXGI_FORMAT_UNKNOWN;
    }
  }
  switch (f) {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16_SNORM: return DXGI_FORMAT_R16G16_SNORM;
    case DXGI_FORMAT_R16G16_UNORM: return DXGI_FORMAT_R16G16_UNORM;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

void Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  if (from == to) return;
  D3D12_RESOURCE_BARRIER b{};
  b.Transition.pResource = r;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  l->ResourceBarrier(1, &b);
}

// ---- The game's frames, by Streamline frame id
struct Frame {
  uint32_t id = 0;
  bool used = false;
  uint64_t generation = 0;
  math::Axes camera{};
  math::Vec3 pos{};
  math::Mat4 proj{}, clip_to_prev{};
  bool inverted = false, reset = false;
  float mvec_scale[2]{};
  bool camera_motion_included = true;
  bool counted = false;
  int64_t x = 0, y = 0;
  uint64_t us = 0;
};

constexpr uint32_t kFrames = 64;
std::mutex g_lock;  // guards frames, learning state, and tagged resource copies
Frame g_frames[kFrames];
uint32_t g_latest = 0;
uint64_t g_latest_tick = 0;
math::WorldUp g_up;
math::PrevClipCheck g_check;
math::PositionCheck g_positions;
double g_orbit = 0;
math::MouseAxis g_mouse[2][2];
int g_lag = -1;

Frame* Find(uint32_t id, uint64_t gen) {
  Frame& f = g_frames[id % kFrames];
  return f.used && f.id == id && f.generation == gen ? &f : nullptr;
}

// ---- Present marker & tagged resource copies
std::atomic<uint32_t> g_present_frame{0};
std::atomic<uint64_t> g_present_tick{0};

enum Kind { kDepth, kHudless, kUi, kMvec, kKinds };
struct Copy {
  Microsoft::WRL::ComPtr<ID3D12Resource> resource;
  uint32_t frame = 0, w = 0, h = 0;
  uint64_t tick = 0;
  uint64_t generation = 0;
};
struct Generated {
  unsigned index = 0, count = 0;
  uint64_t tick = 0;
  uint32_t frame = 0;
  bool matched = false;
};

// Presenting-thread timing & smoothing state
uint64_t g_last_present_us = 0;
double g_interval_us = 0;
uint32_t g_batch_frame = 0, g_batch_count = 0;
uint64_t g_batch_start_us = 0, g_batch_came_us = 0;
double g_speed = 0;
uint32_t g_speed_frame = 0;
uint64_t g_outcomes = 0;
uint64_t g_pause_until = 0, g_pauses = 0;
double g_real_interval_us = 0;
uint64_t g_lead_sum_us = 0, g_lead_count = 0;
double g_warp_sum_deg = 0, g_jump_sum_deg = 0, g_ahead_sum_ms = 0, g_age_sum_ms = 0;
double g_last_heading = 0, g_last_pitch = 0;
uint64_t g_warp_count = 0, g_lead_held = 0, g_degrees_held = 0;
bool g_last_warped = false;

// Real-frame priority guard after a batch's last generated frame (guarded by g_generated_lock)
uint32_t g_real_frame = 0;
bool g_real_matched = false;
uint64_t g_real_tick = 0;
std::mutex g_generated_lock;
std::deque<Generated> g_generated;

void ClearInvalidBatch() {
  if (!g_invalid_batch.exchange(false, std::memory_order_acq_rel)) return;
  g_generated.clear();
  g_real_tick = g_real_frame = 0;
  g_real_matched = false;
}

constexpr int kCopies = 3;
// These copies are referenced by the game's command lists. A Host fence does
// not cover them. Keep displaced allocations until process exit.
struct CoreState {
  Copy copies[kKinds][kCopies];
  ComPtr<ID3D12Resource> depth_staging;
  ComPtr<IUnknown> copy_device;
  uint64_t copy_epoch = 0;
};

struct RetainedCopies {
  std::vector<ComPtr<ID3D12Resource>> resources;
  uint64_t retained_bytes = 0;
};
RetainedCopies* g_retained = nullptr;

void Retain(ComPtr<ID3D12Resource>& resource) {
  if (!resource) return;
  ComPtr<ID3D12Device> device;
  const auto desc = resource->GetDesc();
  uint64_t bytes = 0;
  if (SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(&device)))) {
    const auto size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    if (size != UINT64_MAX) bytes = size;
  }
  // Fallback for the single-mip, single-sample copies and depth staging buffer in CopyInto.
  if (!bytes) {
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      bytes = desc.Width;
    } else {
      unsigned bytes_per_pixel = 4;
      switch (desc.Format) {
        case DXGI_FORMAT_R16_UNORM: bytes_per_pixel = 2; break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT: bytes_per_pixel = 8; break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: bytes_per_pixel = 16; break;
        default: break;
      }
      bytes = desc.Width * desc.Height * bytes_per_pixel;
    }
  }
  g_retained->resources.push_back(std::move(resource));
  constexpr uint64_t kWarnStep = 128ull * 1024 * 1024;
  const uint64_t previous = g_retained->retained_bytes;
  g_retained->retained_bytes += bytes;
  const uint64_t retained_bytes = g_retained->retained_bytes;
  if (previous / kWarnStep != retained_bytes / kWarnStep && log::Enabled(log::Level::kWarn)) {
    const size_t retained_count = g_retained->resources.size();
    log::Defer([retained_count, retained_bytes] {
      log::Printf(log::Level::kWarn, "FrameWarp: retained game-list copies count=%zu bytes=%llu (%.1f MiB); "
                  "no game fence available for release", retained_count, retained_bytes, retained_bytes / 1048576.0);
    });
  }
}

void RetainCopies(CoreState& state) {
  for (auto& kind : state.copies)
    for (auto& copy : kind) {
      Retain(copy.resource);
      copy = {};
    }
  Retain(state.depth_staging);
  if (!g_retained->resources.empty())
    log::Printf(log::Level::kInfo, "FrameWarp: retained game-list copies count=%zu bytes=%llu",
                g_retained->resources.size(), g_retained->retained_bytes);
}
std::atomic<CoreState*> g_state{nullptr};

// ---- Counters & runtime config cache
struct Counters {
  std::atomic<uint64_t> presents{0}, generated{0}, warped{0}, still{0}, learning{0}, no_mouse{0}, no_focus{0},
      no_frame{0}, no_depth{0}, refused{0}, hud{0}, matched{0}, by_camera{0}, marker_other{0}, burst{0}, paused{0},
      from_game{0};
};
Counters g_counters;
std::atomic<uint64_t> g_constants_tick{0}, g_last_log{0};

std::atomic_bool g_keep_hud{true};
std::atomic<float> g_hold_near_m{0.75f};
std::atomic_bool g_trace_on{false};
std::atomic_bool g_viewmodel{false};
std::atomic<uint64_t> g_third_lead_us{kDefaultThirdPersonLeadMs * 1000ull};
std::atomic_bool g_holes{true};
std::atomic_bool g_generated_mouse{true};
std::atomic_bool g_background{false};

uint64_t g_third_count = 0;
uint64_t g_moving_count = 0;
std::atomic<uint64_t> g_mv_tagged{0}, g_mv_other_list{0}, g_mv_copy_failed{0};
uint64_t g_mv_no_copy = 0, g_mv_no_frame = 0, g_mv_no_scale = 0;
uint64_t g_memory_us = 0;
constexpr double kMemoryHalfS = 0.15;
constexpr int kThirdFrames = 30;
bool g_third_on = false;
int g_third_run = 0;
constexpr double kThirdMouseDegrees = 0.5;
constexpr double kThirdHoldReach = 1.3;

void TripFault(const char* reason) {
  if (!g_faulted.exchange(true, std::memory_order_acq_rel)) {
    fw::log::Printf(fw::log::Level::kError, "FrameWarp: fault latched (%s); disabling all hooks and restoring mouse.",
                    reason != nullptr ? reason : "runtime fault");
  }
  g_slot.cancel.store(true, std::memory_order_release);
  input::RequestStop();
}

bool Counts(bool arrived, int64_t& x, int64_t& y) {
  switch (input::CurrentMode()) {
    case input::Mode::kTaken: {
      if (arrived) return input::SumsAt(input::Newest(), x, y);
      const input::Counts c = input::Read();
      if (c.took == 0) {
        x = y = 0;
        return true;
      }
      return input::SumsAt(c.took, x, y);
    }
    case input::Mode::kReadOnly: {
      const input::Counts c = input::Read();
      x = c.x;
      y = c.y;
      return true;
    }
    default: return false;
  }
}

bool CopyInto(CoreState* state, Copy& copy, ID3D12Resource* source, D3D12_RESOURCE_STATES state_before, Kind kind,
              ID3D12GraphicsCommandList* list) {
  if (state == nullptr) return false;
  const D3D12_RESOURCE_DESC sd = source->GetDesc();
  const bool bits24 =
      kind == kDepth && (sd.Format == DXGI_FORMAT_R24G8_TYPELESS || sd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT);
  const bool planar = bits24 || (kind == kDepth && (sd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                                                    sd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT));
  const bool mv4 =
      kind == kMvec &&
      (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
       sd.Format == DXGI_FORMAT_R32G32B32A32_FLOAT || sd.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS);
  const DXGI_FORMAT format =
      bits24   ? DXGI_FORMAT_R32_UINT
      : planar ? DXGI_FORMAT_R32_FLOAT
      : mv4    ? (sd.Format == DXGI_FORMAT_R32G32B32A32_FLOAT || sd.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS
                      ? DXGI_FORMAT_R32G32B32A32_FLOAT
                      : DXGI_FORMAT_R16G16B16A16_FLOAT)
               : CopyFormat(sd.Format, kind == kDepth, kind == kHudless || kind == kUi);
  if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.MipLevels != 1 || sd.DepthOrArraySize != 1 ||
      sd.SampleDesc.Count != 1 || format == DXGI_FORMAT_UNKNOWN)
    return false;
  if (copy.resource) {
    const D3D12_RESOURCE_DESC cd = copy.resource->GetDesc();
    if (cd.Width != sd.Width || cd.Height != sd.Height || cd.Format != format) {
      Retain(copy.resource);
    }
  }
  if (!copy.resource) {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(source->GetDevice(IID_PPV_ARGS(&device)))) return false;
    D3D12_RESOURCE_DESC d = sd;
    d.Format = format;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    d.Alignment = 0;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                               IID_PPV_ARGS(&copy.resource))))
      return false;
    static const wchar_t* kNames[] = {L"FrameWarp depth", L"FrameWarp hudless", L"FrameWarp ui",
                                      L"FrameWarp motion vectors"};
    copy.resource->SetName(kNames[kind]);
  }
  if (planar) {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(source->GetDevice(IID_PPV_ARGS(&device)))) return false;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device->GetCopyableFootprints(&sd, 0, 1, 0, &footprint, &rows, &row_size, &total);
    if (total == 0 || total == UINT64_MAX) return false;
    if (state->depth_staging && state->depth_staging->GetDesc().Width < total) {
      Retain(state->depth_staging);
    }
    if (!state->depth_staging) {
      D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC b{};
      b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      b.Width = total;
      b.Height = 1;
      b.DepthOrArraySize = 1;
      b.MipLevels = 1;
      b.SampleDesc.Count = 1;
      b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&state->depth_staging))))
        return false;
      state->depth_staging->SetName(L"FrameWarp depth plane staging");
    }
    Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, source, state_before, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION plane{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    plane.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION into{state->depth_staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    into.PlacedFootprint = footprint;
    list->CopyTextureRegion(&into, 0, 0, 0, &plane, nullptr);
    Barrier(list, state->depth_staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from = into;
    from.PlacedFootprint.Footprint.Format = format;
    D3D12_TEXTURE_COPY_LOCATION to{copy.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.SubresourceIndex = 0;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(list, state->depth_staging.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state_before);
    Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
  }
  Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  Barrier(list, source, state_before, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(copy.resource.Get(), source);
  Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state_before);
  Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  return true;
}

const Copy* CopyFor(CoreState* state, Kind kind, uint32_t id, bool any, uint64_t gen) {
  if (!state || state->copy_device.Get() != g_tag_device.load(std::memory_order_acquire) ||
      state->copy_epoch != g_copy_epoch.load(std::memory_order_acquire)) return nullptr;
  const uint64_t now = GetTickCount64();
  const Copy* newest = nullptr;
  for (const Copy& c : state->copies[kind]) {
    if (c.tick == 0 || !c.resource || c.generation != gen || now - c.tick > 500) continue;
    if (c.frame == id) return &c;
    if (newest == nullptr || c.tick > newest->tick) newest = &c;
  }
  return any ? newest : nullptr;
}

// Strict depth lookup: prefer exact frame `id`; allow only adjacent non-reset same-generation frames
// when the current frame is not a reset.
const Copy* DepthCopyFor(CoreState* state, uint32_t id, uint64_t gen, bool current_reset) {
  if (const Copy* exact = CopyFor(state, kDepth, id, false, gen); exact != nullptr) return exact;
  if (current_reset) return nullptr;
  if (const Frame* prev = Find(id - 1, gen); prev != nullptr && !prev->reset) {
    if (const Copy* c = CopyFor(state, kDepth, id - 1, false, gen); c != nullptr) return c;
  }
  if (const Frame* next = Find(id + 1, gen); next != nullptr && !next->reset) {
    if (const Copy* c = CopyFor(state, kDepth, id + 1, false, gen); c != nullptr) return c;
  }
  return nullptr;
}

// ---- Per-present outcome tracking, 32-frame failure pause, and CSV trace
std::mutex g_trace_lock;
FILE* g_trace = nullptr;
uint64_t g_trace_rows = 0;

void CloseTraceSafe() {
  std::unique_lock lock(g_trace_lock, std::try_to_lock);
  if (!lock.owns_lock()) return;
  if (g_trace != nullptr) {
    std::fflush(g_trace);
    std::fclose(g_trace);
    g_trace = nullptr;
  }
  g_trace_on.store(false, std::memory_order_relaxed);
}

struct TraceRow {
  uint64_t present_us = 0, sample_us = 0;
  double drawn_us = 0, target_us = 0, shown_us = 0, game_ms = 0, mouse_ms = 0, heading_deg = 0, pitch_deg = 0;
  uint32_t count = 0, index = 0, id = 0;
  Outcome outcome = Outcome::kNone;
  const char* why = "";

  void Write() const {
    std::lock_guard lock(g_trace_lock);
    if (!g_trace_on.load(std::memory_order_relaxed)) return;
    if (g_trace == nullptr) {
      const std::filesystem::path path = GetSelfDirectory() / L"FrameWarp-trace.csv";
      if (_wfopen_s(&g_trace, path.c_str(), L"w") != 0 || g_trace == nullptr) {
        g_trace_on.store(false, std::memory_order_relaxed);
        return;
      }
      setvbuf(g_trace, nullptr, _IOFBF, 1 << 20);
      std::fprintf(g_trace,
                   "present_us,count,index,id,sample_us,drawn_us,target_us,game_ms,mouse_ms,heading_deg,"
                   "pitch_deg,outcome,why\n");
    }
    static const char* kNames[] = {"none", "warped", "still", "failed", "paused"};
    std::fprintf(g_trace, "%llu,%u,%u,%u,%llu,%.0f,%.0f,%.3f,%.3f,%.4f,%.4f,%s,\"%s\"\n",
                 static_cast<unsigned long long>(present_us), count, index, id,
                 static_cast<unsigned long long>(sample_us), drawn_us, target_us, game_ms, mouse_ms, heading_deg,
                 pitch_deg, kNames[static_cast<int>(outcome)], why);
    if (++g_trace_rows >= 100000) {
      std::fflush(g_trace);
      std::fclose(g_trace);
      g_trace = nullptr;
      g_trace_on.store(false, std::memory_order_relaxed);
    } else if (g_trace_rows % 1024 == 0) {
      std::fflush(g_trace);
    }
  }
};

struct Record : TraceRow {
  const uint64_t generation = g_generation.load(std::memory_order_acquire);
  ~Record() {
    if (generation != g_generation.load(std::memory_order_acquire)) return;
    if (TrackOutcome(outcome, GetTickCount64(), g_outcomes, g_pause_until) && g_pauses++ < 20)
      log::Printf(log::Level::kInfo, "FrameWarp: 6 failures in 32 frames, paused for 1 second (last: %s)", why);
    if (g_trace_on.load(std::memory_order_relaxed))
      log::Defer([row = static_cast<const TraceRow&>(*this)] { row.Write(); });
  }
};

template<class... Args>
void Summary(const char* format, Args... args) {
  const auto dropped = log::DroppedCount();
  log::Defer([=] {
    log::Printf(log::Level::kInfo, format, args...);
    if (dropped) log::Printf(log::Level::kInfo, "FrameWarp: deferred log entries dropped (total)=%llu", dropped);
  });
}

void LogNow(runtime::Host& host) {
  const uint64_t interval_ms = static_cast<uint64_t>(std::clamp(g_config.summary_interval_ms, 1000, 600000));
  const uint64_t now = GetTickCount64();
  uint64_t last = g_last_log.load(std::memory_order_relaxed);
  if (now - last < interval_ms || !g_last_log.compare_exchange_strong(last, now)) return;
  if (last == 0) return;
  auto& c = g_counters;
  std::unique_lock guard(g_lock, std::try_to_lock);
  if (!guard) return;
  const auto take = [](std::atomic<uint64_t>& counter) {
    return static_cast<unsigned long long>(counter.exchange(0, std::memory_order_relaxed));
  };
  Summary(
      "FrameWarp: %llu presents (%llu generated), warped %llu, still %llu, learning %llu, no mouse %llu, not in "
      "front %llu, no camera %llu, no depth %llu, refused %llu, HUD kept %llu; up %s, camera check %d/%d (off %.1f "
      "px), positions %d/%d (circling %.2f), lag %d, mouse x %d y %d (%.4g / %.4g deg a count), busy %llu; HUD found "
      "%llu, HUD kept from the last %llu (scene under it %llu) (%.1f%% of the picture); not warped for want of the "
      "HUD %llu; held near %.1f%%; frames named by frame generation's camera %llu (the present marker named another "
      "for %llu), evaluations matched %llu; presents under 1 ms after the last %llu, mouse read %.1f ms back (average "
      "gap %.2f ms); warp %.2f deg on average, %.2f deg from one frame to the next, to %.1f ms past the camera drawn "
      "(shown %.1f ms after it), lead shortened %llu, held to MaxDegrees %llu; turned to the game's own newer camera "
      "%llu; paused %llu; edges from the next real frame %llu, from the one before %llu, holes behind near things "
      "filled on %llu; third person %llu (lead %llu ms); weapon laid over %llu; what moves with the camera looked for "
      "on %llu (motion vectors tagged %llu, on other lists %llu, copies failed %llu; none of the frame %llu, frame "
      "unknown %llu, no scale %llu), by colour on %llu (in all); the scene kept behind what is held shown on %llu "
      "(in all).",
      take(c.presents), take(c.generated), take(c.warped), take(c.still), take(c.learning), take(c.no_mouse),
      take(c.no_focus), take(c.no_frame), take(c.no_depth), take(c.refused), take(c.hud),
      g_up.Known() ? "known" : "unknown", g_check.Score(),
      math::PrevClipCheck::kOn, g_check.LastOff(), g_positions.Score(), math::PositionCheck::kOn, g_orbit, g_lag,
      g_lag >= 0 ? g_mouse[g_lag][0].Trust() : 0, g_lag >= 0 ? g_mouse[g_lag][1].Trust() : 0,
      g_lag >= 0 ? g_mouse[g_lag][0].PerCount() * 180 / math::kPi : 0.0,
      g_lag >= 0 ? g_mouse[g_lag][1].PerCount() * 180 / math::kPi : 0.0,
      static_cast<unsigned long long>(host.busy()), static_cast<unsigned long long>(host.hud_found()),
      static_cast<unsigned long long>(host.hud_reused()), static_cast<unsigned long long>(host.hud_composed()),
      host.hud_share_permille() / 10.0, static_cast<unsigned long long>(host.no_hud()),
      host.held_permille() / 10.0, take(c.by_camera), take(c.marker_other), take(c.matched), take(c.burst),
      g_lead_count ? g_lead_sum_us / 1000.0 / double(g_lead_count) : 0.0, g_interval_us / 1000.0,
      g_warp_count ? g_warp_sum_deg / double(g_warp_count) : 0.0,
      g_warp_count ? g_jump_sum_deg / double(g_warp_count) : 0.0,
      g_warp_count ? g_ahead_sum_ms / double(g_warp_count) : 0.0,
      g_warp_count ? g_age_sum_ms / double(g_warp_count) : 0.0, static_cast<unsigned long long>(g_lead_held),
      static_cast<unsigned long long>(g_degrees_held), take(c.from_game),
      take(c.paused), static_cast<unsigned long long>(host.edges_newer()),
      static_cast<unsigned long long>(host.edges_older()), static_cast<unsigned long long>(host.holes()),
      static_cast<unsigned long long>(g_third_count),
      static_cast<unsigned long long>(g_third_lead_us.load(std::memory_order_relaxed) / 1000),
      static_cast<unsigned long long>(host.layered()), static_cast<unsigned long long>(g_moving_count),
      take(g_mv_tagged), take(g_mv_other_list), take(g_mv_copy_failed), static_cast<unsigned long long>(g_mv_no_copy),
      static_cast<unsigned long long>(g_mv_no_frame), static_cast<unsigned long long>(g_mv_no_scale),
      static_cast<unsigned long long>(host.by_colour()), static_cast<unsigned long long>(host.background()));
  g_lead_sum_us = g_lead_count = 0;
  g_warp_sum_deg = g_jump_sum_deg = g_ahead_sum_ms = g_age_sum_ms = 0;
  g_warp_count = g_lead_held = g_degrees_held = 0;
  g_third_count = 0;
  g_moving_count = 0;
  g_mv_no_copy = g_mv_no_frame = g_mv_no_scale = 0;
}

// Keep C++ objects out of the SEH boundaries. An SEH may strand a Host mutex,
// so a fault permanently quarantines the whole slot.
WarpOutcome InvokeWarp(runtime::Host* host, ID3D12CommandQueue* queue, const runtime::Inputs& in) noexcept {
  try {
    bool waiting = false;
    if (host->Warp(queue, in, waiting)) return WarpOutcome::Submitted;
    if (host->faulted()) return WarpOutcome::Fault;
    return waiting ? WarpOutcome::WaitingForHud : WarpOutcome::Rejected;
  } catch (...) {
    return WarpOutcome::Fault;
  }
}

WarpOutcome GuardedWarp(runtime::Host* host, ID3D12CommandQueue* queue, const runtime::Inputs& in) {
  unsigned long code = 0;
  __try {
    return InvokeWarp(host, queue, in);
  } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    g_faulted.store(true, std::memory_order_release);
    host->Crashed(code);
    return WarpOutcome::Fault;
  }
}

bool ReleaseHost(Control& c, bool shutdown) noexcept {
  try {
    if (g_faulted.load() || g_process_terminating.load()) return false;
    if (c.device && FAILED(c.device->GetDeviceRemovedReason())) return false;
    if (!c.host) return true;
    const auto result = shutdown ? c.host->Shutdown(c.queue.Get()) : c.host->Release(c.queue.Get());
    if (result != runtime::WaitResult::kCompleted || g_faulted.load() || g_process_terminating.load()) return false;
    if (shutdown) delete std::exchange(c.host, nullptr);
    return true;
  } catch (...) { return false; }
}

bool GuardedRelease(Control& c, bool shutdown) {
  __try { return ReleaseHost(c, shutdown); }
  __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void Retire() {
  if (g_slot.Retire()) SetEvent(g_control->wake);
}

bool HoldPossible() {
  return g_config.hold_near_cm > 0 || g_config.view_model || g_config.third_person_hold;
}

bool Prepare(Control& c) noexcept {
  try {
    ComPtr<ID3D12Device> device = c.device;
    if (g_slot.cancel.load() || g_callbacks.Closed()) return false;
    c.timing.stage = "host";
    c.host = new runtime::Host;
    runtime::PipelineOptions opts{};
    opts.auto_hud_mask = g_config.keep_hud && g_config.auto_hud_mask;
    opts.keep_hud = g_config.keep_hud;
    opts.hold = HoldPossible();
    opts.hold_moving = opts.hold && g_config.hold_moving;
    opts.debug = g_config.debug;
    opts.background = g_config.background && opts.hold;
    opts.view_model = g_config.view_model;
    const bool prepared = c.host->PrepareOnDevice(device.Get(), g_config.runtime_path, GetSelfDirectory(),
                                                 GetExeDirectory(), opts, g_slot.cancel, c.timing);
    if (g_faulted.load() || g_process_terminating.load()) return false;
    if (FAILED(device->GetDeviceRemovedReason())) {
      c.timing.stage = "device_removed";
      TripFault("device removed during preparation");
      return false;
    }
    return prepared;
  } catch (...) {
    c.timing.stage = "exception";
    return false;
  }
}

DWORD WINAPI WarmupWorker(void* arg) {
  t_background = true;
  Control& c = *static_cast<Control*>(arg);
  c.timing.entered = ClockMs();
  c.timing.thread = GetCurrentThreadId();
  if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL))
    log::Warn("FrameWarp: unable to lower warmup priority");
  bool ok = false;
  __try {
    ok = Prepare(c);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    c.timing.stage = "seh";
    TripFault("warmup SEH");
  }
  c.timing.finished = ClockMs();
  if (g_callbacks.Closed() || g_process_terminating.load() || g_faulted.load()) return 0;
  g_slot.Publish(ok);
  return 0;
}

void Report(Control& c, WarmupState state) {
  if (c.reported || g_process_terminating.load()) return;
  c.reported = true;
  const auto& t = c.timing;
  const char* result = g_faulted.load() ? "fault" : state == WarmupState::kReady ? "ready" :
                       state == WarmupState::kFailed ? "failed" : "cancelled";
  const auto ms = [](double value, char* buffer) -> const char* {
    if (value < 0) return "NA";
    std::snprintf(buffer, 32, "%.3f", value);
    return buffer;
  };
  char a[32], b[32], d[32], e[32];
  log::Printf(log::Level::kInfo,
              "FrameWarp: warmup epoch=%llu result=%s stage=%s tid=%lu dispatch_ms=%s "
              "locate_ms=%s start_ms=%s pso_ms=%s total_ms=%.3f pso_mask=0x%02X",
              c.epoch, result, t.stage, t.thread, ms(t.entered ? t.entered - t.dispatched : -1, a),
              ms(t.locate_ms, b), ms(t.start_ms, d), ms(t.pso_ms, e),
              (t.finished ? t.finished : ClockMs()) - t.dispatched, unsigned(t.pso_mask));
}

void Quarantine(const char* reason) {
  TripFault(reason);
  g_slot.state.store(WarmupState::kFaulted, std::memory_order_release);
}

DWORD Coordinate(Control& c) {
  for (;;) {
    if (g_process_terminating.load()) return 0;
    const bool finish = c.finish.load(std::memory_order_acquire);
    const auto state = g_slot.Read();
    if (state == WarmupState::kQueued) {
      if (!g_slot.Claim()) continue;
      if (!g_slot.cancel.load()) {
        HANDLE worker = CreateThread(nullptr, 0, WarmupWorker, &c, 0, nullptr);
        if (worker) {
          if (WaitForSingleObject(worker, INFINITE) != WAIT_OBJECT_0) {
            Quarantine("could not join warmup worker");
            return 1;
          }
          CloseHandle(worker);
        } else {
          c.timing.stage = "create_thread";
          c.timing.finished = ClockMs();
          g_slot.Publish(false);
        }
      }
      const auto result = g_slot.Read();
      Report(c, result);
      if (g_faulted.load()) {
        Quarantine("warmup fault");
        return 1;
      }
      // kFailed keeps its identity until retirement. Never touch a published Ready Host.
      if (result == WarmupState::kFailed) {
        input::RequestStop();
        if (!GuardedRelease(c, true)) {
          Quarantine("failed warmup cleanup");
          return 1;
        }
      }
      continue;
    }
    if (state == WarmupState::kRetiring || (finish && state == WarmupState::kIdle)) {
      if (state == WarmupState::kRetiring) Report(c, state);
      if (!GuardedRelease(c, true)) {
        Quarantine("runtime retirement failed");
        return 1;
      }
      c.queue.Reset();
      c.identity.Reset();
      c.device.Reset();
      g_slot.state.store(finish ? WarmupState::kStopped : WarmupState::kIdle, std::memory_order_release);
      if (finish) return 0;
      continue;
    }
    if (state == WarmupState::kFaulted || state == WarmupState::kStopped) return 0;
    if (WaitForSingleObject(c.wake, INFINITE) != WAIT_OBJECT_0) {
      Quarantine("coordinator wait failed");
      return 1;
    }
  }
}

DWORD WINAPI Coordinator(void* arg) {
  t_background = true;
  __try { return Coordinate(*static_cast<Control*>(arg)); }
  __except (EXCEPTION_EXECUTE_HANDLER) {
    Quarantine("coordinator exception");
    return 1;
  }
}

DWORD WINAPI Maintenance(void* arg) {
  t_background = true;
  auto& c = *static_cast<Control*>(arg);
  while (!g_process_terminating.load()) {
    const bool done = c.stop_service.load(std::memory_order_acquire);
    log::Drain();
    if (done) break;
    if (c.scan.exchange(false) && !g_callbacks.Closed()) PollExternalHooks();
    if (WaitForSingleObject(c.service_event, 50) == WAIT_FAILED) return 1;
  }
  return 0;
}

bool Join(HANDLE& thread, HANDLE& event) {
  if (thread && WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) return false;
  if (thread) CloseHandle(std::exchange(thread, nullptr));
  if (event) CloseHandle(std::exchange(event, nullptr));
  return true;
}

void Cleanup() {
  if (!g_cleanup_requested.load() || !g_cleanup_safe.load() || g_process_terminating.load()) return;
  std::call_once(g_cleanup_once, [] {
    if (auto* state = g_state.exchange(nullptr, std::memory_order_acq_rel); state && !g_faulted.load()) {
      // Unknown faults may have stranded a driver or Host lock. Do not query
      // any device or release the corresponding objects in that case.
      try {
        RetainCopies(*state);
        delete state;
      } catch (...) {
        log::Warn("FrameWarp: keeping remaining game-list copies until process exit");
      }
      // Maintenance has joined. Final retention can itself queue a threshold warning.
      log::Drain();
    }
    g_generated.clear();
    log::Shutdown();
  });
}

DWORD WINAPI FinishStop(void*) {
  t_stopping = true;
  g_callbacks.Drain();
  if (auto* c = g_control) {
    Retire();
    c->finish.store(true, std::memory_order_release);
    if (c->wake) SetEvent(c->wake);
    if (!Join(c->coordinator, c->wake)) {
      g_cleanup_safe.store(false);
      TripFault("coordinator join failed");
    }
    if (!input::Stop()) {
      g_cleanup_safe.store(false);
      TripFault("input join failed");
    }
    c->stop_service.store(true, std::memory_order_release);
    if (c->service_event) SetEvent(c->service_event);
    if (!Join(c->maintenance, c->service_event)) {
      g_cleanup_safe.store(false);
      TripFault("maintenance join failed");
    }
  }
  if (g_cleanup_safe.load() && !g_process_terminating.load()) CloseTraceSafe();
  g_stop.store(StopPhase::Done, std::memory_order_release);
  g_stop.notify_all();
  Cleanup();
  t_stopping = false;
  return 0;
}

void Stop(bool cleanup) {
  if (cleanup) g_cleanup_requested.store(true);
  g_callbacks.Close();
  input::CloseTakeover();
  g_enabled.store(false, std::memory_order_release);
  g_slot.cancel.store(true, std::memory_order_release);
  const bool nested = t_callback_depth || t_background || t_stopping;
  if (nested) g_faulted.store(true, std::memory_order_release);
  for (;;) {
    auto expected = StopPhase::Open;
    if (!g_stop.compare_exchange_strong(expected, StopPhase::Draining, std::memory_order_acq_rel)) {
      if (nested) return;
      if (expected == StopPhase::Done) { Cleanup(); return; }
      g_stop.wait(StopPhase::Draining, std::memory_order_acquire);
      continue;
    }
    if (!nested) {
      FinishStop(nullptr);
      return;
    }
    // Never drain the caller's own lease or join the thread we are running on.
    if (QueueUserWorkItem(FinishStop, nullptr, WT_EXECUTELONGFUNCTION)) return;
    if (HANDLE thread = CreateThread(nullptr, 0, FinishStop, nullptr, 0, nullptr)) {
      CloseHandle(thread);
      return;
    }
    g_stop.store(StopPhase::Open, std::memory_order_release);
    g_stop.notify_all();
    return;
  }
}

HWND ResolveSwapChainHwnd(IDXGISwapChain* swapchain, HWND provided) {
  if (provided != nullptr) return provided;
  if (swapchain == nullptr) return nullptr;
  Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
  if (SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&sc1)))) {
    HWND h = nullptr;
    if (SUCCEEDED(sc1->GetHwnd(&h)) && h != nullptr) return h;
  }
  DXGI_SWAP_CHAIN_DESC desc{};
  if (SUCCEEDED(swapchain->GetDesc(&desc))) return desc.OutputWindow;
  return nullptr;
}

}  // namespace

void InitCore(HMODULE self_module) {
  std::call_once(g_init_once, [self_module]() {
    if (self_module != nullptr) g_self_module = self_module;
    const auto self_dir = GetSelfDirectory();
    g_config = LoadConfig(self_dir);

    std::filesystem::path log_path;
    if (!g_config.log_file.empty()) {
      std::filesystem::path p(g_config.log_file);
      log_path = p.is_absolute() ? p : (self_dir / p);
    }
    fw::log::Configure(static_cast<fw::log::Level>(g_config.log_level), log_path);

    g_viewmodel.store(g_config.view_model, std::memory_order_relaxed);
    int near_cm = g_config.hold_near_cm;
    if (near_cm == 0 && g_config.view_model) near_cm = 60;
    g_hold_near_m.store(std::clamp(near_cm, 0, 500) / 100.0f, std::memory_order_relaxed);
    g_keep_hud.store(g_config.keep_hud, std::memory_order_relaxed);
    g_trace_on.store(g_config.trace_csv, std::memory_order_relaxed);
    g_third_lead_us.store(static_cast<uint64_t>(std::clamp(g_config.third_person_lead_ms, 0, 200)) * 1000ull,
                          std::memory_order_relaxed);
    g_holes.store(g_config.holes, std::memory_order_relaxed);
    g_generated_mouse.store(g_config.generated_mouse_only, std::memory_order_relaxed);
    g_background.store(g_config.background, std::memory_order_relaxed);

    g_retained = new RetainedCopies;
    g_state.store(new CoreState(), std::memory_order_release);
    g_enabled.store(g_config.enabled, std::memory_order_release);

    fw::log::Printf(
        fw::log::Level::kInfo,
        "FrameWarp: initialized (ini=%ls, enabled=%d, MaxDegrees=%d, MaxLeadMs=%d, KeepHud=%d, AutoHudMask=%d, "
        "HoldNearCm=%d, HoldGrowPx=%d, ThirdPersonHold=%d, HoldMoving=%d, ThirdPersonLeadMs=%d, Holes=%d, "
        "GeneratedMouseOnly=%d, ViewModel=%d, Background=%d, Debug=%d, TraceCsv=%d)",
        g_config.source_ini.empty() ? L"<defaults>" : g_config.source_ini.c_str(), g_config.enabled ? 1 : 0,
        g_config.max_degrees, g_config.max_lead_ms, g_config.keep_hud ? 1 : 0, g_config.auto_hud_mask ? 1 : 0,
        near_cm, g_config.hold_grow_px, g_config.third_person_hold ? 1 : 0, g_config.hold_moving ? 1 : 0,
        g_config.third_person_lead_ms, g_config.holes ? 1 : 0, g_config.generated_mouse_only ? 1 : 0,
        g_config.view_model ? 1 : 0, g_config.background ? 1 : 0, g_config.debug ? 1 : 0, g_config.trace_csv ? 1 : 0);
  });
}

bool StartObservers() {
  auto* c = g_control = new (std::nothrow) Control;
  if (c) {
    c->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    c->service_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (c->wake && c->service_event && input::Prepare(g_self_module)) {
      c->maintenance = CreateThread(nullptr, 0, Maintenance, c, 0, nullptr);
      if (c->maintenance) c->coordinator = CreateThread(nullptr, 0, Coordinator, c, 0, nullptr);
      if (c->coordinator) return true;
    }
  }
  log::Error("FrameWarp: background service initialization failed, forwarding only");
  Stop(false);
  return false;
}

void ShutdownCore(bool process_terminating) {
  if (process_terminating) {
    g_process_terminating.store(true, std::memory_order_release);
    g_enabled.store(false, std::memory_order_release);
    g_faulted.store(true, std::memory_order_release);
    g_slot.cancel.store(true, std::memory_order_release);
    return;
  }
  Stop(true);
}

const FrameWarpConfig& Config() { return g_config; }

bool IsEnabled() { return g_enabled.load(std::memory_order_acquire); }

void OnConstants(const sl::Constants& values, uint32_t id) {
  CallbackLease lease;
  if (!lease || t_background) return;
  if (g_faulted.load(std::memory_order_acquire) || !IsEnabled()) return;
  const uint64_t gen = g_generation.load(std::memory_order_acquire);
  input::Start();
  const math::Axes camera{math::FromFloats(&values.cameraRight.x), math::FromFloats(&values.cameraUp.x),
                          math::FromFloats(&values.cameraFwd.x)};
  if (!math::Sound(camera)) return;
  int64_t x = 0, y = 0;
  const bool counted = Counts(false, x, y);
  uint64_t given_us = input::NowUs();
  if (input::CurrentMode() == input::Mode::kTaken) {
    const uint64_t took = input::Read().took;
    int64_t nx = 0, ny = 0;
    uint64_t next_us = 0;
    if (took != 0 && input::SumsAt(took + 1, nx, ny, &next_us) && next_us != 0 && next_us < given_us)
      given_us = next_us;
  }
  std::lock_guard guard(g_lock);
  if (gen != g_generation.load(std::memory_order_acquire)) return;
  g_constants_tick.store(GetTickCount64(), std::memory_order_relaxed);
  Frame& f = g_frames[id % kFrames];
  const bool again = f.used && f.id == id && f.generation == gen;
  f.id = id;
  f.used = true;
  f.generation = gen;
  f.camera = camera;
  f.pos = math::FromFloats(&values.cameraPos.x);
  if (!std::isfinite(f.pos.x) || !std::isfinite(f.pos.y) || !std::isfinite(f.pos.z)) f.pos = {};
  std::memcpy(f.proj.data(), &values.cameraViewToClip, 64);
  std::memcpy(f.clip_to_prev.data(), &values.clipToPrevClip, 64);
  f.inverted = values.depthInverted == sl::Boolean::eTrue;
  f.reset = values.reset == sl::Boolean::eTrue;
  f.mvec_scale[0] = values.mvecScale.x;
  f.mvec_scale[1] = values.mvecScale.y;
  f.camera_motion_included = values.cameraMotionIncluded == sl::Boolean::eTrue;
  if (!again) {
    f.counted = counted;
    f.x = x;
    f.y = y;
    f.us = given_us;
  }
  g_latest = id;
  g_latest_tick = GetTickCount64();
  if (again) return;
  g_up.Observe(camera);
  const Frame* before = Find(id - 1, gen);
  if (before == nullptr || f.reset || !g_up.Known()) return;
  const double turn = (std::max)(math::AngleBetween(before->camera.fwd, camera.fwd),
                                 math::AngleBetween(before->camera.right, camera.right));
  g_check.Observe(camera, f.proj.data(), before->camera, before->proj.data(), f.clip_to_prev.data(), turn);
  {
    const int sign = math::ForwardSign(f.proj.data());
    const double near_plane = math::NearPlane(f.proj.data(), sign);
    if (near_plane > 0 && turn < 20 * math::kPi / 180) {
      const math::Vec3 moved = math::Sub(before->pos, f.pos);
      const double without = math::PrevClipMismatch(camera, f.proj.data(), before->camera, before->proj.data(),
                                                    f.clip_to_prev.data(), sign, nullptr, 50 * near_plane);
      const double with = math::PrevClipMismatch(camera, f.proj.data(), before->camera, before->proj.data(),
                                                 f.clip_to_prev.data(), sign, &moved, 50 * near_plane);
      const bool was = g_positions.Agrees();
      g_positions.Observe(with, without);
      const math::Vec3 dfwd = math::Sub(camera.fwd, before->camera.fwd), dpos = math::Sub(f.pos, before->pos);
      const double dd = math::Dot(dfwd, dfwd);
      if (turn > 0.5 * math::kPi / 180 && dd > 1e-10) {
        const double d = std::clamp(-math::Dot(dpos, dfwd) / dd, 0.0, 1000 * near_plane);
        g_orbit = g_orbit * 0.9 + d * 0.1;
        const bool circling = d > 5 * near_plane && g_orbit > 5 * near_plane;
        g_third_run = circling == g_third_on ? 0 : g_third_run + 1;
        if (g_third_run >= kThirdFrames) {
          g_third_on = circling;
          g_third_run = 0;
        }
      }
      if (g_positions.Agrees() != was) {
        fw::log::Printf(fw::log::Level::kInfo,
                        "FrameWarp: the game's camera positions %s (near points off %.1f px with them, %.1f px "
                        "without).",
                        g_positions.Agrees() ? "are used now" : "are no longer used", g_positions.LastWith(),
                        g_positions.LastWithout());
      }
    }
  }
  const math::Orientation now = math::OrientationOf(camera, g_up.Up()),
                          was = math::OrientationOf(before->camera, g_up.Up());
  if (std::fabs(now.pitch) > 75 * math::kPi / 180 || std::fabs(was.pitch) > 75 * math::kPi / 180) return;
  const double heading = math::Wrapped(now.heading - was.heading), pitch = now.pitch - was.pitch;
  if (!f.counted || !before->counted) return;
  g_mouse[0][0].Observe(double(f.x - before->x), heading);
  g_mouse[0][1].Observe(double(f.y - before->y), pitch);
  if (const Frame* older = Find(id - 2, gen); older != nullptr && older->counted) {
    g_mouse[1][0].Observe(double(before->x - older->x), heading);
    g_mouse[1][1].Observe(double(before->y - older->y), pitch);
  }
  const int t0 = g_mouse[0][0].Trust(), t1 = g_mouse[1][0].Trust();
  const int lag = g_lag < 0 ? (g_mouse[0][0].Trusted() && t0 >= t1 ? 0 : g_mouse[1][0].Trusted() && t1 > t0 ? 1 : -1)
                            : (g_lag == 0 && t1 >= t0 + 8 && g_mouse[1][0].Trusted()) ? 1
                            : (g_lag == 1 && t0 >= t1 + 8 && g_mouse[0][0].Trusted()) ? 0
                                                                                      : g_lag;
  if (lag != g_lag) {
    fw::log::Printf(fw::log::Level::kInfo, "FrameWarp: the game shows the mouse %s (%.3g degrees a count).",
                    lag == 0 ? "of the same frame" : "one frame later", g_mouse[lag][0].PerCount() * 180 / math::kPi);
    g_lag = lag;
  }
}

void OnTags(const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* cmd_buffer, int64_t frame) {
  CallbackLease lease;
  if (!lease || t_background) return;
  if (g_faulted.load(std::memory_order_acquire) || !IsEnabled() || tags == nullptr || cmd_buffer == nullptr) return;
  CoreState* state = g_state.load(std::memory_order_acquire);
  if (state == nullptr) return;
  const uint64_t gen = g_generation.load(std::memory_order_acquire);
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_buffer);
  if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
    for (uint32_t i = 0; i < count && i < 64; ++i)
      if (tags[i].type == sl::kBufferTypeMotionVectors) g_mv_other_list.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  ComPtr<IUnknown> device, previous;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !device) return;
  std::lock_guard guard(g_lock);
  if (gen != g_generation.load(std::memory_order_acquire)) return;
  const auto epoch = g_copy_epoch.load(std::memory_order_acquire);
  auto* expected = g_tag_device.load(std::memory_order_acquire);
  if (expected && device.Get() != expected) return;
  if (state->copy_epoch != epoch || state->copy_device.Get() != device.Get()) {
    RetainCopies(*state);
    previous = std::move(state->copy_device);  // last Release outside g_lock
    state->copy_device = device;
    state->copy_epoch = epoch;
  }
  const uint64_t now = GetTickCount64();
  const uint32_t id = frame >= 0 ? static_cast<uint32_t>(frame) : g_latest;
  for (uint32_t i = 0; i < count && i < 64; ++i) {
    const sl::ResourceTag& tag = tags[i];
    const int kind = tag.type == sl::kBufferTypeDepth            ? kDepth
                     : tag.type == sl::kBufferTypeHUDLessColor   ? kHudless
                     : tag.type == sl::kBufferTypeUIColorAndAlpha ? kUi
                     : tag.type == sl::kBufferTypeMotionVectors  ? kMvec
                                                                 : -1;
    if (kind < 0 || tag.resource == nullptr || tag.resource->native == nullptr || tag.resource->state == UINT_MAX)
      continue;
    if ((kind == kHudless || kind == kUi) && !g_keep_hud.load(std::memory_order_relaxed)) continue;
    if (kind == kMvec && !(HoldPossible() && g_config.hold_moving)) continue;
    if (kind == kMvec) g_mv_tagged.fetch_add(1, std::memory_order_relaxed);
    Copy* slot = &state->copies[kind][0];
    for (Copy& c : state->copies[kind]) {
      if (c.tick != 0 && c.generation == gen && c.frame == id) {
        slot = &c;
        break;
      }
      if (c.tick < slot->tick) slot = &c;
    }
    auto* source = static_cast<ID3D12Resource*>(tag.resource->native);
    ComPtr<IUnknown> source_device;
    if (FAILED(source->GetDevice(IID_PPV_ARGS(&source_device))) || source_device.Get() != device.Get()) continue;
    if (!CopyInto(state, *slot, source, static_cast<D3D12_RESOURCE_STATES>(tag.resource->state),
                  static_cast<Kind>(kind), list)) {
      slot->tick = 0;
      slot->generation = 0;
      if (kind == kMvec) g_mv_copy_failed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const D3D12_RESOURCE_DESC d = source->GetDesc();
    const bool whole = tag.extent.width == 0 || tag.extent.height == 0 || tag.extent.left != 0 || tag.extent.top != 0;
    slot->frame = id;
    slot->w = whole ? static_cast<uint32_t>(d.Width) : tag.extent.width;
    slot->h = whole ? d.Height : tag.extent.height;
    slot->tick = now;
    slot->generation = gen;
  }
}

void OnPresentMarker(uint32_t frame) {
  CallbackLease lease;
  if (!lease || t_background) return;
  if (g_faulted.load(std::memory_order_acquire) || !IsEnabled()) return;
  g_present_frame.store(frame, std::memory_order_relaxed);
  g_present_tick.store(GetTickCount64(), std::memory_order_release);
}

void OnSlShutdown() { Stop(false); }

void OnFrameGeneration(ID3D12GraphicsCommandList*, NVSDK_NGX_Parameter* params) {
  CallbackLease lease;
  if (!lease || t_background) return;
  if (g_faulted.load(std::memory_order_acquire) || !IsEnabled() || params == nullptr) return;
  const auto generation = g_generation.load(std::memory_order_acquire);
  unsigned index = 0, count = 0;
  const bool got_index = params->Get("DLSSG.MultiFrameIndex", &index) == NVSDK_NGX_Result_Success;
  const bool got_count = params->Get("DLSSG.MultiFrameCount", &count) == NVSDK_NGX_Result_Success;
  if (!got_index || !got_count || index < 1 || index > count || count > 8) return;

  uint32_t frame = 0;
  bool matched = false;
  void* matrix = nullptr;
  const bool has_matrix = params->Get("DLSSG.ClipToPrevClip", &matrix) == NVSDK_NGX_Result_Success && matrix != nullptr;
  bool matrix_finite = false;
  if (has_matrix) {
    const auto* m = static_cast<const float*>(matrix);
    matrix_finite = true;
    for (int i = 0; i < 16; ++i) {
      if (!std::isfinite(m[i])) {
        matrix_finite = false;
        break;
      }
    }
  }
  if (matrix_finite) {
    std::lock_guard guard(g_lock);
    const uint64_t cur_gen = g_generation.load(std::memory_order_acquire);
    const auto* m = static_cast<const float*>(matrix);
    double best = 1e-4;
    for (const Frame& f : g_frames) {
      if (!f.used || f.generation != cur_gen) continue;
      double off = 0, off_t = 0;
      for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 4; ++k) {
          off = (std::max)(off, double(std::fabs(m[r * 4 + k] - f.clip_to_prev[r * 4 + k])));
          off_t = (std::max)(off_t, double(std::fabs(m[r * 4 + k] - f.clip_to_prev[k * 4 + r])));
        }
      const double o = (std::min)(off, off_t);
      if (std::isfinite(o) && (o < best || (o <= best && matched && f.id > frame))) {
        best = o;
        frame = f.id;
        matched = true;
      }
    }
  }
  g_counters.matched.fetch_add(matched ? 1 : 0, std::memory_order_relaxed);
  static std::atomic_flag said = ATOMIC_FLAG_INIT;
  if (!matched && !said.test_and_set()) {
    fw::log::Write(fw::log::Level::kInfo,
                   has_matrix ? "FrameWarp: a generated frame's ClipToPrevClip matches none of the game's frames; the "
                                "present marker names its frame."
                              : "FrameWarp: frame generation gives no ClipToPrevClip; the present marker names each "
                                "frame.");
  }
  std::lock_guard guard(g_generated_lock);
  if (generation != g_generation.load(std::memory_order_acquire)) return;
  ClearInvalidBatch();
  if (g_generated.size() >= 8) g_generated.pop_front();
  g_generated.push_back({index, count, GetTickCount64(), frame, matched});
}

namespace {
thread_local unsigned t_dxgi_depth = 0;
thread_local bool t_retire = false;

void ResetFrameHistory() {
  g_generation.fetch_add(1, std::memory_order_acq_rel);
  g_present_tick.store(0, std::memory_order_release);
  g_invalid_batch.store(true, std::memory_order_release);
  g_outcomes = g_pause_until = 0;
  g_last_present_us = g_batch_start_us = g_batch_came_us = g_memory_us = 0;
  g_batch_frame = g_batch_count = g_speed_frame = 0;
  g_interval_us = g_real_interval_us = g_speed = 0;
  g_last_warped = false;
}

void InvalidateDevice() {
  g_tag_device.store(nullptr, std::memory_order_release);
  g_copy_epoch.fetch_add(1, std::memory_order_acq_rel);
  ResetFrameHistory();
  t_retire = true;
}

// The DXGI mutex is recursive. A nested destruction invalidates the frame now,
// but only the outermost scope can hand the Host to the coordinator.
struct DxgiScope {
  DxgiScope() { ++t_dxgi_depth; }
  ~DxgiScope() {
    if (--t_dxgi_depth == 0 && std::exchange(t_retire, false)) Retire();
  }
};

bool BindDevice(Control& c, ID3D12CommandQueue* queue, bool& dispatched) {
  const auto state = g_slot.Read();
  if (state == WarmupState::kRetiring || state == WarmupState::kStopped || state == WarmupState::kFaulted)
    return false;
  if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
  ComPtr<ID3D12Device> device;
  ComPtr<IUnknown> identity;
  if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device || FAILED(device.As(&identity)) ||
      !identity || t_retire) return false;
  if (state == WarmupState::kIdle) {
    c.timing = {};
    c.timing.dispatched = ClockMs();
    c.reported = false;
    c.device = std::move(device);
    c.identity = std::move(identity);
    g_slot.cancel.store(false, std::memory_order_release);
    if (g_callbacks.Closed() || g_faulted.load() || g_process_terminating.load()) {
      g_slot.cancel.store(true, std::memory_order_release);
      return false;  // Final stop owns the partially filled idle slot.
    }
    ++c.epoch;
    g_tag_device.store(c.identity.Get(), std::memory_order_release);
    g_slot.state.store(WarmupState::kQueued, std::memory_order_release);
    SetEvent(c.wake);
    dispatched = true;
    return false;
  }
  if (identity.Get() != c.identity.Get() || (c.queue && c.queue.Get() != queue)) {
    InvalidateDevice();
    return false;
  }
  return state == WarmupState::kReady;
}

// Measured after all per-frame objects are gone. Only dispatch and first
// successful submission are logged by default.
struct PresentTimer {
  double begin = ClockMs(), dispatch = 0;
  uint64_t epoch = 0;
  const char* event = nullptr;
  ~PresentTimer() {
    if (event) {
      const double elapsed = ClockMs() - begin;
      log::Defer([elapsed, cost = dispatch, id = epoch, what = event, tid = GetCurrentThreadId()] {
        if (cost > 0)
          log::Printf(log::Level::kInfo, "FrameWarp: %s epoch=%llu tid=%lu dispatch_cpu_ms=%.3f on_present_ms=%.3f",
                      what, id, tid, cost, elapsed);
        else
          log::Printf(log::Level::kInfo, "FrameWarp: %s epoch=%llu tid=%lu on_present_ms=%.3f", what, id, tid, elapsed);
      });
      t_time_forward = true;
    }
  }
};
}  // namespace

void OnPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, HWND hwnd) {
  CallbackLease lease;
  if (!lease || t_background) return;
  if (g_faulted.load(std::memory_order_acquire) || !IsEnabled() || queue == nullptr || swapchain == nullptr) return;
  CoreState* state = g_state.load(std::memory_order_acquire);
  if (state == nullptr) return;
  if (t_dxgi_depth || !g_control) return;
  PresentTimer timer;
  DxgiScope scope;
  auto& control = *g_control;
  bool dispatched = false;
  const bool ready = BindDevice(control, queue, dispatched);
  if (dispatched) {
    timer.dispatch = ClockMs() - timer.begin;
    timer.event = "dispatch";
    timer.epoch = control.epoch;
  }
  const uint64_t gen = g_generation.load(std::memory_order_acquire);
  const uint64_t poll = GetTickCount64();
  uint64_t last = g_last_hook_poll.load(std::memory_order_relaxed);
  if (poll - last >= 250 && g_last_hook_poll.compare_exchange_strong(last, poll) &&
      !control.scan.exchange(true)) SetEvent(control.service_event);

  auto& c = g_counters;
  c.presents.fetch_add(1, std::memory_order_relaxed);
  const HWND window = ResolveSwapChainHwnd(swapchain, hwnd);
  if (window != nullptr) input::SetWindow(window);

  // Match generated vs real frame (real_due protects the real frame after the last generated frame of a batch,
  // even when the last generated frame's ClipToPrevClip did not match, so B1 of the next batch never steals it).
  Generated generated{};
  {
    std::unique_lock guard(g_generated_lock, std::try_to_lock);
    if (!guard) {
      g_invalid_batch.store(true, std::memory_order_release);
      return;
    }
    ClearInvalidBatch();
    const uint64_t now = GetTickCount64();
    while (!g_generated.empty() && now - g_generated.front().tick > 100) g_generated.pop_front();
    const bool real_due = g_real_tick != 0 && now - g_real_tick < 100;
    if (!real_due && !g_generated.empty()) {
      generated = g_generated.front();
      g_generated.pop_front();
    }
    if (generated.count != 0 && generated.index == generated.count) {
      g_real_frame = generated.matched ? generated.frame : 0;
      g_real_matched = generated.matched;
      g_real_tick = now;
    } else if (generated.count == 0 && real_due) {
      generated.frame = g_real_frame;
      generated.matched = g_real_matched;
      g_real_frame = 0;
      g_real_matched = false;
      g_real_tick = 0;
    } else if (g_real_tick != 0 && now - g_real_tick >= 100) {
      g_real_frame = 0;
      g_real_matched = false;
      g_real_tick = 0;
    }
  }
  if (generated.count != 0) c.generated.fetch_add(1, std::memory_order_relaxed);

  if (!ready || t_retire || g_callbacks.Closed() || g_faulted.load() ||
      g_slot.Read() != WarmupState::kReady) return;
  auto& host = *control.host;
  LogNow(host);
  if (host.unavailable()) return;

  // Foreground focus check
  const HWND front = GetForegroundWindow();
  if (front == nullptr || window == nullptr || GetAncestor(front, GA_ROOT) != GetAncestor(window, GA_ROOT)) {
    c.no_focus.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  Record record;
  record.present_us = input::NowUs();
  record.count = generated.count;
  record.index = generated.index;

  // Pause guard (triggered when >= 6 of last 32 warpable frames failed)
  if (GetTickCount64() < g_pause_until) {
    c.paused.fetch_add(1, std::memory_order_relaxed);
    record.outcome = Outcome::kPaused;
    return;
  }

  // Timing history is owned by serialized DXGI callbacks.
  const uint64_t now_us = record.present_us;
  if (g_last_present_us != 0) {
    const double gap = double(now_us - g_last_present_us);
    if (gap < 50000) g_interval_us = g_interval_us == 0 ? gap : g_interval_us * 0.98 + gap * 0.02;
    if (gap < 1000) c.burst.fetch_add(1, std::memory_order_relaxed);
  }
  g_last_present_us = now_us;
  uint64_t sample_us = now_us;
  if (generated.matched) {
    if (generated.frame != g_batch_frame || g_batch_start_us == 0) {
      const bool next = g_batch_start_us != 0 && generated.frame == g_batch_frame + 1;
      if (next) {
        const double real = double(now_us - g_batch_came_us);
        if (real < 100000)
          g_real_interval_us = g_real_interval_us == 0 ? real : g_real_interval_us * 0.9 + real * 0.1;
      }
      const double foretold = double(g_batch_start_us) + g_real_interval_us;
      const double off = double(now_us) - foretold;
      g_batch_start_us = next && g_real_interval_us > 0 && std::fabs(off) < g_real_interval_us / 2
                             ? static_cast<uint64_t>(foretold + off / 6)
                             : now_us;
      g_batch_came_us = now_us;
      g_batch_frame = generated.frame;
    }
    if (generated.count != 0) g_batch_count = generated.count;
    const uint32_t n = g_batch_count + 1;
    const uint32_t k = generated.count != 0 ? (std::min)(generated.index, g_batch_count) : n;
    const double step = (std::min)(g_real_interval_us / double(n), 20000.0);
    const double at = double(g_batch_start_us) - double(n - k) * step;
    if (at > 0 && at < double(now_us)) sample_us = static_cast<uint64_t>(at);
  }
  g_lead_sum_us += now_us - sample_us;
  g_lead_count += 1;
  record.sample_us = sample_us;

  // Acquire current backbuffer strictly scoped to this OnPresent call (never held across frames)
  Microsoft::WRL::ComPtr<IDXGISwapChain3> sc3;
  Microsoft::WRL::ComPtr<ID3D12Resource> backbuffer;
  if (SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&sc3)))) {
    const UINT bb_idx = sc3->GetCurrentBackBufferIndex();
    sc3->GetBuffer(bb_idx, IID_PPV_ARGS(&backbuffer));
  }
  sc3.Reset();
  if (!backbuffer) {
    c.refused.fetch_add(1, std::memory_order_relaxed);
    record.outcome = Outcome::kFailed;
    record.why = "no backbuffer";
    return;
  }

  // Strong ComPtr keep-alive for every source resource passed to runtime::Inputs after releasing g_lock.
  struct InputRefs {
    Microsoft::WRL::ComPtr<ID3D12Resource> depth;
    Microsoft::WRL::ComPtr<ID3D12Resource> depth_before;
    Microsoft::WRL::ComPtr<ID3D12Resource> hudless;
    Microsoft::WRL::ComPtr<ID3D12Resource> ui;
    Microsoft::WRL::ComPtr<ID3D12Resource> scene;
    Microsoft::WRL::ComPtr<ID3D12Resource> last_scene;
    Microsoft::WRL::ComPtr<ID3D12Resource> last_ui;
    Microsoft::WRL::ComPtr<ID3D12Resource> mvec;
    Microsoft::WRL::ComPtr<ID3D12Resource> colour_now;
    Microsoft::WRL::ComPtr<ID3D12Resource> colour_was;
    Microsoft::WRL::ComPtr<ID3D12Resource> bg_scene;
    Microsoft::WRL::ComPtr<ID3D12Resource> newer;
    Microsoft::WRL::ComPtr<ID3D12Resource> older;
    Microsoft::WRL::ComPtr<ID3D12Resource> newer_depth;
    Microsoft::WRL::ComPtr<ID3D12Resource> older_depth;
  } refs;
  runtime::Inputs in;
  in.frame_generation = &g_generation;
  in.generation = gen;
  {
    std::lock_guard guard(g_lock);
    if (gen != g_generation.load(std::memory_order_acquire)) return;
    if (!g_up.Known() || !g_check.Agrees()) {
      c.learning.fetch_add(1, std::memory_order_relaxed);
      record.outcome = Outcome::kNone;
      record.why = "the camera not yet understood";
      return;
    }
    const uint64_t now = GetTickCount64();
    const bool marked = now - g_present_tick.load(std::memory_order_acquire) < 500;
    const uint32_t id = generated.matched ? generated.frame
                        : marked          ? g_present_frame.load(std::memory_order_relaxed)
                                          : g_latest;
    record.id = id;
    if (generated.matched) c.by_camera.fetch_add(1, std::memory_order_relaxed);
    if (generated.matched && marked && g_present_frame.load(std::memory_order_relaxed) != id)
      c.marker_other.fetch_add(1, std::memory_order_relaxed);

    const int lag = g_lag == 1 ? 1 : 0;
    const auto holder = [&](uint32_t k) -> const Frame* {
      const Frame* h = Find(lag == 1 ? k - 1 : k, gen);
      return h != nullptr && h->us != 0 ? h : nullptr;
    };
    const Frame* f = Find(id, gen);
    const Frame* before = generated.count != 0 ? Find(id - 1, gen) : nullptr;
    if (f == nullptr || f->reset || holder(id) == nullptr || now - g_latest_tick > 500 ||
        (generated.count != 0 && (before == nullptr || holder(id - 1) == nullptr))) {
      c.no_frame.fetch_add(1, std::memory_order_relaxed);
      // Menus, cutscenes, and scene transitions omit 3D camera constants; do not penalize the 32-frame fault window.
      record.outcome = Outcome::kNone;
      record.why = "no camera for it";
      return;
    }

    math::Axes drawn = f->camera;
    const bool placed = g_positions.Agrees();
    const auto place = [placed](const Frame* x) { return placed ? x->pos : math::Vec3{}; };
    math::Vec3 drawn_pos = place(f);
    double drawn_us = double(holder(id)->us);
    const double t = generated.count != 0 ? double(generated.index) / double(generated.count + 1) : 1.0;
    if (generated.count != 0) {
      drawn = math::Partway(before->camera, f->camera, t);
      drawn_pos = math::Between(place(before), place(f), t);
      const double was_us = double(holder(id - 1)->us);
      drawn_us = was_us + (drawn_us - was_us) * t;
    }
    record.drawn_us = drawn_us;

    if (g_latest != g_speed_frame) {
      const Frame *a = Find(g_latest - 1, gen), *b = Find(g_latest, gen), *ha = holder(g_latest - 1),
                  *hb = holder(g_latest);
      if (a != nullptr && b != nullptr && ha != nullptr && hb != nullptr && hb->us > ha->us && !b->reset) {
        const double turn = (std::max)(math::AngleBetween(a->camera.fwd, b->camera.fwd),
                                       math::AngleBetween(a->camera.right, b->camera.right));
        const double speed = turn / double(hb->us - ha->us);
        g_speed = g_speed == 0 ? speed : g_speed * 0.6 + speed * 0.4;
      }
      g_speed_frame = g_latest;
    }

    const double most = std::clamp(g_config.max_degrees, 1, 30) * math::kPi / 180;
    double lead_us = double(std::clamp(g_config.max_lead_ms, 0, 200)) * 1000;
    if (lead_us == 0) lead_us = 1e9;
    const double near_plane = math::NearPlane(f->proj.data(), math::ForwardSign(f->proj.data()));
    const bool third = placed && near_plane > 0 && g_third_on;
    if (third) {
      lead_us = (std::min)(lead_us, double(g_third_lead_us.load(std::memory_order_relaxed)));
      g_third_count += 1;
    }
    if (g_speed > 0 && lead_us > 0.8 * most / g_speed) {
      lead_us = 0.8 * most / g_speed;
      g_lead_held += 1;
    }
    const double target_us = (std::min)(double(sample_us), drawn_us + lead_us);
    record.target_us = target_us;
    if (target_us <= drawn_us) {
      c.still.fetch_add(1, std::memory_order_relaxed);
      g_last_warped = false;
      record.outcome = Outcome::kStill;
      return;
    }

    const bool mouse_only = generated.count != 0 && g_generated_mouse.load(std::memory_order_relaxed);
    uint32_t k = generated.count != 0 ? id - 1 : id;
    math::Axes target = mouse_only ? drawn : generated.count != 0 ? before->camera : f->camera;
    math::Vec3 target_pos = mouse_only ? drawn_pos : generated.count != 0 ? place(before) : place(f);
    bool from_game = false, cut = false;
    double game_us = drawn_us;
    for (int guard_steps = 0; !mouse_only && guard_steps < 16; ++guard_steps) {
      const Frame* next = Find(k + 1, gen);
      const Frame* hn = next != nullptr ? holder(k + 1) : nullptr;
      const Frame* now_frame = Find(k, gen);
      if (next == nullptr || hn == nullptr || now_frame == nullptr) break;
      if (next->reset || (std::max)(math::AngleBetween(now_frame->camera.fwd, next->camera.fwd),
                                    math::AngleBetween(now_frame->camera.right, next->camera.right)) >
                             30 * math::kPi / 180) {
        cut = true;
        break;
      }
      const double at_k = double(holder(k)->us), at_next = double(hn->us);
      if (at_next >= target_us) {
        if (at_next > at_k && target_us > at_k) {
          target = math::Partway(now_frame->camera, next->camera, (target_us - at_k) / (at_next - at_k));
          target_pos = math::Between(place(now_frame), place(next), (target_us - at_k) / (at_next - at_k));
          from_game = true;
          game_us = target_us;
        } else {
          target = now_frame->camera;
          target_pos = place(now_frame);
          game_us = at_k;
        }
        break;
      }
      k += 1;
      target = next->camera;
      target_pos = place(next);
      game_us = at_next;
      from_game = true;
    }

    double residual = 0;
    if (!from_game || game_us < target_us) {
      const Frame* hk = holder(k);
      int64_t ax = 0, ay = 0;
      bool counted = hk != nullptr && hk->counted;
      double from_x = counted ? double(hk->x) : 0, from_y = counted ? double(hk->y) : 0;
      if (mouse_only) {
        const Frame *ha = holder(id - 1), *hb = holder(id);
        counted = ha != nullptr && hb != nullptr && ha->counted && hb->counted;
        if (counted) {
          from_x = double(ha->x) + double(hb->x - ha->x) * t;
          from_y = double(ha->y) + double(hb->y - ha->y) * t;
        }
      }
      if (!cut && counted && g_lag >= 0 && g_mouse[g_lag][0].Trusted() &&
          input::CurrentMode() == input::Mode::kTaken &&
          input::SumsAt(input::ArrivedBy(uint64_t(target_us), 0), ax, ay)) {
        double heading = (double(ax) - from_x) * g_mouse[g_lag][0].Usable();
        double pitch = (double(ay) - from_y) * g_mouse[g_lag][1].Usable();
        const double was = math::OrientationOf(target, g_up.Up()).pitch, limit = 89 * math::kPi / 180;
        pitch = std::clamp(was + pitch, -limit, limit) - was;
        if (third) {
          const double turn = std::hypot(heading, pitch), cap = kThirdMouseDegrees * math::kPi / 180;
          if (turn > cap) {
            heading *= cap / turn;
            pitch *= cap / turn;
          }
        }
        const math::Vec3 pivot = math::Add(target_pos, math::Mul(target.fwd, g_orbit));
        target = math::Turned(target, g_up.Up(), heading, pitch);
        if (placed) target_pos = math::Sub(pivot, math::Mul(target.fwd, g_orbit));
        residual = target_us - (mouse_only ? drawn_us : (std::max)(game_us, double(hk->us)));
      }
    }
    if (cut && !from_game) {
      target = drawn;
      target_pos = drawn_pos;
    }
    record.game_ms = (game_us - drawn_us) / 1000.0;
    record.mouse_ms = residual / 1000.0;
    if (from_game) c.from_game.fetch_add(1, std::memory_order_relaxed);

    double size = (std::max)(math::AngleBetween(drawn.fwd, target.fwd), math::AngleBetween(drawn.right, target.right));
    if (size > most) {
      target = math::Partway(drawn, target, most / size);
      target_pos = math::Between(drawn_pos, target_pos, most / size);
      record.shown_us = drawn_us + (target_us - drawn_us) * most / size;
      size = most;
      g_degrees_held += 1;
    }
    const double moved = math::Length(math::Sub(target_pos, drawn_pos));
    if (size < 0.005 * math::kPi / 180 && (!placed || near_plane <= 0 || moved < near_plane / 50)) {
      c.still.fetch_add(1, std::memory_order_relaxed);
      g_last_warped = false;
      record.outcome = Outcome::kStill;
      return;
    }
    {
      const double deg = 180 / math::kPi;
      const math::Orientation od = math::OrientationOf(drawn, g_up.Up()), ot = math::OrientationOf(target, g_up.Up());
      const double heading = math::Wrapped(ot.heading - od.heading), pitch = ot.pitch - od.pitch;
      record.heading_deg = heading * deg;
      record.pitch_deg = pitch * deg;
      g_warp_sum_deg += size * deg;
      if (g_last_warped) g_jump_sum_deg += std::hypot(heading - g_last_heading, pitch - g_last_pitch) * deg;
      g_ahead_sum_ms += (target_us - drawn_us) / 1000.0;
      g_age_sum_ms += (double(now_us) - drawn_us) / 1000.0;
      g_warp_count += 1;
      g_last_heading = heading;
      g_last_pitch = pitch;
      g_last_warped = true;
    }

    const int sign = math::ForwardSign(f->proj.data());
    const math::Vec3 to_target = math::Sub(target_pos, drawn_pos);
    const double target_at[3] = {to_target.x, to_target.y, to_target.z};
    in.drawn_view = math::WorldToView(drawn, sign);
    in.target_view = math::WorldToView(target, sign, placed ? target_at : nullptr);
    in.drawn_proj = in.target_proj = f->proj;

    if (generated.count != 0)
      if (const Copy* next = CopyFor(state, kHudless, id, false, gen); next != nullptr && next->resource) {
        refs.newer = next->resource;
        in.newer = refs.newer.Get();
        const math::Vec3 to_newer = math::Sub(place(f), drawn_pos);
        const double newer_at[3] = {to_newer.x, to_newer.y, to_newer.z};
        in.newer_view = math::WorldToView(f->camera, sign, placed ? newer_at : nullptr);
        in.newer_proj = f->proj;
      }
    const Frame* was_frame = Find(id - 1, gen);
    if (was_frame != nullptr && !f->reset && !was_frame->reset)
      if (const Copy* last = CopyFor(state, kHudless, id - 1, false, gen); last != nullptr && last->resource) {
        refs.older = last->resource;
        in.older = refs.older.Get();
        const math::Vec3 to_older = math::Sub(place(was_frame), drawn_pos);
        const double older_at[3] = {to_older.x, to_older.y, to_older.z};
        in.older_view = math::WorldToView(was_frame->camera, sign, placed ? older_at : nullptr);
        in.older_proj = was_frame->proj;
      }
    in.fill_holes = g_holes.load(std::memory_order_relaxed);
    in.depth_inverted = f->inverted;
    const Copy* depth = DepthCopyFor(state, id, gen, f->reset);
    if (depth == nullptr) {
      c.no_depth.fetch_add(1, std::memory_order_relaxed);
      record.outcome = Outcome::kFailed;
      record.why = "no depth";
      return;
    }
    refs.depth = depth->resource;
    in.depth = refs.depth.Get();
    in.depth_w = depth->w;
    in.depth_h = depth->h;
    if (was_frame != nullptr && !f->reset && !was_frame->reset) {
      if (const Copy* was = CopyFor(state, kDepth, id - 1, false, gen);
          was != nullptr && was->w == depth->w && was->h == depth->h) {
        if (generated.count != 0) {
          refs.depth_before = was->resource;
          in.depth_before = refs.depth_before.Get();
        }
        refs.older_depth = was->resource;
        in.older_depth = refs.older_depth.Get();
      }
    }
    if (in.newer != nullptr) {
      refs.newer_depth = refs.depth;
      in.newer_depth = refs.newer_depth.Get();
    }

    in.backbuffer = backbuffer.Get();
    in.hold_near_m = g_hold_near_m.load(std::memory_order_relaxed);
    const bool third_now = g_third_on && g_positions.Agrees() && g_orbit > 0;
    if (third_now && g_config.third_person_hold)
      in.hold_near_m = (std::max)(in.hold_near_m, float(g_orbit * kThirdHoldReach));

    const Frame* of = Find(depth->frame, gen);
    if (of != nullptr && !of->reset) in.clip_to_prev = of->clip_to_prev;
    if (g_config.hold_moving && in.hold_near_m > 0 && of != nullptr && !of->reset) {
      const Copy* motion = CopyFor(state, kMvec, depth->frame, false, gen);
      g_mv_no_copy += motion == nullptr ? 1 : 0;
      g_mv_no_scale += motion != nullptr && (of->mvec_scale[0] == 0 || of->mvec_scale[1] == 0) ? 1 : 0;
      if (third_now && motion != nullptr && of->mvec_scale[0] != 0 && of->mvec_scale[1] != 0) {
        refs.mvec = motion->resource;
        in.mvec = refs.mvec.Get();
        in.mvec_w = motion->w;
        in.mvec_h = motion->h;
        in.mvec_scale[0] = of->mvec_scale[0];
        in.mvec_scale[1] = of->mvec_scale[1];
        in.camera_motion_included = of->camera_motion_included;
        g_moving_count += 1;
      }
      const Copy *now_colour = CopyFor(state, kHudless, depth->frame, false, gen),
                 *was_colour = CopyFor(state, kHudless, depth->frame - 1, false, gen);
      if (now_colour != nullptr && was_colour != nullptr) {
        refs.colour_now = now_colour->resource;
        refs.colour_was = was_colour->resource;
        in.colour_now = refs.colour_now.Get();
        in.colour_was = refs.colour_was.Get();
      }
      in.hold_reach = third_now ? (std::max)(float(g_orbit * 2), in.hold_near_m * 2) : in.hold_near_m * 2;
      const double dt = g_memory_us != 0 ? (std::min)(0.1, double(now_us - g_memory_us) / 1e6) : 0.0;
      g_memory_us = now_us;
      in.memory_decay = third_now ? float(std::exp2(-dt / kMemoryHalfS)) : 0.0f;
    } else if (g_config.hold_moving && in.hold_near_m > 0) {
      g_mv_no_frame += 1;
    }

    if (g_background.load(std::memory_order_relaxed) && depth->frame == id && of != nullptr && !of->reset &&
        (generated.count == 0 || in.newer != nullptr))
      if (const Copy* scene = CopyFor(state, kHudless, depth->frame, false, gen); scene != nullptr) {
        refs.bg_scene = scene->resource;
        in.bg_scene = refs.bg_scene.Get();
        in.bg_frame = depth->frame;
        in.bg_is_newer = generated.count != 0;
      }
    in.hold_grow_px = static_cast<uint32_t>(std::clamp(g_config.hold_grow_px, 0, 64));
    in.viewmodel_layer = g_viewmodel.load(std::memory_order_relaxed);
    in.debug = g_config.debug;

    if (g_keep_hud.load(std::memory_order_relaxed) && in.backbuffer != nullptr) {
      const D3D12_RESOURCE_DESC bd = in.backbuffer->GetDesc();
      const auto fits = [&](const Copy* x) { return x != nullptr && x->w == bd.Width && x->h == bd.Height; };
      in.hud_required = fits(CopyFor(state, kHudless, id, true, gen));
      if (generated.count == 0) {
        const Copy *hudless = CopyFor(state, kHudless, id, false, gen), *hud = CopyFor(state, kUi, id, false, gen);
        if (fits(hudless) && fits(hud)) {
          refs.hudless = hudless->resource;
          refs.ui = hud->resource;
          in.hudless = refs.hudless.Get();
          in.ui = refs.ui.Get();
          c.hud.fetch_add(1, std::memory_order_relaxed);
        } else if (fits(hudless)) {
          refs.scene = hudless->resource;
          in.scene = refs.scene.Get();
        } else {
          const Copy* last = CopyFor(state, kHudless, id, true, gen);
          if (fits(last)) {
            refs.last_scene = last->resource;
            in.last_scene = refs.last_scene.Get();
          }
        }
      } else {
        in.last_hud = true;
        const Copy* last = CopyFor(state, kHudless, id, true, gen);
        if (last != nullptr && last->w == bd.Width && last->h == bd.Height) {
          refs.last_scene = last->resource;
          in.last_scene = refs.last_scene.Get();
        }
        if (const Copy* layer = CopyFor(state, kUi, id, true, gen); fits(layer)) {
          refs.last_ui = layer->resource;
          in.last_ui = refs.last_ui.Get();
        }
      }
    }
  }

  if (t_retire || g_callbacks.Closed() || g_faulted.load(std::memory_order_acquire) ||
      gen != g_generation.load(std::memory_order_acquire) || g_slot.Read() != WarmupState::kReady) return;
  if (!control.queue) control.queue = queue;
  const auto warped = GuardedWarp(&host, queue, in);
  backbuffer.Reset();

  record.outcome = Classify(warped);
  if (warped == WarpOutcome::Submitted) {
    c.warped.fetch_add(1, std::memory_order_relaxed);
    if (host.warps() == 1) {
      timer.event = "first_submit";
      timer.epoch = control.epoch;
    }
  } else if (warped == WarpOutcome::WaitingForHud) {
    record.why = "waiting for first HUD";
  } else {
    c.refused.fetch_add(1, std::memory_order_relaxed);
    record.why = warped == WarpOutcome::Fault ? "runtime fault" : "runtime refused";
    if (warped == WarpOutcome::Fault) {
      TripFault("runtime fault");
      t_retire = true;
    } else if (host.unavailable()) {
      input::RequestStop();
    }
  }
}

void OnDestroySwapchain(IDXGISwapChain*, bool resize) {
  CallbackLease lease;
  if (!lease || t_background || !g_control) return;
  DxgiScope scope;
  if (!resize || t_dxgi_depth > 1) {
    InvalidateDevice();
    return;
  }
  ResetFrameHistory();
  if (g_faulted.load() || g_slot.Read() != WarmupState::kReady) return;
  auto& control = *g_control;
  if (!control.queue) return;  // No Warp attempted since the last resize.
  if (!GuardedRelease(control, false)) {
    TripFault("resize GPU wait failed");
    t_retire = true;
    return;
  }
  // ResizeBuffers1 may supply a new DIRECT queue. The previous one is idle.
  control.queue.Reset();
}

}  // namespace fw

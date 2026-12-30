// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <string>

namespace fw {

inline constexpr int kDefaultThirdPersonLeadMs = 9;

struct FrameWarpConfig {
  // 16 keys 1:1 matching MFGAdaUnlock [FrameWarp]
  bool enabled = true;
  int max_degrees = 10;           // 1..30
  int max_lead_ms = 20;           // 0..200 (0 = unlimited)
  bool keep_hud = true;           // 0/1
  bool auto_hud_mask = false;     // 0/1 (default 0: skip full-frame HUD diff in games without separate UI layer)
  int hold_near_cm = 75;          // 0..500 (60 if ViewModel=1 and HoldNearCm==0)
  int hold_grow_px = 2;           // 0..64
  bool third_person_hold = true;  // 0/1
  bool hold_moving = true;        // 0/1
  int third_person_lead_ms = kDefaultThirdPersonLeadMs; // 0..200
  bool holes = true;              // 0/1
  bool generated_mouse_only = true; // 0/1
  bool view_model = false;        // 0/1
  bool background = false;        // 0/1
  bool debug = false;             // 0/1
  bool trace_csv = false;         // 0/1
  std::wstring runtime_path;      // optional explicit path or folder for nvngx_latewarp.dll

  // [Logging]
  int log_level = 3;              // 0=Off, 1=Error, 2=Warn, 3=Info, 4=Debug
  std::wstring log_file = L"FrameWarp.log";
  int summary_interval_ms = 10000; // 1000..600000

  // Resolved path of the loaded INI (for diagnostics)
  std::filesystem::path source_ini;
};

FrameWarpConfig LoadConfig(const std::filesystem::path& base_dir);

}  // namespace fw

// SPDX-License-Identifier: MIT
#include "fw_config.hpp"

#include <windows.h>
#include <algorithm>

namespace fw {

namespace {

int ClampInt(int v, int lo, int hi) {
  return std::clamp(v, lo, hi);
}

int ReadInt(const std::wstring& ini, const wchar_t* section, const wchar_t* key, int fallback) {
  return static_cast<int>(GetPrivateProfileIntW(section, key, fallback, ini.c_str()));
}

std::wstring ReadString(const std::wstring& ini, const wchar_t* section, const wchar_t* key,
                        const wchar_t* fallback) {
  wchar_t buf[MAX_PATH * 4]{};
  GetPrivateProfileStringW(section, key, fallback, buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
  std::wstring s(buf);
  // Trim leading/trailing whitespace
  const auto first = s.find_first_not_of(L" \t\r\n");
  if (first == std::wstring::npos) return {};
  const auto last = s.find_last_not_of(L" \t\r\n");
  return s.substr(first, last - first + 1);
}

}  // namespace

FrameWarpConfig LoadConfig(const std::filesystem::path& base_dir) {
  FrameWarpConfig cfg;
  std::error_code ec;

  std::filesystem::path ini_path = base_dir / L"FrameWarp.ini";
  if (!std::filesystem::is_regular_file(ini_path, ec)) {
    return cfg;  // defaults (enabled=true)
  }

  cfg.source_ini = ini_path;
  const std::wstring ini = ini_path.wstring();

  constexpr const wchar_t* kFw = L"FrameWarp";
  cfg.enabled = ReadInt(ini, kFw, L"Enabled", 1) != 0;
  cfg.max_degrees = ClampInt(ReadInt(ini, kFw, L"MaxDegrees", 10), 1, 30);
  cfg.max_lead_ms = ClampInt(ReadInt(ini, kFw, L"MaxLeadMs", 20), 0, 200);
  cfg.keep_hud = ReadInt(ini, kFw, L"KeepHud", 1) != 0;
  cfg.auto_hud_mask = ReadInt(ini, kFw, L"AutoHudMask", 0) != 0;
  cfg.view_model = ReadInt(ini, kFw, L"ViewModel", 0) != 0;

  const int default_near = cfg.view_model ? 60 : 75;
  cfg.hold_near_cm = ClampInt(ReadInt(ini, kFw, L"HoldNearCm", default_near), 0, 500);
  cfg.hold_grow_px = ClampInt(ReadInt(ini, kFw, L"HoldGrowPx", 2), 0, 64);
  cfg.third_person_hold = ReadInt(ini, kFw, L"ThirdPersonHold", 1) != 0;
  cfg.hold_moving = ReadInt(ini, kFw, L"HoldMoving", 1) != 0;
  cfg.third_person_lead_ms = ClampInt(ReadInt(ini, kFw, L"ThirdPersonLeadMs", cfg.third_person_lead_ms), 0, 200);
  cfg.holes = ReadInt(ini, kFw, L"Holes", 1) != 0;
  cfg.generated_mouse_only = ReadInt(ini, kFw, L"GeneratedMouseOnly", 1) != 0;
  cfg.background = ReadInt(ini, kFw, L"Background", 0) != 0;
  cfg.debug = ReadInt(ini, kFw, L"Debug", 0) != 0;
  cfg.trace_csv = ReadInt(ini, kFw, L"TraceCsv", 0) != 0;
  cfg.runtime_path = ReadString(ini, kFw, L"RuntimePath", L"");

  constexpr const wchar_t* kLog = L"Logging";
  cfg.log_level = ClampInt(ReadInt(ini, kLog, L"Level", 3), 0, 4);
  cfg.log_file = ReadString(ini, kLog, L"File", L"FrameWarp.log");
  cfg.summary_interval_ms = ClampInt(ReadInt(ini, kLog, L"SummaryIntervalMs", 10000), 1000, 600000);

  return cfg;
}

}  // namespace fw

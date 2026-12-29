// SPDX-License-Identifier: MIT
#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "fw_config.hpp"
#include "frame_warp_math.hpp"

int main() {
  // 1. Test INI config parsing and clamping
  const auto temp_dir = std::filesystem::temp_directory_path() / L"fw_unit_test_ini";
  std::filesystem::create_directories(temp_dir);
  {
    std::ofstream out(temp_dir / L"FrameWarp.ini");
    out << "[FrameWarp]\n"
        << "Enabled=1\n"
        << "MaxDegrees=99\n"
        << "MaxLeadMs=20\n"
        << "KeepHud=1\n"
        << "HoldNearCm=75\n"
        << "HoldGrowPx=2\n"
        << "ThirdPersonHold=1\n"
        << "HoldMoving=1\n"
        << "ThirdPersonLeadMs=8\n"
        << "Holes=1\n"
        << "GeneratedMouseOnly=1\n"
        << "ViewModel=0\n"
        << "Background=0\n"
        << "Debug=0\n"
        << "TraceCsv=0\n"
        << "RuntimePath=C:\\test\\nvngx_latewarp.dll\n"
        << "[Logging]\n"
        << "Level=2\n"
        << "SummaryIntervalMs=5000\n";
  }
  const auto cfg = fw::LoadConfig(temp_dir);
  assert(cfg.enabled == true);
  assert(cfg.max_degrees == 30);  // clamped from 99
  assert(cfg.max_lead_ms == 20);
  assert(cfg.third_person_lead_ms == 8);
  assert(cfg.hold_near_cm == 75);
  assert(cfg.hold_grow_px == 2);
  assert(cfg.keep_hud == true);
  assert(cfg.third_person_hold == true);
  assert(cfg.hold_moving == true);
  assert(cfg.holes == true);
  assert(cfg.generated_mouse_only == true);
  assert(cfg.view_model == false);
  assert(cfg.background == false);
  assert(cfg.runtime_path == L"C:\\test\\nvngx_latewarp.dll");
  assert(cfg.log_level == 2);
  assert(cfg.summary_interval_ms == 5000);
  std::filesystem::remove_all(temp_dir);

  // 2. Test FrameWarp math sanity (identity axes, turned angle)
  using namespace fw::math;
  const Axes id{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  assert(Sound(id));
  const Vec3 up{0, 1, 0};
  const float yaw = 10.0f * static_cast<float>(kPi) / 180.0f;
  const Axes turned = Turned(id, up, yaw, 0.0f);
  assert(Sound(turned));
  const float angle = static_cast<float>(AngleBetween(id, turned));
  assert(std::fabs(angle - yaw) < 1e-4f);

  std::printf("fw_unit_tests PASSED (INI + FrameWarp math)\n");
  return 0;
}

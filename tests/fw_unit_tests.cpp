// SPDX-License-Identifier: MIT
// CTest runs Release builds too. Keep every assertion (and its expression) live.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <thread>
#include <latch>
#include "fw_lifecycle.hpp"
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "fw_config.hpp"
#include "fw_log.hpp"
#include "frame_warp_math.hpp"

namespace {
void TestOutcomes() {
  using namespace fw;
  using runtime::WarpOutcome;
  uint64_t bits = 0x1f, until = 0;
  for (int i = 0; i < 100; ++i) {
    assert(!TrackOutcome(Outcome::kNone, 100 + i, bits, until));
    assert(bits == 0x1f && !until);
  }
  for (int i = 0; i < 100; ++i) {
    assert(!TrackOutcome(Classify(WarpOutcome::WaitingForHud), 200 + i, bits, until));
    assert(bits == 0x1f && !until);
  }
  assert(!TrackOutcome(Classify(WarpOutcome::Submitted), 300, bits, until));
  assert(bits == 0x3e && !until);
  assert(TrackOutcome(Classify(WarpOutcome::Rejected), 301, bits, until));
  assert(!bits && until == 1301);
  assert(Classify(WarpOutcome::Fault) == Outcome::kFailed);
  until = 0;
  // The oldest failure counts at position 32, and expires at position 33.
  for (int length : {32, 33}) {
    bits = until = 0;
    for (int i = 1; i < length; ++i)
      assert(!TrackOutcome(i <= 5 ? Outcome::kFailed : Outcome::kWarped, i, bits, until));
    assert(TrackOutcome(Outcome::kFailed, 900, bits, until) == (length == 32));
    assert(until == (length == 32 ? 1900u : 0u));
  }
}

void TestSlot() {
  using namespace fw;
  WarmupSlot slot;
  using S = WarmupState;
  assert(slot.Read() == S::kIdle && !slot.Claim());
  slot.state.store(S::kQueued);
  assert(slot.Retire() && !slot.Claim() && !slot.Retire());
  // Arrange cancellation before publication and immediately after both
  // publication outcomes. Never reuse the slot until the old worker exits.
  for (bool success : {false, true}) {
    for (bool cancel_first : {false, true}) {
      slot.cancel.store(false);
      slot.state.store(S::kQueued);
      assert(slot.Claim() && !slot.Claim());
      std::latch publish(1), published(1), leave(1);
      std::thread worker([&] {
        publish.wait();
        assert(slot.Publish(success) == !cancel_first);
        published.count_down();
        leave.wait();
      });
      if (cancel_first) assert(slot.Retire());
      publish.count_down();
      published.wait();
      if (!cancel_first) {
        assert(slot.Read() == (success ? S::kReady : S::kFailed));
        assert(slot.Retire());
      }
      assert(slot.Read() == S::kRetiring && !slot.Claim() && !slot.Retire());
      leave.count_down();
      worker.join();
      assert(slot.Read() == S::kRetiring);
      slot.state.store(S::kIdle);
    }
  }
  for (S terminal : {S::kStopped, S::kFaulted}) {
    slot.state.store(terminal);
    assert(!slot.Retire() && !slot.Publish(true) && !slot.Claim() && slot.Read() == terminal);
  }
}

void TestGate() {
  fw::CallbackGate gate;
  assert(gate.Enter() && gate.Enter());
  std::latch closed(1);
  std::atomic_bool drained{false};
  std::thread stopper([&] {
    gate.Close();
    closed.count_down();
    gate.Drain();
    drained.store(true);
  });
  closed.wait();
  assert(!gate.Enter() && !drained.load());
  gate.Leave();
  assert(!drained.load());
  gate.Leave();
  stopper.join();
  assert(drained.load() && !gate.Enter());
  gate.Close();
  gate.Drain();
}

void TestLogging(const std::filesystem::path& dir) {
  using namespace fw::log;
  const auto path = dir / L"FrameWarp.log";
  for (int threshold = 0; threshold <= 4; ++threshold) {
    Configure(static_cast<Level>(threshold), path);
    for (int level = 0; level <= 4; ++level)
      assert(Enabled(static_cast<Level>(level)) == (level != 0 && level <= threshold));
  }
  Configure(Level::kWarn, path);
  Info("filtered");
  assert(!std::filesystem::exists(path));
  Warn("visible");
  {
    std::ifstream reader(path);
    std::string line;
    assert(std::getline(reader, line) && line.find("visible") != std::string::npos);
    assert(!std::getline(reader, line));
    std::ofstream writer(path, std::ios::app);
    assert(!writer);
  }
  Shutdown();

  const auto before = DroppedCount();
  assert(TryReserve([](void*) {}) != nullptr);
  std::thread producer([] { Defer([] {}); });
  producer.join();
  Commit();
  assert(DroppedCount() == before + 1);
  Drain();

  unsigned executed = 0;
  for (int i = 0; i < 513; ++i) Defer([&executed] { ++executed; });
  assert(DroppedCount() == before + 2 && executed == 0);
  Drain();
  assert(executed == 512);
  Defer([&executed] { ++executed; });
  Drain();
  assert(executed == 513 && DroppedCount() == before + 2);
}
}  // namespace

int main() {
  TestOutcomes();
  TestSlot();
  TestGate();
  // 1. Test INI config parsing and clamping
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto temp_dir = std::filesystem::current_path() / ("fw_unit_test_ini_" + std::to_string(stamp));
  assert(std::filesystem::create_directory(temp_dir));
  const auto defaults = fw::LoadConfig(temp_dir);
  assert(defaults.source_ini.empty() && defaults.enabled);
  assert(defaults.third_person_lead_ms == 9 && !defaults.auto_hud_mask);
  assert(defaults.log_level == 3 && defaults.summary_interval_ms == 10000);
  TestLogging(temp_dir);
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
  assert(cfg.auto_hud_mask == false);  // defaults to 0 when omitted
  assert(cfg.third_person_hold == true);
  assert(cfg.hold_moving == true);
  assert(cfg.holes == true);
  assert(cfg.generated_mouse_only == true);
  assert(cfg.view_model == false);
  assert(cfg.background == false);
  assert(cfg.runtime_path == L"C:\\test\\nvngx_latewarp.dll");
  assert(cfg.log_level == 2);
  assert(cfg.summary_interval_ms == 5000);

  // Verify explicit AutoHudMask=1 parsing
  {
    std::ofstream out(temp_dir / L"FrameWarp.ini", std::ios::binary | std::ios::trunc);
    out << "[FrameWarp]\nAutoHudMask=1\n";
  }
  const auto cfg2 = fw::LoadConfig(temp_dir);
  assert(cfg2.auto_hud_mask && cfg2.third_person_lead_ms == 9);
  assert(cfg2.source_ini == temp_dir / L"FrameWarp.ini");
  {
    std::ofstream out(temp_dir / L"FrameWarp.ini", std::ios::trunc);
    out << "[FrameWarp]\nThirdPersonLeadMs=201\nHoldNearCm=0\nHoldMoving=1\nThirdPersonHold=0\n"
        << "[Logging]\nLevel=8\nSummaryIntervalMs=1\n";
  }
  const auto clamped = fw::LoadConfig(temp_dir);
  assert(clamped.third_person_lead_ms == 200 && !clamped.auto_hud_mask);
  assert(!clamped.third_person_hold && !clamped.view_model && clamped.hold_moving && clamped.hold_near_cm == 0);
  assert(clamped.log_level == 4 && clamped.summary_interval_ms == 1000);
  std::filesystem::remove(temp_dir / L"FrameWarp.ini");
  std::filesystem::remove(temp_dir / L"FrameWarp.log");
  assert(std::filesystem::remove(temp_dir));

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

  std::printf("fw_unit_tests PASSED (INI + logging + FrameWarp math + warmup + leases + HUD outcomes)\n");
  return 0;
}

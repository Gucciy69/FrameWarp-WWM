// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <bit>
#include <cstdint>

namespace fw {

enum class WarmupState { kIdle, kQueued, kRunning, kReady, kFailed, kRetiring, kStopped, kFaulted };

// One DXGI producer, one coordinator. Only the coordinator can recycle a slot,
// after the actual worker handle has signalled and the old Host is gone.
struct WarmupSlot {
  std::atomic<WarmupState> state{WarmupState::kIdle};
  std::atomic_bool cancel{false};

  WarmupState Read() const { return state.load(std::memory_order_acquire); }
  bool Claim() {
    auto expected = WarmupState::kQueued;
    return state.compare_exchange_strong(expected, WarmupState::kRunning, std::memory_order_acq_rel);
  }
  bool Publish(bool success) {
    auto expected = WarmupState::kRunning;
    return !cancel.load(std::memory_order_acquire) &&
           state.compare_exchange_strong(expected, success ? WarmupState::kReady : WarmupState::kFailed,
                                         std::memory_order_release, std::memory_order_relaxed);
  }
  bool Retire() {
    cancel.store(true, std::memory_order_release);
    auto s = Read();
    while (s == WarmupState::kQueued || s == WarmupState::kRunning ||
           s == WarmupState::kReady || s == WarmupState::kFailed) {
      if (state.compare_exchange_weak(s, WarmupState::kRetiring, std::memory_order_acq_rel)) return true;
    }
    return false;
  }
};

// The closed bit and the reference count must share a single linearization point.
class CallbackGate {
  static constexpr uint32_t closed = 1u << 31;
  std::atomic<uint32_t> word_{0};

 public:
  bool Enter() {
    auto n = word_.load(std::memory_order_acquire);
    while (!(n & closed)) {
      if (word_.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel)) return true;
    }
    return false;
  }
  void Leave() {
    if (word_.fetch_sub(1, std::memory_order_acq_rel) == closed + 1) word_.notify_all();
  }
  void Close() { word_.fetch_or(closed, std::memory_order_acq_rel); }
  bool Closed() const { return (word_.load(std::memory_order_acquire) & closed) != 0; }
  void Drain() {
    for (auto n = word_.load(std::memory_order_acquire); n != closed; n = word_.load(std::memory_order_acquire))
      word_.wait(n, std::memory_order_acquire);
  }
};

inline std::atomic_bool g_faulted{false};
inline CallbackGate g_callbacks;
inline thread_local unsigned t_callback_depth = 0;
class CallbackLease {
  bool active_ = g_callbacks.Enter();

 public:
  CallbackLease() { if (active_) ++t_callback_depth; }
  CallbackLease(const CallbackLease&) = delete;
  CallbackLease& operator=(const CallbackLease&) = delete;
  ~CallbackLease() {
    if (active_) {
      --t_callback_depth;
      g_callbacks.Leave();
    }
  }
  explicit operator bool() const { return active_; }
};

namespace runtime {
enum class WarpOutcome { Submitted, WaitingForHud, Rejected, Fault };
}

enum class Outcome { kNone, kWarped, kStill, kFailed, kPaused };
constexpr Outcome Classify(runtime::WarpOutcome result) {
  if (result == runtime::WarpOutcome::WaitingForHud) return Outcome::kNone;
  return result == runtime::WarpOutcome::Submitted ? Outcome::kWarped : Outcome::kFailed;
}

inline bool TrackOutcome(Outcome result, uint64_t now, uint64_t& outcomes, uint64_t& pause_until) {
  if (result != Outcome::kWarped && result != Outcome::kFailed) return false;
  outcomes = uint32_t((outcomes << 1) | (result == Outcome::kFailed ? 1u : 0u));
  if (std::popcount(uint32_t(outcomes)) < 6) return false;
  outcomes = 0;
  pause_until = now + 1000;
  return true;
}

}  // namespace fw

// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <type_traits>
#include <new>
#include <cstddef>
#include <cstdint>
#include <string>

namespace fw::log {

enum class Level : int {
  kOff = 0,
  kError = 1,
  kWarn = 2,
  kInfo = 3,
  kDebug = 4,
};

void Configure(Level level, const std::filesystem::path& file_path);
bool Enabled(Level level) noexcept;
void Shutdown();
void Write(Level level, const char* text);
void Printf(Level level, const char* fmt, ...);

// Bounded diagnostics. Captures must own their values or refer to static strings.
using Job = void(*)(void*);
void* TryReserve(Job job) noexcept;
void Commit() noexcept;
uint64_t DroppedCount() noexcept;  // Cumulative, including producer contention.
void Drain();
template<class F>
void Defer(F fn) noexcept {
  static_assert(std::is_trivially_copyable_v<F> && sizeof(F) <= 1152 && alignof(F) <= alignof(std::max_align_t));
  if (void* slot = TryReserve([](void* data) { (*static_cast<F*>(data))(); })) {
    new (slot) F(fn);
    Commit();
  }
}

inline void Error(const char* text) { Write(Level::kError, text); }
inline void Warn(const char* text) { Write(Level::kWarn, text); }
inline void Info(const char* text) { Write(Level::kInfo, text); }
inline void Debug(const char* text) { Write(Level::kDebug, text); }

}  // namespace fw::log

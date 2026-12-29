// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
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
void Shutdown();
void Write(Level level, const char* text);
void Printf(Level level, const char* fmt, ...);

inline void Error(const char* text) { Write(Level::kError, text); }
inline void Warn(const char* text) { Write(Level::kWarn, text); }
inline void Info(const char* text) { Write(Level::kInfo, text); }
inline void Debug(const char* text) { Write(Level::kDebug, text); }

}  // namespace fw::log

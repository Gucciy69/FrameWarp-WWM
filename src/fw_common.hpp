// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>
#include <atomic>
#include <filesystem>
#include <string>

namespace fw {

// Private threads still forward native calls but never feed the observers.
inline thread_local bool t_background = false, t_time_forward = false;
inline double ClockMs() noexcept {
  LARGE_INTEGER now{}, frequency{};
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&now);
  return double(now.QuadPart) * 1000.0 / double(frequency.QuadPart);
}

inline HMODULE g_self_module = nullptr;
inline std::atomic<bool> g_process_terminating{false};

inline std::filesystem::path GetSelfPath() {
  wchar_t buf[MAX_PATH * 4]{};
  const DWORD n = GetModuleFileNameW(g_self_module, buf, static_cast<DWORD>(std::size(buf)));
  if (n == 0 || n >= std::size(buf)) return {};
  return std::filesystem::path(buf);
}

inline std::filesystem::path GetSelfDirectory() {
  const auto p = GetSelfPath();
  return p.empty() ? std::filesystem::path{} : p.parent_path();
}

inline std::filesystem::path GetExePath() {
  wchar_t buf[MAX_PATH * 4]{};
  const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  if (n == 0 || n >= std::size(buf)) return {};
  return std::filesystem::path(buf);
}

inline std::filesystem::path GetExeDirectory() {
  const auto p = GetExePath();
  return p.empty() ? std::filesystem::path{} : p.parent_path();
}

}  // namespace fw

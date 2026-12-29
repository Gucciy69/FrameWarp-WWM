// SPDX-License-Identifier: MIT
#include "fw_log.hpp"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace fw::log {

namespace {

std::atomic<int> g_level{static_cast<int>(Level::kInfo)};
std::mutex g_mutex;
FILE* g_file = nullptr;
std::filesystem::path g_path;
bool g_open_attempted = false;

const char* LevelTag(Level level) {
  switch (level) {
    case Level::kError: return "ERROR";
    case Level::kWarn:  return "WARN ";
    case Level::kInfo:  return "INFO ";
    case Level::kDebug: return "DEBUG";
    default:            return "LOG  ";
  }
}

void EnsureOpenLocked() {
  if (g_file != nullptr || g_open_attempted || g_path.empty()) return;
  g_open_attempted = true;
  std::error_code ec;
  if (g_path.has_parent_path()) {
    std::filesystem::create_directories(g_path.parent_path(), ec);
  }
  _wfopen_s(&g_file, g_path.c_str(), L"wb");
  if (g_file) {
    setvbuf(g_file, nullptr, _IOFBF, 4096);
  }
}

}  // namespace

void Configure(Level level, const std::filesystem::path& file_path) {
  std::lock_guard lock(g_mutex);
  g_level.store(static_cast<int>(level), std::memory_order_release);
  if (g_file != nullptr) {
    fclose(g_file);
    g_file = nullptr;
  }
  g_path = file_path;
  g_open_attempted = false;
}

void Shutdown() {
  std::unique_lock lock(g_mutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
  if (g_file != nullptr) {
    fflush(g_file);
    fclose(g_file);
    g_file = nullptr;
  }
}

void Write(Level level, const char* text) {
  if (!text) return;
  const int cur = g_level.load(std::memory_order_acquire);
  if (cur <= static_cast<int>(Level::kOff) || static_cast<int>(level) > cur) return;

  SYSTEMTIME st{};
  GetLocalTime(&st);
  const DWORD pid = GetCurrentProcessId();
  const DWORD tid = GetCurrentThreadId();

  char header[96];
  std::snprintf(header, sizeof(header), "%02u:%02u:%02u.%03u [%lu:%lu] | %s | ",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                static_cast<unsigned long>(pid), static_cast<unsigned long>(tid),
                LevelTag(level));

  std::lock_guard lock(g_mutex);
  EnsureOpenLocked();
  if (g_file != nullptr) {
    std::fputs(header, g_file);
    std::fputs(text, g_file);
    std::fputc('\n', g_file);
    std::fflush(g_file);
  }
  std::string dbg = "[FrameWarp] ";
  dbg += text;
  dbg += '\n';
  OutputDebugStringA(dbg.c_str());
}

void Printf(Level level, const char* fmt, ...) {
  if (!fmt) return;
  const int cur = g_level.load(std::memory_order_acquire);
  if (cur <= static_cast<int>(Level::kOff) || static_cast<int>(level) > cur) return;

  char stack_buf[1024];
  va_list ap;
  va_start(ap, fmt);
  const int needed = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
  va_end(ap);
  if (needed < 0) return;
  if (static_cast<size_t>(needed) < sizeof(stack_buf)) {
    Write(level, stack_buf);
    return;
  }
  std::string heap_buf(static_cast<size_t>(needed) + 1, '\0');
  va_start(ap, fmt);
  std::vsnprintf(heap_buf.data(), heap_buf.size(), fmt, ap);
  va_end(ap);
  Write(level, heap_buf.c_str());
}

}  // namespace fw::log

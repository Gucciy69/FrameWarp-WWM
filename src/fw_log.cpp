// SPDX-License-Identifier: MIT
#include "fw_log.hpp"
#include "fw_lifecycle.hpp"
#include "fw_common.hpp"

#include <windows.h>
#include <share.h>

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
  g_file = _wfsopen(g_path.c_str(), L"wb", _SH_DENYWR);
  if (g_file) {
    setvbuf(g_file, nullptr, _IOFBF, 4096);
  }
}

}  // namespace

namespace {
struct Entry {
  Job run;
  alignas(std::max_align_t) unsigned char data[1152];
};
Entry entries[512]{};
SRWLOCK pending = SRWLOCK_INIT;
size_t head = 0, tail = 0;
std::atomic<uint64_t> g_deferred_dropped{0};
}  // namespace

uint64_t DroppedCount() noexcept {
  return g_deferred_dropped.load(std::memory_order_relaxed);
}

void* TryReserve(Job job) noexcept {
  if (TryAcquireSRWLockExclusive(&pending)) {
    if (tail - head < std::size(entries)) {
      Entry& entry = entries[tail % std::size(entries)];
      entry.run = job;
      return entry.data;
    }
    ReleaseSRWLockExclusive(&pending);
  }
  g_deferred_dropped.fetch_add(1, std::memory_order_relaxed);
  return nullptr;
}

void Commit() noexcept {
  ++tail;
  ReleaseSRWLockExclusive(&pending);
}

// Single consumer: maintenance, then cleanup after joining it. Leave the slot
// occupied while calling out so no producer can overwrite the captured object.
void Drain() {
  for (size_t i = 0; i < std::size(entries); ++i) {
    AcquireSRWLockExclusive(&pending);
    Entry* entry = head != tail ? &entries[head % std::size(entries)] : nullptr;
    ReleaseSRWLockExclusive(&pending);
    if (!entry) return;
    try { entry->run(entry->data); } catch (...) {}
    AcquireSRWLockExclusive(&pending);
    ++head;
    ReleaseSRWLockExclusive(&pending);
  }
}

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

bool Enabled(Level level) noexcept {
  return level != Level::kOff && static_cast<int>(level) <= g_level.load(std::memory_order_relaxed);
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

  if (t_callback_depth && !t_background) {
    char copy[1024]{};
    std::snprintf(copy, sizeof(copy), "%s", text);
    Defer([level, copy] { Write(level, copy); });
    return;
  }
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

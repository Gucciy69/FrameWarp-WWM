// SPDX-License-Identifier: MIT
// Thread-safe Detours transaction helper adapted from MFGAdaUnlock-RenoDx (MIT).
#pragma once

#include <windows.h>
#include <tlhelp32.h>
#include <detours.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include "fw_log.hpp"

namespace fw::hook {

using HookItem = std::tuple<const char*, void**, void*>;

inline std::mutex& TransactionLock() {
  static std::mutex lock;
  return lock;
}

struct ProcessHeapGuard {
  HANDLE heap = GetProcessHeap();
  bool locked = heap != nullptr && HeapLock(heap) != FALSE;
  ProcessHeapGuard() = default;
  ~ProcessHeapGuard() {
    if (locked) HeapUnlock(heap);
  }
  ProcessHeapGuard(const ProcessHeapGuard&) = delete;
  ProcessHeapGuard& operator=(const ProcessHeapGuard&) = delete;
};

inline bool Readable(const void* ptr, size_t bytes) {
  if (!ptr || bytes == 0) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
  if (mbi.State != MEM_COMMIT) return false;
  const DWORD p = mbi.Protect & 0xFFu;
  if (p == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
  const auto start = reinterpret_cast<uintptr_t>(ptr);
  const auto region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  return start + bytes <= region_end;
}

inline const uint8_t* FollowJumps(const uint8_t* code) {
  for (int hop = 0; hop < 4; ++hop) {
    if (!Readable(code, 6)) break;
    if (code[0] == 0xE9) {
      int32_t offset = 0;
      std::memcpy(&offset, code + 1, sizeof(offset));
      code += 5 + offset;
    } else if (code[0] == 0xEB) {
      code += 2 + static_cast<int8_t>(code[1]);
    } else if (code[0] == 0xFF && code[1] == 0x25) {
      int32_t offset = 0;
      std::memcpy(&offset, code + 2, sizeof(offset));
      const uint8_t* slot = code + 6 + offset;
      if (!Readable(slot, sizeof(void*))) break;
      std::memcpy(&code, slot, sizeof(code));
    } else {
      break;
    }
  }
  return code;
}

inline bool JumpsIntoSelf(const void* code) {
  const auto* start = static_cast<const uint8_t*>(code);
  const auto* end = FollowJumps(start);
  if (end == start) return false;
  HMODULE self = nullptr, target = nullptr;
  constexpr DWORD kFlags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
  return GetModuleHandleExW(kFlags, reinterpret_cast<LPCWSTR>(&JumpsIntoSelf), &self) &&
         GetModuleHandleExW(kFlags, reinterpret_cast<LPCWSTR>(end), &target) && self == target;
}

namespace internal {

struct ThreadCoverage {
  std::vector<HANDLE> handles;
  DWORD error = ERROR_SUCCESS;
  bool complete = false;
  void Close() {
    for (HANDLE h : handles) CloseHandle(h);
    handles.clear();
  }
};

inline ThreadCoverage OpenOtherThreads() {
  ThreadCoverage result;
  const DWORD pid = GetCurrentProcessId();
  const DWORD self = GetCurrentThreadId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) {
    result.error = GetLastError();
    return result;
  }
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  bool found = Thread32First(snap, &entry) != FALSE;
  if (!found) result.error = GetLastError();
  while (found) {
    if (entry.dwSize < FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(entry.th32OwnerProcessID)) {
      result.error = ERROR_BAD_LENGTH;
      break;
    }
    if (entry.th32OwnerProcessID == pid && entry.th32ThreadID != self) {
      HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                            FALSE, entry.th32ThreadID);
      if (h) {
        result.handles.push_back(h);
      } else if (GetLastError() != ERROR_INVALID_PARAMETER) {
        result.error = GetLastError();
        break;
      }
    }
    entry.dwSize = sizeof(entry);
    found = Thread32Next(snap, &entry) != FALSE;
    if (!found) result.error = GetLastError();
  }
  CloseHandle(snap);
  result.complete = (result.error == ERROR_NO_MORE_FILES);
  return result;
}

struct InstallResult {
  LONG error;
  size_t thread_count;
  const char* stage;
};

// Return only scalars. Logging here could take the logger mutex under the process heap lock.
inline InstallResult AttachAll(const std::vector<std::pair<void**, void*>>& pairs,
                               const std::vector<std::atomic<void*>*>& slots) {
  ProcessHeapGuard heap;
  LONG error = DetourTransactionBegin();
  if (error != NO_ERROR) return {error, 0, "begin"};

  auto threads = OpenOtherThreads();
  const size_t thread_count = threads.handles.size();
  const char* stage = "register threads";
  if (!threads.complete) error = threads.error ? threads.error : ERROR_GEN_FAILURE;
  for (HANDLE h : threads.handles) {
    if (error != NO_ERROR) break;
    error = DetourUpdateThread(h);
  }
  if (error == NO_ERROR) error = DetourUpdateThread(GetCurrentThread());

  if (error == NO_ERROR) {
    stage = "attach";
    for (size_t i = 0; i < pairs.size(); ++i) {
      const auto& [real, replacement] = pairs[i];
      PDETOUR_TRAMPOLINE trampoline = nullptr;
      error = DetourAttachEx(real, replacement, slots.empty() ? nullptr : &trampoline, nullptr, nullptr);
      if (error != NO_ERROR) break;
      if (!slots.empty()) {
        if (!trampoline) {
          error = ERROR_INVALID_ADDRESS;
          break;
        }
        // On x64 rbCode starts at offset zero. Publish before commit resumes other threads.
        slots[i]->store(trampoline, std::memory_order_release);
      }
    }
  }
  if (error == NO_ERROR) {
    stage = "commit";
    error = DetourTransactionCommit();
  } else {
    DetourTransactionAbort();
  }
  if (error != NO_ERROR)
    for (auto* slot : slots) slot->store(nullptr, std::memory_order_release);
  threads.Close();
  return {error, thread_count, stage};
}

}  // namespace internal

inline bool Install(HMODULE module, const std::vector<HookItem>& hooks, const char* module_label,
                    const std::vector<std::atomic<void*>*>& slots = {}) {
  if (!module || hooks.empty() || (!slots.empty() && slots.size() != hooks.size())) return false;

  std::vector<std::pair<void**, void*>> resolved;
  resolved.reserve(hooks.size());
  const auto clear_resolved = [&resolved]() {
    for (auto& [real, unused] : resolved) *real = nullptr;
  };

  for (const auto& [name, real, replacement] : hooks) {
    FARPROC proc = GetProcAddress(module, name);
    if (!proc) {
      clear_resolved();
      fw::log::Printf(fw::log::Level::kError, "hook: %s has no export %s", module_label, name);
      return false;
    }
    if (*real != nullptr) return false;
    if (JumpsIntoSelf(reinterpret_cast<const void*>(proc))) {
      clear_resolved();
      fw::log::Printf(fw::log::Level::kWarn, "hook: %s!%s already jumps into self", module_label, name);
      return false;
    }
    resolved.emplace_back(real, replacement);
  }

  for (const auto& [name, real, replacement] : hooks) {
    *real = reinterpret_cast<void*>(GetProcAddress(module, name));
  }

  internal::InstallResult result{};
  {
    std::lock_guard transaction(TransactionLock());
    result = internal::AttachAll(resolved, slots);
    if (result.error != NO_ERROR) clear_resolved();
  }
  if (result.error != NO_ERROR) {
    fw::log::Printf(fw::log::Level::kError, "hook: %s failed in %s (error %ld, %zu other threads)",
                    result.stage, module_label, result.error, result.thread_count);
    return false;
  }
  fw::log::Printf(fw::log::Level::kInfo, "hook: installed %zu hook(s) in %s (%zu other threads)",
                  resolved.size(), module_label, result.thread_count);
  return true;
}

inline bool InstallOne(void** real, void* replacement) {
  if (!real || !*real || !replacement) return false;
  if (JumpsIntoSelf(*real)) return false;

  std::lock_guard transaction(TransactionLock());
  ProcessHeapGuard heap;
  if (DetourTransactionBegin() != NO_ERROR) return false;

  auto threads = internal::OpenOtherThreads();
  bool ok = threads.complete;
  for (HANDLE h : threads.handles) {
    if (DetourUpdateThread(h) != NO_ERROR) ok = false;
  }
  if (DetourUpdateThread(GetCurrentThread()) != NO_ERROR) ok = false;
  if (ok) ok = (DetourAttach(real, replacement) == NO_ERROR);
  if (ok) {
    ok = (DetourTransactionCommit() == NO_ERROR);
  } else {
    DetourTransactionAbort();
  }
  threads.Close();
  return ok;
}

inline bool InstallBatch(const std::vector<std::pair<void**, void*>>& pairs, const char* label) {
  if (pairs.empty()) return false;
  for (const auto& [real, replacement] : pairs) {
    if (!real || !*real || !replacement) return false;
    if (JumpsIntoSelf(*real)) return false;
  }
  internal::InstallResult result{};
  {
    std::lock_guard transaction(TransactionLock());
    result = internal::AttachAll(pairs, {});
  }
  if (result.error != NO_ERROR) {
    fw::log::Printf(fw::log::Level::kError, "hook: batch %s failed for %s (error %ld, %zu other threads)",
                    result.stage, label, result.error, result.thread_count);
    return false;
  }
  fw::log::Printf(fw::log::Level::kInfo, "hook: batch installed %zu hook(s) for %s (%zu other threads)",
                  pairs.size(), label, result.thread_count);
  return true;
}

inline constexpr int kMaxGenerations = 4;

struct Rehookable {
  const char* name;
  void* entries[kMaxGenerations];
  std::atomic<void*> slots[kMaxGenerations]{};
  std::atomic<int> generations{0};
};
static_assert(std::atomic<void*>::is_always_lock_free);

struct Nesting {
  int& depth;
  const int level;
  explicit Nesting(int& d) : depth(d), level(d++) {}
  ~Nesting() { --depth; }
  Nesting(const Nesting&) = delete;
  Nesting& operator=(const Nesting&) = delete;
};

inline bool StillHooked(HMODULE module, const std::vector<Rehookable*>& set) {
  if (!module || set.empty()) return false;
  for (const Rehookable* h : set) {
    if (h->generations.load(std::memory_order_acquire) == 0) return false;
    const void* proc = reinterpret_cast<const void*>(GetProcAddress(module, h->name));
    if (!proc || !JumpsIntoSelf(proc)) return false;
  }
  return true;
}

inline bool InstallGeneration(HMODULE module, const std::vector<Rehookable*>& set, const char* label) {
  if (!module || set.empty()) return false;
  static std::mutex writers;
  std::lock_guard guard(writers);
  const int gen = set.front()->generations.load(std::memory_order_acquire);
  if (gen >= kMaxGenerations) return false;

  std::vector<void*> fresh(set.size(), nullptr);
  std::vector<HookItem> items;
  std::vector<std::atomic<void*>*> slots;
  items.reserve(set.size());
  slots.reserve(set.size());
  for (size_t i = 0; i < set.size(); ++i) {
    if (set[i]->generations.load(std::memory_order_acquire) != gen) return false;
    items.emplace_back(set[i]->name, &fresh[i], set[i]->entries[gen]);
    slots.push_back(&set[i]->slots[gen]);
  }

  if (!Install(module, items, label, slots)) return false;
  for (auto* item : set) item->generations.store(gen + 1, std::memory_order_release);
  return true;
}

inline bool Reinstall(HMODULE module, const std::vector<Rehookable*>& set, const char* label) {
  if (!module || set.empty() || set.front()->generations.load(std::memory_order_acquire) == 0) return false;
  if (StillHooked(module, set)) return false;
  if (!InstallGeneration(module, set, label)) return false;
  fw::log::Printf(fw::log::Level::kWarn, "hook: reinstalled %s hooks (generation %d of %d)",
                  label, set.front()->generations.load(), kMaxGenerations);
  return true;
}

inline bool Uninstall(const std::vector<HookItem>& hooks) {
  std::unique_lock transaction(TransactionLock(), std::try_to_lock);
  if (!transaction.owns_lock()) return false;
  if (DetourTransactionBegin() != NO_ERROR) return false;
  auto threads = internal::OpenOtherThreads();
  bool ok = threads.complete;
  for (HANDLE h : threads.handles) {
    if (DetourUpdateThread(h) != NO_ERROR) ok = false;
  }
  if (DetourUpdateThread(GetCurrentThread()) != NO_ERROR) ok = false;
  if (ok) {
    for (const auto& [name, real, replacement] : hooks) {
      if (*real && DetourDetach(real, replacement) != NO_ERROR) {
        ok = false;
        break;
      }
    }
  }
  if (ok) ok = (DetourTransactionCommit() == NO_ERROR);
  else DetourTransactionAbort();
  threads.Close();
  return ok;
}

}  // namespace fw::hook

// SPDX-License-Identifier: MIT
#pragma once
// Minimal utilities for NVIDIA Latewarp runtime verification and companion shim extraction.
#include <windows.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <winver.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include "fw_common.hpp"
#include "fw_log.hpp"

namespace fw::latewarp {

inline bool SignedByNvidia(const std::wstring& path) {
  // One process-lifetime reference per library, shared by all generations.
  static const HMODULE wintrust = LoadLibraryExW(L"wintrust.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static const HMODULE crypt32 = LoadLibraryExW(L"crypt32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!wintrust || !crypt32) return false;
  const auto pWinVerifyTrust =
      reinterpret_cast<LONG(WINAPI*)(HWND, GUID*, LPVOID)>(GetProcAddress(wintrust, "WinVerifyTrust"));
  const auto pWTHelperProvDataFromStateData = reinterpret_cast<CRYPT_PROVIDER_DATA*(WINAPI*)(HANDLE)>(
      GetProcAddress(wintrust, "WTHelperProvDataFromStateData"));
  const auto pWTHelperGetProvSignerFromChain = reinterpret_cast<CRYPT_PROVIDER_SGNR*(WINAPI*)(
      CRYPT_PROVIDER_DATA*, DWORD, BOOL, DWORD)>(GetProcAddress(wintrust, "WTHelperGetProvSignerFromChain"));
  const auto pCertGetNameStringW =
      reinterpret_cast<DWORD(WINAPI*)(PCCERT_CONTEXT, DWORD, DWORD, void*, LPWSTR, DWORD)>(
          GetProcAddress(crypt32, "CertGetNameStringW"));
  if (!pWinVerifyTrust || !pWTHelperProvDataFromStateData || !pWTHelperGetProvSignerFromChain || !pCertGetNameStringW)
    return false;
  WINTRUST_FILE_INFO file{sizeof(file), path.c_str(), nullptr, nullptr};
  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  WINTRUST_DATA data{};
  data.cbStruct = sizeof(data);
  data.dwUIChoice = WTD_UI_NONE;
  data.fdwRevocationChecks = WTD_REVOKE_NONE;
  data.dwUnionChoice = WTD_CHOICE_FILE;
  data.pFile = &file;
  data.dwStateAction = WTD_STATEACTION_VERIFY;
  bool nvidia = false;
  if (pWinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data) == ERROR_SUCCESS)
    if (CRYPT_PROVIDER_DATA* provider = pWTHelperProvDataFromStateData(data.hWVTStateData))
      if (CRYPT_PROVIDER_SGNR* signer = pWTHelperGetProvSignerFromChain(provider, 0, FALSE, 0))
        if (signer->csCertChain > 0 && signer->pasCertChain[0].pCert) {
          wchar_t name[256]{};
          pCertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256);
          nvidia = std::wcscmp(name, L"NVIDIA Corporation") == 0;
        }
  data.dwStateAction = WTD_STATEACTION_CLOSE;
  pWinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
  return nvidia;
}

inline std::string FileVersion(const std::wstring& path) {
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
  if (size == 0) return {};
  std::vector<uint8_t> data(size);
  VS_FIXEDFILEINFO* info = nullptr;
  UINT bytes = 0;
  if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &bytes) || info == nullptr)
    return {};
  char text[64];
  std::snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
  return text;
}

inline bool VerifyFileContents(const std::filesystem::path& file, const uint8_t* expected, DWORD expected_size) {
  HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER file_size{};
  if (!GetFileSizeEx(h, &file_size) || file_size.QuadPart != static_cast<LONGLONG>(expected_size)) {
    CloseHandle(h);
    return false;
  }
  std::vector<uint8_t> actual(expected_size);
  DWORD total_read = 0;
  while (total_read < expected_size) {
    DWORD chunk = 0;
    if (!ReadFile(h, actual.data() + total_read, expected_size - total_read, &chunk, nullptr) || chunk == 0) {
      CloseHandle(h);
      return false;
    }
    total_read += chunk;
  }
  CloseHandle(h);
  return std::memcmp(actual.data(), expected, expected_size) == 0;
}

// Extracts embedded RCDATA resource FW_LATEWARP_SHIM to
// %LOCALAPPDATA%\FrameWarp\shim\<size>-<fnv1a64>\fw_nvngx.dll.
inline std::wstring ExtractShim(const std::atomic_bool& cancel) {
  HMODULE self = fw::g_self_module;
  if (self == nullptr) {
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ExtractShim), &self);
  }
  if (self == nullptr) return {};
  HRSRC info = FindResourceW(self, L"FW_LATEWARP_SHIM", MAKEINTRESOURCEW(10));
  HGLOBAL data = info ? LoadResource(self, info) : nullptr;
  const auto* bytes = data ? static_cast<const uint8_t*>(LockResource(data)) : nullptr;
  const DWORD size = info ? SizeofResource(self, info) : 0;
  if (!bytes || !size) return {};

  uint64_t hash = 1469598103934665603ull;
  for (DWORD i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;

  wchar_t base[MAX_PATH]{};
  if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) GetTempPathW(MAX_PATH, base);
  wchar_t leaf[64];
  std::swprintf(leaf, 64, L"%lu-%016llx", static_cast<unsigned long>(size), static_cast<unsigned long long>(hash));
  const std::filesystem::path dir = std::filesystem::path(base) / L"FrameWarp" / L"shim" / leaf;
  const std::filesystem::path file = dir / L"fw_nvngx.dll";

  std::error_code error;
  if (std::filesystem::exists(file, error) && VerifyFileContents(file, bytes, size)) return file.wstring();

  if (cancel.load(std::memory_order_acquire)) return {};
  std::filesystem::create_directories(dir, error);
  const std::filesystem::path temp = dir / (std::wstring(L"fw_nvngx.dll.") + std::to_wstring(GetCurrentProcessId()) +
                                            L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp");
  HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    // Another process may have concurrently finished writing the exact file; verify before accepting.
    if (VerifyFileContents(file, bytes, size)) return file.wstring();
    fw::log::Printf(fw::log::Level::kError, "FrameWarp: failed to create temp shim file %ls", temp.c_str());
    return {};
  }
  DWORD total_written = 0;
  BOOL write_ok = TRUE;
  while (total_written < size) {
    DWORD chunk = 0;
    if (!WriteFile(h, bytes + total_written, size - total_written, &chunk, nullptr) || chunk == 0) {
      write_ok = FALSE;
      break;
    }
    total_written += chunk;
  }
  CloseHandle(h);
  if (cancel.load(std::memory_order_acquire) || !write_ok || total_written != size ||
      !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(temp.c_str());
  }
  if (cancel.load(std::memory_order_acquire)) return {};
  if (!VerifyFileContents(file, bytes, size)) {
    fw::log::Printf(fw::log::Level::kError,
                    "FrameWarp: companion shim content verification failed at %ls; refusing to load.", file.c_str());
    return {};
  }
  fw::log::Printf(fw::log::Level::kInfo, "FrameWarp: extracted and verified companion shim at %ls", file.c_str());
  return file.wstring();
}

}  // namespace fw::latewarp

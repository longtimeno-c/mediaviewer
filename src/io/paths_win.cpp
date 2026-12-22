// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "io/paths.h"

#include <windows.h>
#include <shlobj.h>

#include <initializer_list>
#include <mutex>
#include <string>

namespace mv::io {
namespace {

std::mutex g_mu;
std::string g_override;
std::string g_addons_override;
std::string g_open_addons_override;
std::string g_addon_settings_override;
std::string g_phone_override;
std::string g_albums_override;
std::string g_snapshot_override;
std::string g_clipboard_override;
std::string g_sensitive_keys_override;

std::string utf8_from_wide(const wchar_t* wide);

// Developer builds only (cmake/import.cmake: MV_ADDON_DEV_PUBLIC_KEY sets
// MV_DEV_OVERRIDES): a validation run keeps its add-ons and thumbnails out of
// the user's real %LocalAppData%\MediaViewer. Release builds read no variable.
std::string dev_override(const wchar_t* name) {
#if defined(MV_DEV_OVERRIDES)
  wchar_t buf[MAX_PATH]{};
  const DWORD n = ::GetEnvironmentVariableW(name, buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    ::CreateDirectoryW(buf, nullptr);
    return utf8_from_wide(buf);
  }
#else
  (void)name;
#endif
  return {};
}

std::string utf8_from_wide(const wchar_t* wide) {
  if (!wide || !wide[0]) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<std::size_t>(n - 1), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), n, nullptr, nullptr);
  return out;
}

}  // namespace

void set_thumb_cache_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_override.assign(utf8_dir);
}

result<std::string> thumb_cache_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_override.empty()) return g_override;
  }
  if (std::string dev = dev_override(L"MV_DEV_THUMBS_DIR"); !dev.empty()) return dev;

  wchar_t local[MAX_PATH]{};
  const HRESULT hr =
      ::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local);
  if (FAILED(hr)) return err(status::io);

  std::wstring dir = local;
  dir += L"\\MediaViewer\\thumbs";
  if (!::CreateDirectoryW((std::wstring(local) + L"\\MediaViewer").c_str(), nullptr)) {
    const DWORD errn = ::GetLastError();
    if (errn != ERROR_ALREADY_EXISTS) return err(status::io);
  }
  if (!::CreateDirectoryW(dir.c_str(), nullptr)) {
    const DWORD errn = ::GetLastError();
    if (errn != ERROR_ALREADY_EXISTS) return err(status::io);
  }
  return utf8_from_wide(dir.c_str());
}

void set_addons_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_addons_override.assign(utf8_dir);
}

result<std::string> addons_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_addons_override.empty()) return g_addons_override;
  }
  if (std::string dev = dev_override(L"MV_DEV_ADDONS_DIR"); !dev.empty()) return dev;
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring app = std::wstring(local) + L"\\MediaViewer";
  const std::wstring dir = app + L"\\addons";
  for (const std::wstring* d : {&app, &dir}) {
    if (!::CreateDirectoryW(d->c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS) {
      return err(status::io);
    }
  }
  return utf8_from_wide(dir.c_str());
}

void set_open_addons_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_open_addons_override.assign(utf8_dir);
}

result<std::string> open_addons_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_open_addons_override.empty()) return g_open_addons_override;
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring dir = std::wstring(local) + L"\\MediaViewer\\open-addons";
  return utf8_from_wide(dir.c_str());
}

void set_addon_settings_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_addon_settings_override.assign(utf8_dir);
}

result<std::string> addon_settings_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_addon_settings_override.empty()) return g_addon_settings_override;
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring dir = std::wstring(local) + L"\\MediaViewer\\addon-settings";
  return utf8_from_wide(dir.c_str());
}

void set_albums_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_albums_override.assign(utf8_dir);
}

result<std::string> albums_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_albums_override.empty()) return g_albums_override;
  }
  // Tests: the core DLL has its own copy of the override above, so mv_tests names the folder in
  // MV_DEV_ALBUMS_DIR, read in every build (CI's are not developer builds): it moves only where
  // this user's own album file is kept, and keeps a test run off a real profile's albums.
  {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = ::GetEnvironmentVariableW(L"MV_DEV_ALBUMS_DIR", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
      ::CreateDirectoryW(buf, nullptr);
      return utf8_from_wide(buf);
    }
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring dir = std::wstring(local) + L"\\MediaViewer\\albums";
  return utf8_from_wide(dir.c_str());
}

void set_phone_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_phone_override.assign(utf8_dir);
}

void set_sensitive_keys_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_sensitive_keys_override.assign(utf8_dir);
}

result<std::string> sensitive_keys_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_sensitive_keys_override.empty()) return g_sensitive_keys_override;
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring dir = std::wstring(local) + L"\\MediaViewer";
  return utf8_from_wide(dir.c_str());
}

result<std::string> phone_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_phone_override.empty()) return g_phone_override;
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring dir = std::wstring(local) + L"\\MediaViewer\\phone-access";
  return utf8_from_wide(dir.c_str());
}

void set_clipboard_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_clipboard_override.assign(utf8_dir);
}

result<std::string> clipboard_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_clipboard_override.empty()) return g_clipboard_override;
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring app = std::wstring(local) + L"\\MediaViewer";
  const std::wstring dir = app + L"\\clipboard";
  for (const std::wstring* d : {&app, &dir}) {
    if (!::CreateDirectoryW(d->c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS) {
      return err(status::io);
    }
  }
  return utf8_from_wide(dir.c_str());
}

void set_metadata_snapshot_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_snapshot_override.assign(utf8_dir);
}

result<std::string> metadata_snapshot_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_snapshot_override.empty()) return g_snapshot_override;
  }
  wchar_t local[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
    return err(status::io);
  }
  const std::wstring app = std::wstring(local) + L"\\MediaViewer";
  const std::wstring dir = app + L"\\metadata-snapshots";
  for (const std::wstring* d : {&app, &dir}) {
    if (!::CreateDirectoryW(d->c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS) {
      return err(status::io);
    }
  }
  return utf8_from_wide(dir.c_str());
}

result<std::string> default_library_dir() {
  wchar_t pictures[MAX_PATH]{};
  if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_MYPICTURES, nullptr, SHGFP_TYPE_CURRENT, pictures))) {
    return err(status::io);
  }
  return utf8_from_wide((std::wstring(pictures) + L"\\MediaViewer").c_str());
}

}  // namespace mv::io

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin twin of paths_win.cpp: the process-wide thumbnail cache lives under
// ~/Library/Caches/MediaViewer/thumbs, never in the folder being browsed
// (browsing must not write into a user's photo folder, and the cached
// thumbnails would otherwise show up in that folder's own listing).
#include "io/paths.h"

#include <cerrno>
#include <cstdlib>
#include <mutex>
#include <string>

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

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

std::string home_dir() {
  if (const char* home = std::getenv("HOME"); home && home[0] == '/') return home;
  if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_dir && pw->pw_dir[0] == '/') {
    return pw->pw_dir;
  }
  return {};
}

bool ensure_dir(const std::string& path) {
  if (::mkdir(path.c_str(), 0755) == 0) return true;
  if (errno != EEXIST) return false;
  struct stat st{};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// A developer build (MV_ADDON_DEV_PUBLIC_KEY, cmake/import.cmake) reads a
// sideloaded pack and its thumbnails from elsewhere, so a real install is
// untouched (paths_win.cpp's twin). A release build never looks.
std::string dev_override(const char* name) {
#if defined(MV_DEV_OVERRIDES)
  if (const char* v = std::getenv(name); v && v[0] == '/') {
    (void)ensure_dir(v);
    return v;
  }
#else
  (void)name;
#endif
  return {};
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
  if (std::string dev = dev_override("MV_DEV_THUMBS_DIR"); !dev.empty()) return dev;

  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  const std::string caches = home + "/Library/Caches";
  const std::string app = caches + "/MediaViewer";
  const std::string dir = app + "/thumbs";
  // ~/Library/Caches always exists on macOS; create only our own two levels.
  if (!ensure_dir(app) || !ensure_dir(dir)) return err(status::io);
  return dir;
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
  if (std::string dev = dev_override("MV_DEV_ADDONS_DIR"); !dev.empty()) return dev;
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  const std::string support = home + "/Library/Application Support";
  const std::string app = support + "/MediaViewer";
  const std::string dir = app + "/Add-ons";
  if (!ensure_dir(support) || !ensure_dir(app) || !ensure_dir(dir)) return err(status::io);
  return dir;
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
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  return home + "/Library/Application Support/MediaViewer/Open Add-ons";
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
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  return home + "/Library/Application Support/MediaViewer/Add-on Settings";
}

void set_phone_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_phone_override.assign(utf8_dir);
}

result<std::string> phone_dir() {
  {
    std::lock_guard lock(g_mu);
    if (!g_phone_override.empty()) return g_phone_override;
  }
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  return home + "/Library/Application Support/MediaViewer/Phone Access";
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
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  return home + "/Library/Application Support/MediaViewer/Albums";
}

void set_sensitive_keys_dir_override(std::string_view utf8_dir) {
  std::lock_guard lock(g_mu);
  g_sensitive_keys_override.assign(utf8_dir);
}

result<std::string> sensitive_keys_dir() {
  std::lock_guard lock(g_mu);
  if (!g_sensitive_keys_override.empty()) return g_sensitive_keys_override;
  return err(status::not_found);  // the app group's container, which the shell names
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
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  const std::string app = home + "/Library/Caches/MediaViewer";
  const std::string dir = app + "/Clipboard";
  if (!ensure_dir(app) || !ensure_dir(dir)) return err(status::io);
  return dir;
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
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  const std::string support = home + "/Library/Application Support";
  const std::string app = support + "/MediaViewer";
  const std::string dir = app + "/Metadata Snapshots";
  if (!ensure_dir(support) || !ensure_dir(app) || !ensure_dir(dir)) return err(status::io);
  return dir;
}

result<std::string> default_library_dir() {
  const std::string home = home_dir();
  if (home.empty()) return err(status::io);
  return home + "/Pictures/MediaViewer";
}

}  // namespace mv::io

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/chrome_host.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

#include "core/boot_timeline.h"
#include "core/trace.h"

namespace mv::shell {

namespace {

using char_t = wchar_t;

struct hostfxr_initialize_parameters {
  std::size_t size;
  const char_t* host_path;
  const char_t* dotnet_root;
};

using hostfxr_initialize_for_runtime_config_fn =
    int (*)(const char_t* runtime_config_path, const hostfxr_initialize_parameters* parameters,
            void** host_context_handle);
using hostfxr_get_runtime_delegate_fn = int (*)(const void* host_context_handle, int type,
                                                void** delegate);

// hostfxr.h: hdt_load_assembly_and_get_function_pointer
constexpr int kLoadAssemblyAndGetFunctionPointer = 5;

// hostfxr StatusCode: Success, Success_HostAlreadyInitialized,
// Success_DifferentRuntimeProperties.
bool hostfxr_ok(int rc) noexcept { return rc == 0 || rc == 1 || rc == 2; }

bool module_directory(wchar_t* out, std::size_t cap) noexcept {
  const DWORD n = ::GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cap));
  if (n == 0 || n >= cap) return false;
  wchar_t* slash = nullptr;
  for (wchar_t* p = out; *p; ++p) {
    if (*p == L'\\' || *p == L'/') slash = p;
  }
  if (!slash) return false;
  *slash = L'\0';
  return true;
}

bool join_path(wchar_t* out, std::size_t cap, const wchar_t* dir, const wchar_t* file) noexcept {
  const int n = ::swprintf_s(out, cap, L"%s\\%s", dir, file);
  return n > 0;
}

bool file_exists(const wchar_t* path) noexcept {
  const DWORD a = ::GetFileAttributesW(path);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

int cmp_dotnet_version(const wchar_t* a, const wchar_t* b) noexcept {
  int av[4] = {};
  int bv[4] = {};
  (void)swscanf_s(a, L"%d.%d.%d.%d", &av[0], &av[1], &av[2], &av[3]);
  (void)swscanf_s(b, L"%d.%d.%d.%d", &bv[0], &bv[1], &bv[2], &bv[3]);
  for (int i = 0; i < 4; ++i) {
    if (av[i] != bv[i]) return av[i] < bv[i] ? -1 : 1;
  }
  return 0;
}

// hostfxr_initialize_for_runtime_config cannot load a self-contained
// COMPONENT: handed a runtimeconfig with includedFrameworks it answers
// 0x80008093 HostApiUnsupportedScenario. Measured, not assumed - which is why
// the chrome stays framework-dependent and PR 8 ships the .NET runtime as a
// private shared-framework layout rather than publishing self-contained.
//
// Search order, most specific first:
//   1. <exe dir>\dotnet          - the runtime we shipped (PR 8 install)
//   2. %DOTNET_ROOT%              - a developer pointing at their own
//   3. %ProgramW6432%\dotnet      - the machine's install, for a dev build
//   4. hostfxr.dll beside the exe - a flat copied layout
//
// Ours comes first deliberately: an installed MediaViewer must run on the
// runtime it was tested against, not on whatever the machine happens to have
// - or, on a clean VM, does not have at all.
bool find_hostfxr(const wchar_t* exe_dir, wchar_t* out, std::size_t cap,
                  wchar_t* dotnet_root, std::size_t root_cap) noexcept {
  wchar_t roots[3][MAX_PATH]{};
  if (!join_path(roots[0], MAX_PATH, exe_dir, L"dotnet")) roots[0][0] = L'\0';
  if (::GetEnvironmentVariableW(L"DOTNET_ROOT", roots[1], MAX_PATH) == 0) roots[1][0] = L'\0';
  if (::GetEnvironmentVariableW(L"ProgramW6432", roots[2], MAX_PATH) == 0) {
    wcsncpy_s(roots[2], L"C:\\Program Files", _TRUNCATE);
  }
  wchar_t program_files_dotnet[MAX_PATH]{};
  if (!join_path(program_files_dotnet, MAX_PATH, roots[2], L"dotnet")) return false;
  wcsncpy_s(roots[2], program_files_dotnet, _TRUNCATE);

  wchar_t best_dll[MAX_PATH]{};
  wchar_t best_ver[64]{};
  wchar_t best_root[MAX_PATH]{};
  for (const auto& root : roots) {
    // First root that has one wins; within a root, the newest version
    // wins. Without this break, a machine with a newer .NET would
    // override the runtime we shipped and tested against.
    if (best_dll[0] != 0) break;
    if (root[0] == L'\0') continue;
    wchar_t fxr[MAX_PATH]{};
    if (!join_path(fxr, MAX_PATH, root, L"host\\fxr")) continue;
    wchar_t glob[MAX_PATH]{};
    if (!join_path(glob, MAX_PATH, fxr, L"*")) continue;
    WIN32_FIND_DATAW fd{};
    HANDLE find = ::FindFirstFileW(glob, &fd);
    if (find == INVALID_HANDLE_VALUE) continue;
    do {
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
      if (fd.cFileName[0] == L'.') continue;
      wchar_t dll[MAX_PATH]{};
      if (::swprintf_s(dll, L"%s\\%s\\hostfxr.dll", fxr, fd.cFileName) < 0) continue;
      if (!file_exists(dll)) continue;
      if (best_dll[0] == L'\0' || cmp_dotnet_version(fd.cFileName, best_ver) > 0) {
        wcsncpy_s(best_dll, dll, _TRUNCATE);
        wcsncpy_s(best_ver, fd.cFileName, _TRUNCATE);
        wcsncpy_s(best_root, root, _TRUNCATE);
      }
    } while (::FindNextFileW(find, &fd));
    ::FindClose(find);
  }
  if (best_dll[0] != L'\0') {
    wcsncpy_s(out, cap, best_dll, _TRUNCATE);
    if (dotnet_root && root_cap) wcsncpy_s(dotnet_root, root_cap, best_root, _TRUNCATE);
    return true;
  }

  // Last resort: a hostfxr copied beside the exe (self-contained layout).
  if (join_path(out, cap, exe_dir, L"hostfxr.dll") && file_exists(out)) {
    if (dotnet_root && root_cap) wcsncpy_s(dotnet_root, root_cap, exe_dir, _TRUNCATE);
    return true;
  }
  return false;
}

}  // namespace

chrome_host::~chrome_host() {
  join_preload();
  detach();
}

void chrome_host::preload() noexcept {
  if (preload_thread_.joinable() || loaded()) return;
  try {
    preload_thread_ = std::thread([this] {
      // Below the render thread, which is making the device at the same time:
      // the view comes first (CLAUDE.md), the chrome is not on screen yet.
      (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      const expected result = load_now();
      preload_error_ = result ? status::ok : result.error();
    });
  } catch (...) {
    // No thread: load() runs it on the caller, as before.
  }
}

void chrome_host::join_preload() noexcept {
  if (preload_thread_.joinable()) preload_thread_.join();
}

bool chrome_host::resolve_paths() noexcept {
  if (!module_directory(chrome_dir_, MAX_PATH)) return false;
  if (!join_path(chrome_dll_, MAX_PATH, chrome_dir_, L"MediaViewer.Chrome.dll")) return false;
  if (!join_path(runtime_config_, MAX_PATH, chrome_dir_, L"MediaViewer.Chrome.runtimeconfig.json")) {
    return false;
  }
  return file_exists(chrome_dll_) && file_exists(runtime_config_);
}

bool chrome_host::load_hostfxr() noexcept {
  if (!find_hostfxr(chrome_dir_, hostfxr_path_, MAX_PATH, dotnet_root_, MAX_PATH)) {
    MV_LOG_WARN("chrome: hostfxr.dll not found (need a .NET 8 runtime)");
    return false;
  }
  hostfxr_ = ::LoadLibraryW(hostfxr_path_);
  if (!hostfxr_) {
    MV_LOG_WARN("chrome: LoadLibrary hostfxr failed (%ls)", hostfxr_path_);
    return false;
  }
  return true;
}

bool chrome_host::load_runtime() noexcept {
  auto init = reinterpret_cast<hostfxr_initialize_for_runtime_config_fn>(
      ::GetProcAddress(hostfxr_, "hostfxr_initialize_for_runtime_config"));
  auto get_delegate = reinterpret_cast<hostfxr_get_runtime_delegate_fn>(
      ::GetProcAddress(hostfxr_, "hostfxr_get_runtime_delegate"));
  if (!init || !get_delegate) {
    MV_LOG_WARN("chrome: hostfxr exports missing");
    return false;
  }

  wchar_t host_path[MAX_PATH]{};
  if (!::GetModuleFileNameW(nullptr, host_path, MAX_PATH)) return false;

  hostfxr_initialize_parameters params{};
  params.size = sizeof(params);
  params.host_path = host_path;
  params.dotnet_root = dotnet_root_[0] ? dotnet_root_ : nullptr;

  const int rc = init(runtime_config_, &params, &context_);
  if (!hostfxr_ok(rc) || !context_) {
    MV_LOG_WARN("chrome: hostfxr_initialize_for_runtime_config failed (%d)", rc);
    context_ = nullptr;
    return false;
  }

  void* load = nullptr;
  const int drc = get_delegate(context_, kLoadAssemblyAndGetFunctionPointer, &load);
  if (!hostfxr_ok(drc) || !load) {
    MV_LOG_WARN("chrome: hostfxr_get_runtime_delegate failed (%d)", drc);
    return false;
  }
  load_fn_ = reinterpret_cast<load_assembly_fn>(load);
  return load_fn_ != nullptr;
}

chrome_entry_fn chrome_host::get_entry(const wchar_t* method) noexcept {
  if (!load_fn_) return nullptr;
  void* fn = nullptr;
  const int rc = load_fn_(chrome_dll_, L"MediaViewer.Chrome.IslandHost, MediaViewer.Chrome",
                          method, nullptr, nullptr, &fn);
  if (rc != 0 || !fn) {
    MV_LOG_WARN("chrome: failed to resolve IslandHost.%ls (%d)", method, rc);
    return nullptr;
  }
  return reinterpret_cast<chrome_entry_fn>(fn);
}

expected chrome_host::load() noexcept {
  if (preload_thread_.joinable()) {
    join_preload();
    if (preload_error_ != status::ok) return err(preload_error_);
    return {};
  }
  return load_now();
}

expected chrome_host::load_now() noexcept {
  if (loaded()) return {};
  if (!resolve_paths()) {
    MV_LOG_WARN("chrome: MediaViewer.Chrome.dll not published beside the exe");
    return err(status::io);
  }
  if (!load_hostfxr()) return err(status::io);
  if (!load_runtime()) return err(status::internal);
  mv::boot::mark(mv::boot::stage::chrome_runtime);

  probe_ = get_entry(L"Probe");
  attach_ = get_entry(L"Attach");
  resize_ = get_entry(L"Resize");
  detach_ = get_entry(L"Detach");
  navigate_ = get_entry(L"NavigateFocus");
  attach_filmstrip_ = get_entry(L"AttachFilmstrip");
  resize_filmstrip_ = get_entry(L"ResizeFilmstrip");
  detach_filmstrip_ = get_entry(L"DetachFilmstrip");
  show_filmstrip_ = get_entry(L"ShowFilmstrip");
  attach_gallery_ = get_entry(L"AttachGallery");
  resize_gallery_ = get_entry(L"ResizeGallery");
  show_gallery_ = get_entry(L"ShowGallery");
  detach_gallery_ = get_entry(L"DetachGallery");
  attach_transport_ = get_entry(L"AttachTransport");
  resize_transport_ = get_entry(L"ResizeTransport");
  show_transport_ = get_entry(L"ShowTransport");
  detach_transport_ = get_entry(L"DetachTransport");
  apply_settings_ = get_entry(L"ApplySettings");
  apply_rate_ = get_entry(L"ApplyRate");
  begin_detach_ = get_entry(L"BeginDetach");
  shutdown_for_exit_ = get_entry(L"ShutdownForExit");
  set_command_table_ = get_entry(L"SetCommandTable");
  show_popup_ = get_entry(L"ShowPopup");
  navigate_gallery_ = get_entry(L"NavigateGallery");
  scale_gallery_ = get_entry(L"ScaleGallery");
  apply_browse_ = get_entry(L"ApplyBrowse");
  if (!probe_ || !attach_ || !resize_ || !detach_ || !navigate_ || !attach_filmstrip_ ||
      !resize_filmstrip_ || !detach_filmstrip_ || !show_filmstrip_ || !attach_gallery_ ||
      !resize_gallery_ || !show_gallery_ || !detach_gallery_ || !attach_transport_ ||
      !resize_transport_ || !show_transport_ || !detach_transport_ || !apply_settings_ ||
      !apply_rate_) {
    return err(status::internal);
  }

  // Optional, like the updater: a chrome without the PR 9 panes still loads.
  attach_panels_ = get_entry(L"AttachPanels");
  detach_panels_ = get_entry(L"DetachPanels");
  show_meta_pane_ = get_entry(L"ShowMetaPane");
  show_folder_tree_ = get_entry(L"ShowFolderTree");
  // Issue #429, optional the same way: without it there is no page sidebar.
  show_page_sidebar_ = get_entry(L"ShowPageSidebar");
  set_page_sidebar_ = get_entry(L"SetPageSidebar");
  set_meta_data_ = get_entry(L"SetMetaData");
  set_meta_privacy_ = get_entry(L"SetMetaPrivacy");  // #604, optional
  set_tree_root_ = get_entry(L"SetTreeRoot");
  take_tree_path_ = get_entry(L"TakeTreePath");
  // PR 11, optional the same way.
  show_adjust_pane_ = get_entry(L"ShowAdjustPane");
  set_adjust_view_ = get_entry(L"SetAdjustView");
  // PR 12, optional the same way: without it the pane shows no rating controls.
  set_meta_edit_ = get_entry(L"SetMetaEdit");
  // #345, optional the same way: without it there is no AI badge.
  show_ai_badge_ = get_entry(L"ShowAiBadge");
  // PR 13 / 14, optional the same way.
  show_jobs_pane_ = get_entry(L"ShowJobsPane");
  set_trim_ = get_entry(L"SetTrim");
  // PR 29, optional the same way: without it there is no Edit workspace.
  show_edit_pane_ = get_entry(L"ShowEditPane");
  set_edit_view_ = get_entry(L"SetEditView");
  // docs/plans/edit-refresh.md S2, optional the same way: without them there is
  // no icon rail and the panes show no edge feedback.
  show_edit_rail_ = get_entry(L"ShowEditRail");
  notify_ = get_entry(L"Notify");
  // docs/plans/edit-refresh.md S3, optional the same way: without it there is
  // no context bar (the keys still work).
  set_tool_bar_ = get_entry(L"SetToolBar");
  // docs/plans/edit-refresh.md S8, optional the same way: without it the
  // Enhance tab has no Faces panel (the canvas boxes and the bar still work).
  set_faces_panel_ = get_entry(L"SetFacesPanel");
  // PR 30 (docs/design/21): the Video Editor window. Optional, like the panes.
  attach_editor_ = get_entry(L"AttachVideoEditor");
  layout_editor_ = get_entry(L"LayoutVideoEditor");
  set_editor_view_ = get_entry(L"SetVideoEditorView");
  set_editor_strip_ = get_entry(L"SetVideoEditorStrip");
  detach_editor_ = get_entry(L"DetachVideoEditor");

  // Optional (Milestone G): a chrome without the Import hand-off still loads.
  show_import_ = get_entry(L"ShowImport");
  // Optional the same way (docs/plans/albums.md): without it there is no Collections sheet.
  show_collections_ = get_entry(L"ShowCollections");
  show_geotag_ = get_entry(L"ShowGeotag");
  // Issue #444, optional the same way: without it the share menu does not open.
  share_menu_ = get_entry(L"ShareMenu");
  // Optional the same way: without it Copy Text in Image says OCR is not available.
  recognize_text_ = get_entry(L"RecognizeText");
  // Optional (Milestone H): the add-on command hand-off by family.
  show_addon_ = get_entry(L"ShowAddon");
  // Optional (docs/design/25): without it a dropped add-on package is not offered.
  offer_addon_ = get_entry(L"OfferAddon");
  // Optional the same way (issue #402): without it the canvas has no context menu.
  show_canvas_menu_ = get_entry(L"ShowCanvasMenu");
  run_addon_command_ = get_entry(L"RunAddonCommand");
  open_addon_screen_ = get_entry(L"OpenAddonScreen");  // #452, optional
  // Optional: without them a drag carries one cell and Open lists no recents.
  set_drag_paths_ = get_entry(L"SetDragPaths");
  set_recent_folders_ = get_entry(L"SetRecentFolders");
  // Optional (docs/design/25 PR 56): without it Settings cannot list what a
  // key layout skipped.
  set_keymap_report_ = get_entry(L"SetKeymapReport");
  // Optional the same way: without it the filmstrip hint is not shown.
  show_hint_ = get_entry(L"ShowHint");
  // Optional the same way (issue #214): without it the More flyout's audio
  // controls do not follow the keys.
  apply_audio_ = get_entry(L"ApplyAudio");
  // Optional the same way: file search (Ctrl+F without Local search, its Esc
  // and filter steps).
  gallery_search_ = get_entry(L"GallerySearch");
  // #814, optional the same way: without it the arrow keys walk an ungrouped grid.
  gallery_grid_ = get_entry(L"GalleryGrid");

  // Optional: a chrome without the updater still loads.
  update_restart_ = get_entry(L"UpdateRestart");
  updater_exit_ = get_entry(L"UpdaterExit");

  mv::boot::mark(mv::boot::stage::chrome_loaded);
  MV_LOG_INFO("chrome: runtime loaded from %ls", chrome_dll_);
  return {};
}

bool chrome_host::request_update_restart(const std::wstring& args_blob) noexcept {
  if (!attached_ || !update_restart_) return false;
  const auto bytes = static_cast<std::int32_t>(args_blob.size() * sizeof(wchar_t));
  return update_restart_(const_cast<wchar_t*>(args_blob.data()), bytes) == 0;
}

void chrome_host::updater_exit() noexcept {
  join_preload();
  if (!updater_exit_) return;
  (void)updater_exit_(nullptr, 0);
}

int chrome_host::probe() const noexcept {
  if (!probe_) return -1;
  return probe_(nullptr, 0);
}

std::int32_t chrome_host::probe_commands() const noexcept {
  if (!probe_) return 0;
  std::int32_t checksum = 0;
  if (probe_(&checksum, sizeof(checksum)) <= 0) return 0;
  return checksum;
}

void chrome_host::refresh_island_windows() noexcept {
  for (auto& hwnd : island_hwnds_) hwnd = nullptr;
  for (auto& hwnd : pane_hwnds_) hwnd = nullptr;
  if (!loaded()) return;
  if (!island_window_) island_window_ = get_entry(L"IslandWindow");
  if (!island_window_) return;
  struct island_window_args {
    std::int32_t island;
    std::int32_t reserved;
    std::int64_t hwnd;
  };
  for (int island = static_cast<int>(focus_kind::command_bar);
       island <= static_cast<int>(focus_kind::transport); ++island) {
    island_window_args args{island, 0, 0};
    if (island_window_(&args, static_cast<std::int32_t>(sizeof(args))) == 0) {
      island_hwnds_[island] = reinterpret_cast<HWND>(static_cast<std::intptr_t>(args.hwnd));
    }
  }
  // The pane islands are asked for by ids past the focus kinds (kPaneIslandIds).
  for (int i = 0; i < kPaneIslandCount; ++i) {
    island_window_args args{kPaneIslandIds[i], 0, 0};
    if (island_window_(&args, static_cast<std::int32_t>(sizeof(args))) == 0) {
      pane_hwnds_[i] = reinterpret_cast<HWND>(static_cast<std::intptr_t>(args.hwnd));
    }
  }
}

bool chrome_host::cursor_over_island() const noexcept {
  POINT pt{};
  if (!::GetCursorPos(&pt)) return false;
  for (int island = static_cast<int>(focus_kind::command_bar);
       island <= static_cast<int>(focus_kind::transport); ++island) {
    const HWND root = island_hwnds_[island];
    if (!root || !::IsWindowVisible(root)) continue;
    RECT r{};
    if (::GetWindowRect(root, &r) && ::PtInRect(&r, pt)) return true;
  }
  return false;
}

bool chrome_host::cursor_over_transport() const noexcept {
  POINT pt{};
  if (!::GetCursorPos(&pt)) return false;
  const HWND root = island_hwnds_[static_cast<int>(focus_kind::transport)];
  if (!root || !::IsWindowVisible(root)) return false;
  RECT r{};
  return ::GetWindowRect(root, &r) && ::PtInRect(&r, pt);
}

focus_kind classify_island_focus(HWND focus, HWND canvas, const HWND* islands, int island_count,
                                 const HWND* panes, int pane_count) noexcept {
  if (focus && focus == canvas) return focus_kind::canvas;
  for (int island = static_cast<int>(focus_kind::command_bar);
       island <= static_cast<int>(focus_kind::transport) && island < island_count; ++island) {
    const HWND root = islands[island];
    if (root && focus && (focus == root || ::IsChild(root, focus))) {
      return static_cast<focus_kind>(island);
    }
  }
  for (int i = 0; i < pane_count; ++i) {
    const HWND root = panes[i];
    if (root && focus && (focus == root || ::IsChild(root, focus))) return focus_kind::pane;
  }
  // A flyout's own popup window, or anything unrecognised: never the canvas,
  // so the router leaves traversal keys to XAML.
  return focus_kind::command_bar;
}

focus_kind chrome_host::classify_focus(HWND focus, HWND canvas) const noexcept {
  return classify_island_focus(focus, canvas, island_hwnds_, static_cast<int>(std::size(island_hwnds_)),
                               pane_hwnds_, kPaneIslandCount);
}

expected chrome_host::attach(HWND parent, void* context, chrome_command_fn on_command,
                             int width, int height, std::uint32_t dpi) noexcept {
  if (!loaded()) return err(status::internal);
  if (!parent) return err(status::invalid_arg);
  if (attached_) detach();

  chrome_attach_args args{};
  args.parent_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parent));
  args.context = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(context));
  args.on_command = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(on_command));
  args.client_width = width;
  args.client_height = height;
  args.dpi = static_cast<std::int32_t>(dpi);

  const int rc = attach_(&args, static_cast<std::int32_t>(sizeof(args)));
  if (rc != 0) {
    MV_LOG_WARN("chrome: Attach failed (%d)", rc);
    return err(status::internal);
  }
  attached_ = true;

  if (HMODULE xaml = ::GetModuleHandleW(L"Microsoft.ui.xaml.dll")) {
    pre_translate_ =
        reinterpret_cast<pre_translate_fn>(::GetProcAddress(xaml, "ContentPreTranslateMessage"));
  }
  MV_LOG_INFO("chrome: island attached %dx%d @ %u dpi", width, height, dpi);
  return {};
}

void chrome_host::resize(int width, int height, std::uint32_t dpi) noexcept {
  if (!attached_ || !resize_) return;
  chrome_resize_args args{};
  args.width = width;
  args.height = height;
  args.dpi = static_cast<std::int32_t>(dpi);
  args.y = 0;
  (void)resize_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::park_bar(int client_height) noexcept {
  if (!attached_ || !resize_) return;
  chrome_resize_args args{};
  args.width = 1;
  args.height = 1;
  args.dpi = 96;
  args.y = client_height;
  (void)resize_(&args, static_cast<std::int32_t>(sizeof(args)));
}

expected chrome_host::attach_filmstrip(HWND parent, void* context, chrome_command_fn on_command,
                                       void* session, int width, int height,
                                       std::uint32_t dpi) noexcept {
  if (!loaded() || !attach_filmstrip_) return err(status::internal);
  if (!parent) return err(status::invalid_arg);
  if (filmstrip_attached_) {
    if (detach_filmstrip_) (void)detach_filmstrip_(nullptr, 0);
    filmstrip_attached_ = false;
  }

  chrome_filmstrip_args args{};
  args.parent_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parent));
  args.context = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(context));
  args.on_command = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(on_command));
  args.session = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(session));
  args.client_width = width;
  args.client_height = height;
  args.dpi = static_cast<std::int32_t>(dpi);

  const int rc = attach_filmstrip_(&args, static_cast<std::int32_t>(sizeof(args)));
  if (rc != 0) {
    MV_LOG_WARN("chrome: AttachFilmstrip failed (%d)", rc);
    return err(status::internal);
  }
  filmstrip_attached_ = true;
  filmstrip_visible_ = false;  // parked, no content until the first show
  return {};
}

void chrome_host::resize_filmstrip(int width, int client_height, std::uint32_t dpi) noexcept {
  if (!filmstrip_attached_ || !resize_filmstrip_) return;
  if (!filmstrip_visible_) {
    // Hidden: keep it parked below the client area so a resize does not walk
    // it back on screen.
    show_filmstrip(false, width, client_height, dpi);
    return;
  }
  const int strip = chrome_filmstrip_height_px(dpi);
  chrome_resize_args args{};
  args.width = width;
  args.height = strip;
  args.dpi = static_cast<std::int32_t>(dpi);
  args.y = client_height > strip ? client_height - strip : 0;
  (void)resize_filmstrip_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_filmstrip(bool visible, int width, int client_height,
                                 std::uint32_t dpi) noexcept {
  if (!filmstrip_attached_ || !show_filmstrip_) return;
  const int strip = chrome_filmstrip_height_px(dpi);
  chrome_show_args args{};
  args.visible = visible ? 1 : 0;
  args.width = visible ? width : 1;
  args.height = visible ? strip : 1;
  args.y = visible ? (client_height > strip ? client_height - strip : 0) : client_height;
  (void)show_filmstrip_(&args, static_cast<std::int32_t>(sizeof(args)));
  filmstrip_visible_ = visible;
}

expected chrome_host::attach_gallery(HWND parent, void* context, chrome_command_fn on_command,
                                     void* session, int width, int height,
                                     std::uint32_t dpi) noexcept {
  if (!loaded() || !attach_gallery_) return err(status::internal);
  if (!parent) return err(status::invalid_arg);
  if (gallery_attached_) {
    if (detach_gallery_) (void)detach_gallery_(nullptr, 0);
    gallery_attached_ = false;
    gallery_visible_ = false;
  }

  chrome_filmstrip_args args{};
  args.parent_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parent));
  args.context = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(context));
  args.on_command = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(on_command));
  args.session = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(session));
  args.client_width = width;
  args.client_height = height;
  args.dpi = static_cast<std::int32_t>(dpi);

  const int rc = attach_gallery_(&args, static_cast<std::int32_t>(sizeof(args)));
  if (rc != 0) {
    MV_LOG_WARN("chrome: AttachGallery failed (%d)", rc);
    return err(status::internal);
  }
  gallery_attached_ = true;
  gallery_visible_ = false;  // AttachGallery builds it parked offscreen
  return {};
}

void chrome_host::resize_gallery(int width, int client_height, std::uint32_t dpi) noexcept {
  if (!gallery_attached_ || !resize_gallery_) return;
  if (!gallery_visible_) {
    show_gallery(false, width, client_height, dpi);
    return;
  }
  const int bar = chrome_bar_height_px(dpi);
  chrome_resize_args args{};
  args.width = width;
  args.height = client_height > bar ? client_height - bar : 1;
  args.dpi = static_cast<std::int32_t>(dpi);
  args.y = bar;
  (void)resize_gallery_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_gallery(bool visible, int width, int client_height,
                               std::uint32_t dpi) noexcept {
  if (!gallery_attached_ || !show_gallery_) return;
  const int bar = chrome_bar_height_px(dpi);
  chrome_show_args args{};
  args.visible = visible ? 1 : 0;
  args.width = visible ? width : 1;
  args.height = visible ? (client_height > bar ? client_height - bar : 1) : 1;
  args.y = visible ? bar : client_height;
  (void)show_gallery_(&args, static_cast<std::int32_t>(sizeof(args)));
  gallery_visible_ = visible;
}

// The transport floats over the bottom of the canvas (issue #38), centred and
// above the filmstrip, never over it: `filmstrip_px` is the bottom chrome
// already spoken for. Native owns this maths for the same reason it owns the
// filmstrip's — the island must never have to guess where "offscreen" is.
namespace {
int dip_px(int dip, std::uint32_t dpi) noexcept {
  if (dpi == 0) dpi = 96;
  return static_cast<int>((dip * static_cast<int>(dpi) + 48) / 96);
}

// `content_dip` is the row's natural width: the bar hugs it, so there is no
// empty box either side of the controls, and trim's wider row is not clipped.
// Only the window's sides bound it. 0 (not reported yet) is the old maximum.
chrome_panel_args transport_rect(bool visible, bool parked, int width, int client_height,
                                 int filmstrip_px, int content_dip, std::uint32_t dpi) noexcept {
  chrome_panel_args args{};
  args.visible = visible ? 1 : 0;
  const int strip = chrome_transport_height_px(dpi);
  const int want = content_dip > 0 ? content_dip + 2 * kTransportPadDip : kTransportMaxWidthDip;
  const int bar = std::max(1, std::min(dip_px(want, dpi),
                                       width - 2 * dip_px(kTransportSideDip, dpi)));
  args.width = visible ? bar : 1;
  args.height = visible ? strip : 1;
  args.x = visible ? std::max(0, (width - bar) / 2) : 0;
  const int bottom = client_height - filmstrip_px - dip_px(kTransportMarginDip, dpi);
  // Parked (hidden, or auto-hidden) is one client height down: off screen.
  args.y = visible && !parked ? std::max(0, bottom - strip) : client_height;
  return args;
}
}  // namespace

expected chrome_host::attach_transport(HWND parent, void* context, chrome_command_fn on_command,
                                       void* session, int width, int height,
                                       std::uint32_t dpi) noexcept {
  if (!loaded() || !attach_transport_) return err(status::internal);
  if (!parent) return err(status::invalid_arg);
  if (transport_attached_) {
    if (detach_transport_) (void)detach_transport_(nullptr, 0);
    transport_attached_ = false;
    transport_visible_ = false;
    tool_bar_visible_ = false;
  }

  chrome_filmstrip_args args{};
  args.parent_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parent));
  args.context = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(context));
  args.on_command = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(on_command));
  args.session = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(session));
  args.client_width = width;
  args.client_height = height;
  args.dpi = static_cast<std::int32_t>(dpi);

  const int rc = attach_transport_(&args, static_cast<std::int32_t>(sizeof(args)));
  if (rc != 0) {
    MV_LOG_WARN("chrome: AttachTransport failed (%d)", rc);
    return err(status::internal);
  }
  transport_attached_ = true;
  transport_visible_ = false;  // AttachTransport parks it: no clip is open yet
  return {};
}

void chrome_host::resize_transport(int width, int client_height, int filmstrip_px,
                                   std::uint32_t dpi) noexcept {
  if (!transport_attached_ || !resize_transport_) return;
  if (!transport_visible_) {
    // S3: the island holds the tool bar, which layout_panels places.
    if (tool_bar_visible_) return;
    show_transport(false, width, client_height, filmstrip_px, dpi);
    return;
  }
  chrome_panel_args args =
      transport_rect(true, transport_parked_, width, client_height, filmstrip_px,
                     transport_content_dip_, dpi);
  (void)resize_transport_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_transport(bool visible, int width, int client_height, int filmstrip_px,
                                 std::uint32_t dpi) noexcept {
  if (!transport_attached_ || !show_transport_) return;
  // S3: a clip takes the island back from the tool bar (a tool is for stills).
  if (visible && tool_bar_visible_) {
    chrome_tool_bar_args none{};
    set_tool_bar(none);
    tool_bar_visible_ = false;
  }
  // A clip arrives with its controls up; the auto-hide rule parks them later.
  transport_parked_ = false;
  chrome_panel_args args = transport_rect(visible, false, width, client_height, filmstrip_px,
                                          transport_content_dip_, dpi);
  (void)show_transport_(&args, static_cast<std::int32_t>(sizeof(args)));
  transport_visible_ = visible;
}

bool chrome_host::set_transport_content(int dip) noexcept {
  dip = std::clamp(dip, 0, 8192);  // a sanity bound; the window's width is the real one
  if (dip == transport_content_dip_) return false;
  transport_content_dip_ = dip;
  return true;
}

void chrome_host::park_transport(bool parked, int width, int client_height, int filmstrip_px,
                                 std::uint32_t dpi) noexcept {
  if (!transport_attached_ || !transport_visible_ || transport_parked_ == parked) return;
  transport_parked_ = parked;
  resize_transport(width, client_height, filmstrip_px, dpi);
}

void chrome_host::apply_settings(std::int32_t flags, std::int32_t sort) noexcept {
  if (!attached_ || !apply_settings_) return;
  chrome_flags_args args{};
  args.flags = flags;
  args.sort = (sort & 0xFF) | (kind_filter_ << 8);
  (void)apply_settings_(&args, static_cast<std::int32_t>(sizeof(args)));
}

expected chrome_host::attach_panels(HWND parent, void* context, chrome_command_fn on_command,
                                    void* session, int width, int height,
                                    std::uint32_t dpi) noexcept {
  if (!loaded() || !attach_panels_ || !show_meta_pane_ || !show_folder_tree_) {
    return err(status::internal);
  }
  if (!parent) return err(status::invalid_arg);
  if (panels_attached_ && detach_panels_) (void)detach_panels_(nullptr, 0);
  panels_attached_ = false;
  meta_visible_ = false;
  tree_visible_ = false;
  adjust_visible_ = false;
  jobs_visible_ = false;
  edit_visible_ = false;
  rail_visible_ = false;
  page_sidebar_visible_ = false;
  page_sidebar_sent_ = {-1, -1, -1};

  chrome_filmstrip_args args{};
  args.parent_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parent));
  args.context = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(context));
  args.on_command = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(on_command));
  args.session = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(session));
  args.client_width = width;
  args.client_height = height;
  args.dpi = static_cast<std::int32_t>(dpi);
  const int rc = attach_panels_(&args, static_cast<std::int32_t>(sizeof(args)));
  if (rc != 0) {
    MV_LOG_WARN("chrome: AttachPanels failed (%d)", rc);
    return err(status::internal);
  }
  panels_attached_ = true;  // built parked below the client area
  return {};
}

namespace {
void show_panel(chrome_entry_fn fn, bool visible, int x, int y, int width, int height,
                bool focus, int client_height) noexcept {
  chrome_panel_args args{};
  args.visible = visible ? 1 : 0;
  args.x = visible ? x : 0;
  args.y = visible ? y : client_height;
  args.width = visible ? width : 1;
  args.height = visible ? height : 1;
  args.focus = visible && focus ? 1 : 0;
  (void)fn(&args, static_cast<std::int32_t>(sizeof(args)));
}
}  // namespace

// `y` is the top of the visible pane and `height` its height, both client
// pixels. Hidden, the pane parks one client-height below the top: `y + height`
// is the bottom edge the caller measured, and anything at or past it is off screen.
void chrome_host::show_meta_pane(bool visible, int x, int y, int width, int height,
                                 bool focus) noexcept {
  if (!panels_attached_ || !show_meta_pane_) return;
  show_panel(show_meta_pane_, visible, x, y, width, height, focus, y + height + 1);
  meta_visible_ = visible;
}

void chrome_host::show_folder_tree(bool visible, int x, int y, int width, int height,
                                   bool focus) noexcept {
  if (!panels_attached_ || !show_folder_tree_) return;
  show_panel(show_folder_tree_, visible, x, y, width, height, focus, y + height + 1);
  tree_visible_ = visible;
}

void chrome_host::show_page_sidebar(bool visible, int x, int y, int width, int height) noexcept {
  if (!panels_attached_ || !show_page_sidebar_) return;
  show_panel(show_page_sidebar_, visible, x, y, width, height, false, y + height + 1);
  page_sidebar_visible_ = visible;
}

// Sent only when it changes: the host calls it on every layout pass.
void chrome_host::set_page_sidebar(std::int32_t count, std::int32_t current,
                                   std::int32_t stop) noexcept {
  if (!panels_attached_ || !set_page_sidebar_) return;
  if (page_sidebar_sent_.count == count && page_sidebar_sent_.current == current &&
      page_sidebar_sent_.stop == stop) {
    return;
  }
  page_sidebar_sent_ = {count, current, stop};
  chrome_page_sidebar_args args{count, current, stop};
  (void)set_page_sidebar_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_adjust_pane(bool visible, int x, int y, int width, int height,
                                   bool focus) noexcept {
  if (!panels_attached_ || !show_adjust_pane_) return;
  show_panel(show_adjust_pane_, visible, x, y, width, height, focus, y + height + 1);
  adjust_visible_ = visible;
}

void chrome_host::show_jobs_pane(bool visible, int x, int y, int width, int height,
                                 bool focus) noexcept {
  if (!panels_attached_ || !show_jobs_pane_) return;
  show_panel(show_jobs_pane_, visible, x, y, width, height, focus, y + height + 1);
  jobs_visible_ = visible;
}

void chrome_host::show_edit_pane(bool visible, int x, int y, int width, int height,
                                 bool focus) noexcept {
  if (!panels_attached_ || !show_edit_pane_) return;
  show_panel(show_edit_pane_, visible, x, y, width, height, focus, y + height + 1);
  edit_visible_ = visible;
}

void chrome_host::set_edit_view(const chrome_edit_args& args) noexcept {
  if (!attached_ || !set_edit_view_) return;
  (void)set_edit_view_(const_cast<chrome_edit_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_faces_panel(const chrome_faces_args& args) noexcept {
  if (!attached_ || !set_faces_panel_) return;
  (void)set_faces_panel_(const_cast<chrome_faces_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_edit_rail(bool visible, int x, int y, int width, int height) noexcept {
  if (!panels_attached_ || !show_edit_rail_) return;
  show_panel(show_edit_rail_, visible, x, y, width, height, false, y + height + 1);
  rail_visible_ = visible;
}

void chrome_host::set_tool_bar(const chrome_tool_bar_args& args) noexcept {
  if (!transport_attached_ || !set_tool_bar_) return;
  (void)set_tool_bar_(const_cast<chrome_tool_bar_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

// The transport's island, with the tool bar in it: SetToolBar first, so
// ShowTransport builds the bar and not the clip controls. Hiding parks the
// island one client height down, as a hidden transport is.
void chrome_host::show_tool_bar(const chrome_tool_bar_args& args, int x, int y, int width, int height,
                                int client_height) noexcept {
  if (!transport_attached_ || !set_tool_bar_ || !show_transport_ || !resize_transport_) return;
  const bool visible = args.visible != 0;
  if (!visible && !tool_bar_visible_) return;
  set_tool_bar(args);
  chrome_panel_args rect{};
  rect.visible = visible ? 1 : 0;
  rect.x = visible ? x : 0;
  rect.y = visible ? y : client_height;
  rect.width = visible ? std::max(width, 1) : 1;
  rect.height = visible ? std::max(height, 1) : 1;
  if (visible && tool_bar_visible_) {
    (void)resize_transport_(&rect, static_cast<std::int32_t>(sizeof(rect)));  // a move, content kept
    return;
  }
  (void)show_transport_(&rect, static_cast<std::int32_t>(sizeof(rect)));
  tool_bar_visible_ = visible;
}

void chrome_host::notify(chrome_command id, float value) noexcept {
  if (!attached_ || !notify_) return;
  chrome_notify_args args{static_cast<std::int32_t>(id), value};
  (void)notify_(&args, static_cast<std::int32_t>(sizeof(args)));
}

bool chrome_host::attach_editor(HWND editor, HWND viewer) noexcept {
  if (!attached_ || !attach_editor_ || !layout_editor_ || !set_editor_view_ || !detach_editor_ || !editor) {
    return false;
  }
  if (editor_attached_) detach_editor();
  chrome_editor_attach_args args{};
  args.editor_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(editor));
  args.viewer_hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(viewer));
  editor_attached_ = attach_editor_(&args, static_cast<std::int32_t>(sizeof(args))) == 0;
  return editor_attached_;
}

void chrome_host::layout_editor(const chrome_editor_layout_args& args) noexcept {
  if (!editor_attached_ || !layout_editor_) return;
  (void)layout_editor_(const_cast<chrome_editor_layout_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_editor_view(const chrome_editor_view_args& args) noexcept {
  if (!editor_attached_ || !set_editor_view_) return;
  (void)set_editor_view_(const_cast<chrome_editor_view_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_editor_strip(const chrome_editor_strip_args& args) noexcept {
  if (!editor_attached_ || !set_editor_strip_) return;
  (void)set_editor_strip_(const_cast<chrome_editor_strip_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::detach_editor() noexcept {
  if (!editor_attached_) return;
  editor_attached_ = false;
  if (detach_editor_) (void)detach_editor_(nullptr, 0);
}

void chrome_host::set_trim(const chrome_trim_args& args) noexcept {
  if (!transport_attached_ || !set_trim_) return;
  (void)set_trim_(const_cast<chrome_trim_args*>(&args), static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_adjust_view(const adjust_view& view) noexcept {
  if (!panels_attached_ || !set_adjust_view_) return;
  (void)set_adjust_view_(const_cast<adjust_view*>(&view), static_cast<std::int32_t>(sizeof(view)));
}

void chrome_host::set_meta_data(bool loading, const std::string& summary,
                                const std::string& properties,
                                const std::string& streams, const meta::summary* facts,
                                std::int32_t extra_facts, const std::string& file_name) noexcept {
  if (!panels_attached_ || !set_meta_data_) return;
  chrome_meta_args args{};
  args.summary = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(summary.data()));
  args.properties = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(properties.data()));
  args.streams = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(streams.data()));
  args.summary_len = static_cast<std::int32_t>(summary.size());
  args.properties_len = static_cast<std::int32_t>(properties.size());
  args.streams_len = static_cast<std::int32_t>(streams.size());
  args.loading = loading ? 1 : 0;
  args.facts = extra_facts;
  if (facts) {
    if (facts->where) {
      args.facts |= kMetaFactWhere;
      args.where_lat = facts->where->lat;
      args.where_lon = facts->where->lon;
      if (facts->where->altitude) {
        args.facts |= kMetaFactAltitude;
        args.where_altitude_m = *facts->where->altitude;
      }
    }
    if (facts->ai_generated) args.facts |= kMetaFactAiGenerated;
    args.made_with = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(facts->made_with.data()));
    args.made_with_len = static_cast<std::int32_t>(facts->made_with.size());
  }
  args.file_name = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(file_name.data()));
  args.file_name_len = static_cast<std::int32_t>(file_name.size());
  (void)set_meta_data_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_meta_privacy(const std::string& table, bool copy_busy) noexcept {
  if (!panels_attached_ || !set_meta_privacy_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(table.data()));
  args.length = static_cast<std::int32_t>(table.size());
  args.reserved = copy_busy ? 1 : 0;
  (void)set_meta_privacy_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_ai_badge(bool visible, const chrome_rect& at, const std::string& title,
                                const std::string& evidence) noexcept {
  if (!panels_attached_ || !show_ai_badge_) return;
  const bool same_rect = at.x == ai_badge_at_.x && at.y == ai_badge_at_.y && at.width == ai_badge_at_.width &&
                         at.height == ai_badge_at_.height;
  if (ai_badge_sent_ && visible == ai_badge_visible_ &&
      (!visible || (same_rect && title == ai_badge_title_ && evidence == ai_badge_evidence_))) {
    return;
  }
  chrome_ai_badge_args args{};
  args.visible = visible ? 1 : 0;
  args.x = at.x;
  args.y = at.y;
  args.width = at.width;
  args.height = at.height;
  args.title = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(title.data()));
  args.title_len = static_cast<std::int32_t>(title.size());
  args.evidence = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(evidence.data()));
  args.evidence_len = static_cast<std::int32_t>(evidence.size());
  (void)show_ai_badge_(&args, static_cast<std::int32_t>(sizeof(args)));
  ai_badge_sent_ = true;
  ai_badge_visible_ = visible;
  ai_badge_at_ = at;
  ai_badge_title_ = title;
  ai_badge_evidence_ = evidence;
}

void chrome_host::set_tree_root(const std::string& utf8_dir) noexcept {
  if (!panels_attached_ || !set_tree_root_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(utf8_dir.data()));
  args.length = static_cast<std::int32_t>(utf8_dir.size());
  (void)set_tree_root_(&args, static_cast<std::int32_t>(sizeof(args)));
}

std::string chrome_host::take_tree_path() noexcept {
  std::string out;
  return take_parked_text(out) ? out : std::string{};
}

bool chrome_host::take_parked_text(std::string& out) noexcept {
  out.clear();
  if (!panels_attached_ || !take_tree_path_) return false;
  // A path, or a comment of at most meta::kMaxCommentBytes; a longer one does
  // not fit and is refused (-1) rather than cut.
  try {
    std::string buf(128u << 10, '\0');  // PR 56: a keymap pack fits (256 bindings)
    chrome_table_args args{};
    args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buf.data()));
    args.length = static_cast<std::int32_t>(buf.size());
    const int n = take_tree_path_(&args, static_cast<std::int32_t>(sizeof(args)));
    if (n < 0 || n >= static_cast<int>(buf.size())) return false;
    buf.resize(static_cast<std::size_t>(n));
    out = std::move(buf);
    return true;
  } catch (...) {
    return false;
  }
}

bool chrome_host::set_meta_edit(std::int32_t rating, const std::string& comment,
                                std::int32_t flags) noexcept {
  if (!panels_attached_ || !set_meta_edit_) return false;
  chrome_meta_edit_args args{};
  args.comment = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(comment.data()));
  args.comment_len = static_cast<std::int32_t>(comment.size());
  args.rating = rating;
  args.flags = flags;
  // S_FALSE (1): Esc closed the pane's confirmation and nothing else.
  return set_meta_edit_(&args, static_cast<std::int32_t>(sizeof(args))) == 1;
}

void chrome_host::apply_rate(float rate) noexcept {
  if (!attached_ || !apply_rate_) return;
  chrome_rate_args args{};
  args.rate = rate;
  (void)apply_rate_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::apply_audio(float volume, bool muted, std::uint32_t track) noexcept {
  if (!attached_ || !apply_audio_) return;
  chrome_audio_args args{};
  args.volume = volume;
  args.muted = muted ? 1 : 0;
  args.track = static_cast<std::int32_t>(track);
  (void)apply_audio_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_command_table(const std::string& utf8) noexcept {
  if (!attached_ || !set_command_table_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(utf8.data()));
  args.length = static_cast<std::int32_t>(utf8.size());
  (void)set_command_table_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_drag_paths(const std::string& utf8_lines, bool own_drag) noexcept {
  if (!attached_ || !set_drag_paths_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(utf8_lines.data()));
  args.length = static_cast<std::int32_t>(utf8_lines.size());
  args.reserved = own_drag ? 1 : 0;
  (void)set_drag_paths_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_recent_folders(const std::string& utf8_lines) noexcept {
  if (!attached_ || !set_recent_folders_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(utf8_lines.data()));
  args.length = static_cast<std::int32_t>(utf8_lines.size());
  (void)set_recent_folders_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::set_keymap_report(const std::string& json) noexcept {
  if (!attached_ || !set_keymap_report_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(json.data()));
  args.length = static_cast<std::int32_t>(json.size());
  (void)set_keymap_report_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_hint(const std::string& utf8) noexcept {
  if (!attached_ || !show_hint_) return;
  chrome_table_args args{};
  args.utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(utf8.data()));
  args.length = static_cast<std::int32_t>(utf8.size());
  (void)show_hint_(&args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::show_popup(chrome_popup kind, std::int32_t mode_mask) noexcept {
  if (!attached_ || !show_popup_) return;
  chrome_popup_args args{};
  args.kind = static_cast<std::int32_t>(kind);
  args.mode_mask = mode_mask;
  (void)show_popup_(&args, static_cast<std::int32_t>(sizeof(args)));
}

bool chrome_host::share_menu(HWND window, std::int32_t target, std::int32_t from,
                             const std::string& files_json) noexcept {
  if (!attached_ || !share_menu_ || !window || files_json.empty()) return false;
  // chrome_share_args, then the UTF-8 JSON; mirrored by IslandHost.ShareMenu.
  chrome_share_args args{};
  args.hwnd = static_cast<std::int64_t>(reinterpret_cast<std::intptr_t>(window));
  args.target = target;
  args.from = from;
  args.bytes = static_cast<std::int32_t>(files_json.size());
  std::vector<std::uint8_t> buf(sizeof(args) + files_json.size());
  std::memcpy(buf.data(), &args, sizeof(args));
  std::memcpy(buf.data() + sizeof(args), files_json.data(), files_json.size());
  return share_menu_(buf.data(), static_cast<std::int32_t>(buf.size())) == 0;
}

void chrome_host::show_import(std::int32_t kind, const std::string& paths_json) noexcept {
  if (!attached_ || !show_import_) return;
  // { int32 kind; int32 byte count; UTF-8 JSON }, mirrored by IslandHost.ShowImport.
  std::vector<std::uint8_t> buf(8 + paths_json.size());
  const auto len = static_cast<std::int32_t>(paths_json.size());
  std::memcpy(buf.data(), &kind, 4);
  std::memcpy(buf.data() + 4, &len, 4);
  if (!paths_json.empty()) std::memcpy(buf.data() + 8, paths_json.data(), paths_json.size());
  (void)show_import_(buf.data(), static_cast<std::int32_t>(buf.size()));
}

bool chrome_host::show_collections(std::int32_t kind, const std::string& json) noexcept {
  if (!attached_ || !show_collections_) return false;
  // { int32 kind; int32 byte count; UTF-8 JSON }, mirrored by IslandHost.ShowCollections.
  // 0 back: the sheet opened.
  std::vector<std::uint8_t> buf(8 + json.size());
  const auto len = static_cast<std::int32_t>(json.size());
  std::memcpy(buf.data(), &kind, 4);
  std::memcpy(buf.data() + 4, &len, 4);
  if (!json.empty()) std::memcpy(buf.data() + 8, json.data(), json.size());
  return show_collections_(buf.data(), static_cast<std::int32_t>(buf.size())) == 0;
}

bool chrome_host::show_geotag(const std::string& json) noexcept {
  if (!attached_ || !show_geotag_) return false;
  // { int32 byte count; UTF-8 JSON }, mirrored by IslandHost.ShowGeotag.
  std::vector<std::uint8_t> buf(4 + json.size());
  const auto len = static_cast<std::int32_t>(json.size());
  std::memcpy(buf.data(), &len, 4);
  if (!json.empty()) std::memcpy(buf.data() + 4, json.data(), json.size());
  return show_geotag_(buf.data(), static_cast<std::int32_t>(buf.size())) == 0;
}

bool chrome_host::show_addon(std::int32_t family, std::int32_t kind,
                             const std::string& json) noexcept {
  if (!attached_ || !show_addon_) return false;
  // { int32 family; int32 kind; int32 byte count; UTF-8 JSON }, mirrored by
  // IslandHost.ShowAddon. 0 back: the add-on ran it.
  std::vector<std::uint8_t> buf(12 + json.size());
  const auto len = static_cast<std::int32_t>(json.size());
  std::memcpy(buf.data(), &family, 4);
  std::memcpy(buf.data() + 4, &kind, 4);
  std::memcpy(buf.data() + 8, &len, 4);
  if (!json.empty()) std::memcpy(buf.data() + 12, json.data(), json.size());
  return show_addon_(buf.data(), static_cast<std::int32_t>(buf.size())) == 0;
}

bool chrome_host::run_addon_command(const std::string& addon, const std::string& id,
                                    const std::string& json) noexcept {
  if (!attached_ || !run_addon_command_) return false;
  // Three UTF-8 strings, each NUL-terminated, mirrored by IslandHost.RunAddonCommand.
  std::vector<std::uint8_t> buf;
  buf.reserve(addon.size() + id.size() + json.size() + 3);
  for (const std::string* part : {&addon, &id, &json}) {
    buf.insert(buf.end(), part->begin(), part->end());
    buf.push_back(0);
  }
  return run_addon_command_(buf.data(), static_cast<std::int32_t>(buf.size())) == 0;
}

chrome_host::addon_screen_opened chrome_host::open_addon_screen(const std::string& addon,
                                                                const std::string& screen) noexcept {
  if (!attached_ || !open_addon_screen_) return addon_screen_opened::none;
  // Two UTF-8 strings, each NUL-terminated, mirrored by IslandHost.OpenAddonScreen.
  std::vector<std::uint8_t> buf;
  buf.reserve(addon.size() + screen.size() + 2);
  for (const std::string* part : {&addon, &screen}) {
    buf.insert(buf.end(), part->begin(), part->end());
    buf.push_back(0);
  }
  switch (open_addon_screen_(buf.data(), static_cast<std::int32_t>(buf.size()))) {
    case 0: return addon_screen_opened::window;
    case 1: return addon_screen_opened::settings_page;
    default: return addon_screen_opened::none;
  }
}

bool chrome_host::offer_addon(const std::string& path_utf8) noexcept {
  if (!attached_ || !offer_addon_ || path_utf8.empty()) return false;
  // { int32 byte count; UTF-8 path }, mirrored by IslandHost.OfferAddon.
  std::vector<std::uint8_t> buf(4 + path_utf8.size());
  const auto len = static_cast<std::int32_t>(path_utf8.size());
  std::memcpy(buf.data(), &len, 4);
  std::memcpy(buf.data() + 4, path_utf8.data(), path_utf8.size());
  return offer_addon_(buf.data(), static_cast<std::int32_t>(buf.size())) == 0;
}

bool chrome_host::show_canvas_menu(std::int32_t x, std::int32_t y) noexcept {
  if (!attached_ || !show_canvas_menu_) return false;
  // Two int32 fields, mirrored by IslandHost.ShowCanvasMenu.
  std::int32_t args[] = {x, y};
  return show_canvas_menu_(args, static_cast<std::int32_t>(sizeof(args))) == 0;
}

void chrome_host::navigate_gallery(std::int32_t direction, std::int32_t index) noexcept {
  if (!attached_ || !navigate_gallery_) return;
  // Two int32 fields, mirrored by ChromeGalleryNavigationArgs in the island.
  std::int32_t args[] = {direction, index};
  (void)navigate_gallery_(args, static_cast<std::int32_t>(sizeof(args)));
}

gallery_search_answer chrome_host::gallery_search(gallery_search_action action,
                                                  std::int32_t arg) noexcept {
  if (!attached_ || !gallery_attached_ || !gallery_search_) return gallery_search_answer::declined;
  // Two int32 fields: action and its argument. Back: a gallery_search_answer
  // (an HRESULT from a failed call counts as declined).
  std::int32_t args[] = {static_cast<std::int32_t>(action), arg};
  const std::int32_t hr = gallery_search_(args, static_cast<std::int32_t>(sizeof(args)));
  switch (hr) {
    case 0: return gallery_search_answer::took;
    case 2: return gallery_search_answer::needs_gallery;
    default: return gallery_search_answer::declined;
  }
}

bool chrome_host::gallery_grid(gallery_grid_model& out, std::uint32_t capacity) noexcept {
  out = {};
  if (!attached_ || !gallery_attached_ || !gallery_grid_ || capacity == 0 ||
      capacity > static_cast<std::uint32_t>(INT32_MAX)) {
    return false;
  }
  try {
    std::vector<std::int32_t> items(capacity);
    std::vector<std::int32_t> starts(capacity);
    chrome_gallery_grid_args args{};
    args.capacity = static_cast<std::int32_t>(capacity);
    args.items = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(items.data()));
    args.starts = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(starts.data()));
    // 0: filled; 1: no groups drawn; an HRESULT from a failed call: none either.
    if (gallery_grid_(&args, static_cast<std::int32_t>(sizeof(args))) != 0) return false;
    if (args.count <= 0 || args.count > args.capacity || args.start_count <= 0 ||
        args.start_count > args.count) {
      return false;
    }
    items.resize(static_cast<std::size_t>(args.count));
    out.items = std::move(items);
    out.starts.reserve(static_cast<std::size_t>(args.start_count));
    for (std::int32_t i = 0; i < args.start_count; ++i) {
      const std::int32_t s = starts[static_cast<std::size_t>(i)];
      // Ascending from 0 and inside the shown photos, or the grid is not trusted.
      if (s < 0 || s >= args.count || (i == 0 ? s != 0 : s <= starts[static_cast<std::size_t>(i) - 1])) {
        out = {};
        return false;
      }
      out.starts.push_back(static_cast<std::size_t>(s));
    }
    out.columns = std::max(0, args.columns);
    return true;
  } catch (...) {  // std::bad_alloc: the keys keep the uniform grid
    out = {};
    return false;
  }
}

void chrome_host::scale_gallery(std::int32_t direction, std::int32_t index) noexcept {
  if (!attached_ || !scale_gallery_) return;
  // Same two-int32 payload as gallery navigation: direction and selection.
  std::int32_t args[] = {direction, index};
  (void)scale_gallery_(args, static_cast<std::int32_t>(sizeof(args)));
}

void chrome_host::apply_browse(std::int32_t folder_cursor, std::int32_t moves,
                               const std::string& crumbs, bool finding,
                               const std::string& query) noexcept {
  if (!attached_ || !apply_browse_) return;
  chrome_browse_args args{};
  args.folder_cursor = folder_cursor;
  args.can_go_up = moves;
  args.crumbs_bytes = static_cast<std::int32_t>(crumbs.size());
  args.query_bytes = finding ? static_cast<std::int32_t>(query.size()) : -1;
  args.crumbs_utf8 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(crumbs.data()));
  args.query_utf8 = finding ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(query.data()))
                            : 0;
  (void)apply_browse_(&args, static_cast<std::int32_t>(sizeof(args)));
}

bool chrome_host::pre_translate(MSG* msg) noexcept {
  if (!attached_ || !pre_translate_ || !msg) return false;
  return pre_translate_(msg) != FALSE;
}

bool chrome_host::navigate_focus(bool reverse) noexcept {
  if (!attached_ || !navigate_) return false;
  chrome_navigate_args args{};
  args.reverse = reverse ? 1 : 0;
  return navigate_(&args, static_cast<std::int32_t>(sizeof(args))) == 0;
}

void chrome_host::detach() noexcept {
  // Before any island goes: a static FocusManager.GotFocus handler firing
  // into a half-disposed island is a XAML fail-fast at exit.
  if ((attached_ || filmstrip_attached_ || gallery_attached_ || transport_attached_ ||
       panels_attached_) &&
      begin_detach_) {
    (void)begin_detach_(nullptr, 0);
  }
  detach_editor();  // PR 30: before the panes (and the bar it borrows the runtime from)
  if (panels_attached_ && detach_panels_) {
    (void)detach_panels_(nullptr, 0);
    panels_attached_ = false;
    meta_visible_ = false;
    tree_visible_ = false;
    adjust_visible_ = false;
    jobs_visible_ = false;
    edit_visible_ = false;
    rail_visible_ = false;
    ai_badge_visible_ = false;
    ai_badge_sent_ = false;
  }
  if (transport_attached_ && detach_transport_) {
    (void)detach_transport_(nullptr, 0);
    transport_attached_ = false;
    transport_visible_ = false;
    tool_bar_visible_ = false;
  }
  if (gallery_attached_ && detach_gallery_) {
    (void)detach_gallery_(nullptr, 0);
    gallery_attached_ = false;
    gallery_visible_ = false;
  }
  if (filmstrip_attached_ && detach_filmstrip_) {
    (void)detach_filmstrip_(nullptr, 0);
    filmstrip_attached_ = false;
    filmstrip_visible_ = false;
  }
  if (attached_ && detach_) {
    (void)detach_(nullptr, 0);
    attached_ = false;
  }
  pre_translate_ = nullptr;
}

void chrome_host::shutdown_for_exit() noexcept {
  join_preload();
  if (attached_ || filmstrip_attached_ || gallery_attached_ || transport_attached_ ||
      panels_attached_) {
    detach();
  }
  if (!shutdown_for_exit_) return;
  const int rc = shutdown_for_exit_(nullptr, 0);
  // Not silent: a live source here means an island skipped detach, which is
  // exactly the shape of the exit fail-fast this path exists to prevent.
  if (rc == 1) MV_LOG_WARN("chrome: XAML left running at exit; an island was not detached");
  else if (rc != 0) MV_LOG_WARN("chrome: ShutdownForExit failed (%d)", rc);
}

}  // namespace mv::shell

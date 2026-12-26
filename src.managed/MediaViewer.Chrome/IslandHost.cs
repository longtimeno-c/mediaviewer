// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using Windows.Foundation;
using Windows.Graphics;
using Windows.UI;

namespace MediaViewer.Chrome;

/// <summary>
/// hostfxr entry points. Each method is the default component signature
/// <c>(IntPtr arg, int sizeBytes) -> int</c> so native code does not have to
/// name a custom delegate type.
/// </summary>
/// <remarks>
/// Pixels never cross this line. The island is command-bar chrome; pan/zoom
/// stay on the native window procedure (docs/design/02, docs/design/14).
/// </remarks>
public static partial class IslandHost
{
    internal const int AttachArgsSize = 40;
    internal const int ResizeArgsSize = 16;
    internal const int FilmstripArgsSize = 48;
    internal const int ShowArgsSize = 16;
    internal const int FlagsArgsSize = 8;
    internal const int RateArgsSize = 8;
    internal const int AudioArgsSize = 16;

    internal static class Command
    {
        public const int Open = 1;
        public const int Fit = 2;
        public const int OneToOne = 3;
        public const int ZoomIn = 4;
        public const int ZoomOut = 5;
        public const int ZoomPreset = 6;
        public const int Overlay = 7;
        public const int SelectItem = 8;
        public const int Prev = 9;
        public const int Next = 10;
        public const int OpenFolder = 11;
        public const int ToggleGallery = 12;
        public const int CloseGallery = 13;
        public const int GalleryActivate = 14;
        public const int SetSettings = 15;
        public const int FolderReady = 16;
        public const int ToggleFilmstrip = 17;
        public const int VideoActive = 18;
        public const int SetRate = 19;
        public const int FocusChanged = 20;
        // Notifications added after the command table filled the low ids.
        public const int Popup = 1000;
        public const int Rebind = 1001;
        public const int ResetKeys = 1002;
        public const int UpdateRestart = 1003;  // PR 8: chrome, not a keyed command
        // PR 9. TreeOpen: native pulls the chosen folder with TakeTreePath.
        // SetSort: arg is the packed order (key in bits 0-2, descending in bit 3).
        public const int TreeOpen = 1004;
        public const int SetSort = 1005;
        // PR 10: the export dialog was confirmed; arg is the packed choice
        // (edit_session.h pack_export). Cancel sends nothing.
        public const int Export = 1006;
        // PR 26 folder tiles.
        public const int OpenSubfolder = 1007;
        public const int OpenCrumb = 1008;
        public const int GalleryColumns = 1009;
        public const int FolderUp = 115;  // mirrors command_id::folder_up
        // docs/design/16 "Folder navigation" / "Drag and drop into folders".
        public const int FolderBack = 228;     // command_id::folder_back
        public const int FolderForward = 229;  // command_id::folder_forward
        public const int NewFolder = 230;      // command_id::new_folder
        public const int PasteFiles = 231;     // command_id::paste_files
        // docs/plans/albums.md (#819): the Collections sheet (IslandHost.Collections.cs).
        public const int OpenCollections = 233;  // command_id::open_collections
        public const int AddToAlbum = 234;       // command_id::add_to_album
        public const int AlbumFromFolder = 235;  // command_id::album_from_folder
        public const int ViewModeCycle = 237;  // command_id::view_mode_cycle (#581)
        public const int ClearoutOpen = 238;   // command_id::clearout_open (#832)
        public const int ClearoutReview = 244; // command_id::clearout_review: arg 1 on, 0 off, 2 off + leave the list
        // Milestone G: arg 1/0 = the Import add-on is loaded / absent (its
        // commands exist only while it is). OpenPath: native pulls the path
        // with TakeTreePath and opens it in the viewer.
        public const int AddonState = 1010;
        public const int OpenPath = 1011;
        public const int HomeColour = 1016;
        // Issue #408: the theme's other tokens and the built-in's ground for the
        // native empty window, sent before HomeColour, which publishes them
        // (chrome_host.h chrome_cmd_home_surface .. home_effect_size).
        public const int HomeSurface = 1070;
        public const int HomeTitle = 1071;
        public const int HomeBody = 1072;
        public const int HomeHairline = 1073;
        public const int HomeAccent = 1074;
        public const int HomeEffect = 1075;
        public const int HomeEffectRgb = 1076;
        public const int HomeEffectIntensity = 1077;
        public const int HomeEffectSpeed = 1078;
        public const int HomeEffectSize = 1079;
        public const int HomeGroundInput = 1080;
        // The filmstrip hint card's "Got it" (chrome_cmd_hint_learned,
        // IslandHost.HintNotice.cs). Not in Checksum, as the Home ids are not.
        public const int HintLearned = 1081;
        // Issue #429: a page sidebar row was clicked; arg is the page
        // (chrome_cmd_select_page). Not in Checksum, as HintLearned is not.
        public const int SelectPage = 1082;
        // Issue #429: an image opened (chrome_cmd_image_opened); native reads its page count.
        public const int ImageOpened = 1083;
        // Issue #38: arg 1 while a scrub or the More flyout holds the transport
        // up, 0 when it lets go (chrome_cmd_transport_hold).
        public const int TransportHold = 1017;
        // The transport row's natural width in DIPs; native sizes the bar to
        // it (chrome_cmd_transport_width).
        public const int TransportWidth = 1018;
        // PR 12: the comment field was committed (native pulls the text with
        // TakeTreePath, as for OpenPath); Revert puts the file's fields back.
        public const int MetaComment = 1012;
        public const int MetaRevert = 1013;
        // PR 14: the clip tools flyout was confirmed; arg is the packed choice
        // (trim_state.h pack_clip_choice). PR 13: the drain saw a keyframe
        // index answer; arg is its request id (chrome_host.h).
        public const int ClipTool = 1014;
        public const int ClipIndex = 1015;
        // Command-table ids the island can post (commands.h).
        public const int Clipping = 46;
        public const int Fullscreen = 41;
        public const int Help = 75;
        public const int RevealInExplorer = 80;
        public const int OpenSettings = 84;
        // Issue #220: the file and Go commands the Open and View flyouts post
        // (IslandHost.FileMenu.cs; chrome_host.h pins each).
        public const int First = 22;
        public const int Last = 23;
        public const int ToggleMark = 61;
        public const int CopyToPick = 65;
        public const int MoveToPick = 67;
        public const int DeleteToRecycleBin = 68;
        public const int SlideshowStart = 69;
        public const int CopyPath = 147;
        public const int CopyFlattened = 148;
        public const int Share = 149;
        // Issue #614: Ctrl+P's Print… (the photo on screen, or the marks as a sheet).
        public const int Print = 184;
        // Keyed commands the View menu and the panes' close buttons also send
        // (mirrors command_id; chrome_host.h pins both with static_asserts).
        public const int FolderTree = 78;
        public const int MetadataPane = 92;
        // PR 11: the adjust pane's close button (the Shift+A command) and its
        // sliders, which carry their value (commands.h adjust_*).
        public const int AdjustPane = 118;
        public const int AdjustExposure = 119;
        public const int AdjustContrast = 120;
        public const int AdjustSaturation = 121;
        public const int AdjustTemperature = 122;
        public const int AdjustTint = 123;
        public const int AdjustReset = 124;
        // The full Adjust list (docs/plans/edit-adjust.md slice 1): sliders in
        // edit::adjust_param order from highlights, then a section's Auto and
        // Reset, whose arg is the edit::adjust_section.
        public const int AdjustHighlights = 185;
        public const int AdjustShadows = 186;
        public const int AdjustWhites = 187;
        public const int AdjustBlacks = 188;
        public const int AdjustVibrance = 189;
        public const int AdjustMono = 190;
        public const int AdjustMonoFilter = 191;
        public const int AdjustMonoTone = 192;
        public const int AdjustVignette = 193;
        public const int AdjustVignetteRadius = 194;
        public const int AdjustVignetteSoftness = 195;
        public const int AdjustAuto = 196;
        public const int AdjustResetSection = 197;
        // Slice 2: Levels, edit::adjust_param order from levels_black; a
        // curve goes as parked "channel\tx,y;x,y" (chrome_cmd_adjust_curve).
        public const int AdjustLevelsBlack = 198;
        public const int AdjustCurve = 1090;
        // Slice 3: AdjustPick's arg is mode * 1000 + (red-eye size + 100);
        // AdjustParam sends parked "param\tvalue" (selective colour).
        public const int AdjustPick = 210;
        public const int AdjustOpenEyes = 211;  // slice 6
        // docs/plans/edit-refresh.md S1: the right column a step (40) wider or
        // narrower. No default key; the View menu sends them.
        public const int PaneWider = 213;
        public const int PaneNarrower = 214;
        // docs/plans/edit-refresh.md S2: the Edit header's ✦ Auto (one undo
        // step; again right after takes it back). No default key.
        public const int AutoEnhance = 215;
        // docs/plans/edit-refresh.md S3: the canvas tools (shell/canvas_tool.h).
        // Keyed in tool mode ([ ] size, Ctrl+Z / Ctrl+Shift+Z one stroke or fix,
        // Backspace / Delete clear, Enter apply, Space held pans); B arms the
        // brush on a still; red-eye, Extend and Faces ship unbound.
        public const int ToolSmaller = 216;
        public const int ToolBigger = 217;
        public const int ToolUndo = 218;
        public const int ToolRedo = 219;
        public const int ToolClear = 220;
        public const int ToolApply = 221;
        public const int ToolPan = 222;
        public const int ToolPanRelease = 223;
        public const int ToolBrush = 224;
        public const int ToolRedEye = 225;
        public const int ToolExtend = 226;
        public const int ToolFaces = 227;
        // The context bar (IslandHost.ToolBar.cs, chrome_host.h). CanvasTool: arg
        // >= 0 arms a tool, tool * 1000 + size (0 keeps the tool's own; tool 0
        // puts it down); arg < 0 is a bar button, -(ToolBarAction + 1).
        // ToolSizeSet: DIP. ToolEraseSet: 1 erase, 0 paint.
        public const int CanvasTool = 1096;
        public const int ToolSizeSet = 1097;
        public const int ToolEraseSet = 1098;
        public const int AdjustParam = 1091;
        public const int AdjustPrompt = 1092;  // slice 5b: parked UTF-8 request
        // Slice 7: the Remove brush: 0 the last stroke off, 1 all, 2 Remove.
        public const int AdjustBrush = 1093;
        // docs/plans/edit-refresh.md S2 (chrome_host.h): the Edit header's own
        // height in DIPs; the column edge's state, native to the island through
        // Notify (0 idle, 1 hot, 2 drag); the theme's narrowest inspector, DIPs.
        public const int EditStripHeight = 1094;
        public const int PaneEdgeState = 1095;
        public const int InspectorMin = 1099;
        // docs/plans/edit-refresh.md S8: the Faces panel's controls
        // (IslandHost.Faces.cs), arg = shell::pack_faces_op.
        public const int Faces = 1109;  // after the Video Editor look's 1100-1108
        // docs/plans/desktop-client.md: a pairing worked or a server was forgotten
        // (IslandHost.Remote.cs); native pins or unpins it with the folders.
        public const int RemoteChanged = 1110;
        // Open > Home: back to the welcome card, nothing open (owner 2026-11-18).
        public const int GoHome = 1111;
        // One click on a folder tile selects it (arg: its index); two open it.
        public const int FolderCursor = 1112;
        // Issue #813: the geotag sheet wrote or undid locations; the files it
        // changed are parked, one per line (IslandHost.Geotag.cs).
        public const int GeotagChanged = 1113;
        // #604 What this file reveals (IslandHost.Privacy.cs): Remove one kind in
        // place (arg: meta::privacy_kind), and Save a copy without these.
        public const int PrivacyRemove = 1140;
        public const int PrivacyCopy = 1141;
        // PR 12: the pane's stars post the rating keys' ids (commands.h
        // set_rating_0..5); 0 clears.
        public const int SetRating0 = 127;
        // PR 13 / 14 keyed commands the transport and the Jobs pane also send.
        public const int TrimMode = 134;
        public const int TrimKeyframe = 139;
        public const int TrimReencode = 140;
        public const int JobsPane = 143;
        public const int ClipToolsFlyout = 144;
        // PR 29 (docs/design/20): the Edit workspace. EditTab: arg is the tab
        // (shell::edit_tab); EditAction: arg is an EditActions value. The
        // keyed ids below are what the strip and the Crop / Trim panes send
        // (chrome_host.h pins each).
        public const int EditTab = 1019;
        public const int EditAction = 1020;
        // PR 29 (owner): every tag editable. MetaTags: native pulls the parked
        // edits (tab-separated "S key value" / "R key" lines); MetaDate: the parked date,
        // or arg 1 to remove every date-taken tag.
        public const int MetaTags = 1021;
        public const int MetaDate = 1022;
        // PR 30 (docs/design/21): the Video Editor window. EditorSeek: arg is the
        // program time in ms (and selects the piece there); EditorAction: arg
        // is an EditorActions value (chrome_editor_action).
        public const int EditorSeek = 1023;
        public const int EditorAction = 1024;
        // The Video Editor's light and colour (chrome_cmd_editor_light_*):
        // one id per slider from 1100 (arg the value), 1105 a drag (1 start, 0 end).
        public const int EditorLightExposure = 1100;
        public const int EditorLightContrast = 1101;
        public const int EditorLightSaturation = 1102;
        public const int EditorLightTemperature = 1103;
        public const int EditorLightTint = 1104;
        public const int EditorLightDrag = 1105;
        // Its sound: volume 1106, fade in 1107, fade out 1108 (ms).
        public const int EditorSoundVolume = 1106;
        public const int EditorSoundFadeIn = 1107;
        public const int EditorSoundFadeOut = 1108;
        // Drag-out (IslandHost.DragDrop.cs). DragItems: a cell starts a drag,
        // arg is its folder index; native answers inside the call with
        // SetDragPaths. DragEnded: that drag finished. OpenRecent: arg is the
        // row of Open > Recent folders (SetRecentFolders).
        public const int DragItems = 1025;
        public const int DragEnded = 1026;
        public const int OpenRecent = 1027;
        // A piece's edge dragged: EditorTrimGrab arg is index * 2 + edge (0 in,
        // 1 out), or -1 to let go; EditorTrimTo arg is the edge's source ms.
        public const int EditorTrimGrab = 1028;
        public const int EditorTrimTo = 1029;
        // A document's "Open in <app>" (docs/design/20): arg is the row of the
        // apps SetEditView listed, -1 the default.
        public const int OpenInApp = 1030;
        // Issue #214: the transport's More flyout. Native owns these, as it
        // owns the rate, and pushes them back with ApplyAudio. VideoVolume:
        // arg 0..1; VideoMuted: arg 1 / 0; VideoTrack: arg is the track
        // index; VideoLoop: arg is a LoopActions value (chrome_loop_action).
        public const int VideoVolume = 1031;
        public const int VideoMuted = 1032;
        public const int VideoTrack = 1033;
        public const int VideoLoop = 1034;
        // docs/design/25 PR 56: Settings applied a keymap pack; native pulls the
        // pack's JSON with TakeTreePath (chrome_cmd_apply_keymap). Not in
        // Checksum: chrome_command_checksum() does not list it either.
        public const int ApplyKeymap = 1050;
        // Issue #210: the rename popup's Enter; native takes the parked name.
        public const int Rename = 1035;
        // Issue #413: the gallery's shift-click range; native takes the parked
        // indices (arg: the anchor, still selected).
        public const int GalleryRange = 1036;
        public const int RotateCcw = 96;
        public const int RotateCw = 97;
        public const int FlipHorizontal = 98;
        public const int FlipVertical = 99;
        public const int CropMode = 100;
        public const int CropCommit = 101;
        public const int ExportImage = 112;
        public const int UndoEdit = 113;
        public const int ResetEdits = 114;
        public const int TrimIn = 135;
        public const int TrimOut = 136;
        public const int TrimClear = 137;
        public const int TrimPreview = 138;
        public const int ClipSplit = 145;
        public const int TrimRemoveMiddle = 146;
        public const int EditWorkspace = 150;
        public const int CropAspectSet = 155;      // arg: preset, + 16 portrait
        public const int CropStraightenSet = 156;  // arg: degrees
        // Keyed commands the island never sends, only names the key of (KeyOf).
        public const int SkimBack = 34;
        public const int SkimForward = 35;
        public const int Zoom200 = 39;
        public const int Zoom400 = 40;
        public const int CropAspectCycle = 151;
        public const int CropAspectSwap = 152;
        public const int ShowOriginal = 153;
        public const int SearchOpen = 157;
        public const int KindFilterSet = 174;      // arg: 0 all, 1 photos, 2 videos, 3 RAW, 4 marked (issue #206);
                                                   // 5 picks, 6 not rejected, 7 red .. 11 purple (issue #207)

        // Mirrors chrome_command_checksum() in chrome_host.h: same constants,
        // same order, same arithmetic. Probe hands it to native for the test.
        internal static int Checksum()
        {
            int[] ids =
            {
                Open, Fit, OneToOne, ZoomIn, ZoomOut, ZoomPreset, Overlay, SelectItem, Prev, Next,
                OpenFolder, ToggleGallery, CloseGallery, GalleryActivate, SetSettings, FolderReady,
                ToggleFilmstrip, VideoActive, SetRate, FocusChanged, Popup, Rebind, ResetKeys,
                UpdateRestart, TreeOpen, SetSort, Export, OpenSubfolder, OpenCrumb, GalleryColumns, AddonState, OpenPath,
                MetaComment, MetaRevert,
                ClipTool, ClipIndex,
                EditTab, EditAction, MetaTags, MetaDate,
                EditorSeek, EditorAction,
                DragItems, DragEnded, OpenRecent,
                EditorTrimGrab, EditorTrimTo, OpenInApp,
                VideoVolume, VideoMuted, VideoTrack, VideoLoop,
                Rename, GalleryRange,
                EditStripHeight, PaneEdgeState, InspectorMin,
                CanvasTool, ToolSizeSet, ToolEraseSet,
                Faces, RemoteChanged, GoHome, FolderCursor,
                GeotagChanged,
            };
            unchecked
            {
                int h = 17;
                foreach (int id in ids) h = h * 31 + id;
                return h;
            }
        }
    }

    // Mirrors mv::shell::focus_kind (key_router.h).
    internal static class FocusKind
    {
        public const int CommandBar = 1;
        public const int Filmstrip = 2;
        public const int Gallery = 3;
        public const int Transport = 4;
        public const int Text = 5;
        // PR 9: the metadata pane or the folder tree holds focus (docs/design/16 "Pane").
        public const int Pane = 6;
    }

    // IslandWindow asks for the pane islands by these ids (past the focus kinds).
    // Mirrors kPaneIslandIds (chrome_host.h): native classifies focus in any of
    // them as FocusKind.Pane, so a pane left out here runs viewer commands (#213).
    internal const int PaneMetaIsland = 6;
    internal const int PaneTreeIsland = 7;
    internal const int PaneAdjustIsland = 8;
    internal const int PaneEditIsland = 9;
    internal const int PaneJobsIsland = 10;
    // docs/plans/edit-refresh.md S2: the Edit workspace's icon rail.
    internal const int PaneRailIsland = 11;

    // Mirrors mv::shell::view_settings. The native side owns the file; the
    // menu is a view of it, pushed in by ApplySettings so a T keypress and the
    // checkmarks cannot drift apart.
    internal static class SettingFlag
    {
        public const int FilmstripForFolder = 1 << 0;
        public const int FilmstripForImage = 1 << 1;
        public const int Wrap = 1 << 2;
        public const int StickyZoom = 1 << 3;
        // Bits 4-6 were the canvas background, removed by issue #408 (settings.h).
        // [update] auto_check, not a view setting (update_guard.h kChromeFlagUpdateAutoCheck).
        public const int UpdateAutoCheck = 1 << 8;
        // [telemetry] enabled / asked (telemetry.h kChromeFlagTelemetry*).
        // Consent, default off. Asked records that the first-run screen has
        // been answered - either way. Asked is not consent (docs/design/13 Part 3).
        public const int Telemetry = 1 << 9;
        public const int TelemetryAsked = 1 << 10;
        // [update] channel = preview (update_guard.h kChromeFlagUpdatePreview).
        public const int UpdatePreview = 1 << 11;
        // Set = folders list the kind (settings.h kSettingShow*). Off by default.
        public const int ShowAudio = 1 << 12;
        public const int ShowDocuments = 1 << 13;
        // #345: set = the AI badge is hidden (settings.h kSettingHideAiBadge), so
        // it is on by default and in every word saved before the bit existed.
        public const int HideAiBadge = 1 << 14;
    }

    // Telemetry is absent from this initial word on purpose: until native
    // pushes the real settings in, the chrome assumes off (docs/design/13).
    // Packed sort order (key in bits 0-2: name, modified, size, type, date taken;
    // descending in bit 3). Native owns it; the menu and Settings are a view of it.
    private static int _sortPacked;
    // Issue #206: the kind filter native applied (bits 8-10 of the pushed sort word).
    private static int _kindFilter;

    private static int _settingFlags = SettingFlag.FilmstripForFolder | SettingFlag.Wrap | SettingFlag.UpdateAutoCheck;

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void NativeCommand(IntPtr context, int command, float arg);

    private static DispatcherQueueController? _dispatcher;
    private static WindowsXamlManager? _xaml;
    private static DesktopWindowXamlSource? _source;
    private static NativeCommand? _onCommand;
    private static IntPtr _context;

    public static int Probe(IntPtr arg, int sizeBytes)
    {
        // With a 4-byte buffer, also report the command-id checksum so the
        // native test can prove both sides number the wire the same way.
        if (arg != IntPtr.Zero && sizeBytes >= 4) Marshal.WriteInt32(arg, Command.Checksum());
        if (Marshal.SizeOf<ChromeAttachArgs>() != AttachArgsSize) return -2;
        if (Marshal.SizeOf<ChromeResizeArgs>() != ResizeArgsSize) return -3;
        if (Marshal.SizeOf<ChromeFilmstripArgs>() != FilmstripArgsSize) return -4;
        if (Marshal.SizeOf<ChromeShowArgs>() != ShowArgsSize) return -5;
        if (Marshal.SizeOf<ChromeFlagsArgs>() != FlagsArgsSize) return -6;
        if (Marshal.SizeOf<ChromeRateArgs>() != RateArgsSize) return -7;
        if (Marshal.SizeOf<ChromePopupArgs>() != PopupArgsSize) return -8;
        if (Marshal.SizeOf<ChromeTableArgs>() != TableArgsSize) return -9;
        if (Marshal.SizeOf<ChromePanelArgs>() != PanelArgsSize) return -10;
        if (Marshal.SizeOf<ChromeMetaArgs>() != MetaDataArgsSize) return -11;
        if (Marshal.SizeOf<ChromeMetaEditArgs>() != MetaEditArgsSize) return -12;
        return AttachArgsSize;
    }

    /// <summary>
    /// The island's top-level bridge window. In: int32 island (FocusKind),
    /// int32 reserved. Out: int64 HWND at offset 8 (0 if not attached).
    /// Native caches these at attach and classifies GetFocus() with IsChild,
    /// so focus is never read from a notification that can go stale.
    /// </summary>
    public static int IslandWindow(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 16) return unchecked((int)0x80070057);
            int island = Marshal.ReadInt32(arg);
            DesktopWindowXamlSource? source = island switch
            {
                FocusKind.CommandBar => _source,
                FocusKind.Filmstrip => _filmstrip,
                FocusKind.Gallery => _gallery,
                FocusKind.Transport => _transport,
                PaneMetaIsland => _metaPane,
                PaneTreeIsland => _tree,
                PaneAdjustIsland => _adjustPane,
                PaneEditIsland => _editPane,
                PaneJobsIsland => _jobsPane,
                PaneRailIsland => _editRail,
                _ => null,
            };
            long hwnd = source?.SiteBridge is null
                ? 0
                : (long)Win32Interop.GetWindowFromWindowId(source.SiteBridge.WindowId);
            Marshal.WriteInt64(arg, 8, hwnd);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int Attach(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < AttachArgsSize) return unchecked((int)0x80070057);

            ChromeAttachArgs args = Marshal.PtrToStructure<ChromeAttachArgs>(arg);
            IntPtr parent = checked((IntPtr)args.ParentHwnd);
            if (parent == IntPtr.Zero) return unchecked((int)0x80070057);

            // DirectWrite snapshots the system collection at XAML init.
            // Register Cozette first so a named FontFamily can resolve.
            RegisterUiFont();
            EnsureApp();
            _context = checked((IntPtr)args.Context);
            _onCommand = args.OnCommand == 0
                ? null
                : Marshal.GetDelegateForFunctionPointer<NativeCommand>(checked((IntPtr)args.OnCommand));
            _themeWindow = parent;
            // Issue #408: the ground's clock reads the window's visibility, and
            // input over the islands reaches the native empty window's ground.
            ThemeMotion.Window = parent;
            ThemeMotion.ForwardInput = () => _onCommand?.Invoke(_context, Command.HomeGroundInput, 0);
            RefreshTheme();

            if (_source is not null) _source.TakeFocusRequested -= OnTakeFocusRequested;
            DisposeSource(ref _source);
            _source = new DesktopWindowXamlSource();
            _source.Initialize(Win32Interop.GetWindowIdFromWindow(parent));
            // Constrain the island to the bar before assigning content so a
            // full-client default size never covers the canvas.
            Move(_source, args.ClientWidth, args.ClientHeight, 0);
            _source.TakeFocusRequested += OnTakeFocusRequested;
            _source.Content = BuildChrome();
            Move(_source, args.ClientWidth, args.ClientHeight, 0);
            EnsureFocusHook();
            StartUpdater();
            ShowWaitingResumeNotice();  // issue #443: a launch read that came first
            RestartNoticeSelfTest();  // #510: MV_ADDON_RESTART_SELFTEST only
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            Console.Error.WriteLine("chrome Attach: {0}", ex);
            return unchecked((int)0x80004005);
        }
    }

    private static bool _focusHooked;

    // Set before any island is torn down. FocusManager.GotFocus is static and
    // fires while a DesktopWindowXamlSource disposes; an exception escaping a
    // XAML event there is a fail-fast in CoreUIComponents (0xC0000602), seen
    // on PR 6a soak exits. Native calls BeginDetach first; every Detach* also
    // unhooks in case it is called alone.
    private static bool _detaching;

    public static int BeginDetach(IntPtr arg, int sizeBytes)
    {
        _ = arg;
        _ = sizeBytes;
        _detaching = true;  // only a whole-chrome teardown sets this
        UnhookFocus();
        return 0;
    }

    // Every Attach* calls this. A single island can be re-attached on its own
    // (chrome_host re-attach, a DPI or adapter move, 6f's folder tree toggling),
    // and its Detach* unhooks; without re-hooking here focus tracking would
    // silently stop for the rest of the session.
    private static void EnsureFocusHook()
    {
        _detaching = false;
        if (_focusHooked) return;
        Microsoft.UI.Xaml.Input.FocusManager.GotFocus += OnXamlGotFocus;
        _focusHooked = true;
    }

    // Unhooks without claiming the whole chrome is going away.
    private static void UnhookFocus()
    {
        if (!_focusHooked) return;
        try
        {
            Microsoft.UI.Xaml.Input.FocusManager.GotFocus -= OnXamlGotFocus;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
        _focusHooked = false;
    }

    // Null the static field before Dispose, so anything Dispose raises cannot
    // reach a half-disposed source through it. Content = null first: Dispose
    // of a live tree without it AVs in IDisposableMethods.Dispose (soak exit
    // after a folder open). A bare test HWND AVs on that assignment instead;
    // that path is not the lab.
    private static void DisposeSource(ref DesktopWindowXamlSource? source)
    {
        DesktopWindowXamlSource? old = source;
        source = null;
        if (old is null) return;
        try { old.Content = null; }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
        old.Dispose();
    }

    // Filmstrip and gallery share `Items`. Two ItemsRepeaters bound to that
    // collection at once is a native AV in set_ItemsSource (folder-open crash:
    // attach built a strip, park dropped Content without unbinding, show built
    // a second repeater on the same ObservableCollection).
    private static void ReleaseRepeater(ref ItemsRepeater? repeater)
    {
        if (repeater is null) return;
        try { repeater.ItemsSource = null; }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
        repeater = null;
    }

    private static void UnbindSharedItems()
    {
        ReleaseRepeater(ref _repeater);
        ReleaseRepeater(ref _galleryRepeater);
        ReleaseRepeater(ref _folderRepeater);
    }

    /// <summary>
    /// Tells the native key router which island holds focus, and whether it is
    /// a text control (docs/design/16: then every key but Esc belongs to the island).
    /// Native checks GetFocus() itself for the canvas, so a stale island value
    /// after focus returns to the swapchain is harmless.
    /// </summary>
    // Shared\FakeInput.cs, whichever assembly compiled it: each add-on links
    // its own copy, so it is found by name, not by `is`.
    private static bool IsTypeInField(object? element)
    {
        for (Type? t = element?.GetType(); t is not null; t = t.BaseType)
        {
            if (t.FullName == "MediaViewer.Shared.FakeInput") return true;
        }
        return false;
    }

    private static void OnXamlGotFocus(object? sender,
                                       Microsoft.UI.Xaml.Input.FocusManagerGotFocusEventArgs e)
    {
        _ = sender;
        if (_detaching || _onCommand is null) return;
        try
        {
            int kind = FocusKind.CommandBar;
            // #352: the Location confirmation's buttons take Enter / Tab and leave on
            // Esc (= Cancel, through DropDraft), as a field does.
            bool metaConfirm = _metaConfirmLocation && e.NewFocusedElement is UIElement inPane &&
                               inPane.XamlRoot is XamlRoot paneRoot && OwnsRoot(_metaPane, paneRoot);
            if (_popupTakesText || metaConfirm || IsTypeInField(e.NewFocusedElement))
            {
                kind = FocusKind.Text;
            }
            else if (e.NewFocusedElement is UIElement element && element.XamlRoot is XamlRoot root)
            {
                if (OwnsRoot(_filmstrip, root)) kind = FocusKind.Filmstrip;
                else if (OwnsRoot(_gallery, root)) kind = FocusKind.Gallery;
                else if (OwnsRoot(_transport, root)) kind = FocusKind.Transport;
                else if (OwnsRoot(_metaPane, root) || OwnsRoot(_tree, root) || OwnsRoot(_adjustPane, root) ||
                         OwnsRoot(_editPane, root) || OwnsRoot(_jobsPane, root) ||
                         OwnsRoot(_editRail, root) ||  // docs/plans/edit-refresh.md S2: the icon rail
                         OwnsRoot(_editorTimeline, root) || OwnsRoot(_editorAway, root))
                {
                    // PR 11: the adjust pane too — its sliders own the arrows.
                    kind = FocusKind.Pane;
                }
            }
            Send(Command.FocusChanged, kind);
        }
        catch (Exception ex)
        {
            // Never let an exception out of a XAML event: that is a fail-fast.
            System.Diagnostics.Debug.WriteLine(ex);
        }
    }

    private static bool OwnsRoot(DesktopWindowXamlSource? source, XamlRoot root) =>
        source?.Content is UIElement content && content.XamlRoot == root;

    public static int Resize(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < ResizeArgsSize) return unchecked((int)0x80070057);
            ChromeResizeArgs args = Marshal.PtrToStructure<ChromeResizeArgs>(arg);
            Move(_source, args.Width, args.Height, args.Y);
            _barTop = Math.Max(0, args.Y);
            PlaceCornerCards();  // the bottom-right corner moved (issues #299, #510)
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int NavigateFocus(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (_source is null) return 1;
            int reverse = 0;
            if (arg != IntPtr.Zero && sizeBytes >= 4) reverse = Marshal.ReadInt32(arg);
            // Tab from the canvas enters the first visible ring, Shift+Tab the
            // last (issue #217).
            bool forward = reverse == 0;
            return FocusRing(forward ? 0 : FocusOrder().Length - 1, forward) ? 0 : 1;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int Detach(IntPtr arg, int sizeBytes)
    {
        _ = arg;
        _ = sizeBytes;
        try
        {
            UnhookFocus();
            DropResumeNotice();  // its island is a child of this window
            DropHintNotice();  // so is the hint card's
            DropRestartNotice();  // and the restart card's (#510)
            if (_source is not null) _source.TakeFocusRequested -= OnTakeFocusRequested;
            DisposeSource(ref _source);
            _onCommand = null;
            _context = IntPtr.Zero;
            UnregisterUiFont();
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int ApplySettings(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < FlagsArgsSize) return unchecked((int)0x80070057);
            ChromeFlagsArgs args = Marshal.PtrToStructure<ChromeFlagsArgs>(arg);
            bool audioWas = HasFlag(SettingFlag.ShowAudio);
            bool documentsWere = HasFlag(SettingFlag.ShowDocuments);
            _settingFlags = args.Flags;
            if (HasFlag(SettingFlag.ShowAudio) != audioWas)
            {
                // #355: Local search indexes audio files only while this is on.
                try { SearchChrome?.OnShowAudioChanged(!audioWas); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
            }
            if (HasFlag(SettingFlag.ShowDocuments) != documentsWere)
            {
                // #354: and PDF / DOCX only while this is.
                try { SearchChrome?.OnShowDocumentsChanged(!documentsWere); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
            }
            int sortBefore = _sortPacked;
            _sortPacked = args.Sort & 0xFF;
            OnSortForGroups(sortBefore);  // #814: date taken or not, the groups follow
            _kindFilter = (args.Sort >> 8) & 15;
            UpdateChannelApplied();
            RefreshSettingsScreen();
            // PR 8: the telemetry first-run screen, once, when native reports
            // the choice has never been made (IslandHost.Telemetry.cs). It
            // rides this push rather than the bar build so a fresh profile
            // sees it on the first launch, not the second.
            if (_telemetryAnchor is not null) MaybeShowConsent(_telemetryAnchor);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    /// <summary>
    /// Native pushing the current playback rate in. The strip's speed menu is a
    /// view of the rate, never a second place it is decided — the keyboard is the one
    /// router (docs/design/16), so Q/E and this menu cannot drift apart.
    /// </summary>
    public static int ApplyRate(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < RateArgsSize) return unchecked((int)0x80070057);
            ChromeRateArgs args = Marshal.PtrToStructure<ChromeRateArgs>(arg);
            SetSpeedSelection(args.Rate);
            // The media controls' clock (IslandHost.Video.cs, issue #216).
            _videoRate = args.Rate > 0 ? args.Rate : 1;
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    /// <summary>
    /// Native pushing volume, mute and the audio track in (issue #214). The
    /// More flyout is a view of them, like the speed dropdown, so Up / Down and
    /// Shift+M move its slider and switch.
    /// </summary>
    public static int ApplyAudio(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < AudioArgsSize) return unchecked((int)0x80070057);
            ChromeAudioArgs args = Marshal.PtrToStructure<ChromeAudioArgs>(arg);
            SetAudioSelection(args.Volume, args.Muted != 0, args.Track);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // The ladder the keyboard steps through, mirrored from main.cpp's
    // kRateLadder. Every value is exact in float, so no epsilon is needed.
    private static readonly double[] SpeedLadder = { 0.25, 0.5, 1, 1.5, 2, 4 };
    // The strip's borderless "1x" menu (TransportView.swift's speed Menu,
    // issue #195); null while the strip is down. It used to be a ComboBox in
    // the command bar, away from the clip it controls.
    private static Button? _speed;
    private static Button? _helpButton;  // `?` on the bar; its tooltip names the live key

    private static string SpeedLabel(double rate) =>
        rate == Math.Floor(rate) ? $"{rate:0}x" : $"{rate:0.##}x";

    // A view of native's rate (ApplyRate), never a second place it is decided.
    private static void SetSpeedSelection(double rate)
    {
        if (_speed?.Content is TextBlock label) label.Text = SpeedLabel(rate > 0 ? rate : 1);
    }

    private static Button BuildSpeed()
    {
        Button speed = TextButton(SpeedLabel(_videoRate), () => { });
        if (speed.Content is TextBlock label) label.FontSize = TypeCaption;
        speed.Padding = Pad(8, 7, 8, 7);
        SetIconTip(speed, SpeedTip());
        var menu = new MenuFlyout
        {
            Placement = FlyoutPlacementMode.Top,
            MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle(),
        };
        foreach (double rate in SpeedLadder)
        {
            float r = (float)rate;
            menu.Items.Add(Item(SpeedLabel(rate), null, () => Send(Command.SetRate, r)));
        }
        // Its own popup, like More: it holds the bar up while it is open.
        menu.Opened += (_, _) => SetTransportHeld(true);
        menu.Closed += (_, _) =>
        {
            SetTransportHeld(false);
            RestoreCanvasFocus();
        };
        FlyoutBase.SetAttachedFlyout(speed, menu);
        speed.Click += (_, _) => FlyoutBase.ShowAttachedFlyout(speed);
        _speed = speed;
        return speed;
    }

    private static string SpeedTip()
    {
        string? back = KeyOf(Command.SkimBack);
        string? forward = KeyOf(Command.SkimForward);
        return back is null || forward is null
            ? "Playback speed"
            : $"Playback speed. {back} / {forward} skip ±2 s (hold to skim)";
    }

    private static void EnsureApp()
    {
        if (_dispatcher is not null) return;
        CrashCapture.Install();  // docs/design/13: managed exceptions -> local report
        _dispatcher = DispatcherQueueController.CreateOnCurrentThread();
        // What Application.Start gives a normal WinUI app, and islands do not:
        // without it every `await` in UI code (ours and the add-ons') resumed
        // on the thread pool and Progress<T> reported there, so touching XAML
        // after one threw RPC_E_WRONG_THREAD -- a crash, or a swallowed failure
        // (paste, Import's folder pickers, drag and drop). Nothing on this
        // thread blocks on a Task, so resuming here cannot deadlock.
        SynchronizationContext.SetSynchronizationContext(
            new DispatcherQueueSynchronizationContext(_dispatcher.DispatcherQueue));
        // Island init path. Application after this throws; styles are set on
        // the bar itself (custom templates, not generic.xaml).
        _xaml = WindowsXamlManager.InitializeForCurrentThread();
        InitialiseTheme();
    }

    /// <summary>
    /// Process-exit only: the host calls this from WM_CLOSE after every island
    /// has detached. Not part of Detach, because re-creating XAML on a thread
    /// whose dispatcher queue has shut down is not something to rely on, and
    /// the tests (and a later island toggle) attach again in one process.
    /// </summary>
    public static int ShutdownForExit(IntPtr arg, int sizeBytes)
    {
        _ = arg;
        _ = sizeBytes;
        try
        {
            // 1: an island was never detached, so the runtime was left up.
            return ShutdownXaml() ? 0 : 1;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // The XAML runtime for this thread goes last, after every island source
    // is disposed: WindowsXamlManager first, then the dispatcher queue. Left to
    // process exit it was torn down under live sources.
    private static bool ShutdownXaml()
    {
        if (_source is not null || _filmstrip is not null || _gallery is not null ||
            _transport is not null)
        {
            return false;
        }
        _busyDelay?.Stop();
        _busyDelay = null;
        _hintNoticeTimer?.Stop();
        _hintNoticeTimer = null;
        // docs/design/25 PR 58: add-on screen windows are WinUI Windows on this
        // thread's XAML runtime; they close before it goes.
        CloseScreenWindowsForShutdown();
        ShutdownTheme();
        _xaml?.Dispose();
        _xaml = null;
        _dispatcher?.ShutdownQueue();
        _dispatcher = null;
        return true;
    }

    private static void Send(int command, float arg = 0)
    {
        _onCommand?.Invoke(_context, command, arg);
    }

    private static void Move(DesktopWindowXamlSource? source, int width, int height, int y)
    {
        if (source?.SiteBridge is null) return;
        int w = Math.Max(width, 1);
        int h = Math.Max(height, 1);
        int top = Math.Max(y, 0);
        source.SiteBridge.MoveAndResize(new RectInt32(0, top, w, h));
    }

    private static void OnTakeFocusRequested(DesktopWindowXamlSource sender,
                                             DesktopWindowXamlSourceTakeFocusRequestedEventArgs args)
    {
        XamlSourceFocusNavigationReason reason = args.Request.Reason;
        if (reason is XamlSourceFocusNavigationReason.First or XamlSourceFocusNavigationReason.Last)
        {
            if (_settingsVisible && sender == _source)
            {
                // Tab stays in Settings instead of stranding focus on the canvas.
                sender.NavigateFocus(new XamlSourceFocusNavigationRequest(reason));
                return;
            }
            // A ring with nothing to focus hands Tab on while FocusRing is
            // walking; the walk itself moves on, so ignore the echo.
            if (_focusWalking) return;
            // Issue #217: on to the next visible ring in Tab order, and from
            // the last one (or an island outside the order) back to the canvas.
            bool forward = reason == XamlSourceFocusNavigationReason.First;
            int at = Array.IndexOf(FocusOrder(), sender);
            if (at >= 0 && FocusRing(forward ? at + 1 : at - 1, forward)) return;
            IntPtr hwnd = Win32Interop.GetWindowFromWindowId(sender.SiteBridge.WindowId);
            IntPtr root = GetAncestor(hwnd, GaRoot);
            if (root != IntPtr.Zero) SetFocus(root);
        }
    }

    // docs/design/16 Focus: the rings Tab crosses, in screen reading order —
    // command bar, folder tree, gallery, the right column (Edit, metadata,
    // adjust, jobs, then the Edit rail at the window's edge), transport,
    // filmstrip, the AI badge while it is up (#345:
    // it sits on the canvas, so it is the last ring before it) — and then the
    // canvas. A ring is visible while its island has content (hidden ones are
    // dropped and parked).
    private static DesktopWindowXamlSource?[] FocusOrder() => new[]
    {
        _source, _tree, _gallery, _editPane, _metaPane, _adjustPane, _jobsPane, _editRail, _transport, _filmstrip,
        _aiBadgeShown ? _aiBadge : null,
    };

    private static bool _focusWalking;

    // Focuses the first (Tab) or last (Shift+Tab) element of the first visible
    // ring from `start` in that direction. False when none took it.
    private static bool FocusRing(int start, bool forward)
    {
        DesktopWindowXamlSource?[] order = FocusOrder();
        var reason = forward ? XamlSourceFocusNavigationReason.First : XamlSourceFocusNavigationReason.Last;
        _focusWalking = true;
        try
        {
            for (int i = start; i >= 0 && i < order.Length; i += forward ? 1 : -1)
            {
                DesktopWindowXamlSource? ring = order[i];
                if (ring?.Content is null) continue;
                try
                {
                    if (ring.NavigateFocus(new XamlSourceFocusNavigationRequest(reason)).WasFocusMoved) return true;
                }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
            }
            return false;
        }
        finally
        {
            _focusWalking = false;
        }
    }

    // Semantic chrome roles. The photo canvas has its own background preference.
    // Shared brushes update in place when Windows changes appearance.
    private const ChromeColour Canvas = ChromeColour.Canvas;
    private const ChromeColour Title = ChromeColour.Title;
    private const ChromeColour Body = ChromeColour.Body;
    private const ChromeColour Hairline = ChromeColour.Hairline;
    private const ChromeColour TextSelection = ChromeColour.TextSelection;
    private const ChromeColour TextSelectionInk = ChromeColour.TextSelectionInk;

    private static SolidColorBrush Brush(Color c) => new(c);

    // CozetteVector — bitmap terminal face (Proggy/Dina lineage), same file
    // as the empty canvas. 16 DIP is readable on the 48 DIP bar. Created
    // after WindowsXamlManager; a static FontFamily ctor runs too early.
    private const string UiFontFile = "CozetteVector.ttf";
    private const string UiFontFamilyName = "CozetteVector";
    // In the theme's type scale (IslandHost.Theme.cs TypeSize), 16 without one.
    private static double UiFontSize => TypeSize(16);
    private static FontFamily? _uiFont;
    private static FontFamily UiFont => _uiFont ??= LoadUiFont();
    private static string? _gdiFontPath;

    [DllImport("gdi32.dll", CharSet = CharSet.Unicode)]
    private static extern int AddFontResourceExW(string name, uint fl, IntPtr pdv);

    [DllImport("gdi32.dll", CharSet = CharSet.Unicode)]
    private static extern int RemoveFontResourceExW(string name, uint fl, IntPtr pdv);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint GetModuleFileNameW(IntPtr hModule, [Out] char[] lpFilename, uint nSize);

    private static string? FindUiFontPath()
    {
        char[] buf = new char[32768];
        uint n = GetModuleFileNameW(IntPtr.Zero, buf, (uint)buf.Length);
        if (n > 0 && n < buf.Length)
        {
            string? dir = Path.GetDirectoryName(new string(buf, 0, (int)n));
            if (dir is not null)
            {
                string nextToExe = Path.Combine(dir, UiFontFile);
                if (File.Exists(nextToExe)) return nextToExe;
            }
        }
        string nextToChrome = Path.Combine(AppContext.BaseDirectory, UiFontFile);
        return File.Exists(nextToChrome) ? nextToChrome : null;
    }

    private static void RegisterUiFont()
    {
        if (_gdiFontPath is not null) return;
        string? path = FindUiFontPath();
        if (path is null) return;
        path = SessionFontCopy(path) ?? path;
        // fl=0 so DirectWrite can see it. FR_PRIVATE is GDI-only and WinUI
        // silently falls back to Segoe. Session-wide until UnregisterUiFont.
        if (AddFontResourceExW(path, 0, IntPtr.Zero) != 0)
            _gdiFontPath = path;
    }

    // A session-wide font outlives a process that never reaches Detach (a
    // crash, a kill, the TerminateProcess exit under a running add-on), and
    // until sign-out Windows holds the file open. Registered from current\,
    // that lock made Update.exe's rename of current\ fail ("Access is denied"
    // x10, update never applies) and Setup's --installto exit 1. So an
    // installed app registers a copy in <root>\fonts, which neither touches.
    // The name carries the source's size and mtime: an existing copy is used
    // as is (one stat), and a new version never overwrites a held one.
    // Returns null on a dev build or any failure: register in place.
    private static string? SessionFontCopy(string source)
    {
        try
        {
            string? current = Path.GetDirectoryName(source);
            string? root = current is null ? null : Path.GetDirectoryName(current);
            if (root is null || !File.Exists(Path.Combine(root, "Update.exe")) ||
                !File.Exists(Path.Combine(current!, "sq.version")))
                return null;
            var info = new FileInfo(source);
            string dir = Path.Combine(root, "fonts");
            string name = $"{Path.GetFileNameWithoutExtension(UiFontFile)}-{info.Length}-{info.LastWriteTimeUtc.Ticks:x}.ttf";
            string copy = Path.Combine(dir, name);
            if (!File.Exists(copy))
            {
                Directory.CreateDirectory(dir);
                string part = copy + ".part";
                File.Copy(source, part, overwrite: true);
                File.Move(part, copy);
                // Older copies go once nothing holds them; one still registered
                // by a leaked session stays until a later start.
                foreach (string old in Directory.EnumerateFiles(dir))
                {
                    if (string.Equals(old, copy, StringComparison.OrdinalIgnoreCase)) continue;
                    try { File.Delete(old); } catch (IOException) { } catch (UnauthorizedAccessException) { }
                }
            }
            return copy;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return null;
        }
    }

    private static void UnregisterUiFont()
    {
        if (_gdiFontPath is null) return;
        RemoveFontResourceExW(_gdiFontPath, 0, IntPtr.Zero);
        _gdiFontPath = null;
        _uiFont = null;
    }

    private static FontFamily LoadUiFont()
    {
        if (FindUiFontPath() is not null)
        {
            try
            {
                // Unpackaged islands resolve ms-appx to the native exe directory
                // (microsoft-ui-xaml#10054). file:// throws and kills the island.
                return new FontFamily($"ms-appx:///{UiFontFile}#{UiFontFamilyName}");
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
            }
            try
            {
                return new FontFamily(UiFontFamilyName);
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
            }
        }
        return new FontFamily("Consolas");
    }

    // Every chrome click runs through here. An exception escaping a XAML event
    // handler is a fail-fast (0xC000027B) with no managed report, so a bug in
    // one button must not take the viewer down with it.
    private static void Guarded(Action action)
    {
        try { action(); }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
    }

    private static Style FlyoutPresenterStyle()
    {
        var style = new Style(typeof(FlyoutPresenter));
        style.Setters.Add(new Setter(FlyoutPresenter.BackgroundProperty, Brush(Canvas)));
        style.Setters.Add(new Setter(FlyoutPresenter.BorderBrushProperty, Brush(Hairline)));
        style.Setters.Add(new Setter(FlyoutPresenter.BorderThicknessProperty, new Thickness(1)));
        style.Setters.Add(new Setter(FlyoutPresenter.CornerRadiusProperty, Corner(RadiusFlyout)));
        style.Setters.Add(new Setter(FlyoutPresenter.PaddingProperty, Pad(4)));
        style.Setters.Add(new Setter(FlyoutPresenter.FontFamilyProperty, UiFont));
        style.Setters.Add(new Setter(FlyoutPresenter.FontSizeProperty, UiFontSize));
        style.Setters.Add(new Setter(Control.AllowFocusOnInteractionProperty, true));
        return style;
    }

    private static Style MenuFlyoutPresenterStyle()
    {
        var style = new Style(typeof(MenuFlyoutPresenter));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.BackgroundProperty, Brush(Canvas)));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.BorderBrushProperty, Brush(Hairline)));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.BorderThicknessProperty, new Thickness(1)));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.CornerRadiusProperty, Corner(RadiusFlyout)));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.PaddingProperty, Pad(4)));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.FontFamilyProperty, UiFont));
        style.Setters.Add(new Setter(MenuFlyoutPresenter.FontSizeProperty, UiFontSize));
        return style;
    }

    private static MenuFlyoutItem Item(string text, string? shortcut, Action action)
    {
        var item = new MenuFlyoutItem
        {
            Text = text,
            Foreground = Brush(Title),
            FontFamily = UiFont,
            FontSize = UiFontSize,
            Background = new SolidColorBrush(Colors.Transparent),
            Padding = Pad(12, 8, 12, 8),
        };
        // Lightweight resources, never a template (see TextButton): the
        // chrome's washes and colours in place of Windows' own.
        item.Resources["MenuFlyoutItemBackgroundPointerOver"] = Brush(ChromeColour.HoverWash);
        item.Resources["MenuFlyoutItemBackgroundPressed"] = Brush(ChromeColour.PressedWash);
        foreach (string key in new[] { "MenuFlyoutItemForegroundPointerOver", "MenuFlyoutItemForegroundPressed" })
            item.Resources[key] = Brush(Title);
        item.Resources["MenuFlyoutItemForegroundDisabled"] = Brush(ChromeColour.Disabled);
        item.Resources["MenuFlyoutItemKeyboardAcceleratorTextForeground"] = Brush(Body);
        item.CornerRadius = Corner(RadiusButton);
        if (!string.IsNullOrEmpty(shortcut))
        {
            item.KeyboardAcceleratorTextOverride = shortcut;
        }
        // Same as TextButton: a focused menu item parks keys on the island
        // until the window is deactivated and reactivated.
        item.AllowFocusOnInteraction = false;
        item.Click += (_, _) => Guarded(action);
        return item;
    }

    private static MenuFlyoutSeparator Sep() =>
        new() { Foreground = Brush(Hairline), Background = Brush(Hairline) };

    // The chosen one of a set (Sort by, Show) or a setting that is on
    // (Descending): Segoe Fluent's checkmark in the item's icon column, as the
    // Mac's flyout shows an SF checkmark, never a "●" or "on"/"off" text glyph
    // (docs/design/20 "Craft rules"). The column is the presenter's: it lines
    // every item of the menu up when any carries an icon (as Share's do).
    private static MenuFlyoutItem CheckItem(string text, bool on, Action action)
    {
        MenuFlyoutItem item = Item(text, null, action);
        if (on)
        {
            item.Icon = new FontIcon
            {
                Glyph = "\uE73E",  // CheckMark
                FontFamily = IconFont,
                Foreground = Brush(Title),
            };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetItemStatus(item, "Chosen");
        }
        return item;
    }

    // Loading indicator. A decode that misses the viewer cache is not
    // instantaneous on a camera dump, and a viewer that shows the previous
    // photo with no sign that a new one is coming reads as a hang. This is the
    // chrome's job: the canvas is native and ImGui is the F3 instrument, never
    // shipped UI (D1).
    private static Grid? _busyTrack;
    private static Border? _busyBar;
    private static TranslateTransform? _busySlide;
    private static Storyboard? _busyAnim;
    private static DispatcherQueueTimer? _busyDelay;
    private static bool _busyVisible;

    private const double BusyBarWidth = 140;

    private static Grid BuildBusyBar()
    {
        _busySlide = new TranslateTransform { X = -BusyBarWidth };
        _busyBar = new Border
        {
            Background = Brush(Title),
            Width = BusyBarWidth,
            HorizontalAlignment = HorizontalAlignment.Left,
            RenderTransform = _busySlide,
        };
        _busyTrack = new Grid
        {
            Height = 2,
            VerticalAlignment = VerticalAlignment.Bottom,
            Visibility = Visibility.Collapsed,
            Children = { _busyBar },
        };
        _busyTrack.SizeChanged += (_, e) =>
        {
            // The track has to clip by hand: a Grid does not, and the sweep runs
            // off both ends by a full bar width.
            _busyTrack.Clip = new RectangleGeometry
            {
                Rect = new Rect(0, 0, e.NewSize.Width, e.NewSize.Height),
            };
            RestartBusyAnimation(e.NewSize.Width);
        };
        return _busyTrack;
    }

    private static void RestartBusyAnimation(double trackWidth)
    {
        _busyAnim?.Stop();
        _busyAnim = null;
        if (_busySlide is null || trackWidth <= 0 || !_busyVisible) return;

        var slide = new DoubleAnimation
        {
            From = -BusyBarWidth,
            To = trackWidth,
            Duration = new Duration(TimeSpan.FromMilliseconds(1100)),
            RepeatBehavior = RepeatBehavior.Forever,
            EasingFunction = new SineEase { EasingMode = EasingMode.EaseInOut },
        };
        Storyboard.SetTarget(slide, _busySlide);
        Storyboard.SetTargetProperty(slide, "X");
        _busyAnim = new Storyboard();
        _busyAnim.Children.Add(slide);
        _busyAnim.Begin();
    }

    /// <summary>
    /// Shows or hides the load indicator. Showing is delayed: a hit in the
    /// viewer cache publishes in the same drain as the selection change, and a
    /// bar that flashes on every arrow key is worse than no bar at all.
    /// </summary>
    private static void SetBusy(bool busy)
    {
        _busyDelay?.Stop();
        if (!busy)
        {
            ApplyBusy(false);
            return;
        }
        if (_busyVisible || _dispatcher is null) return;
        _busyDelay ??= _dispatcher.DispatcherQueue.CreateTimer();
        _busyDelay.Interval = TimeSpan.FromMilliseconds(150);
        _busyDelay.IsRepeating = false;
        _busyDelay.Tick -= OnBusyDelay;
        _busyDelay.Tick += OnBusyDelay;
        _busyDelay.Start();
    }

    private static void OnBusyDelay(DispatcherQueueTimer sender, object args) => ApplyBusy(true);

    private static void ApplyBusy(bool visible)
    {
        if (_busyVisible == visible) return;
        _busyVisible = visible;
        if (_busyTrack is null) return;
        _busyTrack.Visibility = visible ? Visibility.Visible : Visibility.Collapsed;
        if (visible) RestartBusyAnimation(_busyTrack.ActualWidth);
        else
        {
            _busyAnim?.Stop();
            _busyAnim = null;
        }
    }

    private static bool HasFlag(int flag) => (_settingFlags & flag) != 0;

    // Native owns the file. Send the whole word, let it persist, and wait for
    // ApplySettings to come back before the menu changes — one direction, so
    // a failed write cannot leave a lying checkmark on screen.
    private static void SetFlag(int flag, bool on)
    {
        int next = on ? _settingFlags | flag : _settingFlags & ~flag;
        Send(Command.SetSettings, next);
    }

    private static void RefreshOpenMenu(MenuFlyout flyout)
    {
        flyout.Items.Clear();
        // Back to the start screen: whatever is open closes, and the pinned and
        // recent folders are one click away (owner 2026-11-18). As the Mac's Open.
        MenuFlyoutItem home = Item("Home", null, () => Send(Command.GoHome));
        ToolTipService.SetToolTip(home, "Close what is open and go back to the start screen");
        flyout.Items.Add(home);
        flyout.Items.Add(Sep());
        flyout.Items.Add(Item("Media…", KeyOf(Command.Open), () => { Send(Command.Open); RestoreCanvasFocus(); }));
        flyout.Items.Add(Item("Folder…", KeyOf(Command.OpenFolder), () =>
        {
            Send(Command.OpenFolder);
            RestoreCanvasFocus();
        }));
        flyout.Items.Add(RecentFoldersSubMenu());
        // docs/plans/albums.md (#819): albums and collections (IslandHost.Collections.cs).
        flyout.Items.Add(Item("Collections", KeyOf(Command.OpenCollections), () => Send(Command.OpenCollections)));
        MenuFlyoutItem addTo = Item("Add to album…", KeyOf(Command.AddToAlbum), () => Send(Command.AddToAlbum));
        addTo.IsEnabled = _selectedIndex >= 0 && _selectedIndex < Items.Count;
        flyout.Items.Add(addTo);
        MenuFlyoutItem fromFolder = Item("Album from folder…", KeyOf(Command.AlbumFromFolder), () => Send(Command.AlbumFromFolder));
        fromFolder.IsEnabled = !_listOpen && Items.Count > 0;
        flyout.Items.Add(fromFolder);
        flyout.Items.Add(Sep());
        string? name = _selectedIndex >= 0 && _selectedIndex < Items.Count
            ? Items[_selectedIndex].Name
            : null;
        // RevealInExplorer reveals the file; it does not open it (issue #187).
        // In the gallery an outlined folder tile is what it shows, and with no
        // file at all the open folder itself opens (native's
        // reveal_current_in_explorer).
        string revealPath = _galleryVisible && _folderCursor >= 0 && _folderCursor < Folders.Count
            ? Folders[_folderCursor].Path
            : !string.IsNullOrEmpty(name) ? Items[_selectedIndex].Path
            : Crumbs.Count > 0 ? Crumbs[^1].Path : "";
        if (revealPath.Length == 0)
        {
            MenuFlyoutItem empty = Item("Show in Explorer", KeyOf(Command.RevealInExplorer), () => { });
            empty.IsEnabled = false;
            flyout.Items.Add(empty);
        }
        else
        {
            MenuFlyoutItem reveal = Item("Show in Explorer", KeyOf(Command.RevealInExplorer), () =>
            {
                Send(Command.RevealInExplorer);
                RestoreCanvasFocus();
            });
            ToolTipService.SetToolTip(reveal, revealPath);
            flyout.Items.Add(reveal);
        }
        AddFileCommandItems(flyout);  // issue #220 (IslandHost.FileMenu.cs)
    }

    // Open > Recent folders: the Mac's File > Open Recent, so the keyboard
    // reaches the jump list's folders (Tab to the bar, Open, arrows). Native
    // owns the list and pushes it (SetRecentFolders); a row posts its index,
    // and a folder that has gone beeps and leaves the list, as on the card.
    private static readonly List<(string Label, string Path)> RecentFolders = new();

    private static MenuFlyoutSubItem RecentFoldersSubMenu()
    {
        var sub = new MenuFlyoutSubItem { Text = "Recent folders" };
        if (RecentFolders.Count == 0)
        {
            MenuFlyoutItem none = Item("No recent folders", null, () => { });
            none.IsEnabled = false;
            sub.Items.Add(none);
            return sub;
        }
        for (int i = 0; i < RecentFolders.Count; i++)
        {
            int row = i;
            MenuFlyoutItem item = Item(RecentFolders[i].Label, null, () =>
            {
                Send(Command.OpenRecent, row);
                RestoreCanvasFocus();
            });
            ToolTipService.SetToolTip(item, RecentFolders[i].Path);
            sub.Items.Add(item);
        }
        return sub;
    }

    /// <summary>Native pushes the recent folders, most recent first. In:
    /// ChromeTableArgs, UTF-8 "label\tpath\n" lines. The Open menu reads
    /// them when it next opens.</summary>
    public static int SetRecentFolders(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < TableArgsSize) return unchecked((int)0x80070057);
            ChromeTableArgs a = Marshal.PtrToStructure<ChromeTableArgs>(arg);
            string text = a.Utf8 == 0 || a.Length <= 0
                ? ""
                : Marshal.PtrToStringUTF8(checked((IntPtr)a.Utf8), a.Length) ?? "";
            RecentFolders.Clear();
            // Every line is a row: native posts back the index, so none is skipped.
            foreach (string line in text.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                int tab = line.IndexOf('\t');
                string label = tab < 0 ? line : line[..tab];
                string path = tab < 0 ? line : line[(tab + 1)..];
                RecentFolders.Add((label.Length > 0 ? label : path, path));
            }
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    private static readonly string[] SortNames =
        { "Name", "Date modified", "Size", "Type", "Date taken (EXIF)" };

    // View > Sort by. Rebuilt each time the flyout opens so the checkmark is
    // the order native actually applied, never a guess.
    private static MenuFlyoutSubItem SortSubMenu(MenuFlyout owner)
    {
        var sub = new MenuFlyoutSubItem { Text = "Sort by" };
        void Fill()
        {
            sub.Items.Clear();
            for (int k = 0; k < SortNames.Length; k++)
            {
                int key = k;
                sub.Items.Add(CheckItem(SortNames[k], (_sortPacked & 7) == k,
                    () => Send(Command.SetSort, (_sortPacked & 8) | key)));
            }
            sub.Items.Add(Sep());
            sub.Items.Add(CheckItem("Descending", (_sortPacked & 8) != 0,
                () => Send(Command.SetSort, _sortPacked ^ 8)));
        }
        owner.Opening += (_, _) => Fill();
        Fill();
        return sub;
    }

    // io::kind_filter order. From FirstCullFilter (issue #207) they filter on
    // each file's rating and colour label, which native reads on a worker.
    private static readonly string[] KindFilterNames =
        { "All", "Photos", "Videos", "RAW", "Marked",
          "Picks", "Not rejected", "Red", "Yellow", "Green", "Blue", "Purple" };
    private const int FirstCullFilter = 5;

    // View > Show (issue #206): a view of the folder, for this run only. Rebuilt
    // on open so the checkmark is the filter native applied. "Marked" keeps the
    // marks as they are when it is chosen. Picks / Not rejected / a colour
    // (issue #207) re-apply when chosen again.
    private static MenuFlyoutSubItem KindFilterSubMenu(MenuFlyout owner)
    {
        var sub = new MenuFlyoutSubItem { Text = "Show" };
        void Fill()
        {
            sub.Items.Clear();
            for (int k = 0; k < KindFilterNames.Length; k++)
            {
                if (k == FirstCullFilter) sub.Items.Add(Sep());
                int filter = k;
                sub.Items.Add(CheckItem(KindFilterNames[k], _kindFilter == k,
                    () => Send(Command.KindFilterSet, filter)));
            }
        }
        owner.Opening += (_, _) => Fill();
        Fill();
        return sub;
    }

    private static void RefreshViewMenu(MenuFlyout flyout, MenuFlyoutSubItem sortMenu, MenuFlyoutSubItem kindMenu)
    {
        flyout.Items.Clear();
        flyout.Items.Add(Item("Zoom in", KeyOf(Command.ZoomIn), () => Send(Command.ZoomIn)));
        flyout.Items.Add(Item("Zoom out", KeyOf(Command.ZoomOut), () => Send(Command.ZoomOut)));
        flyout.Items.Add(Sep());
        flyout.Items.Add(Item("Fit to window", KeyOf(Command.Fit), () => Send(Command.Fit)));
        flyout.Items.Add(Item("50 %", null, () => Send(Command.ZoomPreset, 0.5f)));
        flyout.Items.Add(Item("100 %", KeyOf(Command.OneToOne), () => Send(Command.OneToOne)));
        flyout.Items.Add(Item("200 %", KeyOf(Command.Zoom200), () => Send(Command.ZoomPreset, 2.0f)));
        flyout.Items.Add(Item("400 %", KeyOf(Command.Zoom400), () => Send(Command.ZoomPreset, 4.0f)));
        flyout.Items.Add(Sep());
        flyout.Items.Add(Item("Gallery", KeyOf(Command.ToggleGallery), () => Send(Command.ToggleGallery)));
        flyout.Items.Add(Item("Full screen", KeyOf(Command.Fullscreen), () => Send(Command.Fullscreen)));
        flyout.Items.Add(Item("Filmstrip", KeyOf(Command.ToggleFilmstrip), () => Send(Command.ToggleFilmstrip)));
        flyout.Items.Add(Item("Metadata pane", KeyOf(Command.MetadataPane), () => Send(Command.MetadataPane)));
        flyout.Items.Add(Item("Folder tree", KeyOf(Command.FolderTree), () => Send(Command.FolderTree)));
        flyout.Items.Add(Item("Wider side pane", KeyOf(Command.PaneWider), () => Send(Command.PaneWider)));
        flyout.Items.Add(Item("Narrower side pane", KeyOf(Command.PaneNarrower), () => Send(Command.PaneNarrower)));
        flyout.Items.Add(sortMenu);
        flyout.Items.Add(kindMenu);
        AddGoItems(flyout);  // issue #220 (IslandHost.FileMenu.cs)
        flyout.Items.Add(Sep());
        flyout.Items.Add(Item("Clipping warnings", KeyOf(Command.Clipping), () => Send(Command.Clipping)));
        flyout.Items.Add(Item("View aids", KeyOf(Command.ViewModeCycle), () => Send(Command.ViewModeCycle)));
        flyout.Items.Add(Item("Frame-time overlay", KeyOf(Command.Overlay), () => Send(Command.Overlay)));
        flyout.Items.Add(Item("Keyboard shortcuts", KeyOf(Command.Help), () => Send(Command.Help)));
    }

    private static UIElement BuildChrome()
    {
        var viewFlyout = new MenuFlyout
        {
            ShouldConstrainToRootBounds = false,
            MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle(),
        };
        MenuFlyoutSubItem sortMenu = SortSubMenu(viewFlyout);
        MenuFlyoutSubItem kindMenu = KindFilterSubMenu(viewFlyout);
        // Rebuilt on open, like Open and Settings: the shortcut column is the
        // live table's, so a key remapped in Settings shows here.
        viewFlyout.Opening += (_, _) => RefreshViewMenu(viewFlyout, sortMenu, kindMenu);
        RefreshViewMenu(viewFlyout, sortMenu, kindMenu);

        // The presenter scrolls both ways by default; About wraps, so it never
        // shows a horizontal bar.
        Style aboutPresenter = FlyoutPresenterStyle();
        aboutPresenter.Setters.Add(new Setter(ScrollViewer.HorizontalScrollModeProperty, ScrollMode.Disabled));
        aboutPresenter.Setters.Add(new Setter(ScrollViewer.HorizontalScrollBarVisibilityProperty, ScrollBarVisibility.Disabled));
        var aboutFlyout = new Flyout
        {
            ShouldConstrainToRootBounds = false,
            FlyoutPresenterStyle = aboutPresenter,
        };
        aboutFlyout.Content = BuildAboutContent();  // IslandHost.About.cs (PR 8)

        var openFlyout = new MenuFlyout
        {
            ShouldConstrainToRootBounds = false,
            MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle(),
        };
        // Reads as "Open media" / "Open folder". The picker takes clips as well
        // as photos, and calling it "Image" was the last place the UI still
        // claimed this was a photo-only viewer.
        openFlyout.Opening += (_, _) => RefreshOpenMenu(openFlyout);
        RefreshOpenMenu(openFlyout);

        Button? openBtn = null;
        openBtn = TextButton("Open", () =>
        {
            if (openBtn is not null) FlyoutBase.ShowAttachedFlyout(openBtn);
        });
        AttachBarFlyout(openBtn, openFlyout);
        Button? viewBtn = null;
        viewBtn = TextButton("View", () =>
        {
            if (viewBtn is not null) FlyoutBase.ShowAttachedFlyout(viewBtn);
        });
        AttachBarFlyout(viewBtn, viewFlyout);
        // PR 29 (docs/design/20): the visible way in to every edit, a bar button like
        // Settings. Enter does the same. Native's SetEditView keeps its label.
        Button editBtn = BuildEditBarButton();
        StackPanel openInBar = BuildOpenInBar();  // a document's "Open in <app>" in its place
        Button? settingsBtn = null;
        settingsBtn = TextButton("Settings", () => Send(Command.OpenSettings));
        Button? aboutBtn = null;
        aboutBtn = TextButton("About", () =>
        {
            if (aboutBtn is not null) FlyoutBase.ShowAttachedFlyout(aboutBtn);
        });
        AttachBarFlyout(aboutBtn, aboutFlyout);
        // The first-run telemetry screen hangs off About, which is where the
        // privacy note and the licence already live.
        _telemetryAnchor = aboutBtn;

        var row = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = Space(2),
            HorizontalAlignment = HorizontalAlignment.Left,
            VerticalAlignment = VerticalAlignment.Center,
            Padding = Pad(8, 0, 8, 0),
        };
        row.Children.Add(openBtn);
        row.Children.Add(viewBtn);
        row.Children.Add(editBtn);
        row.Children.Add(openInBar);
        row.Children.Add(settingsBtn);
        row.Children.Add(aboutBtn);
        row.Children.Add(BuildUpdateButton());
        row.Children.Add(BuildImportHint());  // Milestone G (IslandHost.Addons.cs)

        Button helpBtn = TextButton("?", () => Send(Command.Help));
        ToolTipService.SetToolTip(helpBtn, WithKey("Keyboard shortcuts", Command.Help));
        _helpButton = helpBtn;

        // Menus left; the folder trail, then `?` on the far right. Speed is in
        // the transport strip (issue #195).
        //
        // The menu cluster is Auto, never Star. A Star column here shrinks to
        // nothing as soon as a change adds an Auto neighbour (the path, a hint,
        // a pill, an add-on icon), and that neighbour paints over Open / View /
        // Settings — the bar looks gone. New items belong in `row` (they keep
        // their width; the window clips them after the menus) or in the path
        // (FitBarPath is what shrinks). `?` is its own Auto column so it stays
        // at the right edge. There is no star *row*: while this island is the
        // 48 DIP bar a star row is 0 tall, and content measured into it blanks
        // the menus. Settings is an overlay, added once the island has grown.
        FrameworkElement path = BuildBarPathRow();
        var bar = new Grid
        {
            Height = 48,
            VerticalAlignment = VerticalAlignment.Top,
        };
        bar.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        bar.ColumnDefinitions.Add(new ColumnDefinition
        {
            Width = new GridLength(1, GridUnitType.Star),
            MinWidth = 0,
        });
        bar.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        Grid.SetColumn(row, 0);
        bar.Children.Add(row);
        Grid.SetColumn(path, 1);
        bar.Children.Add(path);
        Grid.SetColumn(helpBtn, 2);
        bar.Children.Add(helpBtn);
        _commandBar = bar;
        _commandBarMenus = row;
        bar.SizeChanged += (_, _) => FitBarPath();
        row.SizeChanged += (_, _) => FitBarPath();
        helpBtn.SizeChanged += (_, _) => FitBarPath();

        var rule = new Border
        {
            Background = Brush(Hairline),
            Height = 1,
            VerticalAlignment = VerticalAlignment.Bottom,
            HorizontalAlignment = HorizontalAlignment.Stretch,
            IsHitTestVisible = false,
        };
        Grid.SetColumnSpan(rule, 3);
        bar.Children.Add(rule);
        Grid busy = BuildBusyBar();
        busy.VerticalAlignment = VerticalAlignment.Bottom;
        busy.Margin = new Thickness(0, 0, 0, 1);  // sits on the 1-DIP rule: a hairline, not spacing
        Grid.SetColumnSpan(busy, 3);
        bar.Children.Add(busy);

        var root = new Grid
        {
            RequestedTheme = IslandTheme,
            Background = Brush(Canvas),
            HorizontalAlignment = HorizontalAlignment.Stretch,
            VerticalAlignment = VerticalAlignment.Stretch,
        };
        root.Children.Add(bar);
        _chromeRoot = root;
        WireFileDrop(root);
        // Settings is built on first open, into this grid, only after native
        // has grown the island to the client. Building it into the 48 DIP bar
        // left the screen blank.
        root.PreviewKeyDown += OnSettingsKeyDown;
        root.PreviewKeyUp += OnSettingsKeyUp;
        root.KeyDown += OnSettingsNavigationKeyDown;
        ThemeField.Lay(root);
        return root;
    }

    private const uint GaRoot = 2;

    [DllImport("user32.dll")]
    private static extern IntPtr GetAncestor(IntPtr hWnd, uint gaFlags);

    [DllImport("user32.dll")]
    private static extern IntPtr SetFocus(IntPtr hWnd);

    [DllImport("user32.dll")]
    private static extern IntPtr GetForegroundWindow();

    // The native canvas HWND. Clicking chrome, closing a flyout, or finishing
    // a scrub must put keys back here so the router sees them.
    private static void AttachBarFlyout(FrameworkElement target, FlyoutBase flyout)
    {
        FlyoutBase.SetAttachedFlyout(target, flyout);
        flyout.Closed += (_, _) => RestoreCanvasFocus();
    }

    private static void RestoreCanvasFocus()
    {
        if (_settingsVisible)
        {
            FocusSettings();
            return;
        }
        DesktopWindowXamlSource? source = _source ?? _filmstrip ?? _transport ?? _gallery;
        if (source?.SiteBridge is null) return;
        IntPtr hwnd = Win32Interop.GetWindowFromWindowId(source.SiteBridge.WindowId);
        IntPtr root = GetAncestor(hwnd, GaRoot);
        if (root == IntPtr.Zero) return;
        // Do not yank focus from Explorer after Ctrl+E / Open: filename.
        IntPtr fg = GetForegroundWindow();
        if (fg != IntPtr.Zero && fg != root && GetAncestor(fg, GaRoot) != root) return;
        SetFocus(root);
    }
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeAttachArgs
{
    public ulong ParentHwnd;
    public ulong Context;
    public ulong OnCommand;
    public int ClientWidth;
    public int ClientHeight;
    public int Dpi;
    public int Reserved;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeResizeArgs
{
    public int Width;
    public int Height;
    public int Dpi;
    public int Y;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeRateArgs
{
    public float Rate;
    public int Reserved;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeAudioArgs
{
    public float Volume;
    public int Muted;
    public int Track;
    public int Reserved;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeFilmstripArgs
{
    public ulong ParentHwnd;
    public ulong Context;
    public ulong OnCommand;
    public ulong Session;
    public int ClientWidth;
    public int ClientHeight;
    public int Dpi;
    public int Reserved;
}

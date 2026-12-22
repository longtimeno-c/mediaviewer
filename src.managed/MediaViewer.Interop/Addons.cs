// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace MediaViewer.Interop;

/// <summary>Mirrors <c>mv_addon_event_kind</c> (mediaviewer_addon.h).</summary>
public enum MvAddonEvent : uint
{
    None = 0,
    ScanDone = 1,
    PlanReady = 2,
    JobProgress = 3,
    JobDone = 4,
    VolumeArrived = 5,
    VolumeRemoved = 6,
    VerifyDone = 7,

    // The AI pack (docs/design/17), 20 and up so the base chrome routes by kind alone.
    AiStatus = 20,
    AiSearchDone = 21,  // id = search id, payload = result count
    AiRoots = 22,
    AiCompute = 23,     // payload = MvAiBackend
    AiPeople = 24,
    AiSensitive = 25,   // #833: the pictures to blur may have changed
}

/// <summary>Mirrors <c>mv_import_job_state</c>.</summary>
public enum MvImportJobState : uint
{
    None = 0,
    Queued = 1,
    Running = 2,
    Paused = 3,
    Done = 4,
    Failed = 5,
    Cancelled = 6,
    Interrupted = 7,
}

/// <summary>Mirrors <c>mv_import_arrival_action</c>.</summary>
public enum MvImportArrival : long
{
    Nothing = 0,
    Open = 1,
    Auto = 2,
}

/// <summary>An add-on completion as it arrives on the session queue.</summary>
public readonly record struct AddonCompletion(MvAddonEvent Event, MvStatus Status, ulong Id, long Payload)
{
    /// <summary>MV_COMPLETION_ADDON: the event kind rides in <c>generation</c>.</summary>
    public const uint CompletionKind = 100;

    public static bool TryFrom(in MvCompletion c, out AddonCompletion e)
    {
        e = default;
        if ((uint)c.Kind != CompletionKind) return false;
        e = new AddonCompletion((MvAddonEvent)c.Generation, c.Status, c.JobId, c.Payload);
        return true;
    }
}

/// <summary>Mirrors <c>mv_import_progress</c> field for field.</summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MvImportProgress
{
    public ulong JobId;
    public MvImportJobState State;
    public uint DestinationCount;
    public uint UnitsTotal;
    public uint UnitsDone;
    public uint UnitsSkipped;
    public uint UnitsFailed;
    public ulong BytesTotal;
    public ulong BytesRead;
    public fixed ulong BytesVerified[2];
    public double BytesPerSecond;
    public long EtaSeconds;
    public long ElapsedMs;
    public fixed byte CurrentName[256];

    public readonly string CurrentNameText
    {
        get
        {
            fixed (byte* p = CurrentName)
            {
                return Marshal.PtrToStringUTF8((IntPtr)p) ?? "";
            }
        }
    }
}

/// <summary>
/// Mirrors <c>mv_import_api</c> (mediaviewer_import.h): the Import add-on's
/// function table, obtained with <see cref="AddonNative.Load"/>. Field order
/// is the ABI; <see cref="ImportApi"/> wraps it with the buffer rules.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MvImportApi
{
    public uint StructSize;
    public uint Reserved;
    public IntPtr Ctx;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> SourcesJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> AddFolderSource;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> RemoveFolderSource;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, MvStatus> ArrivalRoot;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, ulong*, MvStatus> Scan;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, ulong*, MvStatus> ScanFiles;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, byte*, ulong*, MvStatus> Plan;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, uint*, MvStatus> PlanJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, int, byte*, uint, MvStatus> Select;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, byte*, uint, MvStatus> Thumbnail;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, ulong*, MvStatus> Start;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, ulong*, MvStatus> ImportNow;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, MvStatus> Pause;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> Cancel;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, MvStatus> SetPriority;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvImportProgress*, MvStatus> Progress;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, uint*, MvStatus> SummaryJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, ulong*, MvStatus> RetryFailed;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> UnfinishedJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> Resume;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, MvStatus> ReportPath;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> Eject;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> PresetsJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> SavePreset;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> DeletePreset;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, MvStatus> BindCard;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, uint*, MvStatus> PreviewNamesJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> HistoryJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, ulong*, MvStatus> VerifyFolder;
    // Not appended here: PR 54's find_duplicates / trash_duplicate follow, and
    // the Import chrome reads them itself (DuplicatesApi.cs), so this struct's
    // size stays what every installed Import chrome was built against.
}

/// <summary>
/// The Import add-on's table with the buffer rules applied: UTF-8 in, strings
/// out, <see cref="MediaViewerException"/> on a failed status. Methods marked
/// "worker" read files or import.db and must not run on the UI thread.
/// </summary>
public sealed unsafe class ImportApi
{
    private readonly MvImportApi* _api;

    public ImportApi(IntPtr table)
    {
        if (table == IntPtr.Zero) throw new ArgumentNullException(nameof(table));
        _api = (MvImportApi*)table;
        if (_api->StructSize < (uint)sizeof(MvImportApi))
            throw new InvalidOperationException("Import add-on table is older than this chrome");
    }

    private IntPtr Ctx => _api->Ctx;

    private static byte[] Z(string? s) => s is null ? Array.Empty<byte>() : Encoding.UTF8.GetBytes(s + "\0");

    private static void Check(MvStatus s, [CallerMemberName] string what = "")
    {
        if (s != MvStatus.Ok) throw new MediaViewerException(s, $"import.{what}", 0);
    }

    private delegate MvStatus JsonCall(byte* buf, uint cap, uint* needed);

    private static string ReadJson(JsonCall call, [CallerMemberName] string what = "")
    {
        uint cap = 64 * 1024;
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            byte[] buf = new byte[cap];
            uint needed = 0;
            MvStatus s;
            fixed (byte* p = buf) s = call(p, cap, &needed);
            if (s == MvStatus.Ok) return Encoding.UTF8.GetString(buf, 0, (int)Math.Max(0, needed - 1));
            if (s != MvStatus.InvalidArg || needed <= cap) Check(s, what);
            cap = needed + 1024;
        }
        throw new MediaViewerException(MvStatus.Internal, $"import.{what}", 0);
    }

    private static string ReadPath(Func<IntPtr, uint, MvStatus> call, [CallerMemberName] string what = "")
    {
        byte[] buf = new byte[32 * 1024];
        fixed (byte* p = buf) Check(call((IntPtr)p, (uint)buf.Length), what);
        return Encoding.UTF8.GetString(buf, 0, Array.IndexOf(buf, (byte)0));
    }

    // ---- sources (worker) ----
    public string SourcesJson() => ReadJson((b, c, n) => _api->SourcesJson(Ctx, b, c, n));
    public void AddFolderSource(string dir) { fixed (byte* p = Z(dir)) Check(_api->AddFolderSource(Ctx, p)); }
    public void RemoveFolderSource(string dir) { fixed (byte* p = Z(dir)) Check(_api->RemoveFolderSource(Ctx, p)); }
    public string ArrivalRoot(ulong seq) => ReadPath((b, c) => _api->ArrivalRoot(Ctx, seq, (byte*)b, c));

    // ---- scan and plan (no-block) ----
    public ulong Scan(string root) { ulong id; fixed (byte* p = Z(root)) Check(_api->Scan(Ctx, p, &id)); return id; }
    public ulong ScanFiles(string pathsJson) { ulong id; fixed (byte* p = Z(pathsJson)) Check(_api->ScanFiles(Ctx, p, &id)); return id; }

    public ulong Plan(ulong scan, string? presetJson, string? markedJson)
    {
        ulong id;
        byte[] preset = Z(presetJson);
        byte[] marked = Z(markedJson);
        fixed (byte* pp = preset)
        fixed (byte* pm = marked)
        {
            Check(_api->Plan(Ctx, scan, presetJson is null ? null : pp, markedJson is null ? null : pm, &id));
        }
        return id;
    }

    public string PlanJson(ulong plan) => ReadJson((b, c, n) => _api->PlanJson(Ctx, plan, b, c, n));

    public void Select(ulong plan, int unit, string? day, bool selected)
    {
        byte[] d = Z(day);
        fixed (byte* p = d) Check(_api->Select(Ctx, plan, unit, day is null ? null : p, selected ? 1u : 0u));
    }

    /// <summary>Worker: may decode the file to make the thumbnail.</summary>
    public string Thumbnail(ulong plan, uint unit) => ReadPath((b, c) => _api->Thumbnail(Ctx, plan, unit, (byte*)b, c));

    // ---- jobs (no-block unless noted) ----
    public ulong Start(ulong plan) { ulong id; Check(_api->Start(Ctx, plan, &id)); return id; }
    public ulong ImportNow(string pathsJson) { ulong id; fixed (byte* p = Z(pathsJson)) Check(_api->ImportNow(Ctx, p, &id)); return id; }
    public void Pause(ulong job, bool paused) => Check(_api->Pause(Ctx, job, paused ? 1u : 0u));
    public void Cancel(ulong job) => Check(_api->Cancel(Ctx, job));
    public void SetPriority(ulong job, bool fast) => Check(_api->SetPriority(Ctx, job, fast ? 1u : 0u));

    public MvImportProgress Progress(ulong job)
    {
        MvImportProgress p;
        Check(_api->Progress(Ctx, job, &p));
        return p;
    }

    public string SummaryJson(ulong job) => ReadJson((b, c, n) => _api->SummaryJson(Ctx, job, b, c, n));
    public ulong RetryFailed(ulong job) { ulong id; Check(_api->RetryFailed(Ctx, job, &id)); return id; }
    public string UnfinishedJson() => ReadJson((b, c, n) => _api->UnfinishedJson(Ctx, b, c, n));
    public void Resume(ulong job) => Check(_api->Resume(Ctx, job));
    public string ReportPath(ulong job) => ReadPath((b, c) => _api->ReportPath(Ctx, job, (byte*)b, c));
    /// <summary>Worker: unmount and eject can take seconds.</summary>
    public void Eject(string root) { fixed (byte* p = Z(root)) Check(_api->Eject(Ctx, p)); }

    // ---- presets (worker) ----
    public string PresetsJson() => ReadJson((b, c, n) => _api->PresetsJson(Ctx, b, c, n));
    public void SavePreset(string json) { fixed (byte* p = Z(json)) Check(_api->SavePreset(Ctx, p)); }
    public void DeletePreset(string name) { fixed (byte* p = Z(name)) Check(_api->DeletePreset(Ctx, p)); }

    public void BindCard(string volumeId, string preset, bool autoImport)
    {
        fixed (byte* v = Z(volumeId))
        fixed (byte* p = Z(preset))
        {
            Check(_api->BindCard(Ctx, v, p, autoImport ? 1u : 0u));
        }
    }

    public string PreviewNamesJson(string presetJson)
    {
        byte[] preset = Z(presetJson);
        return ReadJson((b, c, n) => { fixed (byte* p = preset) return _api->PreviewNamesJson(Ctx, p, b, c, n); });
    }

    // ---- library tools ----
    public string HistoryJson() => ReadJson((b, c, n) => _api->HistoryJson(Ctx, b, c, n));
    public ulong VerifyFolder(string dir) { ulong id; fixed (byte* p = Z(dir)) Check(_api->VerifyFolder(Ctx, p, &id)); return id; }
}

/// <summary>
/// The core's add-on management (mediaviewer_addon.h, host side). The core
/// never downloads: the chrome fetches, the core verifies and installs.
/// Everything here but <see cref="SetPresentBusy"/> reads or hashes files:
/// worker threads only.
/// </summary>
public static unsafe partial class AddonNative
{
    private const string Library = NativeMethods.Library;

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_installed_json(byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_check_manifest(byte* manifest, uint manifestLen, byte* sig,
        uint sigLen, byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_sha256_file(byte* path, byte* output65);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_make_staging(byte* output, uint cap);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_install(byte* staged);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_remove(byte* id, uint keepData);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_family_usage(byte* family, ulong* used, ulong* ceiling);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial void mv_ai_hold_models(uint hold);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_load(IntPtr session, byte* id, byte* iface, IntPtr* outIface,
        byte* chrome, uint chromeCap);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_load_reader(IntPtr session, byte* id, byte* iface, IntPtr* outIface,
        byte* chrome, uint chromeCap);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_load_guest(IntPtr session, byte* id, byte* iface, IntPtr* outIface,
        byte* chrome, uint chromeCap);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_slot_addons_json(byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_unload(byte* id);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial void mv_present_set_busy(uint busy);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_volume_watch(IntPtr session, uint enable);

    // ---- open add-ons (docs/design/25): add-ons from other makers, data only ----------

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_open_addon_inspect(byte* package, byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_open_addon_install(byte* package, byte* approvedSha256, byte* output,
        uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_open_addon_list_json(byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_open_addon_remove(byte* folder);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_open_addon_theme_json(byte* addon, byte* theme, byte* output, uint cap,
        uint* needed);

    // ---- PR 56: declarative contributions (docs/design/25 "Settings page", "Keymap") ----

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_settings_json(byte* addon, byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_setting_set(byte* addon, byte* key, byte* valueJson, byte* output,
        uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_settings_forget(byte* addon);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_open_addon_keymap_json(byte* addon, byte* pack, byte* output, uint cap,
        uint* needed);

    /// <summary>The settings page of an open add-on (dotted id) or a first-party one
    /// ("import"), values folded in; null when it has none, is not installed, or the
    /// core predates PR 56.</summary>
    public static string? SettingsJson(string addonId)
    {
        byte[] addon = Z(addonId);
        try
        {
            return Json((b, c, n) =>
            {
                fixed (byte* a = addon) return mv_addon_settings_json(a, (byte*)b, c, (uint*)n);
            }, "mv_addon_settings_json");
        }
        catch (Exception ex) when (ex is MediaViewerException or EntryPointNotFoundException)
        {
            return null;
        }
    }

    /// <summary>Stores one value of that page (JSON text: true, 15, "english"):
    /// {"ok","message"}. Throws <see cref="MediaViewerException"/> when the core
    /// cannot answer at all.</summary>
    public static string SettingSet(string addonId, string key, string valueJson)
    {
        byte[] addon = Z(addonId);
        byte[] k = Z(key);
        byte[] v = Z(valueJson);
        return Json((b, c, n) =>
        {
            fixed (byte* a = addon)
            fixed (byte* pk = k)
            fixed (byte* pv = v)
            {
                return mv_addon_setting_set(a, pk, pv, (byte*)b, c, (uint*)n);
            }
        }, "mv_addon_setting_set");
    }

    /// <summary>Forgets what was chosen on the add-on's page (Remove without "Keep its settings").</summary>
    public static void SettingsForget(string addonId)
    {
        fixed (byte* p = Z(addonId)) Check(mv_addon_settings_forget(p), "mv_addon_settings_forget");
    }

    /// <summary>One keymap pack of an installed open add-on, for the shell to apply;
    /// null when the add-on or pack is gone.</summary>
    public static string? OpenKeymapJson(string addonId, string packId)
    {
        byte[] addon = Z(addonId);
        byte[] pack = Z(packId);
        try
        {
            return Json((b, c, n) =>
            {
                fixed (byte* a = addon)
                fixed (byte* k = pack)
                {
                    return mv_open_addon_keymap_json(a, k, (byte*)b, c, (uint*)n);
                }
            }, "mv_open_addon_keymap_json");
        }
        catch (Exception ex) when (ex is MediaViewerException or EntryPointNotFoundException)
        {
            return null;
        }
    }

    private static byte[] Z(string s) => Encoding.UTF8.GetBytes(s + "\0");

    /// <summary>What a package is, for the consent sheet (mediaviewer_addon.h). Installs nothing.</summary>
    public static string OpenInspect(string packagePath)
    {
        byte[] path = Z(packagePath);
        return Json((b, c, n) =>
        {
            fixed (byte* p = path) return mv_open_addon_inspect(p, (byte*)b, c, (uint*)n);
        }, "mv_open_addon_inspect");
    }

    /// <summary>
    /// Installs the package the user agreed to. Called once: the answer is a
    /// few hundred bytes, so the buffer is never too small and the call is
    /// never repeated for a size (an install must not run twice).
    /// </summary>
    public static string OpenInstall(string packagePath, string approvedSha256)
    {
        byte[] path = Z(packagePath);
        byte[] sha = Z(approvedSha256);
        byte[] buf = new byte[8 * 1024];
        uint needed = 0;
        MvStatus s;
        fixed (byte* p = path)
        fixed (byte* h = sha)
        fixed (byte* o = buf)
        {
            s = mv_open_addon_install(p, h, o, (uint)buf.Length, &needed);
        }
        Check(s, "mv_open_addon_install");
        return Encoding.UTF8.GetString(buf, 0, (int)Math.Max(0, Math.Min(needed, (uint)buf.Length) - 1));
    }

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_addon_commands_json(byte* output, uint cap, uint* needed);

    /// <summary>docs/design/25: the loaded add-ons' contributed commands; "[]" on an older core.</summary>
    public static string CommandsJson()
    {
        try
        {
            return Json((b, c, n) => mv_addon_commands_json((byte*)b, c, (uint*)n), "mv_addon_commands_json");
        }
        catch (EntryPointNotFoundException)
        {
            return "[]";
        }
    }

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_script_status_json(byte* output, uint cap, uint* needed);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_script_restart(byte* addonId);

    /// <summary>docs/design/25 PR 57: the script add-ons the core runs, for Settings
    /// (running, or stopped and why). Reads no file. "[]" on an older core.</summary>
    public static string ScriptStatus()
    {
        try
        {
            return Json((b, c, n) => mv_script_status_json((byte*)b, c, (uint*)n), "mv_script_status_json");
        }
        catch (EntryPointNotFoundException)
        {
            return "[]";
        }
    }

    /// <summary>Settings "Start again" for a stopped script add-on. Reads and
    /// hashes its files: a worker.</summary>
    public static void ScriptRestart(string addonId)
    {
        fixed (byte* p = Z(addonId)) Check(mv_script_restart(p), "mv_script_restart");
    }

    /// <summary>Installed open add-ons, re-verified. "[]" when none.</summary>
    public static string OpenList() =>
        Json((b, c, n) => mv_open_addon_list_json((byte*)b, c, (uint*)n), "mv_open_addon_list_json");

    public static void OpenRemove(string folder)
    {
        fixed (byte* p = Z(folder)) Check(mv_open_addon_remove(p), "mv_open_addon_remove");
    }

    /// <summary>A theme of an installed, verified add-on; null when it is gone
    /// or no longer verifies.</summary>
    public static string? OpenTheme(string addonId, string themeId)
    {
        byte[] addon = Z(addonId);
        byte[] theme = Z(themeId);
        try
        {
            return Json((b, c, n) =>
            {
                fixed (byte* a = addon)
                fixed (byte* t = theme)
                {
                    return mv_open_addon_theme_json(a, t, (byte*)b, c, (uint*)n);
                }
            }, "mv_open_addon_theme_json");
        }
        catch (MediaViewerException)
        {
            return null;
        }
    }

    private static void Check(MvStatus s, string what)
    {
        if (s == MvStatus.Ok) return;
        string message = Marshal.PtrToStringUTF8(NativeMethods.mv_last_error_message()) ?? what;
        throw new MediaViewerException(s, message, NativeMethods.mv_last_error_correlation_id());
    }

    private static string Json(Func<IntPtr, uint, IntPtr, MvStatus> call, string what)
    {
        uint cap = 16 * 1024;
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            byte[] buf = new byte[cap];
            uint needed = 0;
            MvStatus s;
            fixed (byte* p = buf) s = call((IntPtr)p, cap, (IntPtr)(&needed));
            if (s == MvStatus.Ok) return Encoding.UTF8.GetString(buf, 0, (int)Math.Max(0, needed - 1));
            if (s != MvStatus.InvalidArg || needed <= cap) Check(s, what);
            cap = needed + 256;
        }
        throw new MediaViewerException(MvStatus.Internal, what, 0);
    }

    public static string InstalledJson() =>
        Json((b, c, n) => mv_addon_installed_json((byte*)b, c, (uint*)n), "mv_addon_installed_json");

    /// <summary>
    /// Issue #402: the installed add-ons a window loads for their screens and slots
    /// alone, from their signed manifests, hashing no file (a later window must not
    /// hash the AI pack to find Places). <see cref="Load"/> verifies the one it loads.
    /// </summary>
    public static string SlotAddonsJson() =>
        Json((b, c, n) => mv_addon_slot_addons_json((byte*)b, c, (uint*)n), "mv_addon_slot_addons_json");

    public static string CheckManifest(byte[] manifest, byte[]? signature)
    {
        byte[] sig = signature ?? Array.Empty<byte>();
        return Json((b, c, n) =>
        {
            fixed (byte* m = manifest)
            fixed (byte* s = sig)
            {
                return mv_addon_check_manifest(m, (uint)manifest.Length, sig.Length == 0 ? null : s,
                    (uint)sig.Length, (byte*)b, c, (uint*)n);
            }
        }, "mv_addon_check_manifest");
    }

    public static string Sha256File(string path)
    {
        byte* hex = stackalloc byte[65];
        fixed (byte* p = Z(path)) Check(mv_addon_sha256_file(p, hex), "mv_addon_sha256_file");
        return Marshal.PtrToStringUTF8((IntPtr)hex) ?? "";
    }

    public static string MakeStaging()
    {
        byte[] buf = new byte[32 * 1024];
        fixed (byte* p = buf) Check(mv_addon_make_staging(p, (uint)buf.Length), "mv_addon_make_staging");
        return Encoding.UTF8.GetString(buf, 0, Array.IndexOf(buf, (byte)0));
    }

    public static void Install(string stagedDir)
    {
        fixed (byte* p = Z(stagedDir)) Check(mv_addon_install(p), "mv_addon_install");
    }

    public static void Remove(string id, bool keepData)
    {
        fixed (byte* p = Z(id)) Check(mv_addon_remove(p, keepData ? 1u : 0u), "mv_addon_remove");
    }

    /// <summary>Removed to install again at once (Remove and install again): its
    /// data kept, and nothing it set up outside the app undone (mv_addon_remove's
    /// keep_data 2; a Phone access host keeps running).</summary>
    public static void RemoveForReinstall(string id)
    {
        fixed (byte* p = Z(id)) Check(mv_addon_remove(p, 2u), "mv_addon_remove");
    }

    /// <summary>Milestone H: a family's installed bytes and its ceiling (0 = none).
    /// An older core without the export reports (0, 0).</summary>
    public static (ulong Used, ulong Ceiling) FamilyUsage(string family)
    {
        ulong used = 0, ceiling = 0;
        try
        {
            fixed (byte* p = Z(family)) Check(mv_addon_family_usage(p, &used, &ceiling), "mv_addon_family_usage");
        }
        catch (EntryPointNotFoundException)
        {
            return (0, 0);
        }
        return (used, ceiling);
    }

    /// <summary>Next <see cref="Load"/> of Local search through the host door
    /// attaches without opening the towers (Settings). Consumed by that load.</summary>
    public static void HoldAiModels(bool hold) => mv_ai_hold_models(hold ? 1u : 0u);

    /// <summary>Loads (or returns the loaded) add-on; the interface table and the chrome path.</summary>
    /// <remarks><paramref name="reader"/>: through the add-on's read-only door, for a window whose
    /// process does not host the add-ons (docs/design/18 "One host process", 2026-10-07).
    /// <see cref="MvStatus.NotFound"/> then means nothing is indexed yet. <see cref="MvStatus.Io"/>:
    /// the add-on verified but Windows would not load it; the exception's message says why.
    /// <paramref name="guest"/> (issue #402): the add-on's own entry in such a window, for one that
    /// only reads (it fills screens and slots); the store is left alone.</remarks>
    public static (IntPtr Interface, string ChromePath) Load(MediaViewerSession session, string id, string interfaceId,
        bool reader = false, bool guest = false)
    {
        byte[] chrome = new byte[32 * 1024];
        IntPtr iface = IntPtr.Zero;
        bool added = false;
        session.Handle.DangerousAddRef(ref added);
        try
        {
            fixed (byte* i = Z(id))
            fixed (byte* f = Z(interfaceId))
            fixed (byte* c = chrome)
            {
                IntPtr h = session.Handle.DangerousGetHandle();
                if (reader) Check(mv_addon_load_reader(h, i, f, &iface, c, (uint)chrome.Length), "mv_addon_load_reader");
                else if (guest) Check(mv_addon_load_guest(h, i, f, &iface, c, (uint)chrome.Length), "mv_addon_load_guest");
                else Check(mv_addon_load(h, i, f, &iface, c, (uint)chrome.Length), "mv_addon_load");
            }
        }
        finally
        {
            if (added) session.Handle.DangerousRelease();
        }
        return (iface, Encoding.UTF8.GetString(chrome, 0, Array.IndexOf(chrome, (byte)0)));
    }

    public static void Unload(string id)
    {
        fixed (byte* p = Z(id)) Check(mv_addon_unload(p), "mv_addon_unload");
    }

    public static void SetPresentBusy(bool busy) => mv_present_set_busy(busy ? 1u : 0u);

    /// <summary>The base app's card watch for the one-time Import hint.</summary>
    public static void WatchVolumes(MediaViewerSession? session)
    {
        if (session is null)
        {
            Check(mv_volume_watch(IntPtr.Zero, 0), "mv_volume_watch");
            return;
        }
        bool added = false;
        session.Handle.DangerousAddRef(ref added);
        try { Check(mv_volume_watch(session.Handle.DangerousGetHandle(), 1), "mv_volume_watch"); }
        finally { if (added) session.Handle.DangerousRelease(); }
    }
}

/// <summary>
/// What the base chrome gives an add-on's chrome (docs/design/18: "given the
/// chrome's IAddonHost"). Lives in this assembly so the add-on's own
/// AssemblyLoadContext shares the one type.
/// </summary>
public interface IAddonHost
{
    /// <summary>Queue work on the chrome's UI thread.</summary>
    void Post(Action action);
    /// <summary>Open a file in the main viewer (culling before copying).</summary>
    void OpenInViewer(string path);
    /// <summary>The viewer's marked files, for selection "marked".</summary>
    IReadOnlyList<string> MarkedPaths();
    /// <summary>A progress line for the command bar while a job runs; null hides it.</summary>
    void SetStatus(string? text);
    /// <summary>A system notification when a job finishes (docs/design/18).</summary>
    void Notify(string title, string body);
}

/// <summary>An add-on chrome's entry point: one public type implementing it.</summary>
public interface IAddonChrome
{
    void Attach(IAddonHost host, IntPtr interfaceTable);
    /// <summary>Open the window, optionally on a source.</summary>
    void Open(string? sourceRoot);
    /// <summary>Ctrl+Shift+F7: import these now with the last preset.</summary>
    void ImportNow(string pathsJson);
    /// <summary>An add-on completion from the session queue.</summary>
    void OnEvent(AddonCompletion e);
    void Shutdown();
}

// ---- Milestone H ---------------------------------------------------------------
// New interfaces, never new members on the two above: an installed Import
// 1.0.0 chrome was compiled against IAddonHost / IAddonChrome as they are.

/// <summary>What is on screen, for find-similar and match walking.</summary>
/// <param name="Path">The open item's path; empty when nothing is open.</param>
/// <param name="PositionMs">The clip's position; -1 for a still.</param>
public readonly record struct AddonCurrentItem(string Path, bool IsVideo, long PositionMs, bool Paused);

/// <summary>The base chrome's colour roles, for an add-on to match it.</summary>
public enum AddonColour
{
    Canvas, PanelBg, Surface, Title, Body, Hairline, Selection, Accent,
}

/// <summary>
/// Milestone H additions to <see cref="IAddonHost"/> (docs/design/17 "UI and
/// commands"). Every member is UI-thread only unless it says otherwise, and
/// none of them blocks.
/// </summary>
public interface IAddonHost2 : IAddonHost
{
    /// <summary>The main window, to centre a panel over and to own it.</summary>
    IntPtr MainWindow { get; }

    /// <summary>The folder the viewer has open, or the one an open result list came from; null for none.</summary>
    string? CurrentFolder { get; }

    AddonCurrentItem CurrentItem();

    /// <summary>
    /// Shows <paramref name="paths"/> as the viewer's listing (mv_folder_open_list):
    /// the gallery, filmstrip and keys work over it as over a folder. A clip with
    /// a moment opens paused on it. <paramref name="gallery"/> opens the grid (G).
    /// </summary>
    void OpenList(string title, IReadOnlyList<string> paths, IReadOnlyList<long>? momentsMs,
                  int selectIndex, bool gallery);

    /// <summary>Seeks the open clip; a paused clip stays paused.</summary>
    void SeekVideo(long ms, bool exact);

    /// <summary>Accent dots over the scrub bar; empty clears. The current one is larger.</summary>
    void SetScrubMarkers(IReadOnlyList<long> ms, int currentIndex);

    /// <summary>The compact pill in the command bar; null hides it. Clicking it
    /// runs <see cref="SearchCommand.Open"/>.</summary>
    void SetIndexingStatus(string? text, bool busy);

    /// <summary>Opens Settings (Local search is on its General page).</summary>
    void ShowSettings();

    /// <summary>Whether a family piece ("ai-faces", "ai-cuda") is installed and verified.</summary>
    bool IsPieceInstalled(string pieceId);

    /// <summary>ARGB of a base colour role, current for light / dark / high contrast.</summary>
    uint Colour(AddonColour role);

    /// <summary>The base UI font as a FontFamily source string, and its size.</summary>
    string UiFontFamily { get; }
    double UiFontSize { get; }

    /// <summary>False when Windows asks for reduced motion.</summary>
    bool AnimationsEnabled { get; }

    /// <summary>Raised on the UI thread when appearance or contrast changes.</summary>
    event Action? ThemeChanged;
}

/// <summary>
/// The command-bar pill's ring and menu (#200, the Mac's LocalSearchBarItem).
/// A new interface, not new members on <see cref="IAddonHost2"/>: an installed
/// pack's chrome was compiled against that as it is. A chrome that finds no
/// IAddonHost3 keeps calling <see cref="IAddonHost2.SetIndexingStatus"/>, and
/// one compiled against this must reach it only from a method that can fail
/// to load on an older host (AiChrome.ReportPill).
/// </summary>
public interface IAddonHost3 : IAddonHost2
{
    /// <summary>
    /// <see cref="IAddonHost2.SetIndexingStatus"/> with the ring's
    /// <paramref name="fraction"/> (0…1 of the pass the text names; negative
    /// for none) and whether indexing is waiting on battery, when the pill's
    /// menu offers <see cref="SearchCommand.IndexAnyway"/>.
    /// </summary>
    void SetIndexingPill(string? text, bool busy, double fraction, bool onBattery);
}

/// <summary>
/// docs/design/25 PR 56 (theme API 2): the shape of the theme in use, as scales of
/// the chrome's own literals (1 = unchanged). A separate interface, never new
/// members on <see cref="IAddonHost2"/>: an installed add-on was compiled
/// against it as it is. UI thread; resolved once when the theme is applied.
/// </summary>
public interface IAddonThemeShape
{
    /// <summary>Corner radii, 0..2.</summary>
    double RadiusScale { get; }
    /// <summary>Padding and spacing, 0.75..1.25.</summary>
    double Density { get; }
    /// <summary>Font sizes, 0.85..1.25.</summary>
    double TypeScale { get; }
}

/// <summary>
/// #482: the Local search model picker (the add-on's own window) asks the host
/// to install the family pieces the chosen tier and its checkboxes need, as
/// their Install buttons in Settings would. A new interface, never new members
/// on <see cref="IAddonHost2"/>: an installed pack's chrome was compiled
/// against that as it is. A chrome compiled against this reaches it only from
/// a method that can fail to load on an older host (AiChrome.ReportPill's
/// pattern); without it, the pieces stay to be installed from Settings.
/// </summary>
public interface IAddonPieces
{
    /// <summary>
    /// Queues installs of these pieces ("ai-faces", "ai-audio", "ai-docs",
    /// "ai-large"), one after another. Ids the host does not offer this way
    /// are ignored; an installed or already queued piece is skipped. Any
    /// thread (the host marshals to its UI thread); never blocks.
    /// </summary>
    void InstallPieces(IReadOnlyList<string> pieceIds);
}

/// <summary>
/// #814 (docs/design/16 "Gallery"): All photos (Ctrl+Shift+T) as a dated list the
/// gallery groups by date, with the Memories row over it. A new interface, never new
/// members on <see cref="IAddonHost2"/>: an installed pack's chrome was compiled
/// against that as it is. A chrome compiled against this reaches it only from a
/// method that can fail to load on an older host (AiChrome.ReportPill's pattern);
/// without it the list opens as a plain one.
/// </summary>
public interface IAddonDatedList
{
    /// <summary>
    /// <see cref="IAddonHost2.OpenList"/> in the gallery, for a list in date order:
    /// <paramref name="days"/> is each path's capture day (yyyymmdd, 0 No date), the
    /// gallery's Group becomes <paramref name="group"/> (1 Days, 2 Months, 3 Years) when
    /// it is None, and <paramref name="memoriesJson"/> is the Memories row, a JSON array
    /// of {"title","detail","first","count","cover"} whose numbers are positions in
    /// <paramref name="paths"/> ("" or "[]" for none). UI thread or any (posted).
    /// </summary>
    void OpenDatedList(string title, IReadOnlyList<string> paths, IReadOnlyList<int> days, int group,
                       string memoriesJson);
}

/// <summary>The search commands the native router forwards (ShowAddon kinds).</summary>
public static class SearchCommand
{
    public const int Open = 0;        // Ctrl+F
    public const int Similar = 1;     // Ctrl+Shift+F
    public const int NextMatch = 2;   // N on a clip
    public const int PrevMatch = 3;   // Shift+N
    public const int IndexAnyway = 4; // the pill's menu, on battery (#200); an older chrome returns false
    public const int ThisPerson = 5;  // Ctrl+Shift+P: the person whose face is on screen; an older chrome returns false
    public const int Timeline = 6;    // Ctrl+Shift+T (#814): All photos in the gallery, by date, with Memories; an older chrome returns false
    public const int ClearOut = 7;    // Clear out… (#832): the review of likely junk; an older chrome returns false
    // #832 S2: the review's keys in mode::review, and Esc leaving it (the host already left the mode).
    public const int ClearOutBin = 8;
    public const int ClearOutKeep = 9;
    public const int ClearOutSkip = 10;
    public const int ClearOutUndo = 11;
    public const int ClearOutKeepLike = 12;
    public const int ClearOutLeave = 13;
}

/// <summary>
/// #832 S2: what Clear out asks of the viewer. A separate interface, never new
/// members on <see cref="IAddonHost2"/>. Thread-safe (posted to the UI thread).
/// </summary>
public interface IClearOutHost
{
    /// <summary>The list just opened is a Clear-out review: the review's keys
    /// (mode::review) are live until <see cref="EndClearoutReview"/> or another list.</summary>
    void StartClearoutReview();

    /// <summary>The review is over; <paramref name="leaveList"/> goes back to the folder.</summary>
    void EndClearoutReview(bool leaveList);

    /// <summary>The open list's item at <paramref name="index"/> on the canvas.</summary>
    void SelectListItem(int index);
}

/// <summary>
/// docs/design/25 (2026-10-03): the commands an add-on's manifest contributes come
/// to its chrome by their own ids, with the payload the row asked for as
/// JSON (an array of paths for "marks" and "marked_or_current", an object for
/// "screen", null for "none"). A chrome without this interface gets the frozen
/// <see cref="IAddonChrome"/> calls for the two ids Import always had.
/// </summary>
public interface IAddonCommands
{
    /// <summary>False: the add-on had nothing to do, and the key falls through.</summary>
    bool RunCommand(string id, string payloadJson);
}

/// <summary>The AI chrome's side of Milestone H, next to <see cref="IAddonChrome"/>.</summary>
public interface ISearchChrome
{
    /// <summary>A <see cref="SearchCommand"/> from the router. False: nothing to do.</summary>
    bool RunCommand(int command);

    /// <summary>The viewer opened a folder (null: a result list or nothing).</summary>
    void OnFolderChanged(string? dir);

    /// <summary>The viewer's current item changed (null: nothing open).</summary>
    void OnItemChanged(string? path);

    /// <summary>
    /// The management panel for Settings → Local search, a
    /// Microsoft.UI.Xaml.UIElement (object here: this assembly does not
    /// reference WinUI). Built for an island: no TextBox.
    /// </summary>
    object? BuildSettingsPanel();

    /// <summary>A family piece (ai-faces, ai-cuda) was installed or removed while
    /// the pack is loaded: the chrome asks the pack to pick it up.</summary>
    void OnPiecesChanged();

    /// <summary>Settings → File types "Show audio files", sent when the chrome
    /// attaches and whenever it changes: audio files are indexed and searched
    /// only while it is on (#355). A default body, so an older search chrome
    /// still loads.</summary>
    void OnShowAudioChanged(bool on) { }

    /// <summary>Settings → File types "Show documents", sent the same way: PDF
    /// and DOCX files are indexed for their words and searched only while it is
    /// on (#354). A default body, so an older search chrome still loads.</summary>
    void OnShowDocumentsChanged(bool on) { }
}

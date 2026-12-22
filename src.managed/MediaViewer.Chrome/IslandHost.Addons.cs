// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.IO.Compression;
using System.Net;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text.Json;
using MediaViewer.Interop;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;

namespace MediaViewer.Chrome;

/// <summary>
/// Add-ons (docs/design/18 "Add-ons: how Import is installed"): Settings → Add-ons,
/// the download, the one-time card hint, and loading an installed add-on's
/// chrome into its own <see cref="AssemblyLoadContext"/>. Milestone H adds the
/// AI pack (docs/design/17 "The AI pack"): a second add-on with a chrome, and two
/// pieces of its family with none (IslandHost.LocalSearch.cs is its Settings).
/// </summary>
/// <remarks>
/// The download is a plain GET of fixed release-asset URLs on the update
/// channel: no query, no cookies, no identifier, nothing about the user's
/// files (rule 6). The core verifies the signed manifest before the archive
/// is even requested, the archive's SHA-256 before it is opened, and every
/// extracted file (and that there is nothing extra) before it is installed;
/// it verifies again at every load. With nothing installed, nothing here
/// writes a byte, and no add-on's commands exist.
/// </remarks>
public static partial class IslandHost
{
    private const string UpdateReleaseBase = "https://github.com/longtimeno-c/mediaviewer/releases/latest/download/";

    // Dir: the installed version's folder (its sibling "data" holds the add-on's own files).
    private sealed record AddonState(bool Installed, string Version, string State, long Size, bool Loaded,
        string Description = "", string HintText = "", string Dir = "", bool Settings = false);

    // Whether the release channel has a piece this build can install. Only
    // a manifest that verifies counts: the button never offers a download that
    // does not exist or that the core would refuse.
    private enum OfferKind { Unknown, Checking, Available, NotPublished, NeedsNewerApp, Unreachable }
    private sealed record AddonOffer(OfferKind Kind, long ArchiveSize, long InstalledSize = 0, string Version = "",
        string Description = "", string HintText = "");

    // Dotted numeric versions ("0.1.10" > "0.1.9"), as the store compares them.
    private static bool IsNewer(string published, string installed)
    {
        int[] a = Array.ConvertAll(published.Split('.'), p => int.TryParse(p, out int n) ? n : 0);
        int[] b = Array.ConvertAll(installed.Split('.'), p => int.TryParse(p, out int n) ? n : 0);
        for (int i = 0; i < Math.Max(a.Length, b.Length); ++i)
        {
            int x = i < a.Length ? a[i] : 0, y = i < b.Length ? b[i] : 0;
            if (x != y) return x > y;
        }
        return false;
    }

    // A newer published version of an installed add-on or piece, or null.
    private static string? UpdateVersion(AddonSlot slot) =>
        slot.State.Installed && slot.Offer.Kind == OfferKind.Available && slot.Offer.Version.Length > 0 &&
        IsNewer(slot.Offer.Version, slot.State.Version) ? slot.Offer.Version : null;

    /// <summary>
    /// One add-on or family piece. Pieces (<see cref="Parent"/> set) have no
    /// native entry and no chrome: the parent's add-on finds them itself.
    /// </summary>
    private sealed class AddonSlot(string id, string name, string? iface, string? parent)
    {
        public string Id { get; } = id;
        public string Name { get; } = name;
        public string? Interface { get; } = iface;
        public string? Parent { get; } = parent;
        public string Channel => UpdateReleaseBase + $"mediaviewer-addon-{Id}-win-x64";
        public AddonState State { get; set; } = new(false, "", "", 0, false);
        public AddonOffer Offer { get; set; } = new(OfferKind.Unknown, 0);
        public bool ProbeRunning { get; set; }
        public bool Busy { get; set; }
        // Being removed (the AI family's rows say "Removing…"); Busy alone is
        // also a load in flight.
        public bool Removing { get; set; }
        // The install in progress (null: none) and the bar of the row on screen,
        // updated in place: rebuilding the row would drop keyboard focus at
        // every 1 %. A row rebuilt for a state change makes a new bar.
        public AddonPhase? Phase { get; set; }
        public AddonProgressView? Progress { get; set; }
        // #525: why the last install did not finish (null: it did, or none ran),
        // drawn with its next step until the next install starts.
        public MediaViewer.Shared.InstallFailure? Failure { get; set; }
        public IAddonChrome? Chrome { get; set; }
        public AddonLoadContext? Alc { get; set; }
        public bool Usable => State.Installed && State.State == "ok";
    }

    private static readonly AddonSlot ImportSlot = new("import", "Import", "mv.import.1", null);
    private static readonly AddonSlot AiSlot = new("ai", "Local search", AiApi.InterfaceId, null);
    private static readonly AddonSlot FacesSlot = new("ai-faces", "People", null, "ai");
    private static readonly AddonSlot CudaSlot = new("ai-cuda", "NVIDIA acceleration", null, "ai");
    // 2026-09-27: sounds (CLAP) and speech (Whisper) in videos.
    private static readonly AddonSlot AudioSlot = new("ai-audio", "Audio", null, "ai");
    // #354 D3: a text model, so document words also match by meaning.
    private static readonly AddonSlot DocsSlot = new("ai-docs", "Documents", null, "ai");
    // #482: the Maxxed tier's picture tower (ViT-H/14, our own export, ~2 GB).
    // Installed when the add-on's model picker chooses Maxxed (InstallPieces).
    private static readonly AddonSlot LargeSlot = new("ai-large", "Large pictures", null, "ai");
    private static readonly AddonSlot[] AddonSlots = { ImportSlot, AiSlot, FacesSlot, AudioSlot, DocsSlot, LargeSlot, CudaSlot };

    /// <summary>What an install is doing, for the bar under its button (the
    /// Mac's AddonChannel.Phase): a determinate download, then the checking
    /// and installing steps, which have no fraction to show.</summary>
    private enum AddonPhaseKind { Downloading, Checking, Installing }

    private readonly record struct AddonPhase(AddonPhaseKind Kind, long Done = 0, long Total = 0)
    {
        // Null until the first bytes arrive, or while the size is unknown:
        // the bar is indeterminate (animated) rather than a frozen 0 %.
        public double? Fraction => Kind == AddonPhaseKind.Downloading && Total > 0 && Done > 0
            ? Math.Min(1.0, (double)Done / Total) : null;

        public string Text => Kind switch
        {
            // #525: the steps' words are shared with the Mac (InstallWords).
            AddonPhaseKind.Downloading when Done <= 0 => MediaViewer.Shared.InstallWords.Connecting,
            AddonPhaseKind.Downloading => Total > 0
                ? MediaViewer.Shared.InstallWords.Downloaded(MediaViewer.Shared.ByteSize.Text(Done), MediaViewer.Shared.ByteSize.Text(Total))
                : MediaViewer.Shared.ByteSize.Text(Done),
            AddonPhaseKind.Checking => MediaViewer.Shared.InstallWords.Verifying,
            _ => MediaViewer.Shared.InstallWords.Installing,
        };
    }

    /// <summary>An install's bar, in the one progress language (ProgressLine):
    /// "Downloading · 412 of 1080 MB · about 2 min left" while downloading, then
    /// the checking and installing steps over a sweeping bar.</summary>
    private sealed class AddonProgressView
    {
        // A JobBar under the line, not a ProgressBar: WinUI's has no default
        // style in this island app, and entering the tree fail-fasts (IslandHost.Clip.cs).
        private readonly ProgressLine _line = new();

        public AddonProgressView(double width)
        {
            Root = _line.Root;
            Root.Width = width;
            Root.HorizontalAlignment = HorizontalAlignment.Left;
        }

        public StackPanel Root { get; }

        public void Show(AddonPhase p)
        {
            bool downloading = p.Kind == AddonPhaseKind.Downloading;
            string verb = !downloading ? p.Text.TrimEnd('…') : p.Done <= 0 ? "Connecting" : "Downloading";
            string? detail = downloading && p.Done > 0
                ? p.Total > 0 ? MediaViewer.Shared.ProgressWords.Amounts(p.Done, p.Total) : MediaViewer.Shared.ByteSize.Text(p.Done)
                : null;
            // One download's meter: its size names it.
            string? key = downloading && p.Total > 0 ? $"addon-download-{p.Total}" : null;
            _line.Show(verb, p.Fraction, detail, key, key is not null);
        }

        /// <summary>The bar at <paramref name="fraction"/> (null: indeterminate)
        /// with <paramref name="text"/> as its line; open add-on downloads use
        /// this with their own sizes (IslandHost.OpenAddons.cs).</summary>
        public void Show(double? f, string text) => _line.Show(text, f);
    }

    // A new bar for the row being built, showing the slot's current phase;
    // progress reports then update it in place (slot.Progress). Not the old
    // bar moved across: detaching it by its Parent missed, and appending it
    // to the new row threw "Element is already the child of another element"
    // out of the Install click -- a fail-fast the moment a second piece was
    // queued behind Core (measured, 0.1.20).
    private static FrameworkElement ProgressFor(AddonSlot slot, double width)
    {
        slot.Progress = new AddonProgressView(width);
        slot.Progress.Show(slot.Phase ?? new AddonPhase(AddonPhaseKind.Downloading));
        return slot.Progress.Root;
    }

    // Reports land on the UI thread through the dispatcher, whichever thread
    // made the reporter. Progress<T> depends on the creating thread's
    // SynchronizationContext; before EnsureApp installed one, it reported on
    // the thread pool and the bar threw RPC_E_WRONG_THREAD (0.1.19: a crash
    // while the Local search pack installed).
    private static IProgress<AddonPhase> PhaseReporter(AddonSlot slot) => new UiProgress<AddonPhase>(p =>
    {
        if (!slot.Busy) return;  // a late report after the install finished
        slot.Phase = p;
        slot.Progress?.Show(p);
    });

    private sealed class UiProgress<T>(Action<T> handler) : IProgress<T>
    {
        public void Report(T value) => DispatcherQueueControllerTryEnqueue(() => handler(value));
    }

    private static bool _addonsStarted;
    // The first installed-state read has landed (StartAddons). It verifies
    // every installed file, seconds for the AI pack; until then Settings says
    // it is checking and offers no Install: the channel probe answering first
    // made it offer a download of what was already installed (owner report,
    // 2026-09-27).
    private static bool _addonStatesRead;
    private static StackPanel? _addonRow;
    private static TextBlock? _addonStatus;
    private static Button? _importHint;
    private static Button? _importHintDismiss;
    private static TextBlock? _importProgressLabel;
    private static bool _hintAfterProbe;

    private static readonly HttpClient AddonHttp = CreateAddonClient();

    private static HttpClient CreateAddonClient()
    {
        var client = new HttpClient(new HttpClientHandler { UseCookies = false }) { Timeout = TimeSpan.FromMinutes(30) };
        client.DefaultRequestHeaders.UserAgent.ParseAdd("MediaViewer");
        return client;
    }

    // docs/design/16 "Window": every window is its own process (Ctrl+N). Add-ons -- the
    // AI pack and its indexer, Import's volume watch -- run in one of them only,
    // the first to own this mutex: two indexers would write one index. It is the
    // process's until it exits, and the next window to start takes it over.
    private static System.Threading.Mutex? _addonHostMutex;

    private static bool ClaimAddonHost()
    {
        try
        {
            var mutex = new System.Threading.Mutex(false, @"Local\MediaViewer.AddonHost");
            bool owned;
            try { owned = mutex.WaitOne(0); }
            catch (System.Threading.AbandonedMutexException) { owned = true; }  // its owner crashed
            if (!owned)
            {
                mutex.Dispose();
                return false;
            }
            _addonHostMutex = mutex;  // held, never released, until exit
            return true;
        }
        catch (Exception ex) when (ex is UnauthorizedAccessException or System.IO.IOException)
        {
            return true;  // cannot tell: as before, this process hosts them
        }
    }

    // Another window's process hosts the add-ons (ClaimAddonHost lost): this
    // window searches through the AI pack's read-only reader (2026-10-07,
    // owner: "make the AI available in more than one instance"). It indexes
    // nothing, loads no Import, and installs or removes nothing: the store is
    // the host window's.
    private static bool _addonsElsewhere;

    // The reader found nothing indexed yet (MvStatus.NotFound): Ctrl+F tries
    // again, at most this often, once the host window has indexed a folder.
    private static long _aiReaderEmptyAt;
    private const long ReaderRetryMs = 10_000;

    /// <summary>Once a session is borrowed: load installed add-ons, watch for cards.</summary>
    private static void StartAddons()
    {
        if (_addonsStarted || _folderSession is null) return;
        _addonsStarted = true;
        if (!ClaimAddonHost())
        {
            // Nothing yet: the reader starts when this window first searches
            // (EnsureReaderStarted). Reading the add-on states hashes every
            // installed file (~1.2 GB with the AI pack, once per process) and the
            // reader holds a text model: neither may compete with this window's
            // first pixel, nor cost a window that never searches.
            _addonsElsewhere = true;
            // Issue #402: the add-ons that fill screens and slots load in every
            // window, this one too, on a worker. They are found by manifest, so
            // this hashes Places' files, never the AI pack's.
            MediaViewerSession guestSession = _folderSession;
            _ = Task.Run(() => StartSlotAddons(guestSession, guest: true));
            return;
        }
        // "Tray": the server menu while `driftwire host` runs, the first window's alone
        // (docs/plans/self-hosted.md "Tray"; Phone access itself is an add-on now).
        HostTrayNative.Start();
        MediaViewerSession session = _folderSession;
        _ = Task.Run(() =>
        {
            Dictionary<string, AddonState> states = ReadAddonStates();
            try { AddonNative.WatchVolumes(session); }
            catch (MediaViewerException ex) { System.Diagnostics.Debug.WriteLine(ex.Message); }
            // docs/design/25 PRs 58-59: the add-ons that fill screens and slots, on
            // this worker, after the first-party ones are read.
            StartSlotAddons(session);
            // Issue #299: an index left unfinished last session is not resumed by
            // itself. The pack's resume.json (beside index.db) says which roots
            // wait, so the window can ask without loading the pack.
            AddonState? ai = states.GetValueOrDefault(AiSlot.Id);
            List<UnfinishedRoot> unfinished = ai is { State: "ok" } && ai.Dir.Length > 0
                ? ReadUnfinishedRoots(ai.Dir) : new List<UnfinishedRoot>();
            DispatcherQueueControllerTryEnqueue(() =>
            {
                ApplyAddonStates(states);
                if (ImportSlot.Usable) LoadAddon(ImportSlot);
                // The AI pack is verified here, not loaded (issue #292,
                // docs/design/17 "Starting on demand"): no runtime, no model
                // sessions, no indexing threads until the first search
                // (OpenFileSearch) or Settings' Start now. The search icon
                // offers it meanwhile (AiOnDemand).
                UpdatePathSearchButton();
                AlertIfUnusable(ImportSlot);
                AlertIfUnusable(AiSlot);
                RefreshAddonRow();
                RefreshLocalSearch();
                MaybeShowResumeNotice(unfinished);
            });
        });
    }

    private static bool _readerStarted;

    /// <summary>
    /// A later window, at its first Ctrl+F, search icon or Settings: read what is
    /// installed and load Local search through the reader, nothing else. A search
    /// asked for meanwhile (<see cref="_searchOpenPending"/>) opens once it attaches,
    /// or as a file search when Local search is not installed.
    /// </summary>
    private static void EnsureReaderStarted()
    {
        if (!_addonsElsewhere || _readerStarted || _folderSession is null) return;
        _readerStarted = true;
        _ = Task.Run(() =>
        {
            Dictionary<string, AddonState> states = ReadAddonStates();
            DispatcherQueueControllerTryEnqueue(() =>
            {
                ApplyAddonStates(states);
                AlertIfUnusable(AiSlot);
                if (AiSlot.Usable)
                {
                    LoadAddon(AiSlot);
                }
                else if (_searchOpenPending)
                {
                    _searchOpenPending = false;
                    OpenSearchFromPath();
                }
                RefreshAddonRow();
                RefreshLocalSearch();
            });
        });
    }

    // Worker: hashes every installed file. One read for every slot.
    private static Dictionary<string, AddonState> ReadAddonStates()
    {
        var states = new Dictionary<string, AddonState>(StringComparer.Ordinal);
        try
        {
            using JsonDocument doc = JsonDocument.Parse(AddonNative.InstalledJson());
            foreach (JsonElement a in doc.RootElement.EnumerateArray())
            {
                string id = a.GetProperty("id").GetString() ?? "";
                if (Array.FindIndex(AddonSlots, s => s.Id == id) < 0) continue;
                states[id] = new AddonState(true, a.GetProperty("version").GetString() ?? "",
                    a.GetProperty("state").GetString() ?? "invalid", a.GetProperty("size").GetInt64(),
                    a.GetProperty("loaded").GetBoolean(),
                    // docs/design/25: Settings' line and the card hint, from the manifest.
                    a.TryGetProperty("description", out JsonElement d) ? d.GetString() ?? "" : "",
                    a.TryGetProperty("hint_text", out JsonElement h) ? h.GetString() ?? "" : "",
                    a.TryGetProperty("dir", out JsonElement dir) ? dir.GetString() ?? "" : "",
                    // PR 56: it has a settings page (IslandHost.AddonSettings.cs).
                    a.TryGetProperty("settings", out JsonElement st) && st.ValueKind == JsonValueKind.True);
            }
        }
        catch (Exception ex) when (ex is MediaViewerException or JsonException or KeyNotFoundException)
        {
            System.Diagnostics.Debug.WriteLine(ex.Message);
        }
        return states;
    }

    // UI thread. The Loaded bit is the chrome's own truth, not the file listing's.
    private static void ApplyAddonStates(Dictionary<string, AddonState> states)
    {
        foreach (AddonSlot slot in AddonSlots)
        {
            AddonState next = states.GetValueOrDefault(slot.Id) ?? new AddonState(false, "", "", 0, false);
            slot.State = next with { Loaded = slot.Chrome is not null };
        }
        _addonStatesRead = true;
        StartAddonUpdateCheck();  // #525
        RefreshAddonUpdates();
        // PR 56: what is installed changed, so may the settings pages shown.
        if (_settingsHost is not null) RefreshFirstPartyPages();
    }

    // ---- loading -------------------------------------------------------------

    /// <summary>Resolves the add-on's own dependencies from its folder; shares
    /// MediaViewer.Interop (IAddonHost) and WinUI with the chrome's context.</summary>
    /// <remarks>
    /// The shell loads this chrome through hostfxr's
    /// load_assembly_and_get_function_pointer, which puts it and its
    /// dependencies (Interop, WinUI, WinRT) in an isolated component context,
    /// not Default. Returning null would fall back to Default, which holds only
    /// the framework: MediaViewer.Interop is not found there (issue #58), and
    /// a second copy would not share IAddonChrome's type identity anyway.
    /// </remarks>
    private sealed class AddonLoadContext(string id, string mainAssembly)
        : AssemblyLoadContext("addon-" + id, isCollectible: true)
    {
        private static readonly AssemblyLoadContext HostContext =
            GetLoadContext(typeof(IAddonHost).Assembly) ?? Default;

        private readonly AssemblyDependencyResolver _resolver = new(mainAssembly);

        protected override Assembly? Load(AssemblyName name)
        {
            // One copy of the contract and of WinUI in the process.
            if (name.Name is "MediaViewer.Interop" || (name.Name?.StartsWith("Microsoft.", StringComparison.Ordinal) ?? false)
                || (name.Name?.StartsWith("WinRT", StringComparison.Ordinal) ?? false))
            {
                return HostContext.LoadFromAssemblyName(name);
            }
            string? path = _resolver.ResolveAssemblyToPath(name);
            return path is null ? null : LoadFromAssemblyPath(path);
        }
    }

    private static void LoadAddon(AddonSlot slot, bool holdModels = false)
    {
        if (slot.Interface is null || slot.Chrome is not null || _folderSession is null || slot.Busy) return;
        // A later window loads Local search only, and only as a reader.
        bool reader = _addonsElsewhere;
        if (reader && slot != AiSlot) return;
        MediaViewerSession session = _folderSession;
        slot.Busy = true;
        bool hold = holdModels && slot == AiSlot && !reader;
        if (slot == AiSlot) _aiModelsHeldLoad = hold;
        // The path bar's search icon shows while the pack starts, and the
        // command-bar pill says so: the panel is the pack's, so it cannot.
        if (slot == AiSlot)
        {
            HostSetIndexingPill(hold ? AiOpeningText : AiStartingText, true, -1, false);
            OnSearchLoadChanged();
            RefreshLocalSearch();
        }
        _ = Task.Run(() =>
        {
            try
            {
                if (slot == AiSlot && !reader) AddonNative.HoldAiModels(hold);
                // Native load re-verifies the signature and every file first.
                (IntPtr table, string chromePath) = AddonNative.Load(session, slot.Id, slot.Interface, reader);
                DispatcherQueueControllerTryEnqueue(() => AttachAddonChrome(slot, table, chromePath));
            }
            catch (Exception ex)
            {
                // #509: anything else thrown here left the slot busy for good, with no word.
                DispatcherQueueControllerTryEnqueue(() =>
                {
                    slot.Busy = false;
                    if (slot == AiSlot && hold) _aiHeldAttachFailed = true;
                    bool asked = slot == AiSlot && _searchOpenPending;
                    if (reader && ex is MediaViewerException { Status: MvStatus.NotFound })
                    {
                        // Not a failure: the first window has indexed nothing yet.
                        _aiReaderEmptyAt = Environment.TickCount64;
                        _searchOpenPending = false;
                        SetSlotStatus(slot, ReaderEmptyText);
                        if (asked) OpenSearchAfterReaderEmpty();
                    }
                    else
                    {
                        string why = ex is MediaViewerException mv
                            ? AddonLoadReason(slot, mv)
                            : $"It could not be loaded ({ex.GetType().Name}). Restart MediaViewer; if it happens again, remove it and install it again in Settings → {SettingsSection(slot)}.";
                        if (ex is not MediaViewerException) CrashCapture.Handled($"addon load ({slot.Id})", ex);
                        SetSlotStatus(slot, $"{AddonFailTitle(slot)}. {why}");
                        ShowAddonAlert(slot, AddonFailTitle(slot), why, open: asked,
                                       details: MediaViewer.Shared.ExceptionFrames.Describe(ex));
                    }
                    if (slot == AiSlot)
                    {
                        HostSetIndexingPill(null, false, -1, false);
                        OnSearchLoadChanged();
                    }
                });
            }
        });
    }

    // Installed but refused before any load (the store's own check at start):
    // the same alert as a failed load, or nothing ever says why.
    private static void AlertIfUnusable(AddonSlot slot)
    {
        if (!slot.State.Installed || slot.Usable) return;
        string why = slot.State.State == "needs_update"
            ? $"Version {slot.State.Version} needs an update to work with this MediaViewer. Update it in Settings → {SettingsSection(slot)}."
            : $"Its files changed since it was installed, so it was not loaded. Remove it and install it again in Settings → {SettingsSection(slot)}.";
        ShowAddonAlert(slot, AddonFailTitle(slot), why);
    }

    private const string AddonsElsewhereText =
        "Add-ons are installed, updated and removed in the first MediaViewer window you opened. " +
        "To manage them here, close every MediaViewer window, then open this one again.";

    private const string ReaderEmptyText =
        "Local search has nothing indexed yet. Index a folder from the first MediaViewer window you opened; search then works here too.";

    /// <summary>Ctrl+F in a later window whose reader found nothing indexed: try
    /// again (the first window may have indexed since), at most every 10 s.
    /// True when a load started and the panel opens once it attaches.</summary>
    private static bool RetryEmptyReader()
    {
        if (!_addonsElsewhere || _aiReaderEmptyAt == 0 || AiSlot.Chrome is not null || AiSlot.Busy || !AiSlot.Usable) return false;
        if (Environment.TickCount64 - _aiReaderEmptyAt < ReaderRetryMs) return false;
        LoadAddon(AiSlot);
        if (!AiSlot.Busy) return false;
        _searchOpenPending = true;
        return true;
    }

    // The retry found nothing either: file search, as without Local search, and why.
    private static void OpenSearchAfterReaderEmpty()
    {
        OpenSearchFromPath();
        ShowAddonAlert(AiSlot, "Nothing indexed for Local search yet", ReaderEmptyText, warn: false);
    }

    private static void AttachAddonChrome(AddonSlot slot, IntPtr table, string chromePath)
    {
        try
        {
            slot.Alc = new AddonLoadContext(slot.Id, chromePath);
            Assembly asm = slot.Alc.LoadFromAssemblyPath(chromePath);
            Type? entry = asm.GetExportedTypes().FirstOrDefault(t => typeof(IAddonChrome).IsAssignableFrom(t) && !t.IsAbstract);
            if (entry is null || Activator.CreateInstance(entry) is not IAddonChrome chrome)
            {
                throw new InvalidOperationException("no IAddonChrome in the add-on");
            }
            // "Starting Local search…" goes; the pack posts its own line.
            if (slot == AiSlot) HostSetIndexingPill(null, false, -1, false);
            chrome.Attach(new AddonHost(slot), table);
            slot.Chrome = chrome;
            slot.State = slot.State with { Loaded = true };
            if (slot == AiSlot)
            {
                _aiReaderEmptyAt = 0;
                _aiHeldAttachFailed = false;
            }
            ClearAddonAlert(slot);
            // Import is 0 / 1 on the wire (Milestone G), the AI pack 2 / 3.
            Send(Command.AddonState, slot == ImportSlot ? 1 : 3);
            if (slot == AiSlot)
            {
                OnSearchChromeAttached();
                OnAiAttachedForResume(table);  // the launch notice's Resume (issue #299)
            }
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            // #509 / #525: plain words on screen; the type goes to the log only
            // (never the message, which can carry a path: rule 6), and the
            // methods it came from to a handled report, so it names where it threw.
            LogInstall(slot, "start", ex);
            CrashCapture.Handled($"addon attach ({slot.Id})", ex);
            if (slot == AiSlot && _aiModelsHeldLoad) _aiHeldAttachFailed = true;
            slot.Failure = MediaViewer.Shared.InstallFailure.NotStarted;
            string why = $"Its window could not start. Restart MediaViewer; if it happens again, use {MediaViewer.Shared.InstallWords.Reinstall} in Settings → {SettingsSection(slot)}.";
            SetSlotStatus(slot, $"{AddonFailTitle(slot)}. {why}");
            ShowAddonAlert(slot, AddonFailTitle(slot), why, open: slot == AiSlot && _searchOpenPending,
                           details: MediaViewer.Shared.ExceptionFrames.Describe(ex));
            if (slot == AiSlot) _searchOpenPending = false;
            UnloadAddonChrome(slot);
            try { AddonNative.Unload(slot.Id); } catch (MediaViewerException) { }
        }
        finally
        {
            slot.Busy = false;
            // Attached (already shown) or failed: the search icon follows.
            if (slot == AiSlot) OnSearchLoadChanged();
            RefreshAddonRow();
            RefreshLocalSearch();
        }
    }

    private static void UnloadAddonChrome(AddonSlot slot)
    {
        bool had = slot.Chrome is not null;
        try { slot.Chrome?.Shutdown(); }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
        slot.Chrome = null;
        slot.Alc?.Unload();
        slot.Alc = null;
        slot.State = slot.State with { Loaded = false };
        if (slot == AiSlot && had) OnSearchChromeDetached();
        if (slot == AiSlot) OnAiDetachedForResume();
        Send(Command.AddonState, slot == ImportSlot ? 0 : 2);
    }

    private static void SetSlotStatus(AddonSlot slot, string text)
    {
        if (slot == ImportSlot) SetAddonStatus(text);
        else SetLocalSearchStatus(text);
    }

    /// <summary>The base chrome's services for an add-on (docs/design/18 IAddonHost; Milestone H IAddonHost2).</summary>
    private sealed class AddonHost(AddonSlot slot) : IAddonHost3, IAddonThemeShape, IAddonPieces, IAddonDatedList,
                                                     IClearOutHost
    {
        public void Post(Action action) => DispatcherQueueControllerTryEnqueue(action);

        public void OpenInViewer(string path) => DispatcherQueueControllerTryEnqueue(() =>
        {
            _treePending = path;
            Send(Command.OpenPath);
        });

        public IReadOnlyList<string> MarkedPaths() => _lastMarks;

        public void SetStatus(string? text) => DispatcherQueueControllerTryEnqueue(() =>
        {
            // Import's progress line; the AI pack has its own pill.
            if (slot != ImportSlot) return;
            NoteImportJob(text is not null);  // #510: Restart now waits for it
            if (_importProgressLabel is null) return;
            _importProgressLabel.Text = text ?? "";
            _importProgressLabel.Visibility = text is null ? Visibility.Collapsed : Visibility.Visible;
        });

        public void Notify(string title, string body) => DispatcherQueueControllerTryEnqueue(() =>
        {
            // #452: registered for this unpackaged build (IslandHost.Notices.cs);
            // before, Show threw without a registration and nothing appeared. Where
            // the OS still refuses, the summary in the window is the notification.
            if (!EnsureNotifications()) return;
            try
            {
                var toast = new Microsoft.Windows.AppNotifications.Builder.AppNotificationBuilder()
                    .AddText(title).AddText(body).BuildNotification();
                Microsoft.Windows.AppNotifications.AppNotificationManager.Default.Show(toast);
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex.Message);
            }
        });

        // ---- IAddonHost2 (IslandHost.LocalSearch.cs) ----
        public IntPtr MainWindow => _themeWindow;
        public string? CurrentFolder => _openedFolder.Length == 0 ? null : _openedFolder;
        public AddonCurrentItem CurrentItem() => HostCurrentItem();

        // The void services touch XAML: from a pack's worker they are posted,
        // not a wrong-thread crash. On the UI thread (every caller today) they
        // still run inline, in order. The getters below are UI-thread only.
        public void OpenList(string title, IReadOnlyList<string> paths, IReadOnlyList<long>? momentsMs,
                             int selectIndex, bool gallery) => OnUi(() =>
        {
            HostOpenList(title, paths, momentsMs, selectIndex, gallery);
            // docs/design/25 PR 59: the same query to the other Local search providers;
            // their rows show in the path row when they arrive (IslandHost.Slots.cs).
            // A query with place terms asks nobody: the pack intersected them (#441).
            _slotListTitle = title;
            SlotNative.Search(SlotNative.ScopeLocal, title, "");
        });

        public void SeekVideo(long ms, bool exact) => OnUi(() => HostSeekVideo(ms, exact));
        public void SetScrubMarkers(IReadOnlyList<long> ms, int currentIndex) => OnUi(() => HostSetScrubMarkers(ms, currentIndex));
        public void SetIndexingStatus(string? text, bool busy) => OnUi(() => HostSetIndexingPill(text, busy, -1, false));
        public void SetIndexingPill(string? text, bool busy, double fraction, bool onBattery) =>
            OnUi(() => HostSetIndexingPill(text, busy, fraction, onBattery));
        public void ShowSettings() => OnUi(HostShowLocalSearchSettings);

        // ---- IAddonDatedList (#814): All photos, grouped by date, with Memories ----
        // No query to the other Local search providers: the title is not a search.
        public void OpenDatedList(string title, IReadOnlyList<string> paths, IReadOnlyList<int> days, int group,
                                  string memoriesJson)
        {
            // The caller's lists may change after it returns.
            string[] p = paths.ToArray();
            int[] d = days.ToArray();
            OnUi(() => HostOpenDatedList(title, p, d, group, memoriesJson));
        }

        // ---- IClearOutHost (#832 S2): mode::review while the pile is on the canvas ----
        public void StartClearoutReview() => OnUi(() => Send(Command.ClearoutReview, 1));
        public void EndClearoutReview(bool leaveList) => OnUi(() => Send(Command.ClearoutReview, leaveList ? 2 : 0));
        public void SelectListItem(int index) => OnUi(() => { if (_listOpen) Send(Command.SelectItem, index); });

        // ---- IAddonPieces (#482): the model picker's Download ----
        public void InstallPieces(IReadOnlyList<string> pieceIds)
        {
            string[] ids = pieceIds.ToArray();  // the caller's list may change after it returns
            OnUi(() => HostInstallPieces(ids));
        }

        private static void OnUi(Action action)
        {
            if (_dispatcher?.DispatcherQueue.HasThreadAccess == true) action();
            else DispatcherQueueControllerTryEnqueue(action);
        }
        public bool IsPieceInstalled(string pieceId) =>
            Array.Find(AddonSlots, s => s.Id == pieceId && s.Parent is not null)?.Usable ?? false;
        public uint Colour(AddonColour role) => HostColour(role);
        public string UiFontFamily => HostUiFontSource();
        public double UiFontSize => IslandHost.UiFontSize;
        public bool AnimationsEnabled => HostAnimationsEnabled();

        // ---- IAddonThemeShape (PR 56): the shape this process was built with ----
        public double RadiusScale => IslandHost.RadiusScale;
        public double Density => IslandHost.Density;
        public double TypeScale => IslandHost.TypeScale;

        public event Action? ThemeChanged
        {
            add => HostThemeChanged += value;
            remove => HostThemeChanged -= value;
        }
    }

    private static IReadOnlyList<string> _lastMarks = Array.Empty<string>();

    /// <summary>
    /// Native: Ctrl+Shift+I (kind 0, the viewer's marks) or Ctrl+Shift+F7
    /// (kind 1, the files to import now). In: { int32 kind; int32 bytes; UTF-8 JSON }.
    /// </summary>
    public static int ShowImport(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 8) return unchecked((int)0x80070057);
            int kind = Marshal.ReadInt32(arg);
            int len = Marshal.ReadInt32(arg, 4);
            if (len < 0 || 8 + len > sizeBytes) return unchecked((int)0x80070057);
            byte[] bytes = new byte[len];
            Marshal.Copy(arg + 8, bytes, 0, len);
            string json = System.Text.Encoding.UTF8.GetString(bytes);
            return RunImportCommand(kind, json);
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    private static int RunImportCommand(int kind, string json)
    {
        IAddonChrome? import = ImportSlot.Chrome;
        if (import is null) return 1;
        if (kind == 0)
        {
            using (JsonDocument doc = JsonDocument.Parse(json.Length == 0 ? "[]" : json))
            {
                _lastMarks = doc.RootElement.EnumerateArray().Select(e => e.GetString() ?? "")
                    .Where(s => s.Length > 0).ToArray();
            }
            import.Open(null);
        }
        else
        {
            import.ImportNow(json);
        }
        return 0;
    }

    // Mirrors mv::shell::addon_family (commands.h).
    private const int FamilyImport = 1;
    private const int FamilyAi = 2;

    /// <summary>
    /// Native: an add-on command from the router (Milestone H). In:
    /// { int32 family; int32 kind; int32 bytes; UTF-8 JSON }. Family 1 is
    /// Import (kinds as <see cref="ShowImport"/>), family 2 the AI pack
    /// (kinds are <see cref="SearchCommand"/>; the JSON is what is on screen,
    /// which the chrome can also read through IAddonHost2). Returns 0 when the
    /// command ran, 1 when there was nothing to do or no add-on to do it.
    /// </summary>
    public static int ShowAddon(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 12) return unchecked((int)0x80070057);
            int family = Marshal.ReadInt32(arg);
            int kind = Marshal.ReadInt32(arg, 4);
            int len = Marshal.ReadInt32(arg, 8);
            if (len < 0 || 12 + len > sizeBytes) return unchecked((int)0x80070057);
            byte[] bytes = new byte[len];
            Marshal.Copy(arg + 12, bytes, 0, len);
            string json = System.Text.Encoding.UTF8.GetString(bytes);
            return family switch
            {
                FamilyImport => RunImportCommand(kind, json),
                FamilyAi => AiSlot.Chrome is ISearchChrome search && search.RunCommand(kind) ? 0 : 1,
                _ => 1,
            };
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    /// <summary>
    /// Native (docs/design/25): a command an add-on's manifest contributed. In: three
    /// NUL-terminated UTF-8 strings, the add-on's id, the command's id and the
    /// payload JSON. Returns 0 when the add-on ran it, 1 when it had nothing
    /// to do or is not loaded.
    /// </summary>
    public static int RunAddonCommand(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 3) return unchecked((int)0x80070057);
            byte[] bytes = new byte[sizeBytes];
            Marshal.Copy(arg, bytes, 0, sizeBytes);
            var parts = new List<string>(3);
            int start = 0;
            for (int i = 0; i < bytes.Length && parts.Count < 3; ++i)
            {
                if (bytes[i] != 0) continue;
                parts.Add(System.Text.Encoding.UTF8.GetString(bytes, start, i - start));
                start = i + 1;
            }
            if (parts.Count != 3) return unchecked((int)0x80070057);
            AddonSlot? slot = Array.Find(AddonSlots, s => s.Id == parts[0]);
            if (slot is null)
            {
                // #410: an add-on that fills slots (Driftwire) has no chrome; its
                // command is an event to the add-on, with the files its payload
                // names (a JSON array, or "[]" for a payload of none).
                string paths = parts[2].StartsWith('[') ? parts[2] : "[]";
                return SlotNative.Command(parts[0], parts[1], paths) ? 0 : 1;
            }
            if (slot.Chrome is null) return 1;
            if (slot.Chrome is IAddonCommands commands) return commands.RunCommand(parts[1], parts[2]) ? 0 : 1;
            // An Import chrome from before the generic entry: its two frozen calls.
            if (slot == ImportSlot)
            {
                switch (parts[1])
                {
                    case "open": return RunImportCommand(0, parts[2]);
                    case "import_now": return parts[2] == "[]" ? 1 : RunImportCommand(1, parts[2]);
                }
            }
            return 1;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    /// <summary>From the session drain (IslandHost.Filmstrip.cs). Routed by
    /// kind: 1–7 are Import's, 20 and up the AI pack's.</summary>
    private static void OnAddonCompletion(AddonCompletion e)
    {
        if (e.Event == MvAddonEvent.AiSensitive)
        {
            // #833: the folder's tiles and the viewer's cover re-read (the core
            // makes the blurred copies and pushes FOLDER_CHANGED).
            _folderSession?.SensitiveRefresh();
            // Tiles by path (Collections' covers and items, add-on screens) are made again:
            // mv_slots_thumbnail_path gives a blurred one's blurred copy.
            SlotThumbCache.Clear();
            if (_collections is { Closed: false } sheet) CollectionsReload(sheet);  // covers chosen again too
            return;
        }
        if ((uint)e.Event >= (uint)MvAddonEvent.AiStatus)
        {
            if (AiSlot.Chrome is null) return;
            try { AiSlot.Chrome.OnEvent(e); }
            catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
            return;
        }
        if (ImportSlot.Chrome is not null)
        {
            try { ImportSlot.Chrome.OnEvent(e); }
            catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
            return;
        }
        // Not installed: the base watch's card arrival may offer it, once.
        if (e.Event == MvAddonEvent.VolumeArrived && e.Payload == 1 && !ImportSlot.State.Installed &&
            !ImportHintDismissed())
        {
            OfferImportHint();
        }
    }

    // Only when there is something to install. Checking the channel is a
    // network call like the update check, so it waits on the same switch:
    // with automatic checks off, a card arriving never reaches the network
    // and Import is offered from Settings only.
    private static void OfferImportHint()
    {
        // Not before the installed state is known: "not installed" is only
        // the default until then.
        if (!_addonStatesRead) return;
        if (ImportSlot.Offer.Kind == OfferKind.Available)
        {
            ShowImportHint(true);
            return;
        }
        if (!HasFlag(SettingFlag.UpdateAutoCheck)) return;
        if (ImportSlot.Offer.Kind is OfferKind.NotPublished or OfferKind.NeedsNewerApp) return;
        _hintAfterProbe = true;
        ProbeOffer(ImportSlot);
    }

    /// <summary>Fetches the signed manifest (two small GETs of fixed URLs, like
    /// the update check) and has the core verify it. UI thread in and out.</summary>
    private static void ProbeOffer(AddonSlot slot)
    {
        if (slot.ProbeRunning) return;
        slot.ProbeRunning = true;
        slot.Offer = new AddonOffer(OfferKind.Checking, 0);
        RefreshSlotUi(slot);
        _ = Task.Run(async () =>
        {
            AddonOffer offer = await ReadOffer(slot).ConfigureAwait(false);
            DispatcherQueueControllerTryEnqueue(() =>
            {
                slot.ProbeRunning = false;
                slot.Offer = offer;
                if (slot == ImportSlot && _hintAfterProbe)
                {
                    _hintAfterProbe = false;
                    if (offer.Kind == OfferKind.Available && _addonStatesRead && !ImportSlot.State.Installed &&
                        !ImportHintDismissed())
                    {
                        ShowImportHint(true);
                    }
                }
                RefreshSlotUi(slot);
                RefreshAddonUpdates();  // #525: the bar's notice
            });
        });
    }

    private static void RefreshSlotUi(AddonSlot slot)
    {
        if (slot == ImportSlot) RefreshAddonRow();
        else if (slot == DriftwireSlot) RefreshDriftwireOffer();  // #410
        else if (slot == PlacesChannel || slot == EnhanceSlot || slot == PhoneAccessSlot || slot == VpnSlot ||
                 IsSlotChannel(slot))
            RefreshSlotSettings();
        else RefreshLocalSearch();
    }

    // Worker.
    private static async Task<AddonOffer> ReadOffer(AddonSlot slot)
    {
        try
        {
            byte[]? manifest = await GetBytes(slot.Channel + ".json").ConfigureAwait(false);
            byte[]? sig = manifest is null ? null : await GetBytes(slot.Channel + ".json.sig").ConfigureAwait(false);
            if (manifest is null || sig is null) return new AddonOffer(OfferKind.NotPublished, 0);
            using JsonDocument check = JsonDocument.Parse(AddonNative.CheckManifest(manifest, sig));
            JsonElement root = check.RootElement;
            if (root.GetProperty("ok").GetBoolean())
            {
                long installed = root.TryGetProperty("installed_size", out JsonElement size) ? size.GetInt64() : 0;
                string version = root.TryGetProperty("version", out JsonElement v) ? v.GetString() ?? "" : "";
                return new AddonOffer(OfferKind.Available, root.GetProperty("archive").GetProperty("size").GetInt64(),
                    installed, version,
                    root.TryGetProperty("description", out JsonElement d) ? d.GetString() ?? "" : "",
                    root.TryGetProperty("hint_text", out JsonElement h) ? h.GetString() ?? "" : "");
            }
            // A signed piece for a newer host API; anything else that does not
            // verify is, to this build, nothing to offer.
            return new AddonOffer(root.GetProperty("why").GetString() == "needs_update"
                ? OfferKind.NeedsNewerApp : OfferKind.NotPublished, 0);
        }
        catch (Exception ex) when (ex is HttpRequestException or TaskCanceledException or IOException)
        {
            System.Diagnostics.Debug.WriteLine(ex.Message);
            return new AddonOffer(OfferKind.Unreachable, 0);
        }
        catch (Exception ex) when (ex is MediaViewerException or JsonException or KeyNotFoundException or InvalidOperationException)
        {
            System.Diagnostics.Debug.WriteLine(ex.Message);
            return new AddonOffer(OfferKind.NotPublished, 0);
        }
    }

    // ---- the one-time hint -----------------------------------------------------

    private static string HintMarker => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "MediaViewer", "import-hint.dismissed");

    private static bool ImportHintDismissed()
    {
        try { return File.Exists(HintMarker); }
        catch (IOException) { return true; }
    }

    private static StackPanel BuildImportHint()
    {
        var panel = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(4) };
        _importHint = TextButton("Card inserted — install Import?", () =>
        {
            ShowImportHint(false);
            StartImportInstall();
        });
        ToolTipService.SetToolTip(_importHint,
            "Import copies a card into your library, skips what is already there, and verifies every copy. An optional add-on.");
        _importHintDismiss = TextButton("Not now", () =>
        {
            ShowImportHint(false);
            // "It never appears again after Not now" (docs/design/18).
            _ = Task.Run(() =>
            {
                try
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(HintMarker)!);
                    File.WriteAllText(HintMarker, "");
                }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
            });
        });
        _importHint.Visibility = Visibility.Collapsed;
        _importHintDismiss.Visibility = Visibility.Collapsed;
        _importProgressLabel = new TextBlock
        {
            Foreground = Brush(Body),
            FontFamily = UiFont,
            FontSize = UiFontSize,
            VerticalAlignment = VerticalAlignment.Center,
            Visibility = Visibility.Collapsed,
        };
        panel.Children.Add(BuildAddonAlert());  // IslandHost.AddonAlert.cs
        panel.Children.Add(_importHint);
        panel.Children.Add(_importHintDismiss);
        panel.Children.Add(_importProgressLabel);
        // Milestone H: the Local search pill (IslandHost.LocalSearch.cs),
        // collapsed unless the AI pack is indexing.
        panel.Children.Add(BuildIndexingPill());
        // docs/design/25 PR 59: the add-ons' command-bar buttons and status text.
        panel.Children.Add(BuildSlotBarItems());
        return panel;
    }

    private static void ShowImportHint(bool show)
    {
        if (_importHint is null || _importHintDismiss is null) return;
        if (show && _importHint.Content is TextBlock text)
        {
            // docs/design/25: the manifest's own words, with the size; the built-in
            // line for a channel manifest from before it said any.
            string hint = ImportSlot.Offer.HintText.Length > 0 ? ImportSlot.Offer.HintText
                : "Card inserted — install Import?";
            text.Text = hint.EndsWith('?')
                ? $"{hint[..^1]} ({MediaViewer.Shared.ByteSize.Text(ImportSlot.Offer.ArchiveSize)})?"
                : $"{hint} ({MediaViewer.Shared.ByteSize.Text(ImportSlot.Offer.ArchiveSize)})";
        }
        Visibility v = show ? Visibility.Visible : Visibility.Collapsed;
        _importHint.Visibility = v;
        _importHintDismiss.Visibility = v;
    }

    // ---- Settings → Add-ons -----------------------------------------------------

    // #510: Import's page and the slot add-ons' page (the list and its
    // heading are IslandHost.AddonList.cs).
    private static void AddAddonsSettingsRow(StackPanel view, StackPanel slots)
    {
        EnsureReaderStarted();  // a later window: what is installed, read now
        // #442: Import's card holds everything of Import: its row (name, line,
        // state, buttons or the install bar), its settings page, its status and
        // its restart, as the Mac's AddonsSection does.
        (Border importCard, StackPanel importBody) = AddonCard("Import");
        importBody.Children.Clear();  // RefreshAddonRow writes the title itself
        _addonRow = new StackPanel { Spacing = Space(6) };
        _addonStatus = Note("");
        importBody.Children.Add(_addonRow);
        importBody.Children.Add(FirstPartyPageHost(ImportSlot));  // PR 56: its settings page
        importBody.Children.Add(_addonStatus);
        _importRestartButton = AddonRestartButton();
        importBody.Children.Add(_importRestartButton);
        view.Children.Add(importCard);
        // docs/design/25 PRs 58-59: MediaViewer's own add-ons that fill screens
        // and slots, a card each (IslandHost.Slots.cs), one at a time on its page.
        AddSlotAddonsSettingsRows(slots);
        RefreshAddonRow();
        // Opening Settings asks the channel, whatever the automatic-check
        // switch says: the person is looking at what can be installed, or
        // updated (docs/design/18).
        ProbeOffer(ImportSlot);
    }

    private static TextBlock WrappedLabel(string text)
    {
        TextBlock t = Label(text);
        t.TextWrapping = TextWrapping.Wrap;
        return t;
    }

    private static void SetAddonStatus(string text)
    {
        if (_addonStatus is not null) _addonStatus.Text = text;
    }

    // "Remove Import?" is open (kept across a refresh of the row).
    private static bool _importConfirming;

    /// <summary>
    /// Esc on an open "Remove …?" or install question in Settings → Add-ons:
    /// it cancels that, as the Mac's .cancelAction, rather than closing
    /// Settings. False when none is open.
    /// </summary>
    private static bool CancelSettingsConfirm()
    {
        if (CancelLocalSearchConfirm()) return true;
        if (_importConfirming)
        {
            _importConfirming = false;
            RefreshAddonRow();
            return true;
        }
        if (_slotConfirming is not null)
        {
            _slotConfirming = null;
            RefreshSlotSettings();
            return true;
        }
        return CancelOpenAddonConfirm();
    }

    private static void RefreshAddonRow()
    {
        if (_addonRow is null) return;
        RefreshAddonList();  // #510: Import's row in the list
        _addonRow.Children.Clear();
        // The page's heading names it (#510); its notes at 13 (the Mac's).
        // docs/design/25: the line is the manifest's (installed, else the channel's);
        // the built-in one serves a manifest from before it carried any.
        string description = ImportSlot.State.Description.Length > 0 ? ImportSlot.State.Description
            : ImportSlot.Offer.Description.Length > 0 ? ImportSlot.Offer.Description
            : "Copy a card or folder into your library: skips what is already there by content, verifies every copy, sorts by date. Never deletes from the card.";
        _addonRow.Children.Add(Note(description));
        if (!_addonStatesRead)
        {
            // Quiet, and no button while what is installed is unknown.
            _addonRow.Children.Add(Note("Checking installed add-ons…"));
            return;
        }
        if (_addonsElsewhere)
        {
            _addonRow.Children.Add(WrappedLabel(AddonsElsewhereText));
            return;
        }
        AddonState state = ImportSlot.State;
        if (ImportSlot.Busy && ImportSlot.Phase is not null)
        {
            // Installing: the bar in place of the buttons.
            _addonRow.Children.Add(ProgressFor(ImportSlot, 320));
            return;
        }
        if (!state.Installed)
        {
            if (InstallFailureRow(ImportSlot, "Import", false, () => StartImportInstall(), () => StartImportInstall(true))
                is FrameworkElement failed)
            {
                _addonRow.Children.Add(failed);
            }
            else if (ImportSlot.Offer.Kind == OfferKind.Available)
            {
                Button install = SettingsButton(
                    MediaViewer.Shared.InstallWords.Install("Import", MediaViewer.Shared.ByteSize.Text(ImportSlot.Offer.ArchiveSize)),
                    () => StartImportInstall());
                install.HorizontalAlignment = HorizontalAlignment.Left;
                install.IsEnabled = !ImportSlot.Busy;
                _addonRow.Children.Add(install);
            }
            else
            {
                AddOfferNote(_addonRow, ImportSlot, "Import");
            }
            return;
        }
        string line = state.State switch
        {
            "ok" => $"Installed, version {state.Version}.",
            "needs_update" => $"Version {state.Version} needs an update to work with this MediaViewer.",
            _ => "The installed copy did not pass verification and is not loaded. Reinstall it.",
        };
        if (_importConfirming)
        {
            AddImportRemoveConfirm();
            return;
        }
        _addonRow.Children.Add(Note(line));
        // While Import is busy (removing, loading) its buttons stay, disabled,
        // rather than vanishing (the Mac's .disabled(store.busy)).
        var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
        if (UpdateVersion(ImportSlot) is string newer)
        {
            buttons.Children.Add(SettingsButton(
                MediaViewer.Shared.InstallWords.UpdateTo(newer, MediaViewer.Shared.ByteSize.Text(ImportSlot.Offer.ArchiveSize)),
                () => StartImportInstall()));
        }
        bool broken = state.State != "ok";
        if (broken && ImportSlot.Failure is null)
        {
            Button again = SettingsButton(MediaViewer.Shared.InstallWords.Reinstall, () => StartImportInstall(true));
            ToolTipService.SetToolTip(again, MediaViewer.Shared.InstallWords.ReinstallTip);
            buttons.Children.Add(again);
        }
        if (ImportSlot.Chrome is not null) buttons.Children.Add(SettingsButton("Open Import", () => ImportSlot.Chrome?.Open(null)));
        buttons.Children.Add(SettingsButton("Remove…", ConfirmImportRemove));
        foreach (UIElement b in buttons.Children)
        {
            if (b is Button button) button.IsEnabled = !ImportSlot.Busy;
        }
        _addonRow.Children.Add(buttons);
        if (InstallFailureRow(ImportSlot, "Import", broken, () => StartImportInstall(), () => StartImportInstall(true))
            is FrameworkElement failure)
        {
            _addonRow.Children.Add(failure);
        }
    }

    private static void ConfirmImportRemove()
    {
        _importConfirming = true;
        RefreshAddonRow();
    }

    private static void AddImportRemoveConfirm()
    {
        if (_addonRow is null) return;
        TextBlock q = Note("Remove Import? Its library index and import history (import.db) can stay, so a reinstall still knows what was imported. \"Remove everything\" deletes them and its settings.");
        q.Foreground = Brush(Title);
        _addonRow.Children.Add(q);
        var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
        Button keep = SettingsButton("Remove, keep history", () => RemoveImport(keepData: true));
        buttons.Children.Add(keep);
        buttons.Children.Add(SettingsButton("Remove everything", () => RemoveImport(keepData: false)));
        buttons.Children.Add(SettingsButton("Cancel", () =>
        {
            _importConfirming = false;
            RefreshAddonRow();
        }));
        _addonRow.Children.Add(buttons);
        _dispatcher?.DispatcherQueue.TryEnqueue(() => keep.Focus(FocusState.Keyboard));
    }

    private static void RemoveImport(bool keepData)
    {
        _importConfirming = false;
        if (ImportSlot.Busy) return;
        ImportSlot.Busy = true;
        UnloadAddonChrome(ImportSlot);
        SetAddonStatus("Removing Import…");
        _ = Task.Run(() =>
        {
            string done;
            try
            {
                AddonNative.Remove(ImportSlot.Id, keepData);
                // PR 56: "Remove everything" forgets its settings page's values too.
                if (!keepData)
                {
                    try { AddonNative.SettingsForget(ImportSlot.Id); }
                    catch (MediaViewerException) { /* a file left behind; the add-on is gone */ }
                }
                done = "Import removed.";
            }
            catch (MediaViewerException)
            {
                done = "Import will finish uninstalling the next time MediaViewer starts.";
            }
            Dictionary<string, AddonState> states = ReadAddonStates();
            DispatcherQueueControllerTryEnqueue(() =>
            {
                ImportSlot.Busy = false;
                ApplyAddonStates(states);
                SetAddonStatus(done);
                RefreshAddonRow();
            });
        });
    }

    // #525: the shared flow (IslandHost.InstallFlow.cs). `reinstall`: Remove
    // and install again, for a copy that did not verify or would not start.
    private static void StartImportInstall(bool reinstall = false)
    {
        if (ImportSlot.Busy || !_addonStatesRead) return;
        // An update of a running Import installs beside it and takes over at
        // the next start (the store keeps the running copy until then), so a
        // restart is offered once it has landed.
        string? update = reinstall ? null : UpdateVersion(ImportSlot);
        if (reinstall) UnloadAddonChrome(ImportSlot);
        bool running = ImportSlot.Chrome is not null;
        SetAddonStatus(MediaViewer.Shared.InstallWords.Downloading("Import", update));
        IProgress<AddonPhase> progress = BeginInstall(ImportSlot);
        RefreshAddonRow();
        _ = Task.Run(async () =>
        {
            InstallOutcome outcome = await RunInstall(ImportSlot, progress, reinstall).ConfigureAwait(false);
            Dictionary<string, AddonState> states = ReadAddonStates();
            DispatcherQueueControllerTryEnqueue(() =>
            {
                ApplyAddonStates(states);
                EndInstall(ImportSlot, outcome);
                bool restart = outcome.Ok && update is not null && running;
                // A failure is the row's own line, with its next step; a restart is the corner card's.
                SetAddonStatus(!outcome.Ok || restart ? ""
                    : reinstall ? MediaViewer.Shared.InstallWords.Reinstalled("Import")
                    : update is null ? MediaViewer.Shared.InstallWords.Installed("Import")
                    : MediaViewer.Shared.InstallWords.Updated("Import", update));
                if (restart) AddonRestartNeeded("Import", update!);
                RefreshAddonRow();
                if (ImportSlot.Usable && ImportSlot.Chrome is null) LoadAddon(ImportSlot);
            });
        });
    }

    // Worker. Manifest first (signature checked before anything else is
    // fetched), then the archive (size + SHA-256 before it is opened), then
    // extraction into staging, then the core's full verify-and-install.
    // `admit` sees the verified manifest before the archive is requested and
    // may refuse it (the AI family's 5 GB rule) by throwing.
    private static async Task DownloadAndInstall(AddonSlot slot, Action<JsonElement>? admit,
                                                 IProgress<AddonPhase>? progress = null)
    {
        byte[] manifest = await GetBytes(slot.Channel + ".json").ConfigureAwait(false)
                          ?? throw new AddonNotPublishedException();
        byte[] sig = await GetBytes(slot.Channel + ".json.sig").ConfigureAwait(false)
                     ?? throw new AddonNotPublishedException();
        using JsonDocument check = JsonDocument.Parse(AddonNative.CheckManifest(manifest, sig));
        JsonElement root = check.RootElement;
        if (!root.GetProperty("ok").GetBoolean())
        {
            throw new InvalidDataException("manifest: " + root.GetProperty("why").GetString());
        }
        admit?.Invoke(root);
        JsonElement archive = root.GetProperty("archive");
        string archiveName = archive.GetProperty("path").GetString() ?? throw new InvalidDataException();
        string archiveSha = archive.GetProperty("sha256").GetString() ?? throw new InvalidDataException();
        long archiveSize = archive.GetProperty("size").GetInt64();

        string staging = AddonNative.MakeStaging();
        string zipPath = Path.Combine(Path.GetDirectoryName(staging)!, Path.GetFileName(staging) + ".zip");
        try
        {
            progress?.Report(new AddonPhase(AddonPhaseKind.Downloading, 0, archiveSize));
            using (HttpResponseMessage r = await AddonHttp.GetAsync(UpdateReleaseBase + archiveName,
                       HttpCompletionOption.ResponseHeadersRead).ConfigureAwait(false))
            {
                r.EnsureSuccessStatusCode();
                await using Stream body = await r.Content.ReadAsStreamAsync().ConfigureAwait(false);
                await using FileStream file = new(zipPath, FileMode.CreateNew, FileAccess.Write);
                byte[] buffer = new byte[1 << 16];
                long total = 0;
                long lastReport = 0;
                var clock = System.Diagnostics.Stopwatch.StartNew();
                int n;
                while ((n = await body.ReadAsync(buffer).ConfigureAwait(false)) > 0)
                {
                    total += n;
                    if (total > archiveSize) throw new InvalidDataException("archive larger than signed");
                    await file.WriteAsync(buffer.AsMemory(0, n)).ConfigureAwait(false);
                    // ~10 reports a second, each a hop to the UI thread. By
                    // time, not 1 % steps: 1 % of a gigabyte is 10 MB, which
                    // on a slow line held the bar at 0 % for many seconds.
                    long now = clock.ElapsedMilliseconds;
                    if (progress is not null && (now - lastReport >= 100 || total == archiveSize))
                    {
                        lastReport = now;
                        progress.Report(new AddonPhase(AddonPhaseKind.Downloading, total, archiveSize));
                    }
                }
            }
            // Size and SHA-256 of a gigabyte: seconds, with no fraction to show.
            progress?.Report(new AddonPhase(AddonPhaseKind.Checking));
            if (new FileInfo(zipPath).Length != archiveSize || AddonNative.Sha256File(zipPath) != archiveSha)
            {
                throw new InvalidDataException("archive does not match the signed manifest");
            }
            // Authenticated bytes only from here. ExtractToDirectory refuses
            // entries that would land outside `staging`.
            progress?.Report(new AddonPhase(AddonPhaseKind.Installing));
            ZipFile.ExtractToDirectory(zipPath, staging);
            File.WriteAllBytes(Path.Combine(staging, "manifest.json"), manifest);
            File.WriteAllBytes(Path.Combine(staging, "manifest.json.sig"), sig);
            AddonNative.Install(staging);  // verifies every file; consumes staging
        }
        finally
        {
            try { File.Delete(zipPath); } catch (IOException) { }
            try { if (Directory.Exists(staging)) Directory.Delete(staging, recursive: true); } catch (IOException) { }
        }
    }

    // The channel has no such add-on (a 404): the row says so rather than blaming the connection.
    private sealed class AddonNotPublishedException : Exception { }

    private static async Task<byte[]?> GetBytes(string url)
    {
        using HttpResponseMessage r = await AddonHttp.GetAsync(url).ConfigureAwait(false);
        if (r.StatusCode == HttpStatusCode.NotFound) return null;
        r.EnsureSuccessStatusCode();
        return await r.Content.ReadAsByteArrayAsync().ConfigureAwait(false);
    }
}

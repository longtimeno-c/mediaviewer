// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using MediaViewer.Interop;
using Microsoft.UI.Dispatching;

namespace MediaViewer.Ai.Chrome;

/// <summary>
/// The AI pack's chrome entry point (docs/design/17 "UI and commands"). Owns the
/// search panel, the management panel Settings embeds (People is a section of
/// it, as on the Mac), the command-bar pill's text, and the search the viewer's result list came from
/// (its clip matches are the scrub bar's dots and what N / Shift+N walk).
/// </summary>
/// <remarks>
/// Threads: every member runs on the chrome's UI thread. Calls the header
/// marks [worker-thread] (roots, people, thumbnails, clip matches) go through
/// <see cref="Task.Run(Action)"/>; status is [no-block] and is read on
/// AI_STATUS events at most 4 Hz, or polled at 4 Hz only while a panel is
/// visible. Rule 6: no path, query or name reaches a log from here.
/// </remarks>
public sealed class AiChrome : IAddonChrome, ISearchChrome
{
    private IAddonHost2? _host;
    private AiApi? _api;
    private Look? _look;
    private SearchWindow? _window;
    private ManagePanel? _panel;
    private ModelPicker? _picker;
    // #832 S2: Clear out's model, its summary window and the panel over the canvas.
    private ClearOutModel? _clearOut;
    private ClearOutWindow? _clearOutWindow;
    private ClearOutHud? _clearOutHud;
    // #482: the picker opens by itself once a process, when no tier is chosen.
    private static bool _pickerOffered;
    private FaceCrops? _crops;
    private DispatcherQueue? _queue;
    private DispatcherQueueTimer? _statusThrottle;
    private long _lastStatusTick;
    private MvAiStatus _status;
    private bool _statusValid;

    // The folder the viewer has open and whether the index covers it.
    private string? _folder;
    private uint _coverage;

    // The search behind the viewer's result list, and its clips' matches.
    private ulong _activeSearch;
    private HashSet<string> _activeClips = new(StringComparer.OrdinalIgnoreCase);
    private string? _matchPath;
    private long[] _matches = Array.Empty<long>();
    private int _matchRequest;

    private readonly Dictionary<ulong, Action<MvStatus, long>> _searchWaiters = new();

    internal AiApi Api => _api ?? throw new InvalidOperationException("not attached");
    internal IAddonHost2 Host => _host ?? throw new InvalidOperationException("not attached");
    internal Look Look => _look ?? throw new InvalidOperationException("not attached");
    internal FaceCrops Crops => _crops ??= new FaceCrops(Api, Look);
    internal MvAiStatus Status => _status;
    internal bool StatusValid => _statusValid;
    internal string? Folder => _folder;

    /// <summary>
    /// Loaded through the pack's reader (a later window, 2026-10-07): it searches
    /// the first window's index and changes nothing, so every control that would
    /// index, pause, or change a setting or a person is hidden here.
    /// </summary>
    internal bool ReadOnly { get; private set; }

    internal const string ReadOnlyNote =
        "Indexing and Local search settings are in the first MediaViewer window you opened. " +
        "Search works here too, and new results appear within a few seconds.";
    internal uint Coverage => _coverage;

    /// <summary>Raised on the UI thread after a status read.</summary>
    internal event Action? StatusChanged;

    // ---- IAddonChrome ----------------------------------------------------------------

    public void Attach(IAddonHost host, IntPtr interfaceTable)
    {
        // The AI chrome needs Milestone H's host; an older app never loads it
        // (host_api 2), so this is a belt to the manifest's braces.
        _host = host as IAddonHost2 ?? throw new InvalidOperationException("this chrome needs IAddonHost2");
        _api = new AiApi(interfaceTable);
        _look = new Look(_host);
        ReadOnly = ReadsOnly(_api);
        _host.ThemeChanged += OnThemeChanged;
        _queue = DispatcherQueue.GetForCurrentThread();
        _statusThrottle = _queue?.CreateTimer();
        if (_statusThrottle is not null)
        {
            _statusThrottle.Interval = TimeSpan.FromMilliseconds(250);
            _statusThrottle.IsRepeating = false;
            _statusThrottle.Tick += (_, _) => ReadStatus();
        }
        ReadStatus();
        string? folder = _host.CurrentFolder;
        if (folder is not null) OnFolderChanged(folder);
    }

    // settings_json's "read_only" ([no-block]); a pack from before it is the host's.
    private static bool ReadsOnly(AiApi api)
    {
        try
        {
            using var doc = System.Text.Json.JsonDocument.Parse(api.SettingsJson());
            return doc.RootElement.TryGetProperty("read_only", out System.Text.Json.JsonElement r) &&
                   r.ValueKind == System.Text.Json.JsonValueKind.True;
        }
        catch (Exception ex) when (ex is MediaViewerException or System.Text.Json.JsonException)
        {
            return false;
        }
    }

    /// <summary>The search panel (Settings' "Open search", the pill).</summary>
    public void Open(string? sourceRoot)
    {
        _ = sourceRoot;
        ShowSearch(null);
    }

    public void ImportNow(string pathsJson) => _ = pathsJson;  // Import's; nothing here

    public void OnEvent(AddonCompletion e)
    {
        switch (e.Event)
        {
            case MvAddonEvent.AiStatus:
                RequestStatus();
                break;
            case MvAddonEvent.AiSearchDone:
                if (_searchWaiters.Remove(e.Id, out Action<MvStatus, long>? waiter)) waiter(e.Status, e.Payload);
                else _window?.OnSearchDone(e.Id, e.Status, e.Payload);
                break;
            case MvAddonEvent.AiRoots:
                RefreshCoverage();
                _panel?.RefreshRoots();
                _window?.OnRootsChanged();
                RequestStatus();
                break;
            case MvAddonEvent.AiCompute:
                _panel?.RefreshSettings();
                RequestStatus();
                break;
            case MvAddonEvent.AiPeople:
                _panel?.PeopleChanged();
                break;
        }
    }

    public void Shutdown()
    {
        _statusThrottle?.Stop();
        _picker?.Close();
        _picker = null;
        if (_clearOut?.Reviewing == true) (_host as IClearOutHost)?.EndClearoutReview(leaveList: false);
        _clearOutHud?.Close();
        _clearOutHud = null;
        _clearOutWindow?.Close();
        _clearOutWindow = null;
        _clearOut = null;
        _window?.Dispose();
        _window = null;
        _panel?.Detach();
        _panel = null;
        if (_host is not null)
        {
            _host.ThemeChanged -= OnThemeChanged;
            _host.SetIndexingStatus(null, false);
            _host.SetScrubMarkers(Array.Empty<long>(), -1);
        }
        if (_api is not null && _activeSearch != 0)
        {
            try { _api.SearchRelease(_activeSearch); } catch (MediaViewerException) { }
        }
        _activeSearch = 0;
        _searchWaiters.Clear();
        _api = null;
        _host = null;
    }

    // ---- ISearchChrome -----------------------------------------------------------------

    public bool RunCommand(int command)
    {
        if (_api is null || _host is null) return false;
        switch (command)
        {
            case SearchCommand.Open:
                ShowSearch(null);
                return true;
            case SearchCommand.Similar:
            {
                AddonCurrentItem item = _host.CurrentItem();
                if (item.Path.Length == 0) return false;
                ShowSearch(new SimilarTo(item.Path, item.IsVideo ? item.PositionMs : -1));
                return true;
            }
            case SearchCommand.ThisPerson:
            {
                // The person whose face is in the still / frame on screen: read
                // the viewer as Similar does; the panel says when no face is there.
                AddonCurrentItem item = _host.CurrentItem();
                if (item.Path.Length == 0) return false;
                ShowSearch(new SimilarTo(item.Path, item.IsVideo ? item.PositionMs : -1, Person: true));
                return true;
            }
            case SearchCommand.NextMatch:
                return WalkMatch(+1);
            case SearchCommand.PrevMatch:
                return WalkMatch(-1);
            case SearchCommand.Timeline:
                // Ctrl+Shift+T (#814): All photos in the gallery, by date, with Memories.
                // A pack from before the timeline says no, and the host says so.
                if (!_api.HasTimeline) return false;
                OpenAllPhotos();
                return true;
            // #832 S2: Clear out…, and its review's keys while it is on the canvas.
            case SearchCommand.ClearOut:
                return OpenClearOut();
            case SearchCommand.ClearOutBin:
            case SearchCommand.ClearOutKeep:
            case SearchCommand.ClearOutSkip:
                if (_clearOut is not { Reviewing: true } bin) return false;
                bin.Decide(command == SearchCommand.ClearOutBin ? "bin" : command == SearchCommand.ClearOutKeep ? "keep" : "skip");
                return true;
            case SearchCommand.ClearOutUndo:
                if (_clearOut is not { Reviewing: true } undo) return false;
                undo.Undo();
                return true;
            case SearchCommand.ClearOutKeepLike:
                if (_clearOut is not { Reviewing: true }) return false;
                _clearOutHud?.OfferKeepLike();
                return true;
            case SearchCommand.ClearOutLeave:
                if (_clearOut is not { Reviewing: true } leave) return false;
                leave.Leave(leaveList: false);
                return true;
            case SearchCommand.IndexAnyway:
                // The command-bar pill's menu, while indexing waits on battery.
                try { _api.IndexAnyway(); }
                catch (MediaViewerException) { return false; }
                ReadStatus();
                return true;
            default:
                return false;
        }
    }

    // ---- Clear out (#832 S2) --------------------------------------------------------------

    private bool OpenClearOut()
    {
        if (_api is null || _host is null || !_api.HasClearout || _host is not IClearOutHost) return false;
        _clearOut ??= new ClearOutModel(this);
        if (_clearOut.Reviewing) _clearOut.Leave(leaveList: true);
        if (_clearOutWindow is null || _clearOutWindow.IsClosed) _clearOutWindow = new ClearOutWindow(this, _clearOut);
        _clearOut.Opened();
        _clearOutWindow.Present();
        return true;
    }

    /// <summary>The pile as the viewer's list, in review mode (its keys live).</summary>
    internal void ClearOutOpenList(string pileName, IReadOnlyList<string> keys, int select)
    {
        if (_host is not IClearOutHost review || keys.Count == 0) return;
        _host.OpenList($"Clear out: {pileName}", keys, null, select, gallery: false);
        review.StartClearoutReview();
        _clearOutWindow?.Hide();
        if (_clearOut is not null && (_clearOutHud is null || _clearOutHud.IsClosed)) _clearOutHud = new ClearOutHud(this, _clearOut);
        _clearOutHud?.ShowOverCanvas();
    }

    internal void ClearOutSelect(int index) => (_host as IClearOutHost)?.SelectListItem(index);

    /// <summary>Esc (the host left review mode already), Done, or the pile's end: the summary again.</summary>
    internal void ClearOutReviewEnded(bool leaveList)
    {
        (_host as IClearOutHost)?.EndClearoutReview(leaveList);
        _clearOutHud?.Hide();
        if (_clearOutWindow is { IsClosed: false } w) w.Present();
    }

    public void OnFolderChanged(string? dir)
    {
        if (_api is null || string.IsNullOrEmpty(dir)) return;
        _folder = dir;
        try
        {
            // Both [no-block]: a covered folder queues its delta; the offer
            // lives in the search panel, never as a banner over the viewer.
            _api.NoteFolderOpened(dir);
            _coverage = _api.FolderCoverage(dir);
        }
        catch (MediaViewerException)
        {
            _coverage = 0;
        }
        _window?.OnFolderChanged();
        _panel?.OnFolderChanged();
    }

    public void OnItemChanged(string? path)
    {
        _matchPath = null;
        _matches = Array.Empty<long>();
        int request = ++_matchRequest;
        if (_api is null || _activeSearch == 0 || path is null || !_activeClips.Contains(path)) return;
        AiApi api = _api;
        ulong search = _activeSearch;
        _ = Task.Run(() =>
        {
            long[] ms;
            try { ms = api.ClipMatches(search, path); }
            catch (MediaViewerException) { return; }
            _queue?.TryEnqueue(() =>
            {
                if (request != _matchRequest || _host is null) return;
                _matchPath = path;
                _matches = ms;
                AddonCurrentItem now = _host.CurrentItem();
                _host.SetScrubMarkers(ms, Nearest(ms, now.PositionMs));
            });
        });
    }

    /// <summary>"Show audio files" as last sent (#355): the Audio segment and
    /// the Settings copy follow it.</summary>
    internal bool AudioFiles { get; private set; }

    /// <summary>"Show documents" as last sent (#354): the Documents segment,
    /// the Text token and the Settings section follow it.</summary>
    internal bool DocumentFiles { get; private set; }

    public void OnShowDocumentsChanged(bool on)
    {
        bool changed = on != DocumentFiles;
        DocumentFiles = on;
        if (_api is not null && !ReadOnly)
        {
            try { _api.SetSetting("document_files", on ? "1" : "0"); }
            catch (MediaViewerException) { }
        }
        if (!changed) return;
        _window?.OnDocumentFilesChanged();
        _panel?.RefreshSettings();
        _panel?.RefreshRoots();  // the folders' Documents menus and counts
    }

    public void OnShowAudioChanged(bool on)
    {
        bool changed = on != AudioFiles;
        AudioFiles = on;
        // A reader (a second window) changes nothing; it only follows.
        if (_api is not null && !ReadOnly)
        {
            try { _api.SetSetting("audio_files", on ? "1" : "0"); }
            catch (MediaViewerException) { }
        }
        if (!changed) return;
        _window?.OnAudioFilesChanged();
        _panel?.RefreshSettings();
    }

    public object? BuildSettingsPanel()
    {
        if (_api is null || _host is null) return null;
        _panel?.Detach();
        _panel = new ManagePanel(this);
        return _panel.Root;
    }

    public void OnPiecesChanged()
    {
        if (_api is null) return;
        // ai-faces is picked up at once (FACES_READY, AI_PEOPLE); ai-cuda sets
        // settings_json's restart_needed, which the panel shows.
        try { _api.Reload(); }
        catch (MediaViewerException) { }
        _panel?.RefreshSettings();
        ReadStatus();
    }

    // ---- the search panel ------------------------------------------------------------------

    /// <summary>
    /// What the panel searches from instead of words: Find similar, or (<paramref name="Person"/>)
    /// "This person", the largest face in the still / frame on screen.
    /// </summary>
    internal readonly record struct SimilarTo(string Path, long PtsMs, bool Person = false)
    {
        public string Name => System.IO.Path.GetFileName(Path);
    }

    private void ShowSearch(SimilarTo? similar)
    {
        if (_api is null || _host is null) return;
        if (_window is null)
        {
            _window = new SearchWindow(this);
            _window.Hidden += () => ReadStatus();
        }
        _window.Present(similar);
        ReadStatus();
    }

    // Ctrl+Shift+T (#814): every indexed photo and clip as All photos in the gallery
    // (AllPhotos.cs reads the pack on a worker); no search owns the list.
    private int _allPhotosSeq;

    private void OpenAllPhotos()
    {
        if (_api is null || _host is null) return;
        _window?.StepAside();
        int seq = ++_allPhotosSeq;
        AiApi api = _api;
        int today = AllPhotos.TodayKey();
        _ = Task.Run(() =>
        {
            AllPhotos.Listing? list = AllPhotos.Read(api, today);
            _queue?.TryEnqueue(() =>
            {
                if (seq != _allPhotosSeq || _host is null || list is null || list.Paths.Count == 0) return;
                SetActiveSearch(0, Array.Empty<string>());
                _host.SetScrubMarkers(Array.Empty<long>(), -1);
                if (!OpenDated(_host, list))
                {
                    var moments = Enumerable.Repeat(-1L, list.Paths.Count).ToList();
                    _host.OpenList(AllPhotos.Title, list.Paths, moments, 0, gallery: true);
                }
            });
        });
    }

    // Its own method so that on a host whose Interop has no IAddonDatedList, only
    // this call fails to load (caught here), and the list opens as a plain one.
    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private static bool OpenDated(IAddonHost2 host, AllPhotos.Listing list)
    {
        try
        {
            return OpenDatedOn(host, list);
        }
        catch (TypeLoadException)
        {
            return false;
        }
    }

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private static bool OpenDatedOn(IAddonHost2 host, AllPhotos.Listing list)
    {
        if (host is not IAddonDatedList dated) return false;
        dated.OpenDatedList(AllPhotos.Title, list.Paths, list.Days, AllPhotos.Months, list.MemoriesJson);
        return true;
    }

    /// <summary>
    /// Settings → Precision changed: the panel's open search answers again under
    /// the new rule. The gallery search bar picks it up with its next query.
    /// </summary>
    internal void PrecisionChanged() => _window?.OnPrecisionChanged();

    internal void RefreshCoverage()
    {
        if (_api is null || _folder is null) return;
        try { _coverage = _api.FolderCoverage(_folder); }
        catch (MediaViewerException) { _coverage = 0; }
    }

    /// <summary>The panel opened a result list: its search becomes the viewer's.</summary>
    internal void SetActiveSearch(ulong search, IEnumerable<string> clipPaths)
    {
        if (_activeSearch != 0 && _activeSearch != search && _api is not null)
        {
            try { _api.SearchRelease(_activeSearch); } catch (MediaViewerException) { }
        }
        _activeSearch = search;
        _activeClips = new HashSet<string>(clipPaths, StringComparer.OrdinalIgnoreCase);
    }

    /// <summary>Releases a search the panel no longer shows, unless the viewer's list uses it.</summary>
    internal void ReleaseSearch(ulong search)
    {
        if (search == 0 || search == _activeSearch || _api is null) return;
        _searchWaiters.Remove(search);
        try { _api.SearchRelease(search); } catch (MediaViewerException) { }
    }

    /// <summary>A search whose answer goes to <paramref name="done"/> instead of the panel.</summary>
    internal void AwaitSearch(ulong search, Action<MvStatus, long> done) => _searchWaiters[search] = done;

    /// <summary>How opening a person's photos went (the Mac's PersonOpen).</summary>
    internal enum PersonOpen { Opened, Nothing, Failed }

    /// <summary>When <paramref name="search"/> answers, its results become the viewer's
    /// listing (People's "Show photos"); <paramref name="done"/> hears how it went.</summary>
    internal void OpenSearchAsList(ulong search, string title, Action<PersonOpen>? done = null)
    {
        AwaitSearch(search, (status, count) =>
        {
            if (status != MvStatus.Ok || count <= 0 || _api is null)
            {
                ReleaseSearch(search);
                done?.Invoke(status == MvStatus.Ok && _api is not null ? PersonOpen.Nothing : PersonOpen.Failed);
                return;
            }
            AiApi api = _api;
            _ = Task.Run(() =>
            {
                var paths = new List<string>();
                var moments = new List<long>();
                try
                {
                    for (uint i = 0; i < Math.Min(count, 1000); ++i)
                    {
                        MvAiResult r = api.ResultAt(search, i);
                        paths.Add(api.ResultPath(search, i));
                        moments.Add(r.Kind == MvAiKinds.Videos ? r.PtsMs : -1);
                    }
                }
                catch (MediaViewerException) { }
                _queue?.TryEnqueue(() =>
                {
                    if (_host is null || paths.Count == 0)
                    {
                        ReleaseSearch(search);
                        done?.Invoke(PersonOpen.Failed);
                        return;
                    }
                    SetActiveSearch(search, paths.Where((_, i) => moments[i] >= 0));
                    _host.OpenList(title, paths, moments, 0, gallery: true);
                    done?.Invoke(PersonOpen.Opened);
                });
            });
        });
    }

    // ---- N / Shift+N ------------------------------------------------------------------------

    private bool WalkMatch(int direction)
    {
        if (_host is null || _matches.Length == 0) return false;
        AddonCurrentItem item = _host.CurrentItem();
        if (!item.IsVideo || !string.Equals(item.Path, _matchPath, StringComparison.OrdinalIgnoreCase)) return false;
        // Half a frame's slack either side, so the moment just landed on is
        // not "next" again.
        const long Slack = 40;
        int target = -1;
        if (direction > 0)
        {
            for (int i = 0; i < _matches.Length; ++i)
            {
                if (_matches[i] > item.PositionMs + Slack) { target = i; break; }
            }
        }
        else
        {
            for (int i = _matches.Length - 1; i >= 0; --i)
            {
                if (_matches[i] < item.PositionMs - Slack) { target = i; break; }
            }
        }
        if (target < 0) return false;
        // Exact: the keyframe before, decoded forward; a paused clip stays paused.
        _host.SeekVideo(_matches[target], exact: true);
        _host.SetScrubMarkers(_matches, target);
        return true;
    }

    private static int Nearest(long[] ms, long position)
    {
        if (ms.Length == 0) return -1;
        int best = 0;
        long bestDelta = long.MaxValue;
        for (int i = 0; i < ms.Length; ++i)
        {
            long d = Math.Abs(ms[i] - Math.Max(0, position));
            if (d < bestDelta) { bestDelta = d; best = i; }
        }
        return best;
    }

    // ---- status -----------------------------------------------------------------------------

    // AI_STATUS can arrive per asset; the line changes at most 4 times a second.
    internal void RequestStatus()
    {
        long now = Environment.TickCount64;
        if (now - _lastStatusTick >= 250 || _statusThrottle is null)
        {
            ReadStatus();
            return;
        }
        if (!_statusThrottle.IsRunning) _statusThrottle.Start();
    }

    /// <summary>[no-block] status read; the pill, the footer and Settings follow.</summary>
    internal void ReadStatus()
    {
        if (_api is null || _host is null) return;
        _lastStatusTick = Environment.TickCount64;
        try
        {
            _status = _api.Status();
            _statusValid = true;
        }
        catch (MediaViewerException)
        {
            _statusValid = false;
            _host.SetIndexingStatus(null, false);
            return;
        }
        string? line = Look.PillVisible(_status) ? Look.StatusLine(_status) : null;
        bool busy = Look.Busy(_status);
        double fraction = Look.Progress(_status);  // the pass the line names, as the search footer's ring
        bool reported = false;
        try
        {
            reported = ReportPill(line, busy, fraction, Look.OnBattery(_status));
        }
        catch (TypeLoadException)
        {
            // A host older than IAddonHost3: the line and the busy state only.
        }
        if (!reported) _host.SetIndexingStatus(line, busy);
        StatusChanged?.Invoke();
        // No model tier chosen yet (#482): nothing is fetched until one is, so
        // the picker offers itself once, after this read, never over a reader.
        if (!_pickerOffered && !ReadOnly && (_status.Flags & MvAiStatus.FlagTierUnchosen) != 0)
        {
            _queue?.TryEnqueue(OfferModelPicker);
        }
    }

    // Offered only once it opens: just after a load the pack's settings_json
    // can still have no tiers (it reads them with its models), and ShowModelPicker
    // then shows nothing. A later status read tries again (#509).
    private void OfferModelPicker()
    {
        if (_pickerOffered) return;
        ShowModelPicker();
        if (_picker is not null) _pickerOffered = true;
    }

    // ---- the model picker (#482) ---------------------------------------------------------

    /// <summary>"Choose your Local search models": by itself once with no tier chosen,
    /// and from Settings → Local search → Models. Nothing from a pack before tiers.</summary>
    internal void ShowModelPicker()
    {
        if (_api is null || _host is null || ReadOnly) return;
        if (_picker is not null)
        {
            _picker.Activate();
            return;
        }
        if (ModelTiers.Read(_api) is not ModelTiers.Choice choice) return;
        _picker = new ModelPicker(this, choice);
        ModelPicker shown = _picker;
        shown.Closed += (_, _) =>
        {
            if (_picker == shown) _picker = null;
        };
        shown.Present();
    }

    /// <summary>The picker saved a tier: Settings' Models row and the status follow.</summary>
    internal void TierChosen()
    {
        _panel?.RefreshSettings();
        ReadStatus();
    }

    // Its own method so that on a host whose Interop has no IAddonHost3, only
    // this call fails to load (caught above), not ReadStatus.
    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private bool ReportPill(string? line, bool busy, double fraction, bool onBattery)
    {
        if (_host is not IAddonHost3 host) return false;
        host.SetIndexingPill(line, busy, fraction, onBattery);
        return true;
    }

    private void OnThemeChanged()
    {
        _look?.Refresh();
        _window?.OnThemeChanged();
    }
}

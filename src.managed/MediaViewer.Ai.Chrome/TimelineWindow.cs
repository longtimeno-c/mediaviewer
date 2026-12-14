// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Text.Json;
using MediaViewer.Interop;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.UI.Core;
using DispatcherQueue = Microsoft.UI.Dispatching.DispatcherQueue;
using VirtualKey = Windows.System.VirtualKey;

namespace MediaViewer.Ai.Chrome;

/// <summary>One cell of the grid: a year, month or day, a memory, or No date.</summary>
internal sealed class TimelineCell
{
    public enum Kinds { Year, Month, Day, Undated, OnThisDay, Trip }

    public Kinds Kind { get; init; }
    public int Key { get; init; }    // yyyy, yyyymm, yyyymmdd; 0 for No date; a memory's first day
    public int Last { get; init; }   // a trip's last day (else = Key)
    public long Count { get; init; }
    public long Cover { get; init; }
    public string Title { get; init; } = "";
    public string Subtitle { get; init; } = "";
    public string Name { get; init; } = "";  // a trip's place name; "" names it by its dates
    public int Index { get; set; }

    // While realized by the repeater; cleared when it recycles the element.
    public Border? Frame { get; set; }
    public Image? View { get; set; }
    public CancellationTokenSource? Thumb { get; set; }
}

/// <summary>
/// The Timeline (#814, #815; docs/design/17 "Timeline"; the Mac's TimelinePanel.swift):
/// the index's photos and clips by the day they were taken, years → months → days, each
/// with its count and a picture that stands for it, and above the years the library's
/// memories: On this day and trips. A floating window over the viewer like Search,
/// never modal; it steps aside when the viewer is clicked.
/// </summary>
/// <remarks>
/// Keyboard-complete: arrows move, Enter goes in (a year to its months, a month to its
/// days) and on a day opens the viewer on that day's first item, its whole month listed
/// so the arrows carry on; Ctrl+Enter opens the selected year or month as it is; Esc or
/// Backspace goes back up, and Esc at the top closes. Every pack call runs on a worker
/// (all four are [worker-thread]); tiles ask for their picture only once the repeater
/// realizes them, four at a time, so a library of 20,000 items opens as fast as its counts.
/// </remarks>
internal sealed class TimelineWindow : Window, IDisposable
{
    private const double TileW = 156, ImageH = 117, TileH = 178, Gap = 12, GridPad = 16;
    // Photos and clips (MV_AI_KIND_PHOTOS | MV_AI_KIND_VIDEOS), in every indexed folder
    // (MV_AI_SCOPE_ALL): the library's timeline, not the open folder's.
    private const uint Kinds = (uint)(MvAiKinds.Photos | MvAiKinds.Videos);
    private const MvAiScope Scope = MvAiScope.All;

    private const string GlyphCalendar = "";
    private const string GlyphBack = "";
    private const string GlyphTrip = "";      // Airplane
    private const string GlyphOnThisDay = ""; // History
    private const string GlyphUndated = "";   // Warning

    private enum Level { Top, Year, Month }

    private readonly AiChrome _chrome;
    private readonly AiApi _api;
    private readonly Look _look;
    private readonly SemaphoreSlim _thumbGate = new(4);
    private readonly ThumbCache _thumbs = new(320);

    private Grid _root = null!;
    private Border _card = null!;
    private Button _back = null!;
    private TextBlock _backText = null!;
    private FontIcon _calendar = null!;
    private TextBlock _heading = null!;
    private TextBlock _total = null!;
    private ScrollViewer _scroll = null!;
    private ContentControl _gridHost = null!;
    private TextBlock _memoriesHeader = null!;
    private ItemsRepeater _memoriesRepeater = null!;
    private TextBlock _yearsHeader = null!;
    private ItemsRepeater _repeater = null!;
    private TextBlock _message = null!;

    // [day, count, cover], newest first, as timeline_json answers.
    private List<(int Key, long Count, long Cover)> _days = new();
    private (long Count, long Cover) _undated;
    private List<TimelineCell> _moments = new();
    private List<TimelineCell> _cells = new();
    private int _memories;  // the first _memories cells at the top are memories
    private Level _level = Level.Top;
    private int _levelKey;  // the year or yyyymm shown
    private int _sel;
    private readonly Dictionary<string, int> _selectionAt = new();  // where each level was left
    private bool _loading = true;
    private string _note = "";
    private long _totalCount;
    private int _loadSeq;
    private int _openSeq;
    private bool _visible;
    private bool _disposing;

    internal TimelineWindow(AiChrome chrome)
    {
        _chrome = chrome;
        _api = chrome.Api;
        _look = chrome.Look;
        Title = "Timeline";

        if (AppWindow.Presenter is not OverlappedPresenter)
        {
            AppWindow.SetPresenter(OverlappedPresenter.Create());
        }
        if (AppWindow.Presenter is OverlappedPresenter p)
        {
            // A panel, as Search is: no caption, no resize, no min / max.
            p.SetBorderAndTitleBar(true, false);
            p.IsResizable = false;
            p.IsMaximizable = false;
            p.IsMinimizable = false;
        }
        AppWindow.IsShownInSwitchers = false;
        try { SystemBackdrop = new DesktopAcrylicBackdrop(); }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex.Message); }
        Native.Adopt(WinRT.Interop.WindowNative.GetWindowHandle(this), chrome.Host.MainWindow);

        Content = BuildLayout();
        AppWindow.Closing += (_, e) =>
        {
            if (_disposing) return;
            e.Cancel = true;  // Alt+F4 hides, like Esc; where it was is kept
            Hide();
        };
        Activated += (_, e) =>
        {
            // Clicking the viewer: step aside rather than cover it.
            if (e.WindowActivationState == WindowActivationState.Deactivated && _visible) Hide();
        };
    }

    // ---- layout ------------------------------------------------------------------------

    private UIElement BuildLayout()
    {
        _root = new Grid { Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent) };
        var body = new Grid { Padding = new Thickness(20, 14, 20, 12), RowSpacing = 10 };
        body.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        body.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        body.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

        // ‹ Back · Heading · N items
        var header = new Grid { ColumnSpacing = 10 };
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        _backText = _look.Text("", 13, AddonColour.Body, wrap: false);
        _backText.VerticalAlignment = VerticalAlignment.Center;
        var backRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
        backRow.Children.Add(new FontIcon
        {
            Glyph = GlyphBack,
            FontFamily = Look.IconFont,
            FontSize = 12,
            Foreground = _look[AddonColour.Body],
            VerticalAlignment = VerticalAlignment.Center,
        });
        backRow.Children.Add(_backText);
        _back = _look.Button("", () => Up());
        _back.Content = backRow;
        _back.IsTabStop = false;  // Backspace and Esc are the keyboard's way back
        _back.VerticalAlignment = VerticalAlignment.Center;
        ToolTipService.SetToolTip(_back, "Back (Backspace)");
        _calendar = new FontIcon
        {
            Glyph = GlyphCalendar,
            FontFamily = Look.IconFont,
            FontSize = 18,
            Foreground = _look[AddonColour.Body],
            VerticalAlignment = VerticalAlignment.Center,
        };
        AutomationProperties.SetAccessibilityView(_calendar, AccessibilityView.Raw);
        var lead = new Grid();
        lead.Children.Add(_back);
        lead.Children.Add(_calendar);
        header.Children.Add(lead);
        _heading = _look.Text("Timeline", 20, AddonColour.Title, wrap: false);
        _heading.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        _heading.VerticalAlignment = VerticalAlignment.Center;
        AutomationProperties.SetHeadingLevel(_heading, AutomationHeadingLevel.Level1);
        Grid.SetColumn(_heading, 1);
        header.Children.Add(_heading);
        _total = _look.Text("", 12, AddonColour.Body, wrap: false);
        _total.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(_total, 2);
        header.Children.Add(_total);
        body.Children.Add(header);

        // Memories, then the years (or a year's months, a month's days).
        _memoriesHeader = SectionHeader("Memories");
        _memoriesRepeater = Repeater("Memories");
        _yearsHeader = SectionHeader("Years");
        _yearsHeader.Margin = new Thickness(0, 6, 0, 0);
        _repeater = Repeater("Timeline");
        var column = new StackPanel { Spacing = 10, Padding = new Thickness(GridPad) };
        column.Children.Add(_memoriesHeader);
        column.Children.Add(_memoriesRepeater);
        column.Children.Add(_yearsHeader);
        column.Children.Add(_repeater);
        _scroll = new ScrollViewer
        {
            Content = column,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
        };
        // The grid takes the keyboard; the scroller carries it.
        _gridHost = new ContentControl
        {
            Content = _scroll,
            IsTabStop = true,
            UseSystemFocusVisuals = false,
            HorizontalContentAlignment = HorizontalAlignment.Stretch,
            VerticalContentAlignment = VerticalAlignment.Stretch,
        };
        AutomationProperties.SetName(_gridHost, "Timeline");
        _message = _look.Text("", 13, AddonColour.Body);
        _message.HorizontalAlignment = HorizontalAlignment.Center;
        _message.VerticalAlignment = VerticalAlignment.Center;
        _message.TextAlignment = TextAlignment.Center;
        _message.MaxWidth = 520;
        AutomationProperties.SetLiveSetting(_message, AutomationLiveSetting.Polite);
        var middle = new Grid();
        middle.Children.Add(_gridHost);
        middle.Children.Add(_message);
        Grid.SetRow(middle, 1);
        body.Children.Add(middle);

        // What the keys do · Close
        var footer = new Grid { ColumnSpacing = 8 };
        footer.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        footer.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock hint = _look.Text("Enter opens · Ctrl+Enter opens all · Esc goes back", 11, AddonColour.Body, wrap: false);
        hint.VerticalAlignment = VerticalAlignment.Center;
        footer.Children.Add(hint);
        Button close = _look.Button("Close", Hide);
        ToolTipService.SetToolTip(close, "Close the timeline (Esc)");
        Grid.SetColumn(close, 1);
        footer.Children.Add(close);
        Grid.SetRow(footer, 2);
        body.Children.Add(footer);

        _card = new Border { Child = body, Background = _look.Tint(AddonColour.Canvas, 110) };
        _root.Children.Add(_card);
        _root.PreviewKeyDown += OnPreviewKeyDown;
        UpdateView();
        return _root;
    }

    private TextBlock SectionHeader(string text)
    {
        TextBlock t = _look.Text(text, 12, AddonColour.Body, wrap: false);
        t.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        AutomationProperties.SetHeadingLevel(t, AutomationHeadingLevel.Level2);
        return t;
    }

    private ItemsRepeater Repeater(string name)
    {
        var r = new ItemsRepeater
        {
            Layout = new UniformGridLayout
            {
                MinItemWidth = TileW,
                MinItemHeight = TileH,
                MinColumnSpacing = Gap,
                MinRowSpacing = Gap,
                ItemsStretch = UniformGridLayoutItemsStretch.None,
                ItemsJustification = UniformGridLayoutItemsJustification.Start,
            },
            ItemTemplate = new TileFactory(this),
        };
        AutomationProperties.SetName(r, name);
        return r;
    }

    // ---- showing ---------------------------------------------------------------------------

    internal void Present()
    {
        if (_disposing) return;
        AppWindow.MoveAndResize(Native.CentreOver(_chrome.Host.MainWindow, 880, 640));
        if (!_visible)
        {
            _visible = true;
            AppWindow.Show();
            Activate();
            _look.PanelIn(_card);
            // Every show reads the counts again: indexing goes on meanwhile.
            Reload();
        }
        else
        {
            Activate();
        }
        _gridHost.Focus(FocusState.Programmatic);
    }

    private void Hide()
    {
        if (!_visible) return;
        _visible = false;
        _look.PanelOut(_card, () =>
        {
            if (_visible || _disposing) return;  // shown again inside the fade
            AppWindow.Hide();
        });
    }

    /// <summary>The search panel takes this one's place.</summary>
    internal void StepAside() => Hide();

    public void Dispose()
    {
        _disposing = true;
        _visible = false;
        ++_loadSeq;
        ++_openSeq;
        foreach (TimelineCell c in _cells) Gone(c);
        try { Close(); }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex.Message); }
    }

    internal void OnThemeChanged()
    {
        _card.Background = _look.Tint(AddonColour.Canvas, 110);
        foreach (TimelineCell c in _cells) Highlight(c);
    }

    // ---- loading (worker) -------------------------------------------------------------------

    private void Reload()
    {
        int seq = ++_loadSeq;
        _loading = true;
        UpdateView();
        AiApi api = _api;
        int today = TodayKey();
        DispatcherQueue q = DispatcherQueue;
        _ = Task.Run(() =>
        {
            string? counts = null, moments = null;
            try { counts = api.TimelineJson(null, Scope, Kinds); }
            catch (MediaViewerException) { }
            // On this day and trips are extras: without them the years still show.
            try { moments = api.MomentsJson(today, null, Scope, Kinds); }
            catch (MediaViewerException) { }
            q.TryEnqueue(() =>
            {
                if (_disposing || seq != _loadSeq) return;
                Apply(counts, moments, today);
            });
        });
    }

    private void Apply(string? counts, string? moments, int today)
    {
        _loading = false;
        var days = new List<(int, long, long)>();
        (long, long) undated = (0, 0);
        long total = 0;
        try
        {
            if (counts is null) throw new JsonException();
            using JsonDocument doc = JsonDocument.Parse(counts);
            JsonElement root = doc.RootElement;
            total = Long(root, "total");
            if (root.TryGetProperty("undated", out JsonElement u) && u.ValueKind == JsonValueKind.Object)
            {
                undated = (Long(u, "count"), Long(u, "cover"));
            }
            if (root.TryGetProperty("days", out JsonElement rows) && rows.ValueKind == JsonValueKind.Array)
            {
                foreach (JsonElement row in rows.EnumerateArray())
                {
                    if (row.ValueKind != JsonValueKind.Array || row.GetArrayLength() < 3) continue;
                    days.Add(((int)row[0].GetInt64(), row[1].GetInt64(), row[2].GetInt64()));
                }
            }
        }
        catch (Exception ex) when (ex is JsonException or InvalidOperationException or FormatException)
        {
            _note = "The timeline could not be read. Is Local search still indexing?";
            _days = new();
            _moments = new();
            _totalCount = 0;
            Rebuild(keepSelection: true);
            return;
        }
        _note = "";
        _days = days;
        _undated = undated;
        _totalCount = total;
        _moments = ParseMoments(moments, today);
        Rebuild(keepSelection: true);
    }

    private static List<TimelineCell> ParseMoments(string? json, int today)
    {
        var list = new List<TimelineCell>();
        if (json is null) return list;
        try
        {
            using JsonDocument doc = JsonDocument.Parse(json);
            JsonElement root = doc.RootElement;
            if (root.TryGetProperty("on_this_day", out JsonElement otd) && otd.ValueKind == JsonValueKind.Array)
            {
                foreach (JsonElement o in otd.EnumerateArray())
                {
                    int day = (int)Long(o, "day");
                    int years = today / 10000 - day / 10000;
                    list.Add(new TimelineCell
                    {
                        Kind = TimelineCell.Kinds.OnThisDay,
                        Key = day,
                        Last = day,
                        Count = Long(o, "count"),
                        Cover = Long(o, "cover"),
                        Title = years == 1 ? "A year ago today" : $"{years} years ago today",
                        Subtitle = DayTitle(day),
                    });
                }
            }
            if (root.TryGetProperty("trips", out JsonElement trips) && trips.ValueKind == JsonValueKind.Array)
            {
                foreach (JsonElement o in trips.EnumerateArray())
                {
                    int first = (int)Long(o, "first"), last = (int)Long(o, "last");
                    string name = o.TryGetProperty("name", out JsonElement n) && n.ValueKind == JsonValueKind.String
                        ? n.GetString() ?? "" : "";
                    list.Add(new TimelineCell
                    {
                        Kind = TimelineCell.Kinds.Trip,
                        Key = first,
                        Last = last,
                        Count = Long(o, "count"),
                        Cover = Long(o, "cover"),
                        Title = name.Length == 0 ? "Trip" : name,
                        Subtitle = RangeTitle(first, last),
                        Name = name,
                    });
                }
            }
        }
        catch (Exception ex) when (ex is JsonException or InvalidOperationException or FormatException)
        {
            list.Clear();
        }
        return list;
    }

    private static long Long(JsonElement o, string name) =>
        o.TryGetProperty(name, out JsonElement v) && v.ValueKind == JsonValueKind.Number ? v.GetInt64() : 0;

    // The cells of the level shown, from the day counts: months and years are sums, and
    // each stands for itself with its busiest day's cover.
    private void Rebuild(bool keepSelection)
    {
        foreach (TimelineCell c in _cells) Gone(c);
        var cells = new List<TimelineCell>();
        _memories = 0;
        switch (_level)
        {
            case Level.Top:
                cells.AddRange(_moments);
                _memories = _moments.Count;
                foreach ((int key, long count, long cover) in Sums(_days, d => d / 10000))
                {
                    cells.Add(new TimelineCell
                    {
                        Kind = TimelineCell.Kinds.Year,
                        Key = key,
                        Last = key,
                        Count = count,
                        Cover = cover,
                        Title = key.ToString(CultureInfo.CurrentCulture),
                        Subtitle = Items(count),
                    });
                }
                if (_undated.Count > 0)
                {
                    cells.Add(new TimelineCell
                    {
                        Kind = TimelineCell.Kinds.Undated,
                        Count = _undated.Count,
                        Cover = _undated.Cover,
                        Title = "No date",
                        Subtitle = Items(_undated.Count),
                    });
                }
                break;
            case Level.Year:
                foreach ((int key, long count, long cover) in Sums(_days.Where(d => d.Key / 10000 == _levelKey), d => d / 100))
                {
                    cells.Add(new TimelineCell
                    {
                        Kind = TimelineCell.Kinds.Month,
                        Key = key,
                        Last = key,
                        Count = count,
                        Cover = cover,
                        Title = MonthName(key),
                        Subtitle = Items(count),
                    });
                }
                break;
            case Level.Month:
                foreach ((int key, long count, long cover) in _days.Where(d => d.Key / 100 == _levelKey))
                {
                    cells.Add(new TimelineCell
                    {
                        Kind = TimelineCell.Kinds.Day,
                        Key = key,
                        Last = key,
                        Count = count,
                        Cover = cover,
                        Title = DayTitle(key),
                        Subtitle = Items(count),
                    });
                }
                break;
        }
        for (int i = 0; i < cells.Count; ++i) cells[i].Index = i;
        _cells = cells;
        int saved = _selectionAt.TryGetValue(LevelName, out int s) ? s : 0;
        _sel = Math.Clamp(keepSelection ? _sel : saved, 0, Math.Max(cells.Count - 1, 0));
        _memoriesRepeater.ItemsSource = cells.Take(_memories).ToList();
        _repeater.ItemsSource = cells.Skip(_memories).ToList();
        UpdateView();
        if (!keepSelection) _scroll.ChangeView(null, 0, null, true);
        Select(_sel, bringIntoView: !keepSelection);
    }

    // Days newest first, grouped by `group` (a year, a month), in that order.
    private static List<(int Key, long Count, long Cover)> Sums(IEnumerable<(int Key, long Count, long Cover)> days, Func<int, int> group)
    {
        var sums = new List<(int Key, long Count, long Cover)>();
        long busiest = 0;
        foreach ((int key, long count, long cover) in days)
        {
            int g = group(key);
            if (sums.Count > 0 && sums[^1].Key == g)
            {
                var last = sums[^1];
                bool more = count > busiest;
                if (more) busiest = count;
                sums[^1] = (g, last.Count + count, more ? cover : last.Cover);
            }
            else
            {
                sums.Add((g, count, cover));
                busiest = count;
            }
        }
        return sums;
    }

    private string LevelName => _level switch
    {
        Level.Year => $"y{_levelKey}",
        Level.Month => $"m{_levelKey}",
        _ => "top",
    };

    // The header, the sections and the message for what is on screen now.
    private void UpdateView()
    {
        switch (_level)
        {
            case Level.Top:
                _heading.Text = "Timeline";
                break;
            case Level.Year:
                _heading.Text = _levelKey.ToString(CultureInfo.CurrentCulture);
                _backText.Text = "Timeline";
                break;
            case Level.Month:
                _heading.Text = MonthName(_levelKey) + " " + (_levelKey / 100).ToString(CultureInfo.CurrentCulture);
                _backText.Text = (_levelKey / 100).ToString(CultureInfo.CurrentCulture);
                break;
        }
        bool top = _level == Level.Top;
        _back.Visibility = top ? Visibility.Collapsed : Visibility.Visible;
        _calendar.Visibility = top ? Visibility.Visible : Visibility.Collapsed;
        AutomationProperties.SetName(_back, "Back to " + _backText.Text);
        _total.Text = _totalCount > 0 ? Items(_totalCount) : "";
        bool memories = top && _memories > 0;
        _memoriesHeader.Visibility = memories ? Visibility.Visible : Visibility.Collapsed;
        _memoriesRepeater.Visibility = memories ? Visibility.Visible : Visibility.Collapsed;
        _yearsHeader.Visibility = memories && _cells.Count > _memories ? Visibility.Visible : Visibility.Collapsed;
        string message =
            _loading && _cells.Count == 0 ? "Reading the timeline…" :
            _note.Length > 0 ? _note :
            !_loading && _cells.Count == 0 ? "Nothing indexed has a date yet. Index a folder in Settings → Local search." :
            "";
        _message.Text = message;
        _message.Visibility = message.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        _gridHost.Visibility = message.Length > 0 ? Visibility.Collapsed : Visibility.Visible;
    }

    // ---- moving -------------------------------------------------------------------------------

    private void Go(Level to, int key)
    {
        _selectionAt[LevelName] = _sel;
        _level = to;
        _levelKey = key;
        Rebuild(keepSelection: false);
    }

    /// <summary>Esc / Backspace: up a level. False at the top (Esc then closes).</summary>
    private bool Up()
    {
        switch (_level)
        {
            case Level.Year:
            {
                int y = _levelKey;
                Go(Level.Top, 0);
                int i = _cells.FindIndex(c => c.Kind == TimelineCell.Kinds.Year && c.Key == y);
                if (i >= 0) Select(i, bringIntoView: true);
                break;
            }
            case Level.Month:
            {
                int m = _levelKey;
                Go(Level.Year, m / 100);
                int i = _cells.FindIndex(c => c.Kind == TimelineCell.Kinds.Month && c.Key == m);
                if (i >= 0) Select(i, bringIntoView: true);
                break;
            }
            default:
                return false;
        }
        _gridHost.Focus(FocusState.Programmatic);
        return true;
    }

    /// <summary>Enter: in, or open. False when there is nothing to do.</summary>
    private bool Enter(int index)
    {
        if (index < 0 || index >= _cells.Count) return false;
        Select(index, bringIntoView: false);
        TimelineCell c = _cells[index];
        switch (c.Kind)
        {
            case TimelineCell.Kinds.Year:
                Go(Level.Year, c.Key);
                return true;
            case TimelineCell.Kinds.Month:
                Go(Level.Month, c.Key);
                return true;
            case TimelineCell.Kinds.Day:
            {
                // The whole month, the viewer on this day's first item: the arrows carry on past it.
                int month = c.Key / 100;
                long newer = _days.Where(d => d.Key / 100 == month && d.Key > c.Key).Sum(d => d.Count);
                Open(MonthRange(month), MonthName(month) + " " + (month / 100).ToString(CultureInfo.CurrentCulture),
                     (int)Math.Min(newer, int.MaxValue));
                return true;
            }
            case TimelineCell.Kinds.Undated:
                Open("none", "No date", 0);
                return true;
            case TimelineCell.Kinds.OnThisDay:
                Open(c.Key.ToString(CultureInfo.InvariantCulture), c.Title, 0);
                return true;
            case TimelineCell.Kinds.Trip:
                Open($"{c.Key.ToString(CultureInfo.InvariantCulture)}-{c.Last.ToString(CultureInfo.InvariantCulture)}",
                     c.Name.Length == 0 ? c.Subtitle : c.Name, 0);
                return true;
        }
        return false;
    }

    /// <summary>Ctrl+Enter: the selected year or month as it is, from its first item.</summary>
    private bool OpenSelectedWhole()
    {
        if (_sel < 0 || _sel >= _cells.Count) return false;
        TimelineCell c = _cells[_sel];
        switch (c.Kind)
        {
            case TimelineCell.Kinds.Year:
                string y = c.Key.ToString(CultureInfo.InvariantCulture);
                Open($"{y}0101-{y}1231", c.Title, 0);
                return true;
            case TimelineCell.Kinds.Month:
                Open(MonthRange(c.Key), c.Title + " " + (c.Key / 100).ToString(CultureInfo.CurrentCulture), 0);
                return true;
            default:
                return Enter(_sel);
        }
    }

    // timeline_items_json on a worker, then the viewer lists them (as Search's results open).
    private void Open(string ranges, string title, int select)
    {
        int seq = ++_openSeq;
        AiApi api = _api;
        DispatcherQueue q = DispatcherQueue;
        _ = Task.Run(() =>
        {
            var paths = new List<string>();
            try
            {
                using JsonDocument doc = JsonDocument.Parse(api.TimelineItemsJson(ranges, null, Scope, Kinds));
                if (doc.RootElement.TryGetProperty("paths", out JsonElement list) && list.ValueKind == JsonValueKind.Array)
                {
                    foreach (JsonElement p in list.EnumerateArray())
                    {
                        if (p.GetString() is string s && s.Length > 0) paths.Add(s);
                    }
                }
            }
            catch (Exception ex) when (ex is MediaViewerException or JsonException or InvalidOperationException) { }
            q.TryEnqueue(() =>
            {
                if (_disposing || seq != _openSeq || paths.Count == 0) return;
                var moments = Enumerable.Repeat(-1L, paths.Count).ToList();
                Hide();
                _chrome.Host.OpenList(title, paths, moments, Math.Clamp(select, 0, paths.Count - 1), gallery: false);
            });
        });
    }

    // ---- selection -------------------------------------------------------------------------------

    private void Select(int index, bool bringIntoView)
    {
        int before = _sel;
        _sel = Math.Clamp(index, 0, Math.Max(_cells.Count - 1, 0));
        if (before >= 0 && before < _cells.Count) Highlight(_cells[before]);
        if (_sel >= _cells.Count) return;
        TimelineCell c = _cells[_sel];
        Highlight(c);
        string what = c.Kind is TimelineCell.Kinds.Trip or TimelineCell.Kinds.OnThisDay
            ? $"{c.Title}, {c.Subtitle}, {Items(c.Count)}"
            : $"{c.Title}, {c.Subtitle}";
        AutomationProperties.SetName(_gridHost, what);
        if (!bringIntoView) return;
        // Realized if it was not, then scrolled to.
        bool memory = _sel < _memories;
        ItemsRepeater r = memory ? _memoriesRepeater : _repeater;
        UIElement? element = null;
        try { element = r.GetOrCreateElement(memory ? _sel : _sel - _memories); }
        catch (ArgumentException) { }
        element?.StartBringIntoView(new BringIntoViewOptions { AnimationDesired = _look.Motion, VerticalOffset = -12 });
    }

    private void Highlight(TimelineCell c)
    {
        if (c.Frame is not Border frame) return;
        bool selected = c.Index == _sel;
        frame.BorderBrush = selected ? _look[AddonColour.Accent] : new SolidColorBrush(Microsoft.UI.Colors.Transparent);
    }

    private int Columns()
    {
        double width = Math.Max(0, _scroll.ViewportWidth - 2 * GridPad);
        return Math.Max(1, (int)((width + Gap) / (TileW + Gap)));
    }

    // ---- keyboard --------------------------------------------------------------------------------

    private static bool Down(VirtualKey key) =>
        InputKeyboardSource.GetKeyStateForCurrentThread(key).HasFlag(CoreVirtualKeyStates.Down);

    private void OnPreviewKeyDown(object sender, KeyRoutedEventArgs e)
    {
        bool ctrl = Down(VirtualKey.Control);
        bool other = Down(VirtualKey.Menu) || Down(VirtualKey.Shift);
        switch (e.Key)
        {
            case VirtualKey.Escape when !ctrl && !other:
                if (!Up()) Hide();
                e.Handled = true;
                return;
            case VirtualKey.Back when !ctrl && !other:
                Up();
                e.Handled = true;
                return;
            case VirtualKey.Enter:
                // A focused button (Close) takes its own Enter.
                if (_root.XamlRoot is XamlRoot xr && FocusManager.GetFocusedElement(xr) is ButtonBase) return;
                if (other) return;
                e.Handled = ctrl ? OpenSelectedWhole() : Enter(_sel);
                return;
        }
        if (_cells.Count == 0 || ctrl || other) return;
        int cols = Columns();
        int next;
        switch (e.Key)
        {
            case VirtualKey.Left: next = _sel - 1; break;
            case VirtualKey.Right: next = _sel + 1; break;
            case VirtualKey.Up: next = Row(_sel, -1, cols, _memories, _cells.Count); break;
            case VirtualKey.Down: next = Row(_sel, 1, cols, _memories, _cells.Count); break;
            case VirtualKey.Home: next = 0; break;
            case VirtualKey.End: next = _cells.Count - 1; break;
            default: return;
        }
        e.Handled = true;
        Select(Math.Clamp(next, 0, _cells.Count - 1), bringIntoView: true);
    }

    // Up (-1) or Down (1) a row. Memories and the tiles below are two grids, each starting its own
    // rows: crossing between them keeps the column. (The Mac panel's TimelineModel.row.)
    internal static int Row(int sel, int dir, int cols, int split, int count)
    {
        cols = Math.Max(cols, 1);
        int start = sel < split ? 0 : split, end = sel < split ? split : count;
        int local = sel - start, col = local % cols, target = local + dir * cols;
        if (target >= 0 && target < end - start) return start + target;
        int lastRow = (end - start - 1) / cols;
        if (dir > 0 && local / cols < lastRow) return end - 1;  // a shorter last row below
        if (dir > 0 && end < count) return end + Math.Min(col, count - end - 1);  // into the tiles below
        if (dir < 0 && start > 0)  // into the memories' last row
        {
            int rowStart = (start - 1) / cols * cols;
            return Math.Min(rowStart + col, start - 1);
        }
        return sel;
    }

    // ---- tiles ------------------------------------------------------------------------------------

    private FrameworkElement BuildTile(TimelineCell cell)
    {
        var image = new Image
        {
            Width = TileW,
            Height = ImageH,
            Stretch = Stretch.UniformToFill,
        };
        cell.View = image;
        var layers = new Grid { Width = TileW, Height = ImageH };
        layers.Children.Add(new Border { Background = _look.Tint(AddonColour.Hairline, 255) });
        if (cell.Kind == TimelineCell.Kinds.Undated && cell.Cover == 0)
        {
            var glyph = new FontIcon
            {
                Glyph = GlyphUndated,
                FontFamily = Look.IconFont,
                FontSize = 26,
                Foreground = _look[AddonColour.Body],
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
            };
            AutomationProperties.SetAccessibilityView(glyph, AccessibilityView.Raw);
            layers.Children.Add(glyph);
        }
        layers.Children.Add(image);
        if (cell.Kind is TimelineCell.Kinds.Trip or TimelineCell.Kinds.OnThisDay)
        {
            var mark = new Border
            {
                Child = new FontIcon
                {
                    Glyph = cell.Kind == TimelineCell.Kinds.Trip ? GlyphTrip : GlyphOnThisDay,
                    FontFamily = Look.IconFont,
                    FontSize = 11,
                    Foreground = new SolidColorBrush(Microsoft.UI.Colors.White),
                },
                Width = 22,
                Height = 22,
                CornerRadius = new CornerRadius(11),
                Background = new SolidColorBrush(Windows.UI.Color.FromArgb(115, 0, 0, 0)),
                Margin = new Thickness(6),
                HorizontalAlignment = HorizontalAlignment.Left,
                VerticalAlignment = VerticalAlignment.Bottom,
            };
            layers.Children.Add(mark);
        }
        var frame = new Border
        {
            Child = layers,
            Width = TileW,
            Height = ImageH,
            CornerRadius = new CornerRadius(8),
            BorderThickness = new Thickness(3),
        };
        cell.Frame = frame;
        Highlight(cell);
        TextBlock title = _look.Text(cell.Title, 13, AddonColour.Title, wrap: false);
        title.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        title.Margin = new Thickness(2, 6, 2, 0);
        title.MaxWidth = TileW;
        string sub = cell.Kind is TimelineCell.Kinds.Trip or TimelineCell.Kinds.OnThisDay
            ? cell.Subtitle + " · " + Items(cell.Count)
            : cell.Subtitle;
        TextBlock subtitle = _look.Text(sub, 11, AddonColour.Body);
        subtitle.MaxLines = 2;
        subtitle.TextTrimming = TextTrimming.CharacterEllipsis;
        subtitle.Margin = new Thickness(2, 2, 2, 0);
        subtitle.MaxWidth = TileW;
        var root = new StackPanel { Width = TileW, Height = TileH, Tag = cell, Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent) };
        root.Children.Add(frame);
        root.Children.Add(title);
        root.Children.Add(subtitle);
        AutomationProperties.SetName(root, $"{cell.Title}, {sub}");
        // A click selects; a double-click is Enter.
        root.Tapped += (_, _) =>
        {
            if (_gridHost.FocusState == FocusState.Unfocused) _gridHost.Focus(FocusState.Pointer);
            Select(cell.Index, bringIntoView: false);
        };
        root.DoubleTapped += (_, _) => Enter(cell.Index);
        RequestThumb(cell);
        return root;
    }

    // Only for a realized tile; four at a time; dropped when the tile is recycled first.
    private void RequestThumb(TimelineCell cell)
    {
        if (cell.Cover == 0 || cell.View is not Image view) return;
        (string, long) key = ("asset", cell.Cover);
        if (_thumbs.TryGet(key, out ImageSource? hit))
        {
            view.Source = hit;
            return;
        }
        var cts = new CancellationTokenSource();
        cell.Thumb = cts;
        CancellationToken token = cts.Token;
        AiApi api = _api;
        long cover = cell.Cover;
        DispatcherQueue q = DispatcherQueue;
        _ = Task.Run(async () =>
        {
            try { await _thumbGate.WaitAsync(token).ConfigureAwait(false); }
            catch (OperationCanceledException) { return; }
            string? path = null;
            try
            {
                if (!token.IsCancellationRequested) path = api.AssetThumb(cover);
            }
            catch (MediaViewerException) { }
            finally { _thumbGate.Release(); }
            if (string.IsNullOrEmpty(path) || token.IsCancellationRequested) return;
            q.TryEnqueue(() =>
            {
                if (token.IsCancellationRequested || _disposing || cell.View is not Image target) return;
                try
                {
                    // BitmapImage decodes off the UI thread; the size bounds it.
                    var image = new BitmapImage { DecodePixelWidth = (int)TileW * 2 };
                    image.UriSource = new Uri(path);
                    _thumbs.Put(key, image);
                    target.Source = image;
                }
                catch (Exception ex) when (ex is UriFormatException or ArgumentException) { }
            });
        });
    }

    // The repeater let the tile go (scrolled away, or a new level): its picture is not wanted.
    private static void Gone(TimelineCell cell)
    {
        cell.Thumb?.Cancel();
        cell.Thumb?.Dispose();
        cell.Thumb = null;
        cell.View = null;
        cell.Frame = null;
    }

    private sealed class TileFactory(TimelineWindow owner) : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args) => owner.BuildTile((TimelineCell)args.Data);

        public void RecycleElement(ElementFactoryRecycleArgs args)
        {
            // Not pooled, as Search's: a recycled tile would carry the last one's picture.
            if (args.Element is FrameworkElement { Tag: TimelineCell cell }) Gone(cell);
        }
    }

    // ---- words ------------------------------------------------------------------------------------

    private static string Items(long n) =>
        n == 1 ? "1 item" : string.Format(CultureInfo.CurrentCulture, "{0:N0} items", n);

    // The capture day's own calendar: built from the key's digits, never moved by a time zone.
    private static DateOnly? Date(int key)
    {
        int y = key / 10000, m = key / 100 % 100, d = key % 100;
        if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1 || d > DateTime.DaysInMonth(y, m)) return null;
        return new DateOnly(y, m, d);
    }

    private static string DayTitle(int key) =>
        Date(key) is DateOnly d ? d.ToString("D", CultureInfo.CurrentCulture) : key.ToString(CultureInfo.InvariantCulture);

    private static string MonthName(int yyyymm)
    {
        int m = yyyymm % 100;
        return m is >= 1 and <= 12
            ? CultureInfo.CurrentCulture.DateTimeFormat.GetMonthName(m)
            : yyyymm.ToString(CultureInfo.InvariantCulture);
    }

    // "Jun 1 – Jun 7 2024", in the culture's day-and-month order.
    private static string RangeTitle(int first, int last)
    {
        if (Date(first) is not DateOnly a || Date(last) is not DateOnly b) return "";
        if (first == last) return DayTitle(first);
        CultureInfo c = CultureInfo.CurrentCulture;
        string md = c.DateTimeFormat.MonthDayPattern.Replace("MMMM", "MMM");
        return a.Year == b.Year
            ? $"{a.ToString(md, c)} – {b.ToString(md, c)} {b.Year.ToString(c)}"
            : $"{a.ToString(md, c)} {a.Year.ToString(c)} – {b.ToString(md, c)} {b.Year.ToString(c)}";
    }

    private static string MonthRange(int yyyymm)
    {
        int y = yyyymm / 100, m = yyyymm % 100;
        int n = y is >= 1 and <= 9999 && m is >= 1 and <= 12 ? DateTime.DaysInMonth(y, m) : 31;
        string k = yyyymm.ToString(CultureInfo.InvariantCulture);
        return $"{k}01-{k}{n.ToString("00", CultureInfo.InvariantCulture)}";
    }

    /// <summary>Today on this PC's calendar, as On this day means it.</summary>
    private static int TodayKey()
    {
        DateTime now = DateTime.Now;
        return now.Year * 10000 + now.Month * 100 + now.Day;
    }
}

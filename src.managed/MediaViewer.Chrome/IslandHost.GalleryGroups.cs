// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text.Json;
using MediaViewer.Interop;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;

namespace MediaViewer.Chrome;

/// <summary>
/// The gallery's date groups and Memories row (#814, docs/design/16 "Gallery"; the Mac's
/// GalleryView / GalleryGroups.swift). With Group set to Days, Months or Years and a
/// date-ordered listing (a folder sorted by date taken, or All photos), the photos fall
/// under a header wherever io::group_key changes, and each group starts a row of its own.
/// </summary>
/// <remarks>
/// The tiles stay one ItemsRepeater over the shown photos, so every position-based caller
/// (scroll to, ranges, file search, the on-screen thumbnail order) is unchanged; grouping
/// swaps its UniformGridLayout for <see cref="GroupGridLayout"/>, which leaves each group's
/// band free, and the headers are a few pooled TextBlocks over the band in view.
/// The arrow keys are native's (main.cpp gallery_move_rows): it reads this grid through
/// <see cref="GalleryGrid"/> and steps it with io::step_row, so the keys and the drawn rows
/// share one set of section starts. Each item's day: a folder's from the core's tag pass
/// (mv_folder_item_days, through calendar::capture_day), All photos' from the pack.
/// </remarks>
public static partial class IslandHost
{
    // ---- the setting: 0 None, 1 Days, 2 Months, 3 Years (io::date_group) -------------

    private static int _galleryGroup;
    private static bool _galleryGroupChosen;  // picked before the saved one was read
    private static readonly string[] GroupNames = ["None", "Days", "Months", "Years"];

    private static string GalleryGroupFile => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "MediaViewer", "gallery-group.txt");

    /// <summary>Chrome start: the Group chosen before. A tiny file read on a worker.</summary>
    private static void LoadGalleryGroup()
    {
        _ = Task.Run(() =>
        {
            int saved = 0;
            try
            {
                if (!File.Exists(GalleryGroupFile)) return;
                if (!int.TryParse(File.ReadAllText(GalleryGroupFile).Trim(), NumberStyles.None,
                        CultureInfo.InvariantCulture, out saved) || saved is < 0 or > 3) return;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                return;
            }
            // The theme's queue: this runs from InitialiseTheme, before the islands' one.
            _themeDispatcher?.TryEnqueue(() =>
            {
                if (_galleryGroupChosen) return;
                _galleryGroup = saved;
                // A sort saved before the group was: No date last while grouped.
                if (_folderSession is not null && SortForGroups(_sortPacked) != _sortPacked)
                {
                    Send(Command.SetSort, SortForGroups(_sortPacked));
                }
                ReadItemDays();
                RefreshGalleryGroups();
            });
        });
    }

    private static void SaveGalleryGroup(int group) => _ = Task.Run(() =>
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(GalleryGroupFile)!);
            File.WriteAllText(GalleryGroupFile, group.ToString(CultureInfo.InvariantCulture));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
    });

    /// <summary>
    /// The Group control's choice. In a folder not sorted by date taken, a group asks
    /// native for date taken, newest first (the folder relists; its days come then).
    /// </summary>
    private static void SetGalleryGroup(int group, bool sortFolder = true)
    {
        group = Math.Clamp(group, 0, 3);
        _galleryGroupChosen = true;
        if (group != _galleryGroup)
        {
            _galleryGroup = group;
            SaveGalleryGroup(group);
        }
        if (sortFolder && group != 0 && !_listOpen && (_sortPacked & 7) != SortDateTaken)
        {
            Send(Command.SetSort, SortDateTaken | SortDescending | SortUndatedLast);
        }
        else if (SortForGroups(_sortPacked) != _sortPacked)
        {
            Send(Command.SetSort, SortForGroups(_sortPacked));
        }
        ReadItemDays();
        RefreshGalleryGroups();
    }

    private const int SortDateTaken = 4;   // mv_folder_set_sort's key bits
    private const int SortDescending = 8;
    private const int SortUndatedLast = 16;  // #814: No date after the dated, either direction

    /// <summary>While grouped and sorted by date taken, No date is one group at the end
    /// (io::sort_order.undated_last); otherwise the plain order.</summary>
    private static int SortForGroups(int packed) =>
        _galleryGroup != 0 && (packed & 7) == SortDateTaken ? packed | SortUndatedLast : packed & ~SortUndatedLast;

    // ---- each item's day ---------------------------------------------------------------

    private static int[] _itemDays = [];   // by listing index; 0 unknown or No date
    private static ulong _itemDaysTag;     // FolderTagGeneration when they were read

    /// <summary>All photos as the pack opened it: the days by path, and its Memories.</summary>
    private sealed class DatedList(string title, Dictionary<string, int> days, List<MemoryCard> memories)
    {
        public string Title { get; } = title;
        public Dictionary<string, int> Days { get; } = days;
        public List<MemoryCard> Memories { get; } = memories;
    }

    /// <summary>A Memories card; the paths are resolved to listing indices when the list lands.</summary>
    private sealed class MemoryCard
    {
        public string Title = "";
        public string Detail = "";
        public string FirstPath = "";
        public string CoverPath = "";
        public int First = -1;
        public int Cover = -1;
        // Its days (yyyymmdd): with its first item not listed (a kind filter, gone), the card
        // opens at the first listed item in this range instead.
        public int DayLo;
        public int DayHi;
    }

    private static DatedList? _datedPending;  // asked for; becomes _datedList when it lands
    private static DatedList? _datedList;     // the open list is All photos

    // A listing in date order: a folder sorted by date taken, or All photos.
    private static bool GroupsDated => _listOpen ? _datedList is not null : (_sortPacked & 7) == SortDateTaken;

    // Whether the Group control shows: any folder; a list only when it is dated.
    private static bool GroupsOffered => Items.Count > 0 && (!_listOpen || _datedList is not null);

    private static bool GroupsActive => _galleryGroup != 0 && GroupsDated;

    /// <summary>
    /// IAddonDatedList: All photos, from the pack (AiChrome). The days and the Memories ride
    /// along until the list's FolderReady (<see cref="OnGroupsListing"/>).
    /// </summary>
    private static void HostOpenDatedList(string title, string[] paths, int[] days, int group, string memoriesJson)
    {
        if (_folderSession is null || paths.Length == 0) return;
        var byPath = new Dictionary<string, int>(paths.Length, StringComparer.OrdinalIgnoreCase);
        for (int i = 0; i < paths.Length; ++i) byPath.TryAdd(paths[i], i < days.Length ? Math.Max(0, days[i]) : 0);
        _datedPending = new DatedList(title, byPath, ParseMemories(memoriesJson, paths, days));
        // All photos opens grouped: Months unless a group was already chosen.
        // Saved directly: the folder being left is not re-sorted or re-read for it.
        if (_galleryGroup == 0 && group is >= 1 and <= 3)
        {
            _galleryGroup = group;
            _galleryGroupChosen = true;
            SaveGalleryGroup(group);
        }
        if (!HostOpenList(title, paths, null, 0, gallery: true)) _datedPending = null;
    }

    private static List<MemoryCard> ParseMemories(string json, string[] paths, int[] days)
    {
        var list = new List<MemoryCard>();
        if (string.IsNullOrWhiteSpace(json)) return list;
        try
        {
            using JsonDocument doc = JsonDocument.Parse(json);
            if (doc.RootElement.ValueKind != JsonValueKind.Array) return list;
            foreach (JsonElement m in doc.RootElement.EnumerateArray())
            {
                if (m.ValueKind != JsonValueKind.Object) continue;
                int first = (int)JNum(m, "first", -1);
                int cover = (int)JNum(m, "cover", first);
                if ((uint)first >= (uint)paths.Length) continue;
                if ((uint)cover >= (uint)paths.Length) cover = first;
                int last = Math.Min(paths.Length - 1, first + Math.Max(1, (int)JNum(m, "count", 1)) - 1);
                int hi = first < days.Length ? days[first] : 0, lo = last < days.Length ? days[last] : 0;
                list.Add(new MemoryCard
                {
                    DayLo = Math.Min(lo, hi),
                    DayHi = Math.Max(lo, hi),
                    Title = JStr(m, "title"),
                    Detail = JStr(m, "detail"),
                    FirstPath = paths[first],
                    CoverPath = paths[cover],
                });
            }
        }
        catch (JsonException)
        {
        }
        return list;
    }

    /// <summary>ReloadItems (IslandHost.Filmstrip.cs): a listing landed.</summary>
    private static void OnGroupsListing(bool list)
    {
        if (!list)
        {
            _datedList = null;
        }
        else
        {
            string title = "";
            try { title = _folderSession?.ListTitle ?? ""; }
            catch (Exception ex) when (ex is MediaViewerException or EntryPointNotFoundException) { }
            if (_datedPending is DatedList pending && pending.Title == title)
            {
                _datedList = pending;
                _datedPending = null;
            }
            else if (_datedList?.Title != title)
            {
                _datedList = null;  // another list (a search, a person): no dates
            }
        }
        if (_datedList is DatedList dated && dated.Memories.Count > 0)
        {
            var at = new Dictionary<string, int>(Items.Count, StringComparer.OrdinalIgnoreCase);
            for (int i = 0; i < Items.Count; ++i) at.TryAdd(Items[i].Path, i);
            foreach (MemoryCard card in dated.Memories)
            {
                card.First = at.TryGetValue(card.FirstPath, out int f) ? f : -1;
                if (card.First < 0 && card.DayLo > 0)
                {
                    for (int i = 0; i < Items.Count; ++i)
                    {
                        if (dated.Days.TryGetValue(Items[i].Path, out int d) && d >= card.DayLo && d <= card.DayHi)
                        {
                            card.First = i;
                            break;
                        }
                    }
                }
                card.Cover = at.TryGetValue(card.CoverPath, out int c) ? c : card.First;
            }
        }
        ReadItemDays();
        RebuildMemoriesRow();
        RefreshGalleryGroups();
    }

    /// <summary>
    /// The days of the listing, when groups would show: from All photos' map, or the
    /// core's tag pass (memory only, never a read). Nothing is read otherwise.
    /// </summary>
    private static void ReadItemDays()
    {
        if (!GroupsActive || Items.Count == 0 || _folderSession is null)
        {
            _itemDays = [];
            return;
        }
        var days = new int[Items.Count];
        if (_datedList is DatedList dated)
        {
            for (int i = 0; i < days.Length; ++i) days[i] = dated.Days.TryGetValue(Items[i].Path, out int d) ? d : 0;
        }
        else if (!_listOpen)
        {
            _itemDaysTag = _folderSession.FolderTagGeneration;
            int[] read = _folderSession.FolderItemDays();
            Array.Copy(read, days, Math.Min(read.Length, days.Length));
        }
        _itemDays = days;
    }

    private static int DayOf(int index) => (uint)index < (uint)_itemDays.Length ? _itemDays[index] : 0;

    // io::group_key (io/gallery_groups.h): the day, its month (yyyymm) or its year; 0 No date.
    internal static int GroupKey(int day, int group)
    {
        if (day <= 0) return 0;
        return group switch
        {
            1 => day,
            2 => day / 100,
            3 => day / 10000,
            _ => 0,
        };
    }

    // ---- the groups of the shown photos ------------------------------------------------

    private static int[] _groupStarts = [];   // io::section_starts of the shown photos; empty: no groups
    private static int[] _groupKeys = [];
    private static int[] _groupCounts = [];
    private static int _groupShownCount;
    private static object? _groupShownSource;
    private static GroupGridLayout? _groupLayout;
    private static UniformGridLayout? _galleryUniform;

    /// <summary>
    /// Recomputes the groups over what the grid shows (file search's filter included),
    /// O(shown), and puts the grid and its headers on them. Called from
    /// UpdateGallerySections, so from every listing, filter and section change.
    /// </summary>
    private static void RefreshGalleryGroups()
    {
        IList<FolderItemVm> shown = GalleryItems;
        int group = _galleryGroup;
        bool active = GroupsActive && shown.Count > 0 && _itemDays.Length > 0;
        if (!active)
        {
            _groupStarts = [];
            _groupKeys = [];
            _groupCounts = [];
        }
        else
        {
            var starts = new List<int>();
            var keys = new List<int>();
            int previous = 0;
            for (int i = 0; i < shown.Count; ++i)
            {
                int key = GroupKey(DayOf(shown[i].Index), group);
                if (i == 0 || key != previous)
                {
                    starts.Add(i);
                    keys.Add(key);
                }
                previous = key;
            }
            // The same starts keep their array, so the layout is not planned again for nothing.
            if (!starts.SequenceEqual(_groupStarts)) _groupStarts = starts.ToArray();
            _groupKeys = keys.ToArray();
            _groupCounts = new int[_groupStarts.Length];
            for (int g = 0; g < _groupStarts.Length; ++g)
            {
                int end = g + 1 < _groupStarts.Length ? _groupStarts[g + 1] : shown.Count;
                _groupCounts[g] = end - _groupStarts[g];
            }
        }
        _groupShownCount = shown.Count;
        _groupShownSource = shown;
        ApplyGroupLayout();
        UpdateGroupControl();
    }

    // The grid's layout follows: the uniform one with no groups (exactly as before),
    // the grouped one with them.
    private static void ApplyGroupLayout()
    {
        if (_galleryRepeater is null) return;
        try
        {
            if (_groupStarts.Length == 0)
            {
                _galleryUniform ??= GalleryGridLayout();
                if (!ReferenceEquals(_galleryRepeater.Layout, _galleryUniform)) _galleryRepeater.Layout = _galleryUniform;
            }
            else
            {
                _groupLayout ??= new GroupGridLayout();
                _groupLayout.SetTile(GalleryTile);
                _groupLayout.SetGroups(_groupStarts);
                if (!ReferenceEquals(_galleryRepeater.Layout, _groupLayout)) _galleryRepeater.Layout = _groupLayout;
            }
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
        PlaceGroupHeaders();
    }

    private static bool GroupsDrawn => _groupStarts.Length > 0 && _galleryRepeater is not null &&
                                       ReferenceEquals(_galleryRepeater.Layout, _groupLayout);

    // A folder's tag pass re-sorts the listing once, when it ends (abi.cpp's scan callback), and
    // that relist reads the days again (OnGroupsListing): no re-grouping per tick over an order
    // not yet sorted by the dates arriving (the Mac's item_days_generation follows the listing).

    /// <summary>The settings push (sort order) may have made the listing dated or not.</summary>
    private static void OnSortForGroups(int sortBefore)
    {
        // A sort chosen elsewhere (menu, Settings, a saved one) keeps No date last while grouped.
        int wanted = SortForGroups(_sortPacked);
        if (wanted != _sortPacked && !_listOpen)
        {
            Send(Command.SetSort, wanted);
            return;  // its push comes back here
        }
        if ((sortBefore & 7) == (_sortPacked & 7)) return;
        ReadItemDays();
        RefreshGalleryGroups();
    }

    // "Saturday 14 December 2024 · 12", "December 2024 · 291", "2024 · 3,535", "No date · 4".
    private static string GroupHeaderText(int key, int group, int count)
    {
        CultureInfo c = CultureInfo.CurrentCulture;
        string n = count.ToString("N0", c);
        if (key <= 0) return $"No date · {n}";
        try
        {
            switch (group)
            {
                case 1:
                    return $"{new DateTime(key / 10000, key / 100 % 100, key % 100).ToString("dddd d MMMM yyyy", c)} · {n}";
                case 2:
                    return $"{new DateTime(key / 100, key % 100, 1).ToString("MMMM yyyy", c)} · {n}";
                default:
                    return $"{key.ToString(c)} · {n}";
            }
        }
        catch (ArgumentOutOfRangeException)
        {
            return $"{key.ToString(CultureInfo.InvariantCulture)} · {n}";
        }
    }

    // ---- the headers: pooled TextBlocks over the bands in view -------------------------

    private static Microsoft.UI.Xaml.Controls.Canvas? _groupHeaderCanvas;
    private static readonly List<TextBlock> _groupHeaderPool = new();
    private static bool _groupHeadersQueued;

    private static void QueueGroupHeaders()
    {
        if (_groupHeadersQueued || _dispatcher is null) return;
        _groupHeadersQueued = _dispatcher.DispatcherQueue.TryEnqueue(
            Microsoft.UI.Dispatching.DispatcherQueuePriority.Low, () =>
            {
                _groupHeadersQueued = false;
                PlaceGroupHeaders();
            });
    }

    private static void PlaceGroupHeaders()
    {
        Microsoft.UI.Xaml.Controls.Canvas? canvas = _groupHeaderCanvas;
        if (canvas is null) return;
        int used = 0;
        if (GroupsDrawn && _groupLayout is GroupGridLayout layout && _galleryScroll is not null &&
            _galleryStack is not null && _galleryRepeater is not null && layout.Planned)
        {
            double top;
            try { top = _galleryRepeater.TransformToVisual(_galleryStack).TransformPoint(default).Y; }
            catch (Exception ex) when (ex is ArgumentException or COMException) { top = 0; }
            double view = Math.Max(_galleryScroll.ViewportHeight, 1);
            double from = _galleryScroll.VerticalOffset - top - view;
            double to = _galleryScroll.VerticalOffset - top + view * 2;
            double width = Math.Max(0, _galleryRepeater.ActualWidth);
            int groups = Math.Min(layout.GroupCount, _groupKeys.Length);
            for (int g = layout.GroupAt(from); g < groups; ++g)
            {
                double y = layout.HeaderTop(g);
                if (y > to) break;
                if (y + GroupGridLayout.HeaderText < from) continue;
                TextBlock label;
                if (used < _groupHeaderPool.Count)
                {
                    label = _groupHeaderPool[used];
                }
                else
                {
                    label = SectionLabel("");
                    AutomationProperties.SetHeadingLevel(label, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level2);
                    _groupHeaderPool.Add(label);
                    canvas.Children.Add(label);
                }
                ++used;
                string text = GroupHeaderText(_groupKeys[g], _galleryGroup, _groupCounts[g]);
                if (label.Text != text) label.Text = text;
                label.MaxWidth = width;
                label.Visibility = Visibility.Visible;
                Microsoft.UI.Xaml.Controls.Canvas.SetLeft(label, 0);
                Microsoft.UI.Xaml.Controls.Canvas.SetTop(label, y);
            }
        }
        for (int i = used; i < _groupHeaderPool.Count; ++i) _groupHeaderPool[i].Visibility = Visibility.Collapsed;
    }

    /// <summary>BuildGallery: the photos' repeater with the header layer over it.</summary>
    private static Grid BuildGroupedPhotos(ItemsRepeater repeater)
    {
        _groupHeaderPool.Clear();
        _groupHeaderCanvas = new Microsoft.UI.Xaml.Controls.Canvas { IsHitTestVisible = false };
        _galleryUniform = repeater.Layout as UniformGridLayout;
        _groupLayout = null;
        var host = new Grid();
        host.Children.Add(repeater);
        host.Children.Add(_groupHeaderCanvas);
        return host;
    }

    /// <summary>ShowGallery's hide: the layer goes with the tree.</summary>
    private static void ReleaseGroupedPhotos()
    {
        _groupHeaderPool.Clear();
        _groupHeaderCanvas = null;
        _groupLayout = null;
        _galleryUniform = null;
        _groupStrip = null;
        _groupButton = null;
        _memoriesRow = null;
        _memoriesCards = null;
        UnbindMemoryCards();
    }

    // ---- the Group control -------------------------------------------------------------

    private static FrameworkElement? _groupStrip;
    private static Button? _groupButton;

    /// <summary>The thin strip over the grid: "Group: Months", a menu of the four.</summary>
    private static FrameworkElement BuildGroupStrip()
    {
        TextBlock label = ButtonLabel("", TypeSize(TypeCaption));
        label.Foreground = Brush(Body);
        _groupButton = ChromeButton(label, CompactButtonPadding, click: null, fontSize: TypeSize(TypeCaption),
                                    name: "Group");
        _groupButton.Foreground = Brush(Body);
        var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
        // Rebuilt on open, so the check follows the choice.
        menu.Opening += (_, _) => Guarded(() =>
        {
            menu.Items.Clear();
            for (int g = 0; g < GroupNames.Length; ++g)
            {
                int pick = g;
                menu.Items.Add(CheckItem(GroupNames[g], g == _galleryGroup, () => SetGalleryGroup(pick)));
            }
        });
        menu.Items.Add(CheckItem(GroupNames[0], true, () => SetGalleryGroup(0)));
        _groupButton.Flyout = menu;
        ToolTipService.SetToolTip(_groupButton, "Group photos by date taken");
        var strip = new Grid
        {
            Margin = Pad(0, 0, 0, 4),
            Visibility = Visibility.Collapsed,
        };
        _groupButton.HorizontalAlignment = HorizontalAlignment.Right;
        strip.Children.Add(_groupButton);
        _groupStrip = strip;
        UpdateGroupControl();
        return strip;
    }

    private static void UpdateGroupControl()
    {
        if (_groupStrip is not null)
            _groupStrip.Visibility = GroupsOffered ? Visibility.Visible : Visibility.Collapsed;
        if (_groupButton?.Content is TextBlock label)
        {
            label.Text = $"Group: {GroupNames[Math.Clamp(_galleryGroup, 0, 3)]}  ▾";
            AutomationProperties.SetName(_groupButton, $"Group by date: {GroupNames[Math.Clamp(_galleryGroup, 0, 3)]}");
        }
    }

    // ---- Memories --------------------------------------------------------------------

    private static StackPanel? _memoriesRow;
    private static StackPanel? _memoriesCards;
    private static ScrollViewer? _memoriesScroll;
    private static readonly List<Action> _memoryUnbind = new();
    private const double MemoryCardSize = 150;

    /// <summary>BuildGallery: "Memories", then the cards in a row that scrolls sideways.</summary>
    private static FrameworkElement BuildMemoriesRow()
    {
        TextBlock header = SectionLabel("Memories");
        header.Visibility = Visibility.Visible;
        header.Margin = Pad(0, 0, 0, 8);
        AutomationProperties.SetHeadingLevel(header, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level2);
        _memoriesCards = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12 };
        _memoriesScroll = new ScrollViewer
        {
            Content = _memoriesCards,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Auto,
            VerticalScrollBarVisibility = ScrollBarVisibility.Disabled,
            HorizontalScrollMode = ScrollMode.Enabled,
            VerticalScrollMode = ScrollMode.Disabled,
            Padding = Pad(0, 0, 0, 8),
        };
        _memoriesScroll.ViewChanged += (_, _) => QueueThumbFlush();
        _memoriesRow = new StackPanel
        {
            Margin = Pad(0, 0, 0, 16),
            Visibility = Visibility.Collapsed,
            Children = { header, _memoriesScroll },
        };
        RebuildMemoriesRow();
        return _memoriesRow;
    }

    private static void UnbindMemoryCards()
    {
        foreach (Action unbind in _memoryUnbind) unbind();
        _memoryUnbind.Clear();
    }

    private static void RebuildMemoriesRow()
    {
        if (_memoriesRow is null || _memoriesCards is null) return;
        UnbindMemoryCards();
        _memoriesCards.Children.Clear();
        List<MemoryCard> cards = _listOpen && _datedList is DatedList dated ? dated.Memories : [];
        foreach (MemoryCard card in cards)
        {
            if ((uint)card.First >= (uint)Items.Count) continue;
            _memoriesCards.Children.Add(BuildMemoryCard(card));
        }
        _memoriesRow.Visibility = _memoriesCards.Children.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        QueueThumbFlush();
    }

    // A cover (the gallery's own thumbnail for that photo, asked for as a tile is), the
    // memory's name, and its dates with the count. A click opens the viewer on its first
    // photo, as a tile's click does.
    private static Border BuildMemoryCard(MemoryCard card)
    {
        FolderItemVm? vm = (uint)card.Cover < (uint)Items.Count ? Items[card.Cover] : null;
        var image = new Image { Width = MemoryCardSize, Height = MemoryCardSize, Stretch = Stretch.UniformToFill };
        Border placeholder = TilePlaceholder();
        // #833: the core picks a cover that is not blurred when the memory has one; a cover that
        // is blurred (all of it is) carries the gallery's "hidden" glyph, as its tile does.
        Grid box = ThumbBox(MemoryCardSize, 8, WithPlayBadge(image, false, 40, vm?.Sensitive == 1), placeholder,
                            out Border _);
        void SetCover() => ShowTileImage(image, vm?.ThumbPath, Math.Min(512, (int)(MemoryCardSize * 2)), placeholder);
        SetCover();
        var title = new TextBlock
        {
            Text = card.Title,
            FontFamily = UiFont,
            FontSize = 13,
            FontWeight = Microsoft.UI.Text.FontWeights.SemiBold,
            Foreground = Brush(Title),
            TextTrimming = TextTrimming.CharacterEllipsis,
            MaxWidth = MemoryCardSize,
            Margin = new Thickness(0, 6, 0, 0),
        };
        var detail = new TextBlock
        {
            Text = card.Detail,
            FontFamily = UiFont,
            FontSize = 11,
            Foreground = Brush(Body),
            TextTrimming = TextTrimming.CharacterEllipsis,
            MaxWidth = MemoryCardSize,
        };
        var col = new StackPanel { Children = { box, title, detail } };
        var border = new Border { Width = MemoryCardSize, Child = col, Background = Brush(Microsoft.UI.Colors.Transparent) };
        AutomationProperties.SetName(border, $"{card.Title}, {card.Detail}");
        int first = card.First;
        border.Tapped += (_, _) => Guarded(() => Send(Command.GalleryActivate, first));
        if (vm is not null)
        {
            void OnChanged(object? _, System.ComponentModel.PropertyChangedEventArgs e)
            {
                if (e.PropertyName is nameof(FolderItemVm.ThumbPath) or null) SetCover();
            }
            vm.PropertyChanged += OnChanged;
            FolderItemVm bound = vm;
            _memoryUnbind.Add(() =>
            {
                bound.PropertyChanged -= OnChanged;
                UntrackThumbTile(border);
            });
            // On screen first (IslandHost.ThumbOrder.cs), as the grid's tiles are.
            TrackThumbTile(border, vm, _memoriesScroll);
        }
        return border;
    }

    // ---- native's view of the grid (main.cpp gallery_move_rows) ------------------------

    /// <summary>
    /// Native: the grid the arrow keys walk while date groups are drawn. In/out:
    /// <see cref="ChromeGalleryGridArgs"/>. Fills each shown position's listing index and
    /// io::section_starts of the shown photos, and the columns the grid lays out. Returns 0
    /// when filled, 1 when no groups are drawn (native keeps its uniform-grid arithmetic).
    /// </summary>
    public static int GalleryGrid(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < Marshal.SizeOf<ChromeGalleryGridArgs>()) return unchecked((int)0x80070057);
            ChromeGalleryGridArgs args = Marshal.PtrToStructure<ChromeGalleryGridArgs>(arg);
            if (!_galleryVisible) return 1;
            IList<FolderItemVm> shown = GalleryItems;
            // The keys must walk the rows drawn: a stale set of starts is made again first.
            if (shown.Count != _groupShownCount || !ReferenceEquals(shown, _groupShownSource)) RefreshGalleryGroups();
            if (!GroupsDrawn || _groupLayout is null || shown.Count == 0) return 1;
            if (shown.Count > args.Capacity || _groupStarts.Length > args.Capacity ||
                args.Items == 0 || args.Starts == 0) return 1;
            var items = new int[shown.Count];
            for (int i = 0; i < items.Length; ++i) items[i] = shown[i].Index;
            Marshal.Copy(items, 0, (IntPtr)(long)args.Items, items.Length);
            Marshal.Copy(_groupStarts, 0, (IntPtr)(long)args.Starts, _groupStarts.Length);
            args.Count = items.Length;
            args.StartCount = _groupStarts.Length;
            args.Columns = _groupLayout.Planned ? _groupLayout.Columns : GalleryColumns;
            Marshal.StructureToPtr(args, arg, false);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    /// <summary>Where a shown position's tile sits, for scrolling to one not realised yet.</summary>
    private static bool GroupedTileTop(int at, out double y)
    {
        y = 0;
        if (!GroupsDrawn || _groupLayout is not GroupGridLayout layout || !layout.Planned) return false;
        y = layout.ItemTop(at);
        return true;
    }

    /// <summary>The first shown position at or below <paramref name="y"/> (repeater coordinates).</summary>
    private static bool GroupedFirstAt(double y, out int at)
    {
        at = 0;
        if (!GroupsDrawn || _groupLayout is not GroupGridLayout layout || !layout.Planned) return false;
        at = layout.FirstAtOrBelow(y);
        return true;
    }

    /// <summary>
    /// The gallery's grid with date groups: each group a band for its header, then its
    /// photos in rows of their own, <see cref="GalleryColumns"/>' columns and gutter. Only
    /// the rows in the realisation rect are asked for; the repeater recycles the rest.
    /// </summary>
    private sealed class GroupGridLayout : VirtualizingLayout
    {
        public const double Gap = 8;             // GalleryGridLayout's spacing
        public const double HeaderText = 18;     // a SectionLabel line
        private const double FirstBand = 26;     // the first header, then 8
        private const double Band = 40;          // 14 over a later header, the line, 8 under

        private int[] _starts = [];
        private double _tileW = 152, _tileH = 176;
        private int _count;
        private int _cols = 1;
        private int[] _groupStart = [];          // the starts that fit _count
        private double[] _top = [];              // each group's band top, then the end
        private int _first, _last = -1;

        public bool Planned { get; private set; }
        public int Columns => _cols;
        public int GroupCount => _groupStart.Length;

        public void SetTile(double tile)
        {
            if (_tileW == tile) return;
            _tileW = tile;
            _tileH = tile + 24;  // GalleryGridLayout's MinItemHeight
            InvalidateMeasure();
        }

        public void SetGroups(int[] starts)
        {
            if (ReferenceEquals(starts, _starts)) return;
            _starts = starts;
            InvalidateMeasure();
        }

        private double RowH => _tileH + Gap;
        private static double BandOf(int g) => g == 0 ? FirstBand : Band;

        public double HeaderTop(int g) => g < _top.Length ? _top[g] + (g == 0 ? 0 : Band - FirstBand) : 0;

        private void Plan(int count, double width)
        {
            _count = count;
            _cols = Math.Max(1, (int)((Math.Max(0, width) + Gap) / (_tileW + Gap)));
            var starts = new List<int>(_starts.Length);
            foreach (int s in _starts)
            {
                if (s >= count) break;
                if (starts.Count == 0 ? s != 0 : s <= starts[^1]) continue;
                starts.Add(s);
            }
            if (starts.Count == 0 && count > 0) starts.Add(0);
            _groupStart = starts.ToArray();
            _top = new double[_groupStart.Length + 1];
            double y = 0;
            for (int g = 0; g < _groupStart.Length; ++g)
            {
                _top[g] = y;
                int n = End(g) - _groupStart[g];
                int rows = (n + _cols - 1) / _cols;
                y += BandOf(g) + rows * RowH;
            }
            _top[^1] = y;
            Planned = true;
        }

        private int End(int g) => g + 1 < _groupStart.Length ? _groupStart[g + 1] : _count;

        // The group whose band or rows reach `y`.
        public int GroupAt(double y)
        {
            if (_groupStart.Length == 0) return 0;
            int lo = 0, hi = _groupStart.Length - 1;
            while (lo < hi)
            {
                int mid = (lo + hi + 1) / 2;
                if (_top[mid] <= y) lo = mid;
                else hi = mid - 1;
            }
            return lo;
        }

        private int GroupOf(int index)
        {
            int lo = 0, hi = _groupStart.Length - 1;
            while (lo < hi)
            {
                int mid = (lo + hi + 1) / 2;
                if (_groupStart[mid] <= index) lo = mid;
                else hi = mid - 1;
            }
            return lo;
        }

        private Rect RectOf(int index)
        {
            int g = GroupOf(index);
            int local = index - _groupStart[g];
            double x = local % _cols * (_tileW + Gap);
            double y = _top[g] + BandOf(g) + local / _cols * RowH;
            return new Rect(x, y, _tileW, _tileH);
        }

        public double ItemTop(int index) =>
            _groupStart.Length == 0 || index < 0 ? 0 : RectOf(Math.Min(index, _count - 1)).Y;

        public int FirstAtOrBelow(double y)
        {
            if (_groupStart.Length == 0 || _count == 0) return 0;
            int g = GroupAt(y);
            double rowsTop = _top[g] + BandOf(g);
            int row = y <= rowsTop ? 0 : (int)Math.Ceiling((y - rowsTop) / RowH);
            int at = _groupStart[g] + row * _cols;
            if (at >= End(g)) at = g + 1 < _groupStart.Length ? _groupStart[g + 1] : _count - 1;
            return Math.Clamp(at, 0, _count - 1);
        }

        // The first and last index whose rows meet [top, bottom].
        private (int First, int Last) Range(double top, double bottom)
        {
            if (_count == 0 || _groupStart.Length == 0 || bottom < top) return (0, -1);
            int g = GroupAt(top);
            double rowsTop = _top[g] + BandOf(g);
            int row = Math.Max(0, (int)Math.Floor((top - rowsTop) / RowH));
            int first = Math.Min(_groupStart[g] + row * _cols, End(g) - 1);
            int h = GroupAt(bottom);
            double hRows = _top[h] + BandOf(h);
            int lastRow = (int)Math.Floor((bottom - hRows) / RowH);
            int last = lastRow < 0
                ? _groupStart[h] - 1
                : Math.Min(End(h) - 1, _groupStart[h] + (lastRow + 1) * _cols - 1);
            return (Math.Max(0, first), Math.Min(_count - 1, last));
        }

        protected override Size MeasureOverride(VirtualizingLayoutContext context, Size availableSize)
        {
            int count = context.ItemCount;
            double width = double.IsInfinity(availableSize.Width) ? _cols * (_tileW + Gap) - Gap : availableSize.Width;
            int colsBefore = _cols;
            double endBefore = _top.Length > 0 ? _top[^1] : -1;
            Plan(count, width);
            Rect r = context.RealizationRect;
            (_first, _last) = Range(r.Y, r.Y + r.Height);
            for (int i = _first; i <= _last; ++i)
            {
                UIElement el = context.GetOrCreateElementAt(i);
                el.Measure(new Size(_tileW, _tileH));
            }
            if (colsBefore != _cols || endBefore != _top[^1]) QueueGroupHeaders();
            return new Size(Math.Max(0, width), Math.Max(0, _top[^1] - (count > 0 ? Gap : 0)));
        }

        protected override Size ArrangeOverride(VirtualizingLayoutContext context, Size finalSize)
        {
            for (int i = _first; i <= _last && i < context.ItemCount; ++i)
            {
                UIElement el = context.GetOrCreateElementAt(i);
                el.Arrange(RectOf(i));
            }
            return finalSize;
        }
    }
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeGalleryGridArgs
{
    public int Capacity;    // in: int32 slots at Items and at Starts
    public int Count;       // out: shown photos
    public int StartCount;  // out: groups
    public int Columns;     // out: tiles per row
    public ulong Items;     // int32*: the listing index at each shown position
    public ulong Starts;    // int32*: io::section_starts of the shown photos
}

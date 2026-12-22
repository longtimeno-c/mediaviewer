// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using MediaViewer.Interop;
using Microsoft.UI;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Graphics;

namespace MediaViewer.Chrome;

public static partial class IslandHost
{
    private static DesktopWindowXamlSource? _filmstrip;
    private static MediaViewerSession? _folderSession;
    private static RegisteredWaitHandle? _completionWait;
    private static readonly ObservableCollection<FolderItemVm> Items = new();
    private static ItemsRepeater? _repeater;
    private static ScrollViewer? _filmstripScroll;
    private static FrameworkElement? _filmstripRoot;
    private static int _selectedIndex = -1;
    // The Mac's strip (FilmstripView.swift, issue #201): 88 high, 78 square
    // cells 4 apart, the thumbnail fitted, no name under it.
    private const int FilmstripDip = 88;
    private const double FilmstripCell = 78;
    private const double FilmstripSpacing = 4;
    // The 78x78 cell fits the thumb, so its long side is what must reach
    // 2x DPI: 160 px covers 156.
    private const int FilmstripDecodeWidth = 160;
    private const double ItemStride = FilmstripCell + FilmstripSpacing;

    public static int AttachFilmstrip(IntPtr arg, int sizeBytes)
    {
        try
        {
            int hr = BeginAttach(arg, sizeBytes, out ChromeFilmstripArgs args, out IntPtr parent);
            if (hr != 0) return hr;

            if (args.Session != 0)
            {
                StopVideoControls();
                _folderSession?.Dispose();
                _folderSession = MediaViewerSession.Borrow(checked((IntPtr)args.Session));
                StartDrain();
                StartVideoControls(parent);
            }

            // Park with no content, same as the gallery. Building the repeater
            // here and then immediately hiding it left an ItemsRepeater bound
            // to `Items`; the first folder-open show bound a second one and
            // AccessViolation'd in set_ItemsSource.
            Move(NewIsland(ref _filmstrip, parent, takeFocus: true), 1, 1, args.ClientHeight);
            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine("chrome AttachFilmstrip: {0}", ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int ResizeFilmstrip(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < ResizeArgsSize) return unchecked((int)0x80070057);
            ChromeResizeArgs args = Marshal.PtrToStructure<ChromeResizeArgs>(arg);
            Move(_filmstrip, args.Width, args.Height, args.Y);
            NoteFilmstripTop(args.Height > 1, args.Y);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int DetachFilmstrip(IntPtr arg, int sizeBytes)
    {
        _ = arg;
        _ = sizeBytes;
        try
        {
            UnhookFocus();
            _completionWait?.Unregister(null);
            _completionWait = null;
            StopVideoControls();
            _folderSession?.Dispose();
            _folderSession = null;
            UnbindSharedItems();
            DisposeSource(ref _filmstrip);
            _filmstripRoot = null;
            Items.Clear();
            _selectedIndex = -1;
            UpdateBarShareButton();
            SetBusy(false);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    private static void StartDrain()
    {
        _completionWait?.Unregister(null);
        _completionWait = null;
        if (_folderSession is null) return;
        StartAddons();  // Milestone G: needs the session (IslandHost.Addons.cs)
        MaybeStartScreenSelfTest();  // MV_SCREEN_SELFTEST only (IslandHost.ScreenSelfTest.cs)
        ArmCompletionWait();
    }

    // The core's completion event is manual-reset: it stays signalled until a
    // drain empties the queue. A repeating wait on it re-fired back to back on
    // a pool thread, queueing a DrainFolder each time, for as long as the UI
    // thread was busy. One shot per drain instead: the drain re-arms it, and a
    // completion that lands after the drain leaves the event set, so the new
    // wait fires at once and nothing is lost.
    private static void ArmCompletionWait()
    {
        _completionWait?.Unregister(null);
        _completionWait = null;
        if (_folderSession is null) return;
        _completionWait = ThreadPool.RegisterWaitForSingleObject(
            _folderSession.CompletionSignal,
            (_, _) =>
            {
                _dispatcher?.DispatcherQueue.TryEnqueue(DrainFolder);
            },
            null,
            -1,
            true);
    }

    private static void DrainFolder()
    {
        try
        {
            DrainFolderOnce();
        }
        finally
        {
            ArmCompletionWait();
        }
    }

    private static void DrainFolderOnce()
    {
        if (_folderSession is null) return;

        // Coalesce. Holding an arrow key produces a selection change per key
        // repeat; walking every view model and forcing a layout pass for each
        // one turns the UI thread into the bottleneck the decode pool no longer
        // is. Only the last selection in a batch is worth applying.
        int select = -1;
        bool? busy = null;
        bool video = false;
        bool itemChanged = false;
        bool imageOpened = false;
        foreach (var c in _folderSession.Drain())
        {
            if (AddonCompletion.TryFrom(c, out AddonCompletion addon))
            {
                OnAddonCompletion(addon);  // Milestone G (IslandHost.Addons.cs)
            }
            else if (c.Kind is MvCompletionKind.ClipIndex or MvCompletionKind.ClipJob)
            {
                OnClipCompletion(c);  // PR 13 / 14 (IslandHost.Clip.cs)
            }
            else if (c.Kind is MvCompletionKind.FolderReady or MvCompletionKind.FolderChanged)
            {
                ReloadItems();
                select = -1;
                busy = null;
                itemChanged = true;
            }
            else if (c.Kind == MvCompletionKind.ThumbReady && c.Status == MvStatus.Ok)
            {
                int index = (int)c.Payload;
                UpdateThumb(index);
            }
            else if (c.Kind == MvCompletionKind.PageThumbReady && c.Status == MvStatus.Ok)
            {
                OnPageThumbReady(c.Generation, (int)c.Payload);  // issue #429 (IslandHost.PageSidebar.cs)
            }
            else if (c.Kind == MvCompletionKind.FolderSummary)
            {
                ApplyFolderSummary((int)c.Payload);
            }
            else if (c.Kind == MvCompletionKind.FolderSelected && c.Status == MvStatus.Ok)
            {
                select = (int)c.Payload;
                busy = true;
                itemChanged = true;
            }
            else if (c.Kind is MvCompletionKind.ImageOpened or MvCompletionKind.VideoOpened)
            {
                // Published (or failed) for the current selection — either way
                // there is nothing left to wait for.
                busy = false;
                video = true;
                if (c.Kind == MvCompletionKind.ImageOpened && c.Status == MvStatus.Ok) imageOpened = true;
            }
            else if (c.Kind is MvCompletionKind.VideoState or MvCompletionKind.VideoEnded)
            {
                // The core changed state on its own (end of clip, device loss)
                // or acknowledged a change we asked for. Either way the Play /
                // Pause label and the transport strip react now instead of on
                // the next 150 ms tick. The timer stays: it is the position
                // pump for the scrubber and the clock, and no completion can
                // replace something that moves continuously. These and the
                // opens are what start it; it stops itself on a still (#216).
                video = true;
            }
        }
        if (select >= 0) SetSelected(select);
        if (busy is bool want) SetBusy(want);
        if (video) UpdateVideoControls();
        if (itemChanged) NotifySearchItem();  // Milestone H (IslandHost.LocalSearch.cs)
        // Issue #429: native learns the page count of what opened (it does not
        // drain while we are attached). Queued, not sent from inside the drain,
        // for FolderReady's reason (ReloadItems): native may show the sidebar.
        if (imageOpened && _dispatcher is not null)
            _dispatcher.DispatcherQueue.TryEnqueue(() => Send(Command.ImageOpened));
    }

    private static void ReloadItems()
    {
        if (_folderSession is null) return;
        _galleryRange.Clear();  // #413: indices of the old listing
        ResetThumbOrder();      // and the tiles reported on screen (IslandHost.ThumbOrder.cs)
        Items.Clear();
        _selectedIndex = -1;
        // Milestone H: a result list (mv_folder_open_list) rather than a
        // directory. Its clips carry the moment they open on, shown as m:ss.
        bool list = IsResultList();
        // Issue #226: the whole listing in one core call (one lock, reused
        // buffers), not eight calls and four allocations per stop.
        int count = _folderSession.ReadFolderEntries(out ReadOnlySpan<MvFolderEntry> entries,
                                                     out ReadOnlySpan<byte> strings);
        for (int i = 0; i < count; ++i)
        {
            ref readonly MvFolderEntry e = ref entries[i];
            MvFolderItem rec = e.Item;
            long moment = list ? e.MomentMs : -1;
            Items.Add(new FolderItemVm
            {
                Index = i,
                Name = MediaViewerSession.EntryString(strings, e.NameOffset),
                Path = MediaViewerSession.EntryString(strings, e.PathOffset),
                PairPath = rec.PairKind == MvPairKind.None ? "" : MediaViewerSession.EntryString(strings, e.PairOffset),
                Badge = moment >= 0 ? MomentLabel(moment) : BadgeFor(rec),
                IsClip = (rec.Flags & MvFolderItem.FlagClip) != 0,
                Sensitive = (rec.Flags & MvFolderItem.FlagSensitive) != 0 ? 1
                          : (rec.Flags & MvFolderItem.FlagRevealed) != 0 ? 2 : 0,
                ThumbPath = MediaViewerSession.EntryString(strings, e.ThumbOffset),
                Selected = (rec.Flags & MvFolderItem.FlagSelected) != 0,
            });
        }
        int selected = -1;
        for (int i = 0; i < Items.Count; ++i)
        {
            if (Items[i].Selected) { selected = i; break; }
        }
        _selectedIndex = selected;
        UpdateBarShareButton();
        if (selected >= 0) ScrollTo(selected);
        ReloadFolders();
        UpdateGalleryCount();
        // Native does not drain completions while an island is attached, so
        // this is how it learns a listing landed. Do not Send synchronously:
        // FolderReady -> apply_view_state -> ShowFilmstrip -> BuildFilmstrip
        // re-entered from DrainFolder and AccessViolation'd in set_ItemsSource.
        // Issue #443: a result list's view (the panel's Enter or Ctrl+Enter) is
        // applied after native has heard FolderReady, not before. Native learns
        // there that a list landed, and a list opened over the empty window
        // (a later window's first search) is what moves it off "nothing open";
        // a ToggleGallery sent ahead of that was refused, so the grid and the
        // strip never showed the results.
        int listed = Items.Count;
        _listOpen = list;
        if (_dispatcher is not null)
        {
            _dispatcher.DispatcherQueue.TryEnqueue(() =>
            {
                Send(Command.FolderReady, listed);
                if (list) ApplyPendingListView();
            });
        }
        else
        {
            Send(Command.FolderReady, listed);
            if (list) ApplyPendingListView();
        }

        // Milestone H: Local search learns the folder (its index offer and
        // "This folder" scope), and a list asked for from the panel shows in
        // the view it asked for (above, once FolderReady is sent).
        bool newFolder = false;
        if (!list)
        {
            _pendingListGallery = null;
            string dir = _folderSession.FolderDirectory;
            if (dir.Length > 0 && !string.Equals(dir, _openedFolder, StringComparison.OrdinalIgnoreCase))
            {
                _openedFolder = dir;
                newFolder = true;
                NotifySearchFolder(dir);
            }
        }
        // #814: All photos' days and Memories, or the folder's days, then the groups.
        OnGroupsListing(list);
        // File search: a new folder closes it, a new listing re-filters.
        OnGalleryListing(list, newFolder);
    }

    // False on a core older than ABI 0.14, which has no result lists.
    private static bool IsResultList()
    {
        if (_folderSession is null) return false;
        try { return _folderSession.ListTitle.Length > 0; }
        catch (EntryPointNotFoundException) { return false; }
    }

    private static string MomentLabel(long ms)
    {
        long s = ms / 1000;
        return s >= 3600 ? $"{s / 3600}:{s / 60 % 60:00}:{s % 60:00}" : $"{s / 60}:{s % 60:00}";
    }

    // PR 7 (docs/design/04): "LIVE" on a Live Photo stop, "RAW" on a RAW+JPEG stop and
    // on a RAW with no JPEG beside it. Decided at scan time; nothing is read.
    private static string BadgeFor(MvFolderItem rec) => rec.PairKind switch
    {
        MvPairKind.LivePhoto => "LIVE",
        MvPairKind.RawJpeg => "RAW",
        _ => (rec.Flags & MvFolderItem.FlagPrimaryRaw) != 0 ? "RAW" : "",
    };

    // The thumbnail with its badge laid over the top-left corner. Not hit-test
    // visible and not focusable, so taps, drags and keyboard focus are the
    // tile's exactly as before.
    private static UIElement WithBadge(Image image, string badge)
    {
        if (string.IsNullOrEmpty(badge)) return image;
        var grid = new Grid();
        grid.Children.Add(image);
        grid.Children.Add(new Border
        {
            Background = new SolidColorBrush(ColorHelper.FromArgb(0xC0, 0, 0, 0)),
            CornerRadius = Corner(2),
            Padding = Pad(3, 0, 3, 1),
            Margin = Pad(3),
            HorizontalAlignment = HorizontalAlignment.Left,
            VerticalAlignment = VerticalAlignment.Top,
            IsHitTestVisible = false,
            Child = new TextBlock
            {
                Text = badge,
                FontFamily = UiFont,
                FontSize = 10,
                Foreground = new SolidColorBrush(Colors.White),
            },
        });
        return grid;
    }

    private static void SetSelected(int index)
    {
        // Touch two items, not two thousand: the old loop was O(folder) per key
        // repeat and every write raised PropertyChanged.
        // Issue #413: another selection ends the gallery's range (native drops
        // it too: its anchor is no longer the current item).
        if (index != _selectedIndex) ClearGalleryRange();
        if (_selectedIndex >= 0 && _selectedIndex < Items.Count) Items[_selectedIndex].Selected = false;
        if (index >= 0 && index < Items.Count) Items[index].Selected = true;
        _selectedIndex = index;
        UpdateBarShareButton();
        ScrollTo(index);
        GalleryScrollTo(index);
        AnnounceSelection(index);
    }

    private static void ScrollTo(int index)
    {
        if (index < 0 || index >= Items.Count) return;
        // No UpdateLayout() here. A synchronous layout pass of the strip on
        // every arrow-key repeat is the UI thread doing the pool's old job.
        UIElement? el = _repeater?.TryGetElement(index);
        if (el is not null)
        {
            el.StartBringIntoView(new BringIntoViewOptions
            {
                AnimationDesired = false,
                HorizontalAlignmentRatio = 0.5,
            });
            return;
        }
        if (_filmstripScroll is null) return;
        double x = 8 + index * ItemStride - _filmstripScroll.ViewportWidth * 0.5 + FilmstripCell * 0.5;
        _filmstripScroll.ChangeView(Math.Max(0, x), null, null, disableAnimation: true);
    }

    private static void UpdateThumb(int index)
    {
        if (_folderSession is null || index < 0 || index >= Items.Count) return;
        Items[index].ThumbPath = _folderSession.FolderItemThumbPath((uint)index);
    }

    private static UIElement BuildFilmstrip()
    {
        ReleaseRepeater(ref _repeater);
        // Bind Items after the tree is parented (RealiseFilmstrip). Setting
        // ItemsSource here, before the repeater has a XamlRoot, is a native
        // AV in IItemsRepeaterMethods.set_ItemsSource on a populated listing.
        _repeater = new ItemsRepeater
        {
            Layout = new StackLayout { Orientation = Orientation.Horizontal, Spacing = FilmstripSpacing },  // the strip keeps its sizes (docs/ADDONS.md)
            Margin = new Thickness(8, 0, 8, 0),
            VerticalAlignment = VerticalAlignment.Center,
            ItemTemplate = new FilmstripFactory(),
        };
        _filmstripScroll = new ScrollViewer
        {
            Content = _repeater,
            // The Mac's showsIndicators: false. The wheel, touch and the
            // arrows still scroll it.
            HorizontalScrollBarVisibility = ScrollBarVisibility.Hidden,
            VerticalScrollBarVisibility = ScrollBarVisibility.Disabled,
            HorizontalScrollMode = ScrollMode.Enabled,
            VerticalScrollMode = ScrollMode.Disabled,
            // Tab lands here (issue #217): ← → walk, typing is typeahead. A
            // click still leaves the keys with the canvas, as before.
            IsTabStop = true,
            AllowFocusOnInteraction = false,
        };
        AutomationProperties_SetName(_filmstripScroll, "Filmstrip");
        var scroll = _filmstripScroll;
        scroll.CharacterReceived += OnTypeahead;  // docs/design/16 typeahead
        scroll.ViewChanged += (_, _) => QueueThumbFlush();
        scroll.SizeChanged += (_, _) => QueueThumbFlush();
        scroll.KeyDown += (_, e) =>
        {
            if (e.Key == Windows.System.VirtualKey.Left) { Send(Command.Prev); e.Handled = true; }
            if (e.Key == Windows.System.VirtualKey.Right) { Send(Command.Next); e.Handled = true; }
        };
        var root = new Grid
        {
            RequestedTheme = IslandTheme,
            Background = Brush(Canvas),
            Height = FilmstripDip,
            Children = { scroll },
        };
        _filmstripRoot = root;
        WireFileDrop(root);
        ThemeField.Lay(root);
        return root;
    }

    private sealed class FilmstripFactory : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args)
        {
            var vm = (FolderItemVm)args.Data;
            // The Mac's FilmstripCell: the thumbnail fitted in a 78 square
            // (a cropped strip hid what a frame held), the placeholder until it
            // arrives, the accent outline over it. No name: the strip is the
            // Mac's 88 high; the name is the accessible one.
            var image = new Image { Stretch = Stretch.Uniform };
            Border placeholder = TilePlaceholder();
            Grid box = ThumbBox(FilmstripCell, 4, WithPlayBadge(WithBadge(image, vm.Badge), vm.IsClip, 28, vm.Sensitive == 1),
                                placeholder, out Border outline);
            SetOutline(outline, vm.Selected);
            var border = new Border { Child = box };  // the cell fills the native strip (FilmstripDip): geometry, not density
            AutomationProperties_SetName(border, vm.Name);

            // Enough for a 2x-DPI fit, not the full JPEG-512 disk thumb.
            void SetThumb() => ShowTileImage(image, vm.ThumbPath, FilmstripDecodeWidth, placeholder);
            SetThumb();

            void OnChanged(object? _, System.ComponentModel.PropertyChangedEventArgs e)
            {
                if (e.PropertyName is nameof(FolderItemVm.ThumbPath) or null) SetThumb();
                if (e.PropertyName is nameof(FolderItemVm.Selected) or null) SetOutline(outline, vm.Selected);
            }
            BindTile(border, vm, OnChanged);
            TrackThumbTile(border, vm, _filmstripScroll);  // on screen first (IslandHost.ThumbOrder.cs)

            border.Tapped += (_, _) => Send(Command.SelectItem, vm.Index);
            // docs/design/25, issue #402: the add-ons' context-menu entries, as on the
            // gallery's tile for the same file. Read when asked, so no remake when
            // they change; nothing is shown while none exists.
            AttachSlotContextMenu(border, vm);
            WireFileDrag(border, vm);
            return border;
        }

        public void RecycleElement(ElementFactoryRecycleArgs args) => UnbindTile(args.Element);
    }
}

internal sealed class FolderItemVm : INotifyPropertyChanged
{
    private string _thumbPath = "";
    private bool _selected;
    public int Index { get; set; }
    public string Name { get; set; } = "";
    public string Path { get; set; } = "";
    // PR 7: the other half of a paired stop (RAW or Live Photo MOV), else "".
    public string PairPath { get; set; } = "";
    // PR 7: "RAW", "LIVE" or "".
    public string Badge { get; set; } = "";
    // File search's key for Name (case and diacritics folded),
    // filled for a whole listing off the UI thread the first time it is needed.
    public string? Folded { get; set; }
    // #291: the tag a file search matched on when the name did not ("Canon EOS
    // R5"), shown under the gallery tile; "" otherwise.
    private string _why = "";
    public string Why
    {
        get => _why;
        set
        {
            if (_why == value) return;
            _why = value;
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Why)));
        }
    }
    // A video: gallery and filmstrip tiles carry a play badge so clips read apart
    // from stills at a glance. False on a core older than ABI 0.15.
    public bool IsClip { get; set; }
    /// <summary>#833: 0 not sensitive, 1 blurred now, 2 shown this run.</summary>
    public int Sensitive { get; set; }
    public bool Selected
    {
        get => _selected;
        set
        {
            if (_selected == value) return;
            _selected = value;
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Selected)));
        }
    }
    public string ThumbPath
    {
        get => _thumbPath;
        set
        {
            if (_thumbPath == value) return;
            _thumbPath = value;
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(ThumbPath)));
        }
    }
    // Issue #413: inside the gallery's shift-click range.
    private bool _inRange;
    public bool InRange
    {
        get => _inRange;
        set
        {
            if (_inRange == value) return;
            _inRange = value;
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(InRange)));
        }
    }
    private bool _galleryCurrent;
    public bool GalleryCurrent
    {
        get => _galleryCurrent;
        set
        {
            if (_galleryCurrent == value) return;
            _galleryCurrent = value;
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(GalleryCurrent)));
        }
    }
    public event PropertyChangedEventHandler? PropertyChanged;
}

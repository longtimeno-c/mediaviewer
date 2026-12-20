// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Runtime.InteropServices;
using MediaViewer.Interop;
using Microsoft.UI;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Foundation;
using Windows.Graphics;

using MediaViewer.Shared;
namespace MediaViewer.Chrome;

/// <summary>
/// The gallery: a full-width thumbnail grid island below the command bar.
/// </summary>
/// <remarks>
/// Same contract as the filmstrip — chrome over the native swapchain, never a
/// XAML canvas (CLAUDE.md rule 2). It shares the filmstrip's
/// <see cref="Items"/> collection and its completion drain, so opening the
/// gallery costs a layout pass, not a second listing or a second thumb sweep.
///
/// Hiding is a move below the client area plus a collapsed root, driven by
/// native geometry (<c>chrome_show_args</c>). A bridge parked at 0,0 would sit
/// under the command bar and eat its clicks.
/// </remarks>
public static partial class IslandHost
{
    private static DesktopWindowXamlSource? _gallery;
    private static ItemsRepeater? _galleryRepeater;
    private static ItemsRepeater? _folderRepeater;
    private static ScrollViewer? _galleryScroll;
    private static FrameworkElement? _galleryRoot;
    private static TextBlock? _galleryCount;
    private static StackPanel? _galleryStack;
    private static TextBlock? _photosHeader;
    private static Grid? _photosRow;
    private static TextBlock? _galleryEmpty;
    private static TextBlock? _folderFindLabel;
    private static ItemsRepeater? _folderChipRepeater;
    private static ScrollViewer? _folderStrip;
    private static FrameworkElement? _barPathRow;
    private static ScrollViewer? _barPathScroller;
    private static Button? _barUpButton;
    private static Button? _barBackButton;
    private static Button? _barForwardButton;
    private static Button? _barRootButton;
    private static TextBlock? _barPathCurrent;
    private static double _barNameNatural;
    private static double _barTrailNatural;
    // Up, root, search, slot icons, rule, spacing and the row margin.
    // Measured when those items change, never from the bar's size pass:
    // measuring a live child there dirties layout and the pass never settles.
    private static double _barPathFixed;
    private static StackPanel? _barCrumbTrail;
    // The command bar grid and its menu cluster. FitBarPath reads their
    // widths so a new bar item cannot cover Open / View / Settings.
    private static Grid? _commandBar;
    private static FrameworkElement? _commandBarMenus;
    // The trail's search icon (owner, 2026-09-28; it replaced the gallery
    // search bar): Ctrl+F's panel with Local search, file search without it.
    private static Button? _barSearchButton;
    private static bool _galleryVisible;
    private static readonly ObservableCollection<FolderCardVm> Folders = new();
    private static int _folderCursor = -1;
    private static bool _canGoUp;
    private static bool _canGoBack;
    private static bool _canGoForward;
    private static string? _folderQuery;
    private static readonly List<(string Name, string Path)> Crumbs = new();

    // Keep the chosen size when the gallery closes/reopens during this session.
    private static double GalleryTile = 152;
    // Mac: (width - 2*12 + 8) / (cell + 8). Same cell and gutter here so
    // Up/Down land in the same column on both hosts.
    // The photo grid keeps its sizes under a theme's density (docs/ADDONS.md
    // "A theme's shape"): the gutter, padding and tile literals here are geometry.
    private static double GalleryStride => GalleryTile + 8;
    private static double GalleryRowStride => GalleryTile + 28;
    private static int GalleryDecodeWidth => Math.Min(512, (int)Math.Ceiling(GalleryTile * 2));

    public static int ScaleGallery(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 8) return unchecked((int)0x80070057);
            // #814: the uniform layout, or the date groups' (IslandHost.GalleryGroups.cs).
            if (!_galleryVisible || _galleryRepeater is null ||
                (_galleryRepeater.Layout is not UniformGridLayout && !GroupsDrawn)) return 1;
            ChromeGalleryNavigationArgs args = Marshal.PtrToStructure<ChromeGalleryNavigationArgs>(arg);
            double next = Math.Clamp(GalleryTile + Math.Sign(args.Direction) * 24, 80, 344);
            if (next == GalleryTile) return 0;
            GalleryTile = next;
            foreach (UniformGridLayout layout in new[] { _galleryRepeater.Layout as UniformGridLayout, _galleryUniform }
                         .OfType<UniformGridLayout>().Distinct())
            {
                layout.MinItemWidth = GalleryTile;
                layout.MinItemHeight = GalleryTile + 24;
            }
            _groupLayout?.SetTile(GalleryTile);
            if (GalleryFolders.Count > 0 && GalleryItems.Count == 0 &&
                _folderRepeater?.Layout is UniformGridLayout folderLayout)
            {
                folderLayout.MinItemWidth = GalleryTile;
                folderLayout.MinItemHeight = GalleryTile + 24;
                ResizeRealisedTiles(_folderRepeater);
            }
            ResizeRealisedTiles(_galleryRepeater);
            _galleryRoot?.UpdateLayout();
            ReportGalleryColumns();
            if (_folderCursor >= 0) FolderScrollTo(_folderCursor);
            else GalleryScrollTo(args.Index);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    private static int GalleryColumns => Math.Max(1,
        (int)((Math.Max(0, (_galleryScroll?.ViewportWidth ?? _galleryRepeater?.ActualWidth ?? 0) - 24) + 8)
              / GalleryStride));

    private static void ReportGalleryColumns()
    {
        if (!_galleryVisible) return;
        Send(Command.GalleryColumns, GalleryColumns);
    }

    private static void ResizeRealisedTiles(ItemsRepeater? repeater)
    {
        if (repeater is null) return;
        int children = VisualTreeHelper.GetChildrenCount(repeater);
        for (int i = 0; i < children; ++i)
        {
            if (VisualTreeHelper.GetChild(repeater, i) is not Border border ||
                border.Child is not StackPanel col) continue;
            border.Width = GalleryTile;
            FrameworkElement? box = col.Children.Count > 0 ? col.Children[0] as FrameworkElement : null;
            if (box is not null) box.Width = box.Height = GalleryTile;
            if (box is Image image && image.Source is BitmapImage bitmap)
                bitmap.DecodePixelWidth = GalleryDecodeWidth;
            // The names are cut again for the new width (SetMiddleTrimmed keeps
            // the full name as the accessible name), so a grown tile does not
            // keep a name cut for the smaller one.
            if (col.Children.Count > 1 && col.Children[1] is TextBlock name)
            {
                name.MaxWidth = GalleryTile;
                string full = AutomationProperties.GetName(name);
                if (full.Length > 0) SetMiddleTrimmed(name, full, GalleryTile);
            }
            if (col.Children.Count > 2 && col.Children[2] is TextBlock why) why.MaxWidth = GalleryTile;
            if (col.Children.Count > 1 && col.Children[1] is StackPanel caption)
            {
                caption.MaxWidth = GalleryTile;
                if (caption.Children.Count > 1 && caption.Children[1] is TextBlock folderName)
                {
                    folderName.MaxWidth = GalleryTile - 20;
                    string full = AutomationProperties.GetName(folderName);
                    if (full.Length > 0) SetMiddleTrimmed(folderName, full, GalleryTile - 20);
                }
            }
        }
    }

    public static int ApplyBrowse(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 32) return unchecked((int)0x80070057);
            ChromeBrowseArgs args = Marshal.PtrToStructure<ChromeBrowseArgs>(arg);
            _folderCursor = args.FolderCursor;
            // Bit 0 Up, bit 1 Back, bit 2 Forward (main.cpp push_browse_state).
            (_canGoUp, _canGoBack, _canGoForward) = DropWords.Moves(args.CanGoUp);
            _folderQuery = args.QueryBytes < 0
                ? null
                : (args.QueryBytes == 0 || args.QueryUtf8 == 0
                    ? ""
                    : Marshal.PtrToStringUTF8((IntPtr)args.QueryUtf8, args.QueryBytes) ?? "");
            string previous = Crumbs.Count > 0 ? Crumbs[^1].Path : "";
            if (args.CrumbsUtf8 != 0 && args.CrumbsBytes >= 0)
            {
                Crumbs.Clear();
                if (args.CrumbsBytes > 0)
                {
                    string blob = Marshal.PtrToStringUTF8((IntPtr)args.CrumbsUtf8, args.CrumbsBytes) ?? "";
                    foreach (string line in blob.Split('\n', StringSplitOptions.RemoveEmptyEntries))
                    {
                        int tab = line.IndexOf('\t');
                        if (tab < 0) Crumbs.Add((line, line));
                        else Crumbs.Add((line[..tab], line[(tab + 1)..]));
                    }
                }
            }
            string current = Crumbs.Count > 0 ? Crumbs[^1].Path : "";
            // Mac clears tiles the moment you leave a folder, before the new
            // listing lands. The ABI has already dropped the old subdirs.
            if (!string.Equals(previous, current, StringComparison.OrdinalIgnoreCase))
            {
                ReloadFolders();
            }
            RebuildPathBars();
            SyncTreeToTrail();  // issue #201: the tree is rooted at the trail's root
            ApplyFolderCursor();
            UpdateGallerySections();
            if (_folderCursor >= 0) FolderScrollTo(_folderCursor);
            else GalleryScrollTo(_selectedIndex);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int NavigateGallery(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 8) return unchecked((int)0x80070057);
            // Up / Down walk the grid as shown: with file search's filter, its matches.
            IList<FolderItemVm> view = GalleryItems;
            if (!_galleryVisible || view.Count == 0) return 1;
            ChromeGalleryNavigationArgs args = Marshal.PtrToStructure<ChromeGalleryNavigationArgs>(arg);
            int at = GalleryPos(args.Index);
            if (at < 0 && _gsFiltering)
            {
                // The selection is filtered out: land on the first match.
                Send(Command.SelectItem, view[0].Index);
                GalleryScrollTo(view[0].Index);
                return 0;
            }
            if (at < 0 || at >= view.Count) return 1;
            int columns = GalleryColumns;
            // Stay in the current row at the top/bottom; clamp into a short last row.
            if ((args.Direction < 0 && at < columns) ||
                (args.Direction > 0 && at / columns == (view.Count - 1) / columns)) return 0;
            int next = view[Math.Clamp(at + Math.Sign(args.Direction) * columns, 0, view.Count - 1)].Index;
            Send(Command.SelectItem, next);
            GalleryScrollTo(next);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int AttachGallery(IntPtr arg, int sizeBytes)
    {
        try
        {
            int hr = BeginAttach(arg, sizeBytes, out ChromeFilmstripArgs args, out IntPtr parent);
            if (hr != 0) return hr;
            BorrowSessionIfNone(args);

            // No content until the first show: the island exists so native can
            // size it, and building the grid for a folder nobody has opened yet
            // would be a listing's worth of work for a hidden view.
            Move(NewIsland(ref _gallery, parent, takeFocus: true), 1, 1, args.ClientHeight);
            _galleryVisible = false;
            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine("chrome AttachGallery: {0}", ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int ResizeGallery(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < ResizeArgsSize) return unchecked((int)0x80070057);
            ChromeResizeArgs args = Marshal.PtrToStructure<ChromeResizeArgs>(arg);
            Move(_gallery, args.Width, args.Height, args.Y);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // The gallery is rebuilt on every show rather than collapsed and revealed.
    // An ItemsRepeater whose viewport has been squeezed to nothing drops its
    // realised elements and does not bring them back when the viewport grows
    // again — the second G showed a correct header over an empty grid. Building
    // the tree fresh is the path that is known to realise, and it costs one
    // ScrollViewer plus one screenful of tiles, not a listing or a thumb sweep.
    public static int ShowGallery(IntPtr arg, int sizeBytes) => ShowIsland(
        arg, sizeBytes, _gallery, BuildGallery,
        onShown: () =>
        {
            _galleryVisible = true;
            RenderEditBarButton();
            UpdateBarShareButton();
            UpdateGalleryCount();
            _dispatcher?.DispatcherQueue.TryEnqueue(RealiseGallery);
        },
        onHidden: () =>
        {
            _galleryVisible = false;
            ClearGalleryRange();  // #413: the range belongs to the grid
            RenderEditBarButton();
            UpdateBarShareButton();  // a folder tile is no longer under the cursor
            GallerySearchHidden();
            ReleaseGroupedPhotos();  // #814: the headers, the Group control, Memories
            ReleaseRepeater(ref _galleryRepeater);
            ReleaseRepeater(ref _folderRepeater);
            ReleaseRepeater(ref _folderChipRepeater);
            ReleaseFilesSection();
            _galleryRoot = null;
            _galleryScroll = null;
            _galleryCount = null;
            _galleryStack = null;
            _photosHeader = null;
            _photosRow = null;
            _galleryEmpty = null;
            _folderFindLabel = null;
            _folderStrip = null;
        });

    public static int ShowFilmstrip(IntPtr arg, int sizeBytes)
    {
        int status = ShowIsland(
            arg, sizeBytes, _filmstrip, BuildFilmstrip,
            onShown: () => _dispatcher?.DispatcherQueue.TryEnqueue(RealiseFilmstrip),
            onHidden: () =>
            {
                ReleaseRepeater(ref _repeater);
                _filmstripRoot = null;
                _filmstripScroll = null;
            });
        if (status == 0)
        {
            // The resume notice (issue #299) sits above the strip while it is up.
            ChromeShowArgs args = Marshal.PtrToStructure<ChromeShowArgs>(arg);
            NoteFilmstripTop(args.Visible != 0, args.Y);
        }
        return status;
    }

    public static int DetachGallery(IntPtr arg, int sizeBytes)
    {
        _ = arg;
        _ = sizeBytes;
        try
        {
            UnhookFocus();
            GallerySearchHidden();
            ReleaseGroupedPhotos();
            ReleaseRepeater(ref _galleryRepeater);
            ReleaseRepeater(ref _folderRepeater);
            ReleaseRepeater(ref _folderChipRepeater);
            DisposeSource(ref _gallery);
            _galleryScroll = null;
            _galleryRoot = null;
            _galleryCount = null;
            _galleryVisible = false;
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // Show is "move the bridge and build the tree", hide is "drop the tree and
    // park the bridge below the client area". Collapsing the root instead left
    // the ItemsRepeater with a squeezed viewport, and a repeater that has
    // dropped its realised elements does not reliably bring them back when the
    // viewport grows again — that is the strip that came back empty, and the
    // gallery that opened onto a correct header over nothing.
    private static int ShowIsland(IntPtr arg, int sizeBytes, DesktopWindowXamlSource? source,
                                  Func<UIElement> build, Action onShown, Action onHidden)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < ShowArgsSize) return unchecked((int)0x80070057);
            if (source is null) return 1;
            ChromeShowArgs args = Marshal.PtrToStructure<ChromeShowArgs>(arg);
            ShowOrPark(source, args.Visible != 0, () => Move(source, args.Width, args.Height, args.Y),
                       build, rebuild: true, onShown, onHidden);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // Bind after the repeater is in a XamlRoot. BuildFilmstrip used to assign
    // ItemsSource in the constructor; that AV'd on every folder open once the
    // listing was populated. A fresh island content pass also does not always
    // realise tiles — force a layout, then bind, then layout again.
    // `source` is the gallery's search view when a filter is on (IslandHost.FileSearch.cs).
    private static void Realise(ItemsRepeater? repeater, FrameworkElement? root, IList<FolderItemVm>? source = null)
    {
        if (repeater is null) return;
        source ??= Items;
        root?.UpdateLayout();
        try
        {
            if (!ReferenceEquals(repeater.ItemsSource, source))
                repeater.ItemsSource = source;
            else if (source.Count > 0 && repeater.TryGetElement(0) is null)
            {
                repeater.ItemsSource = null;
                repeater.ItemsSource = source;
            }
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
        root?.UpdateLayout();
    }

    private static void RealiseFilmstrip()
    {
        Realise(_repeater, _filmstripRoot);
        ScrollTo(_selectedIndex);
    }

    private static void RealiseGallery()
    {
        RealiseSource(_folderRepeater, GalleryFolders, _galleryRoot);
        RealiseSource(_folderChipRepeater, GalleryFolders, _galleryRoot);
        Realise(_galleryRepeater, _galleryRoot, GalleryItems);
        OnGalleryRealised();
        ReportGalleryColumns();
        UpdateGallerySections();
        RebuildPathBars();
        ApplyFolderCursor();
        if (_folderCursor >= 0) FolderScrollTo(_folderCursor);
        else GalleryScrollTo(_selectedIndex);
    }

    private static void RealiseSource(ItemsRepeater? repeater, object source, FrameworkElement? root)
    {
        if (repeater is null) return;
        root?.UpdateLayout();
        try
        {
            if (!ReferenceEquals(repeater.ItemsSource, source))
                repeater.ItemsSource = source;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
        root?.UpdateLayout();
    }

    private static void UpdateGalleryCount()
    {
        if (_galleryCount is null) return;
        _galleryCount.Text = Items.Count == 1 ? "1 item" : $"{Items.Count} items";
    }

    private static void GalleryScrollTo(int index)
    {
        if (!_galleryVisible || index < 0 || index >= Items.Count) return;
        // The repeater counts the grid as shown, which file search's filter narrows.
        int at = GalleryPos(index);
        if (at < 0) return;
        UIElement? el = _galleryRepeater?.TryGetElement(at);
        if (el is not null)
        {
            el.StartBringIntoView(new BringIntoViewOptions
            {
                AnimationDesired = false,
                VerticalAlignmentRatio = 0.5,
            });
            return;
        }
        if (_galleryScroll is null || _galleryScroll.ViewportWidth <= 0) return;
        // Not realised yet: estimate from the uniform grid stride. Off by at
        // most one row, and the next realised BringIntoView corrects it.
        int columns = GalleryColumns;
        double y = at / columns * GalleryRowStride - _galleryScroll.ViewportHeight * 0.5;
        // #814: with date groups, the grouped layout knows the row (bands included).
        if (GroupedTileTop(at, out double grouped) && _galleryRepeater is not null && _galleryStack is not null)
        {
            double top = 0;
            try { top = _galleryRepeater.TransformToVisual(_galleryStack).TransformPoint(default).Y; }
            catch (Exception ex) when (ex is ArgumentException or COMException) { }
            y = top + grouped - _galleryScroll.ViewportHeight * 0.5;
        }
        _galleryScroll.ChangeView(null, Math.Max(0, y), null, disableAnimation: true);
    }

    private static UniformGridLayout GalleryGridLayout() => new()
    {
        MinItemWidth = GalleryTile,
        MinItemHeight = GalleryTile + 24,
        MinColumnSpacing = 8,
        MinRowSpacing = 8,
        ItemsStretch = UniformGridLayoutItemsStretch.None,
    };

    private static UIElement BuildGallery()
    {
        ReadGalleryFade();  // the tiles' fade, or none with animations off
        ReleaseRepeater(ref _galleryRepeater);
        ReleaseRepeater(ref _folderRepeater);
        ReleaseRepeater(ref _folderChipRepeater);
        _folderRepeater = new ItemsRepeater
        {
            Layout = GalleryGridLayout(),
            ItemTemplate = new FolderTileFactory(),
        };
        _folderChipRepeater = new ItemsRepeater
        {
            Layout = new StackLayout { Orientation = Orientation.Horizontal, Spacing = Space(8) },
            ItemTemplate = new FolderChipFactory(),
        };
        _galleryRepeater = new ItemsRepeater
        {
            Layout = GalleryGridLayout(),
            ItemTemplate = new GalleryFactory(),
        };

        _folderFindLabel = new TextBlock
        {
            FontFamily = UiFont,
            FontSize = 13,
            FontWeight = Microsoft.UI.Text.FontWeights.Medium,
            Foreground = Brush(Title),
            Margin = Pad(0, 8, 0, 4),  // on the tiles' edge, not 2 DIP off it
            Visibility = Visibility.Collapsed,
        };
        _folderStrip = new ScrollViewer
        {
            Content = _folderChipRepeater,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Hidden,
            VerticalScrollBarVisibility = ScrollBarVisibility.Disabled,
            HorizontalScrollMode = ScrollMode.Enabled,
            VerticalScrollMode = ScrollMode.Disabled,
            Height = 80,
            Visibility = Visibility.Collapsed,
        };

        _photosHeader = SectionLabel("");
        _galleryEmpty = new TextBlock
        {
            Text = "No supported photos or videos in this folder",
            FontFamily = UiFont,
            FontSize = TypeSize(TypeBody),  // the Mac's 14: one quiet line
            Foreground = Brush(Body),
            HorizontalAlignment = HorizontalAlignment.Center,
            Margin = Pad(0, 60, 0, 0),
            Visibility = Visibility.Collapsed,
        };

        _galleryStack = new StackPanel { Padding = new Thickness(12, 8, 12, 12) };  // the grid's gutter (GalleryColumns)
        _galleryStack.Children.Add(BuildGallerySearchNote());
        // #814: Group (None / Days / Months / Years), over everything the grid shows.
        _galleryStack.Children.Add(BuildGroupStrip());
        _galleryStack.Children.Add(_folderFindLabel);
        _galleryStack.Children.Add(_folderStrip);
        _galleryStack.Children.Add(_folderRepeater);
        // The photos' header in a mixed folder, 12 DIP over the first row of
        // tiles, never touching it; collapsed when empty. Share is the command
        // bar's one button beside Home (docs/design/16 "Share"), not a second
        // one over the grid.
        var photosRow = new Grid
        {
            Margin = Pad(0, 0, 0, 12),
            Visibility = Visibility.Collapsed,
        };
        photosRow.Children.Add(_photosHeader);
        _photosRow = photosRow;
        // #814: All photos' Memories row, over the groups.
        _galleryStack.Children.Add(BuildMemoriesRow());
        _galleryStack.Children.Add(photosRow);
        // The tiles, with the date groups' headers over their bands (IslandHost.GalleryGroups.cs).
        _galleryStack.Children.Add(BuildGroupedPhotos(_galleryRepeater));
        _galleryStack.Children.Add(_galleryEmpty);
        AddFilesSection(_galleryStack);

        _galleryScroll = new ScrollViewer
        {
            Content = _galleryStack,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            HorizontalScrollMode = ScrollMode.Disabled,
            VerticalScrollMode = ScrollMode.Enabled,
            // File search's Down / Return / Esc hand it the keyboard.
            IsTabStop = true,
            UseSystemFocusVisuals = false,
        };
        _galleryScroll.CharacterReceived += OnTypeahead;
        _galleryScroll.SizeChanged += (_, _) =>
        {
            ReportGalleryColumns();
            QueueThumbFlush();
            QueueGroupHeaders();
        };
        _galleryScroll.ViewChanged += (_, _) =>
        {
            QueueThumbFlush();
            PlaceGroupHeaders();
        };
        _galleryScroll.KeyDown += (_, e) =>
        {
            switch (e.Key)
            {
                case Windows.System.VirtualKey.Escape:
                    // The grid closes, over a result list too; the next Esc,
                    // on the canvas, is "Back to folder" (docs/design/16 `Esc`, the
                    // native router's result_list step, same as the Mac).
                    Send(Command.CloseGallery);
                    e.Handled = true;
                    break;
                case Windows.System.VirtualKey.Left:
                    Send(Command.Prev);
                    e.Handled = true;
                    break;
                case Windows.System.VirtualKey.Right:
                    Send(Command.Next);
                    e.Handled = true;
                    break;
            }
        };

        // The folder trail is in the command bar above (BuildBarPathRow). File
        // search, while open, sits over the grid, never over a tile.
        var root = new Grid
        {
            RequestedTheme = IslandTheme,
            Background = Brush(Canvas),
        };
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        // The grid is the folder on screen: what is dropped on it goes there
        // (with nothing open, a drop opens it, as on the canvas).
        WireFolderDrop(root, () => Crumbs.Count > 0 ? Crumbs[^1].Path : "",
                       () => Crumbs.Count > 0 ? Crumbs[^1].Name : "");
        root.Children.Add(BuildGallerySearchBar());
        Grid.SetRow(_galleryScroll, 1);
        root.Children.Add(_galleryScroll);
        _galleryRoot = root;
        UpdateGallerySections();
        ThemeField.Lay(root);
        return root;
    }

    // On the tiles' edge (no 2 DIP near-tangent).
    private static TextBlock SectionLabel(string text)
    {
        var t = new TextBlock
        {
            Text = text,
            FontFamily = UiFont,
            FontSize = 12,
            FontWeight = Microsoft.UI.Text.FontWeights.SemiBold,
            Foreground = Brush(Body),
            VerticalAlignment = VerticalAlignment.Center,
            TextTrimming = TextTrimming.CharacterEllipsis,
            Visibility = Visibility.Collapsed,
        };
        Microsoft.UI.Xaml.Documents.Typography.SetNumeralAlignment(t, FontNumeralAlignment.Tabular);
        return t;
    }

    // The photos' row shows while its header does.
    private static void SyncPhotosRow()
    {
        if (_photosRow is null) return;
        _photosRow.Visibility = _photosHeader?.Visibility ?? Visibility.Collapsed;
    }

    // The folder trail, in the command bar just left of `?` (Mac PathBar in
    // CommandBarView.swift). Up and Root are icons outside the scrolling
    // ancestor trail; the current name is pinned at the end, then the search
    // icon. Collapsed with no folder open.
    private static FrameworkElement BuildBarPathRow()
    {
        _barUpButton = PathIconButton("\uE74A", () => Send(Command.FolderUp));
        AutomationProperties.SetName(_barUpButton, "Up one folder");
        // docs/design/16 "Folder navigation": Explorer's Back / Forward, beside Up.
        _barBackButton = PathIconButton("\uE72B", () => Send(Command.FolderBack));
        AutomationProperties.SetName(_barBackButton, "Back");
        _barForwardButton = PathIconButton("\uE72A", () => Send(Command.FolderForward));
        AutomationProperties.SetName(_barForwardButton, "Forward");
        var moves = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = Space(2),
            VerticalAlignment = VerticalAlignment.Center,
            Children = { _barBackButton, _barForwardButton, _barUpButton },
        };
        _barRootButton = PathIconButton("\uE80F", () => Send(Command.OpenCrumb, 0));
        AutomationProperties.SetName(_barRootButton, "Return to browsing root");
        // Issue #444: Share beside Home, in Home's column so the trail's
        // columns (2 and 3, FitBarPath) keep their numbers.
        var rootAndShare = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = Space(2),
            VerticalAlignment = VerticalAlignment.Center,
            Children = { _barRootButton, BuildBarShareButton() },
        };
        _barCrumbTrail = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = Space(4),
            VerticalAlignment = VerticalAlignment.Center,
            Margin = Pad(4, 0, 0, 0),
        };
        // Only as wide as the trail, up to a cap; past that it scrolls.
        // FitBarPath sets Width from the room the menus left, so a long
        // trail shrinks instead of pushing Open / View off the bar.
        ScrollViewer scroller = PathScroller(_barCrumbTrail);
        scroller.MaxWidth = 300;
        scroller.VerticalAlignment = VerticalAlignment.Center;
        _barPathScroller = scroller;
        _barPathCurrent = new TextBlock
        {
            FontFamily = UiFont, FontSize = 13,
            FontWeight = Microsoft.UI.Text.FontWeights.SemiBold,
            Foreground = Brush(Title), VerticalAlignment = VerticalAlignment.Center,
            MaxWidth = 200, TextTrimming = TextTrimming.CharacterEllipsis,
            Margin = Pad(4, 0, 0, 0),
        };
        // Does what Ctrl+F does: the Local search panel (the same ISearchChrome
        // command), or file search without the pack. Beside the folder name,
        // or beside "Search: ..." while a result list is shown.
        _barSearchButton = PathIconButton("\uE721", OpenSearchFromPath);
        AutomationProperties.SetName(_barSearchButton, "Search");
        _barSearchButton.Margin = Pad(4, 0, 0, 0);
        // Right-aligned in the bar's middle column. Every column is Auto:
        // a Star column here would swallow the spare width and open a gap
        // in the middle of the trail. FitBarPath gives the scroller and the
        // current name an explicit width so they are the parts that shrink.
        var row = new Grid
        {
            ColumnSpacing = Space(2),
            VerticalAlignment = VerticalAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Right,
            Margin = Pad(0, 0, 4, 0),
            Visibility = Visibility.Collapsed,
            MinWidth = 0,
        };
        for (int i = 0; i < 7; ++i)
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto, MinWidth = 0 });
        Put(row, moves, 0);
        Put(row, rootAndShare, 1);
        Put(row, scroller, 2);
        Put(row, _barPathCurrent, 3);
        Put(row, _barSearchButton, 4);
        // docs/design/25 PR 59: the add-ons' path-bar icons.
        Put(row, (FrameworkElement)BuildSlotPathItems(), 5);
        Put(row, new Border
        {
            Width = 1, Height = 18,
            Background = Brush(Hairline),
            Margin = Pad(8, 0, 0, 0),
            VerticalAlignment = VerticalAlignment.Center,
            IsHitTestVisible = false,
        }, 6);
        row.SizeChanged += (_, e) =>
        {
            // Children laid out past the room the menus left must not paint
            // over Open / View / Settings. The clip is this row, not the bar.
            row.Clip = new RectangleGeometry
            {
                Rect = new Rect(0, 0, e.NewSize.Width, e.NewSize.Height),
            };
        };
        _barPathRow = row;
        RebuildPathBars();
        MeasurePathFixed();
        return row;
    }

    private static void MeasurePathFixed()
    {
        if (_barPathRow is not Grid path) return;
        try
        {
            double w = path.Margin.Left + path.Margin.Right +
                       path.ColumnSpacing * Math.Max(0, path.ColumnDefinitions.Count - 1);
            foreach (FrameworkElement fe in path.Children.OfType<FrameworkElement>())
            {
                int column = Grid.GetColumn(fe);
                if (column is 2 or 3 || fe.Visibility != Visibility.Visible) continue;
                fe.Measure(new Size(double.PositiveInfinity, 48));
                w += fe.DesiredSize.Width;
            }
            _barPathFixed = w;
            FitBarPath();
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
    }

    private static void Put(Grid row, FrameworkElement element, int column)
    {
        Grid.SetColumn(element, column);
        row.Children.Add(element);
    }

    // The trail keeps the current name and gives up the ancestor crumbs
    // first. Menus and `?` are not in this sum: they have their own columns
    // and this must not change their width. Called when the bar, the menu
    // cluster or the crumbs change size — a new button on the bar included.
    private static bool _fittingPath;

    private static void FitBarPath()
    {
        if (_fittingPath || _commandBar is null || _barPathRow is not Grid path ||
            _barPathScroller is null || _barPathCurrent is null ||
            _commandBarMenus is null || _helpButton is null)
        {
            return;
        }
        double bar = _commandBar.ActualWidth;
        if (bar <= 0) return;
        double room = bar - _commandBarMenus.ActualWidth - _helpButton.ActualWidth;
        if (room < 0) room = 0;

        _fittingPath = true;
        try
        {
            // _barPathFixed already includes this row's margin. What remains
            // is the scroller and the current name.
            double flex = Math.Max(0, room - _barPathFixed);
            double inner = Math.Max(0, room - path.Margin.Left - path.Margin.Right);
            double nameMargin = _barPathCurrent.Margin.Left + _barPathCurrent.Margin.Right;
            double nameW = Math.Min(_barNameNatural, Math.Max(0, flex - nameMargin));
            double trailW = Math.Min(_barTrailNatural, Math.Max(0, flex - nameMargin - nameW));
            if (double.IsNaN(_barPathScroller.Width) || Math.Abs(_barPathScroller.Width - trailW) > 0.5)
                _barPathScroller.Width = trailW;
            if (double.IsNaN(_barPathCurrent.Width) || Math.Abs(_barPathCurrent.Width - nameW) > 0.5)
                _barPathCurrent.Width = nameW;
            // MaxWidth is the element, inside its margin, so the row cannot
            // extend into the menu column.
            if (double.IsNaN(path.MaxWidth) || double.IsPositiveInfinity(path.MaxWidth) ||
                Math.Abs(path.MaxWidth - inner) > 0.5)
            {
                path.MaxWidth = inner;
            }
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
        finally
        {
            _fittingPath = false;
        }
    }

    private static Button PathIconButton(string glyph, Action click)
    {
        Button button = TextButton("", click);
        button.Content = new FontIcon { Glyph = glyph, FontSize = 12, Foreground = Brush(Title) };
        button.Padding = Pad(7, 5, 7, 5);
        button.MinHeight = 26;
        return button;
    }

    private static ScrollViewer PathScroller(StackPanel trail) => new()
    {
        Content = trail,
        HorizontalScrollBarVisibility = ScrollBarVisibility.Hidden,
        VerticalScrollBarVisibility = ScrollBarVisibility.Disabled,
        HorizontalScrollMode = ScrollMode.Enabled,
        VerticalScrollMode = ScrollMode.Disabled,
    };

    private static void RebuildPathBars()
    {
        FillPathTrail(_barCrumbTrail, _barUpButton, _barRootButton, _barPathCurrent, _barPathRow);
        UpdatePathSearchButton();
        FitBarPath();
    }

    // Always there (owner, 2026-09-28): it does what Ctrl+F does. With Local
    // search loaded, starting, or installed and waiting for the first search
    // (issue #292), that is its panel;
    // without it, file search, which needs no add-on and no index (docs/design/16
    // "File search"). Only the tip and the name follow the pack. The tips here
    // and on Up name the live keys (KeyOf); RefreshKeyTips calls this again.
    private static void UpdatePathSearchButton()
    {
        if (_barUpButton is not null)
        {
            ToolTipService.SetToolTip(_barUpButton, "Open the enclosing folder" + KeyNote(Command.FolderUp));
        }
        if (_barBackButton is not null)
            ToolTipService.SetToolTip(_barBackButton, "Back to the folder before" + KeyNote(Command.FolderBack));
        if (_barForwardButton is not null)
            ToolTipService.SetToolTip(_barForwardButton, "Forward" + KeyNote(Command.FolderForward));
        if (_barSearchButton is null) return;
        bool loaded = SearchChrome is not null;
        // docs/design/25 §7: while the pack is attached it is the local-scope provider.
        SlotNative.LocalSearchProvider(loaded);
        bool waiting = AiOnDemand();
        bool pack = loaded || waiting || AiStarting();
        _barSearchButton.Visibility = Visibility.Visible;
        string key = KeyNote(Command.SearchOpen);
        ToolTipService.SetToolTip(_barSearchButton, loaded || waiting ? $"Search photos and videos{key}"
            : pack ? $"Search photos and videos{key}. Local search is starting…"
            : $"Find files by name in this folder{key}");
        AutomationProperties.SetName(_barSearchButton, pack ? "Search" : "Find files by name");
    }

    private static void FillPathTrail(StackPanel? trail, Button? up, Button? root, TextBlock? current, FrameworkElement? row)
    {
        if (trail is null || up is null || root is null || current is null || row is null) return;
        // TextButton's FlattenButton dims a disabled button.
        up.IsEnabled = _canGoUp;
        if (_barBackButton is not null) _barBackButton.IsEnabled = _canGoBack;
        if (_barForwardButton is not null) _barForwardButton.IsEnabled = _canGoForward;
        row.Visibility = Crumbs.Count == 0 ? Visibility.Collapsed : Visibility.Visible;
        root.IsEnabled = Crumbs.Count > 1;
        ToolTipService.SetToolTip(root, Crumbs.Count > 0 ? "Return to browsing root: " + Crumbs[0].Path : "No folder open");
        current.Text = Crumbs.Count > 0 ? (Crumbs.Count > 1 ? "›  " : "") + Crumbs[^1].Name : "";
        ToolTipService.SetToolTip(current, Crumbs.Count > 0 ? Crumbs[^1].Path : "");
        // Natural width, before FitBarPath locks Width to the room left.
        // MaxWidth 200 is the cap; a set Width would hide the real text width.
        current.Width = double.NaN;
        try
        {
            current.Measure(new Size(double.PositiveInfinity, 48));
            _barNameNatural = Math.Max(0,
                current.DesiredSize.Width - current.Margin.Left - current.Margin.Right);
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
        trail.Children.Clear();
        var shown = DisplayCrumbs();
        for (int i = 0; i < shown.Count - 1; ++i)
        {
            if (i > 0)
            {
                trail.Children.Add(new FontIcon
                {
                    Glyph = "\uE76C",
                    FontSize = 8,
                    Foreground = Brush(Body),
                    Margin = Pad(2, 0, 2, 0),
                    VerticalAlignment = VerticalAlignment.Center,
                });
            }
            var piece = shown[i];
            if (piece.Ellipsis)
            {
                var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
                for (int hidden = 1; hidden < Crumbs.Count - 2; ++hidden)
                {
                    int index = hidden;
                    // The chrome's menu item (Item), as the bar's other menus.
                    MenuFlyoutItem item = Item(Crumbs[index].Name, null, () => Send(Command.OpenCrumb, index));
                    ToolTipService.SetToolTip(item, Crumbs[index].Path);
                    menu.Items.Add(item);
                }
                Button more = CrumbButton("…", () => { });
                more.Flyout = menu;
                more.Padding = Pad(4, 2, 4, 2);
                more.MinHeight = 24;
                AutomationProperties.SetName(more, "Hidden parent folders");
                ToolTipService.SetToolTip(more, "Open a parent folder");
                trail.Children.Add(more);
            }
            else
            {
                int index = piece.Index;
                Button crumb = CrumbButton(piece.Name, () => Send(Command.OpenCrumb, index));
                crumb.Padding = Pad(4, 2, 4, 2);
                crumb.MinHeight = 24;
                crumb.MaxWidth = 120;
                // The Mac's crumb: .truncationMode(.middle) inside 120.
                if (crumb.Content is TextBlock label) SetMiddleTrimmed(label, piece.Name, 120 - 8);
                ToolTipService.SetToolTip(crumb, Crumbs[index].Path);
                // Drop files on a segment: they go into that folder.
                string crumbPath = Crumbs[index].Path;
                string crumbName = piece.Name;
                WireFolderDrop(crumb, () => crumbPath, () => crumbName);
                trail.Children.Add(crumb);
            }
        }
        try
        {
            trail.Measure(new Size(double.PositiveInfinity, 48));
            _barTrailNatural = Math.Min(300, trail.DesiredSize.Width);
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
    }

    private readonly record struct PathPiece(int Index, string Name, bool Ellipsis);

    // An ancestor in the trail: the Mac's PathBar crumb, 14 in the body colour
    // (the current folder after it stays the title colour), not the bar's 16.
    private static Button CrumbButton(string name, Action click)
    {
        TextBlock label = ButtonLabel(name, TypeSize(TypeBody), trim: true);
        label.Foreground = Brush(Body);
        Button b = ChromeButton(label, ButtonPadding, click, fontSize: TypeSize(TypeBody));
        b.Foreground = Brush(Body);
        return b;
    }

    private static List<PathPiece> DisplayCrumbs()
    {
        if (Crumbs.Count <= 4)
        {
            var all = new List<PathPiece>(Crumbs.Count);
            for (int i = 0; i < Crumbs.Count; ++i) all.Add(new PathPiece(i, Crumbs[i].Name, false));
            return all;
        }
        int n = Crumbs.Count;
        return
        [
            new PathPiece(0, Crumbs[0].Name, false),
            new PathPiece(-1, "…", true),
            new PathPiece(n - 2, Crumbs[n - 2].Name, false),
            new PathPiece(n - 1, Crumbs[n - 1].Name, false),
        ];
    }

    private static void UpdateGallerySections()
    {
        // What the grid shows: with file search's filter, its matches.
        bool folders = GalleryFolders.Count > 0;
        bool photos = GalleryItems.Count > 0;
        bool mixed = folders && photos;
        bool foldersOnly = folders && !photos;
        if (_folderFindLabel is not null)
        {
            _folderFindLabel.Text = _folderQuery is null ? ""
                : (_folderQuery.Length == 0 ? "Find folder" : $"Find folder: {_folderQuery}");
            _folderFindLabel.Visibility = folders && _folderQuery is not null
                ? Visibility.Visible : Visibility.Collapsed;
        }
        if (_folderStrip is not null)
            _folderStrip.Visibility = mixed ? Visibility.Visible : Visibility.Collapsed;
        if (_folderRepeater is not null)
            _folderRepeater.Visibility = foldersOnly ? Visibility.Visible : Visibility.Collapsed;
        if (_photosHeader is not null)
        {
            _photosHeader.Text = $"Photos and videos  {GalleryItems.Count}";
            _photosHeader.Visibility = mixed ? Visibility.Visible : Visibility.Collapsed;
        }
        SyncPhotosRow();
        if (_galleryRepeater is not null)
            _galleryRepeater.Visibility = photos ? Visibility.Visible : Visibility.Collapsed;
        bool files = UpdateFilesSection();
        if (_galleryEmpty is not null)
            _galleryEmpty.Visibility = !folders && !photos && !files && !_gsFiltering ? Visibility.Visible : Visibility.Collapsed;
        if (_galleryCount is not null)
            _galleryCount.Text = Items.Count == 1 ? "1 item" : $"{Items.Count} items";
        RefreshGalleryGroups();  // #814: the date groups of what the grid shows
    }

    private static void ApplyFolderCursor()
    {
        for (int i = 0; i < Folders.Count; ++i) Folders[i].Cursor = i == _folderCursor;
        for (int i = 0; i < Items.Count; ++i)
            Items[i].GalleryCurrent = Items[i].Selected && _folderCursor < 0;
        UpdateBarShareButton();  // the outlined folder tile is something to share
    }

    private static void FolderScrollTo(int index)
    {
        if (!_galleryVisible || index < 0 || index >= Folders.Count) return;
        int at = GalleryFolderPos(index);
        if (at < 0) return;
        UIElement? el = GalleryItems.Count > 0
            ? _folderChipRepeater?.TryGetElement(at)
            : _folderRepeater?.TryGetElement(at);
        if (el is not null)
        {
            el.StartBringIntoView(new BringIntoViewOptions
            {
                AnimationDesired = false,
                VerticalAlignmentRatio = 0.5,
                HorizontalAlignmentRatio = 0.5,
            });
        }
    }

    private static void ReloadFolders()
    {
        if (_folderSession is null) return;
        var keep = new Dictionary<string, FolderCardVm>(StringComparer.OrdinalIgnoreCase);
        foreach (FolderCardVm old in Folders) keep[old.Path] = old;
        Folders.Clear();
        uint count = _folderSession.FolderSubfolderCount;
        for (uint i = 0; i < count; ++i)
        {
            string path = _folderSession.FolderSubfolderPath(i);
            string name = _folderSession.FolderSubfolderName(i);
            if (keep.TryGetValue(path, out FolderCardVm? existing))
            {
                existing.Index = (int)i;
                existing.Name = name;
                existing.Cursor = existing.Index == _folderCursor;
                Folders.Add(existing);
                continue;
            }
            MvFolderSummary summary = _folderSession.FolderSummaryAt(i);
            Folders.Add(ApplySummary(new FolderCardVm
            {
                Index = (int)i,
                Path = path,
                Name = name,
                Cursor = (int)i == _folderCursor,
            }, summary, i));
        }
        ReloadOtherFiles();
        UpdateGallerySections();
    }

    private static void ApplyFolderSummary(int index)
    {
        if (_folderSession is null || index < 0 || index >= Folders.Count) return;
        string path = _folderSession.FolderSubfolderPath((uint)index);
        FolderCardVm? card = Folders.FirstOrDefault(c => c.Path == path) ?? Folders[index];
        ApplySummary(card, _folderSession.FolderSummaryAt((uint)card.Index), (uint)card.Index);
        if (!card.Loaded) card.Requested = false;
    }

    private static FolderCardVm ApplySummary(FolderCardVm card, MvFolderSummary summary, uint index)
    {
        card.MediaCount = (int)summary.MediaCount;
        card.SubfolderCount = (int)summary.SubdirCount;
        card.PhotosInside = (summary.Flags & MvFolderSummary.FlagPhotosInside) != 0;
        card.OtherFiles = (summary.Flags & MvFolderSummary.FlagOtherFiles) != 0;
        card.SearchStopped = (summary.Flags & MvFolderSummary.FlagSearchIncomplete) != 0;
        card.Loaded = (summary.Flags & MvFolderSummary.FlagLoaded) != 0;
        card.CoverPath = (summary.Flags & MvFolderSummary.FlagHasCover) != 0
            ? _folderSession!.FolderSummaryCoverThumb(index) : "";
        // ABI 0.42: the tile's small photos. An older core leaves CoverCount 0,
        // which reads as the one cover above.
        uint covers = Math.Min(summary.CoverCount, 3u);
        if (covers <= 1 || card.CoverPath.Length == 0)
        {
            card.CoverPaths = card.CoverPath.Length == 0 ? [] : [card.CoverPath];
        }
        else
        {
            var paths = new string[covers];
            for (uint slot = 0; slot < covers; ++slot)
                paths[slot] = _folderSession!.FolderSummaryCoverThumb(index, slot);
            card.CoverPaths = paths;
        }
        return card;
    }

    // The hairline between a folder tile's photos: the gallery shows through.
    private const double FolderMosaicGap = 2;

    /// <summary>
    /// A folder tile's mosaic for <paramref name="count"/> photos (children:
    /// big, small, small): one fills the tile; two split it in halves; three
    /// put the big one over two thirds and stack the small ones beside it.
    /// Only a change of count re-lays it, so the big photo never moves when
    /// the small ones arrive after it.
    /// </summary>
    private static void LayoutFolderMosaic(Grid mosaic, int count)
    {
        int shape = Math.Clamp(count, 1, 3);
        if (mosaic.Tag is int laid && laid == shape) return;
        mosaic.Tag = shape;
        mosaic.ColumnDefinitions.Clear();
        mosaic.RowDefinitions.Clear();
        if (shape >= 2)
        {
            mosaic.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(shape == 3 ? 2 : 1, GridUnitType.Star) });
            mosaic.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        }
        if (shape == 3)
        {
            mosaic.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
            mosaic.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        }
        var big = (FrameworkElement)mosaic.Children[0];
        var first = (FrameworkElement)mosaic.Children[1];
        var second = (FrameworkElement)mosaic.Children[2];
        Grid.SetColumn(big, 0);
        Grid.SetRow(big, 0);
        Grid.SetRowSpan(big, shape == 3 ? 2 : 1);
        Grid.SetColumn(first, 1);
        Grid.SetRow(first, 0);
        Grid.SetRowSpan(first, 1);
        Grid.SetColumn(second, 1);
        Grid.SetRow(second, 1);
    }

    // A clip's gallery or filmstrip tile: a play glyph in a dark disc over the
    // centre, so videos read apart from stills without opening them. Like
    // WithBadge it is not hit-test visible, so taps and drags stay the tile's.
    /// <summary>The play glyph over a clip's tile; #833: over a blurred tile, the
    /// "hidden" glyph in its place (it names nothing about the picture).</summary>
    private static UIElement WithPlayBadge(UIElement thumb, bool clip, double diameter, bool blurred = false)
    {
        if (!clip && !blurred) return thumb;
        var grid = new Grid();
        grid.Children.Add(thumb);
        grid.Children.Add(new Border
        {
            Width = diameter,
            Height = diameter,
            CornerRadius = new CornerRadius(diameter / 2),
            Background = new SolidColorBrush(ColorHelper.FromArgb(0x99, 0, 0, 0)),
            BorderBrush = new SolidColorBrush(ColorHelper.FromArgb(0xCC, 0xFF, 0xFF, 0xFF)),
            BorderThickness = new Thickness(1.5),
            HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Center,
            IsHitTestVisible = false,
            Child = new FontIcon
            {
                Glyph = blurred ? "\uED1A" : "\uF5B0",  // Hide / PlaySolid
                FontFamily = new FontFamily("Segoe Fluent Icons,Segoe MDL2 Assets"),
                FontSize = diameter * 0.4,
                // The triangle's optical centre sits left of its box: the
                // Mac's 0.04 offset (PlayBadge.swift). A left margin moves a
                // centred glyph by half its width, so the margin is twice that.
                Margin = new Thickness(blurred ? 0 : diameter * 0.08, 0, 0, 0),
                Foreground = new SolidColorBrush(Colors.White),
            },
        });
        return grid;
    }

    private sealed class GalleryFactory : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args)
        {
            var vm = (FolderItemVm)args.Data;
            var image = new Image
            {
                Width = GalleryTile,
                Height = GalleryTile,
                Stretch = Stretch.Uniform,
            };
            // Centred under the thumbnail in the title colour, as the Mac's
            // GalleryCell: the name is the tile's content, its tag line the quiet one.
            var name = new TextBlock
            {
                FontFamily = UiFont,
                FontSize = 12,
                Foreground = Brush(Title),
                TextTrimming = TextTrimming.CharacterEllipsis,
                TextAlignment = TextAlignment.Center,
                MaxWidth = GalleryTile,
                Margin = new Thickness(0, 2, 0, 0),
            };
            // The Mac's .truncationMode(.middle): a camera name keeps its number.
            SetMiddleTrimmed(name, vm.Name, GalleryTile);
            var col = new StackPanel { Spacing = 4 };  // the tile's height (MinItemHeight): grid geometry
            // docs/design/25 PR 59: the add-ons' badges, from a table (no add-on call per
            // tile). With no add-on contributing badges the tile is exactly the plain one:
            // no extra element, no subscription (the tiles are rebuilt when that changes).
            UIElement badged = WithPlayBadge(WithBadge(image, vm.Badge), vm.IsClip, 40, vm.Sensitive == 1);
            Action? unsubscribeBadges = null;
            if (_slotTileBadges)
            {
                badged = WithSlotBadges(badged, vm, out Action unsubscribe);
                unsubscribeBadges = unsubscribe;
            }
            // Issue #201: the placeholder until the thumbnail arrives, and the
            // outline and the range's wash on the thumbnail only, as on the
            // Mac's GalleryCell, never around the name under it.
            Border placeholder = TilePlaceholder();
            var wash = new Border { Background = Brush(ChromeColour.RangeWash) };
            Grid box = ThumbBox(GalleryTile, 6, badged, placeholder, out Border outline, wash);
            FadingLayer(wash, vm.InRange);
            FadingOutline(outline, TileRinged(vm));
            col.Children.Add(box);
            col.Children.Add(name);
            // #291: why a file search showed this tile when its name did not match.
            var why = new TextBlock
            {
                Text = vm.Why,
                FontFamily = UiFont,
                FontSize = 11,
                Foreground = Brush(Body),
                TextTrimming = TextTrimming.CharacterEllipsis,
                TextAlignment = TextAlignment.Center,
                MaxWidth = GalleryTile,
                Visibility = vm.Why.Length > 0 ? Visibility.Visible : Visibility.Collapsed,
            };
            col.Children.Add(why);
            var border = new Border
            {
                Width = GalleryTile,
                Child = col,
            };

            // Decode for the current tile size, bounded by the JPEG-512 cache.
            void SetThumb() => ShowTileImage(image, vm.ThumbPath, GalleryDecodeWidth, placeholder);
            SetThumb();

            // Issue #413: the shift-click range is tinted; the accent ring is
            // the keyboard's tile alone (docs/design/20 "Craft rules": lift,
            // don't ring). Both fade on the change, never on scroll.
            void PaintRange()
            {
                ShowLayer(wash, vm.InRange);
                ShowLayer(outline, TileRinged(vm));
            }

            void OnChanged(object? _, System.ComponentModel.PropertyChangedEventArgs e)
            {
                if (e.PropertyName is nameof(FolderItemVm.ThumbPath) or null) SetThumb();
                if (e.PropertyName is nameof(FolderItemVm.Why) or null)
                {
                    why.Text = vm.Why;
                    why.Visibility = vm.Why.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
                }
                if (e.PropertyName is nameof(FolderItemVm.Selected) or nameof(FolderItemVm.GalleryCurrent)
                    or nameof(FolderItemVm.InRange) or null)
                    PaintRange();
            }
            BindTile(border, vm, OnChanged, unsubscribeBadges);
            TrackThumbTile(border, vm, _galleryScroll);  // on screen first (IslandHost.ThumbOrder.cs)

            border.Tapped += (_, _) =>
            {
                // Issue #413: Shift-click selects every image from the selected
                // cell to this one and the grid stays; a plain click opens it.
                if (ShiftDown()) ExtendGalleryRange(vm.Index);
                else Send(Command.GalleryActivate, vm.Index);
            };
            // docs/design/25 PR 59: the add-ons' context-menu entries; issue #444:
            // Share, always.
            AttachSlotContextMenu(border, vm);
            WireFileDrag(border, vm);
            return border;
        }

        public void RecycleElement(ElementFactoryRecycleArgs args) => UnbindTile(args.Element);
    }

    private sealed class FolderTileFactory : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args)
        {
            var vm = (FolderCardVm)args.Data;
            // One big photo and two small ones (the album look), split by a
            // hairline of the gallery behind. Two photos halve the tile; one
            // fills it, as before. The images fill their cells and are clipped
            // to them, so a portrait and a landscape sit side by side.
            var cover = new Image { Stretch = Stretch.UniformToFill };
            var small1 = new Image { Stretch = Stretch.UniformToFill };
            var small2 = new Image { Stretch = Stretch.UniformToFill };
            var mosaic = new Grid
            {
                Width = GalleryTile,
                Height = GalleryTile,
                ColumnSpacing = FolderMosaicGap,
                RowSpacing = FolderMosaicGap,
            };
            mosaic.Children.Add(cover);
            mosaic.Children.Add(small1);
            mosaic.Children.Add(small2);
            var placeholder = new Grid
            {
                Width = GalleryTile,
                Height = GalleryTile,
                Background = Brush(ChromeColour.Placeholder),  // the Mac's .quaternary
            };
            placeholder.Children.Add(new FontIcon
            {
                Glyph = "\uE8B7",
                FontSize = GalleryTile * 0.32,
                Foreground = Brush(Body),
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
            });
            var box = new Grid { Width = GalleryTile, Height = GalleryTile };
            box.Children.Add(placeholder);
            box.Children.Add(mosaic);

            // The Mac's .ultraThinMaterial Capsule: the theme's surface, a
            // little see-through, and its text colour, not a fixed black.
            var count = new Border
            {
                Background = Brush(ChromeColour.Capsule),
                CornerRadius = new CornerRadius(10),  // a pill (the Mac's Capsule), not a theme radius
                Padding = Pad(6, 2, 6, 2),
                Margin = Pad(6),
                HorizontalAlignment = HorizontalAlignment.Left,
                VerticalAlignment = VerticalAlignment.Bottom,
                Child = new TextBlock
                {
                    FontFamily = UiFont,
                    FontSize = 11,
                    Foreground = Brush(Title),
                },
            };
            var overlay = new Grid { Width = GalleryTile, Height = GalleryTile };
            overlay.Children.Add(box);
            overlay.Children.Add(count);

            // Centred under the cover like a photo's name (the Mac's FolderTile).
            var caption = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = Space(4),
                MaxWidth = GalleryTile,
                HorizontalAlignment = HorizontalAlignment.Center,
            };
            caption.Children.Add(new FontIcon
            {
                Glyph = "\uE8B7", FontSize = 12, Foreground = Brush(Body),
                VerticalAlignment = VerticalAlignment.Center,
            });
            var captionName = new TextBlock
            {
                FontFamily = UiFont,
                FontSize = 12,
                Foreground = Brush(Title),
                TextTrimming = TextTrimming.CharacterEllipsis,
                MaxWidth = GalleryTile - 20,
            };
            SetMiddleTrimmed(captionName, vm.Name, GalleryTile - 20);
            caption.Children.Add(captionName);

            var col = new StackPanel { Spacing = 4 };  // the tile's height (MinItemHeight): grid geometry
            // The outline wraps the cover only, as on the Mac's FolderTile.
            Grid clipped = ThumbBox(GalleryTile, 6, overlay, new Grid(), out Border outline);
            FadingOutline(outline, vm.Cursor);
            col.Children.Add(clipped);
            col.Children.Add(caption);
            var border = new Border
            {
                Width = GalleryTile,
                Child = col,
            };

            void SetCover()
            {
                string[] paths = vm.CoverPaths;
                LayoutFolderMosaic(mosaic, paths.Length);
                string big = paths.Length > 0 ? paths[0] : vm.CoverPath;
                // The big photo is already up when the small ones arrive: keep
                // its source rather than decode it again (no blink).
                if (cover.Tag as string != big || big.Length == 0)
                {
                    cover.Tag = big;
                    ShowTileImage(cover, big, GalleryDecodeWidth, placeholder);
                }
                ShowSmall(small1, paths.Length > 1 ? paths[1] : "");
                ShowSmall(small2, paths.Length > 2 ? paths[2] : "");
            }
            static void ShowSmall(Image image, string path)
            {
                image.Visibility = path.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
                if (image.Tag as string == path) return;
                image.Tag = path;
                ShowTileImage(image, path, GalleryDecodeWidth);
            }
            void SetCount()
            {
                count.Visibility = vm.Loaded ? Visibility.Visible : Visibility.Collapsed;
                if (count.Child is TextBlock label) label.Text = vm.Status;
            }
            SetCover();
            SetCount();

            void OnChanged(object? _, System.ComponentModel.PropertyChangedEventArgs e)
            {
                if (e.PropertyName is nameof(FolderCardVm.CoverPath) or nameof(FolderCardVm.CoverPaths) or null)
                    SetCover();
                if (e.PropertyName is nameof(FolderCardVm.Loaded) or nameof(FolderCardVm.MediaCount)
                    or nameof(FolderCardVm.SubfolderCount) or nameof(FolderCardVm.PhotosInside)
                    or nameof(FolderCardVm.SearchStopped) or nameof(FolderCardVm.OtherFiles)
                    or nameof(FolderCardVm.Status) or null)
                    SetCount();
                if (e.PropertyName is nameof(FolderCardVm.Cursor) or null) ShowLayer(outline, vm.Cursor);
            }
            BindTile(border, vm, OnChanged);
            // One click selects the tile, two open it (Finder, Explorer).
            border.Tapped += (_, _) => Send(Command.FolderCursor, vm.Index);
            border.DoubleTapped += (_, _) => Send(Command.OpenSubfolder, vm.Index);
            // Drop files on it; rest on it with a drag and it opens.
            WireFolderDrop(border, () => vm.Path, () => vm.Name, () => Send(Command.OpenSubfolder, vm.Index));
            AttachFolderContextMenu(border, vm);
            if (!vm.Requested)
            {
                vm.Requested = true;
                try { _folderSession?.FolderRequestSummary((uint)vm.Index); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); vm.Requested = false; }
            }
            return border;
        }

        public void RecycleElement(ElementFactoryRecycleArgs args) => UnbindTile(args.Element);
    }

    private sealed class FolderChipFactory : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args)
        {
            var vm = (FolderCardVm)args.Data;
            var cover = new Image { Width = 36, Height = 36, Stretch = Stretch.UniformToFill };
            var placeholder = new FontIcon
            {
                Glyph = "\uE8B7",
                FontSize = 16,
                Foreground = Brush(Body),
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
            };
            var box = new Grid
            {
                Width = 36,
                Height = 36,
                Background = Brush(ChromeColour.Surface),
            };
            box.Children.Add(placeholder);
            box.Children.Add(cover);
            var clipped = new Border { CornerRadius = Corner(4), Child = box, Width = 36, Height = 36 };

            var name = new TextBlock
            {
                FontFamily = UiFont,
                FontSize = 12,
                Foreground = Brush(Title),
                TextTrimming = TextTrimming.CharacterEllipsis,
            };
            var status = new TextBlock
            {
                FontFamily = UiFont,
                FontSize = 11,
                Foreground = Brush(Body),
                TextTrimming = TextTrimming.CharacterEllipsis,
            };
            var text = new StackPanel { Spacing = Space(2), Width = 120, VerticalAlignment = VerticalAlignment.Center };
            text.Children.Add(name);
            text.Children.Add(status);
            var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
            row.Children.Add(clipped);
            row.Children.Add(text);
            // One surface (docs/design/20 "Craft rules"), the Mac's FolderChip:
            // the chip's own fill at rest, and the keyboard's chip takes the
            // accent ring alone, faded, drawn over the chip so nothing in it
            // moves. The cover pads 4 on three sides, so the chip's corner is
            // the cover's plus 4; the words keep 10 from its end.
            var surface = new Border
            {
                Padding = Pad(4, 4, 10, 4),
                CornerRadius = Corner(8),
                Background = Brush(ChromeColour.Surface2),
                Child = row,
            };
            var ring = new Border
            {
                CornerRadius = Corner(8),
                BorderBrush = Brush(ChromeColour.Accent),
                IsHitTestVisible = false,
            };
            FadingOutline(ring, vm.Cursor);
            var border = new Border { Child = new Grid { Children = { surface, ring } } };

            void SetCover() => ShowTileImage(cover, vm.CoverPath, 72, placeholder);
            void SetText()
            {
                name.Text = vm.Name;
                status.Text = vm.Status;
                status.Visibility = vm.Loaded ? Visibility.Visible : Visibility.Collapsed;
            }
            SetCover();
            SetText();

            void OnChanged(object? _, PropertyChangedEventArgs e)
            {
                if (e.PropertyName is nameof(FolderCardVm.CoverPath) or null) SetCover();
                if (e.PropertyName is nameof(FolderCardVm.Name) or nameof(FolderCardVm.Loaded)
                    or nameof(FolderCardVm.MediaCount) or nameof(FolderCardVm.SubfolderCount)
                    or nameof(FolderCardVm.PhotosInside) or nameof(FolderCardVm.SearchStopped)
                    or nameof(FolderCardVm.OtherFiles)
                    or nameof(FolderCardVm.Status) or null)
                    SetText();
                if (e.PropertyName is nameof(FolderCardVm.Cursor) or null) ShowLayer(ring, vm.Cursor);
            }
            BindTile(border, vm, OnChanged);
            border.Tapped += (_, _) => Send(Command.FolderCursor, vm.Index);
            border.DoubleTapped += (_, _) => Send(Command.OpenSubfolder, vm.Index);
            WireFolderDrop(border, () => vm.Path, () => vm.Name, () => Send(Command.OpenSubfolder, vm.Index));
            AttachFolderContextMenu(border, vm);
            if (!vm.Requested)
            {
                vm.Requested = true;
                try { _folderSession?.FolderRequestSummary((uint)vm.Index); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); vm.Requested = false; }
            }
            return border;
        }

        public void RecycleElement(ElementFactoryRecycleArgs args) => UnbindTile(args.Element);
    }
}

internal sealed class FolderCardVm : INotifyPropertyChanged
{
    private string _coverPath = "";
    private bool _cursor;
    private bool _loaded;
    private int _media;
    private int _subs;
    private bool _photosInside;
    private bool _searchStopped;
    private string? _folded;
    private string? _foldedFrom;
    public int Index { get; set; }
    public string Path { get; set; } = "";
    public string Name { get; set; } = "";
    public bool Requested { get; set; }
    // File search's key for Name, folded once per name.
    public string FoldedName
    {
        get
        {
            if (_folded is null || !ReferenceEquals(_foldedFrom, Name))
            {
                _folded = IslandHost.FoldName(Name);
                _foldedFrom = Name;
            }
            return _folded;
        }
    }
    public int MediaCount
    {
        get => _media;
        set { if (_media == value) return; _media = value; Changed(nameof(MediaCount)); }
    }
    public int SubfolderCount
    {
        get => _subs;
        set { if (_subs == value) return; _subs = value; Changed(nameof(SubfolderCount)); }
    }
    public bool PhotosInside
    {
        get => _photosInside;
        set { if (_photosInside == value) return; _photosInside = value; Changed(nameof(PhotosInside)); }
    }
    public bool SearchStopped
    {
        get => _searchStopped;
        set { if (_searchStopped == value) return; _searchStopped = value; Changed(nameof(SearchStopped)); }
    }
    public bool Loaded
    {
        get => _loaded;
        set { if (_loaded == value) return; _loaded = value; Changed(nameof(Loaded)); }
    }
    public bool Cursor
    {
        get => _cursor;
        set { if (_cursor == value) return; _cursor = value; Changed(nameof(Cursor)); }
    }
    public string CoverPath
    {
        get => _coverPath;
        set { if (_coverPath == value) return; _coverPath = value; Changed(nameof(CoverPath)); }
    }
    // The big tile's photos, the big one first (0..3); the chip shows CoverPath alone.
    public string[] CoverPaths
    {
        get => _coverPaths;
        set
        {
            if (_coverPaths.AsSpan().SequenceEqual(value)) return;
            _coverPaths = value;
            Changed(nameof(CoverPaths));
        }
    }
    private string[] _coverPaths = [];
    public bool OtherFiles
    {
        get => _otherFiles;
        set { if (_otherFiles == value) return; _otherFiles = value; Changed(nameof(OtherFiles)); }
    }
    private bool _otherFiles;
    public string Status =>
        MediaViewer.Shared.FolderWords.Status(_loaded, _searchStopped, _media, _subs, _photosInside, _otherFiles);
    public event PropertyChangedEventHandler? PropertyChanged;
    private void Changed(string name) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeBrowseArgs
{
    public int FolderCursor;
    public int CanGoUp;
    public int CrumbsBytes;
    public int QueryBytes;
    public ulong CrumbsUtf8;
    public ulong QueryUtf8;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeShowArgs
{
    public int Visible;
    public int Width;
    public int Height;
    public int Y;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeFlagsArgs
{
    public int Flags;
    public int Sort;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeGalleryNavigationArgs
{
    public int Direction;
    public int Index;
}

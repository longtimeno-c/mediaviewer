// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using MediaViewer.Interop;
using Microsoft.UI;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using Windows.Graphics;
using Windows.UI;

namespace MediaViewer.Chrome;

/// <summary>
/// PR 9: the metadata pane (right) and the folder tree (left). Two islands that
/// float over the canvas like the gallery does; neither insets the swapchain, so
/// opening one never refits the photo or touches the present path (docs/design/12
/// 2026-09-24, the same call the macOS host made).
/// </summary>
/// <remarks>
/// Neither island reads a file. The pane shows three text tables native pushes in
/// from a record it already holds (<c>meta::summary_table</c> and friends) and
/// re-renders only when a new set arrives. The tree lists a folder's subfolders
/// on a worker task through the ABI's one directory read, never on the UI thread
/// (CLAUDE.md rule 1). Keys stay with the canvas: only the search box takes text.
/// </remarks>
public static partial class IslandHost
{
    internal const int PanelArgsSize = 24;
    internal const int MetaDataArgsSize = 96;
    internal const int MetaEditArgsSize = 24;
    private const int MetaFactWhere = 1 << 0;
    private const int MetaFactAltitude = 1 << 1;
    private const int MetaFactAiGenerated = 1 << 2;
    // #352: what the Summary's Location row may do (kMetaFactLocation* in chrome_host.h).
    private const int MetaFactLocationSet = 1 << 3;
    private const int MetaFactLocationClear = 1 << 4;
    private const int MetaFactLocationInOriginal = 1 << 5;

    private static DesktopWindowXamlSource? _metaPane;
    private static DesktopWindowXamlSource? _tree;
    private static bool _metaPaneVisible;
    private static bool _treeVisible;

    private const ChromeColour PanelBg = ChromeColour.PanelBg;

    // ---- geometry: native owns the maths, the island only moves --------------

    private static void MoveAt(DesktopWindowXamlSource? source, int x, int y, int width, int height)
    {
        if (source?.SiteBridge is null) return;
        source.SiteBridge.MoveAndResize(new RectInt32(
            Math.Max(x, 0), Math.Max(y, 0), Math.Max(width, 1), Math.Max(height, 1)));
    }

    public static int AttachPanels(IntPtr arg, int sizeBytes)
    {
        try
        {
            int hr = BeginAttach(arg, sizeBytes, out ChromeFilmstripArgs args, out IntPtr parent);
            if (hr != 0) return hr;

            // Parked below the client area with no content until first shown.
            // The metadata pane, then on the same right edge (one at a time) the
            // adjust pane (PR 11), the Jobs pane (PR 13 / 14) and the Edit
            // workspace heading the column (PR 29); the tree on the left.
            MoveAt(NewIsland(ref _metaPane, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            MoveAt(NewIsland(ref _tree, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            MoveAt(NewIsland(ref _adjustPane, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            MoveAt(NewIsland(ref _jobsPane, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            MoveAt(NewIsland(ref _editPane, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            // docs/plans/edit-refresh.md S2: the workspace's icon rail at the right edge.
            MoveAt(NewIsland(ref _editRail, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            // Issue #429: the page sidebar, on the tree's edge.
            MoveAt(NewIsland(ref _pageSidebar, parent, takeFocus: true), 0, args.ClientHeight, 1, 1);
            // #345: the AI badge, a small island of its own (IslandHost.AiBadge.cs).
            AttachAiBadge(parent, args.ClientHeight);
            _metaPaneVisible = false;
            _editPaneVisible = false;
            _editRailVisible = false;
            _treeVisible = false;
            _adjustPaneVisible = false;
            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine("chrome AttachPanels: {0}", ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int DetachPanels(IntPtr arg, int sizeBytes)
    {
        _ = arg;
        _ = sizeBytes;
        try
        {
            _metaPaneVisible = false;
            _treeVisible = false;
            _adjustPaneVisible = false;
            _jobsPaneVisible = false;
            _editPaneVisible = false;
            _editRailVisible = false;
            _jobsTimer?.Stop();
            DropMetaUi();
            DropJobsUi();
            DropTreeUi();
            DropAdjustUi();
            DropEditUi();
            DropRailUi();
            DropPageSidebarUi();
            DetachAiBadge();
            DisposeSource(ref _metaPane);
            DisposeSource(ref _tree);
            DisposeSource(ref _adjustPane);
            DisposeSource(ref _jobsPane);
            DisposeSource(ref _editPane);
            DisposeSource(ref _editRail);
            DisposeSource(ref _pageSidebar);
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    public static int ShowMetaPane(IntPtr arg, int sizeBytes) => ShowPanel(
        arg, sizeBytes, _metaPane, BuildMetaPane,
        onShown: () =>
        {
            _metaPaneVisible = true;
            AskSlotInfo();  // docs/design/25 PR 59: the add-ons' sections, only while it shows
        },
        onHidden: () =>
        {
            _metaPaneVisible = false;
            DropMetaUi();
            AskSlotInfo();  // closed: the sections go, nothing is asked
        });

    public static int ShowFolderTree(IntPtr arg, int sizeBytes) => ShowPanel(
        arg, sizeBytes, _tree, BuildTree,
        onShown: () => _treeVisible = true,
        onHidden: () =>
        {
            _treeVisible = false;
            DropTreeUi();
        });

    // Show is "move the bridge and build the tree", hide is "drop the tree and
    // park the bridge below the client area" — the gallery's rule, for the same
    // reason: a bridge left at 0,0 would eat the command bar's clicks.
    private static int ShowPanel(IntPtr arg, int sizeBytes, DesktopWindowXamlSource? source,
                                 Func<UIElement> build, Action onShown, Action onHidden)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < PanelArgsSize) return unchecked((int)0x80070057);
            if (source is null) return 1;
            ChromePanelArgs args = Marshal.PtrToStructure<ChromePanelArgs>(arg);
            ShowOrPark(source, args.Visible != 0, () => MoveAt(source, args.X, args.Y, args.Width, args.Height),
                       build, rebuild: false, onShown, onHidden);
            if (args.Visible == 0) return 0;
            // `I` / Ctrl+Shift+E focus the pane (docs/design/16): the first focusable
            // element takes it, arrows walk, and Esc returns to the canvas.
            if (args.Focus != 0)
            {
                source.NavigateFocus(new XamlSourceFocusNavigationRequest(
                    XamlSourceFocusNavigationReason.First));
            }
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // ---- small builders -------------------------------------------------------

    // size 0: the UI size (a default parameter must be a constant, and that one
    // follows the theme's type scale).
    private static TextBlock Text(string text, ChromeColour color, double size = 0,
                                  bool bold = false, int maxLines = 0)
    {
        var t = new TextBlock
        {
            Text = text,
            Foreground = Brush(color),
            FontFamily = UiFont,
            FontSize = size > 0 ? size : UiFontSize,
            TextWrapping = TextWrapping.Wrap,
        };
        if (bold) t.FontWeight = FontWeights.SemiBold;
        if (maxLines > 0) t.MaxLines = maxLines;
        return t;
    }

    // Off for the rest of the session once making a value selectable throws, so
    // one failure leaves plain text everywhere rather than a broken pane.
    private static bool _selectableTextOff;

    /// <summary>
    /// A metadata value that can be selected and copied, as the Mac's
    /// <c>.textSelection(.enabled)</c> (MetadataView.swift). A TextBlock with
    /// <c>IsTextSelectionEnabled</c>, not a read-only TextBox: TextBox fail-fasts
    /// in these islands (Shared\FakeInput.cs). What sank TextBox there is its
    /// default context flyout, a TextCommandBarFlyout this host cannot create;
    /// a selectable TextBlock's default context and selection flyouts are the
    /// same type, so both are replaced with a plain MenuFlyout (which loads here,
    /// MediaViewer.Ai.Chrome\PeopleGrid.cs) <em>before</em> selection is turned
    /// on, and the default is never asked for. The add-on alert's body
    /// (IslandHost.AddonAlert.cs) is the other selectable TextBlock in this host.
    /// Needs a Windows island check (#198): a fail-fast cannot be caught here.
    /// </summary>
    private static TextBlock Selectable(TextBlock t)
    {
        if (_selectableTextOff) return t;
        try
        {
            var menu = new MenuFlyout();
            var copy = new MenuFlyoutItem { Text = "Copy" };
            copy.Click += (_, _) => CopyTextBlock(t);
            var all = new MenuFlyoutItem { Text = "Select all" };
            all.Click += (_, _) =>
            {
                try { t.SelectAll(); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
            };
            menu.Items.Add(copy);
            menu.Items.Add(all);
            t.ContextFlyout = menu;
            t.SelectionFlyout = null;
            t.IsTextSelectionEnabled = true;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            _selectableTextOff = true;
            try
            {
                t.IsTextSelectionEnabled = false;
                t.ContextFlyout = null;
            }
            catch (Exception inner)
            {
                System.Diagnostics.Debug.WriteLine(inner);
            }
        }
        return t;
    }

    // The selection, or the whole value when nothing is selected (the menu's
    // Copy on an unselected value copies it, as the Mac's Copy does on a row).
    private static void CopyTextBlock(TextBlock t)
    {
        try
        {
            string text = t.SelectedText;
            if (string.IsNullOrEmpty(text)) text = t.Text;
            if (string.IsNullOrEmpty(text)) return;
            var package = new Windows.ApplicationModel.DataTransfer.DataPackage();
            package.SetText(text);
            Windows.ApplicationModel.DataTransfer.Clipboard.SetContent(package);
        }
        catch (Exception ex)
        {
            // Another process holding the clipboard: nothing is copied.
            System.Diagnostics.Debug.WriteLine(ex);
        }
    }

    // The Mac's xmark with its .help: an icon, a tooltip and an accessible
    // name rather than a bare "×" a screen reader cannot name.
    private static Button CloseButton(int command, string title)
    {
        var b = new Button
        {
            Content = new FontIcon { Glyph = Glyph.Close, FontFamily = IconFont, FontSize = TypeCaption, Foreground = Brush(Body) },
            Background = Brush(Colors.Transparent),
            BorderThickness = new Thickness(0),
            Padding = Pad(8, 6, 8, 6),
            IsTabStop = false,
            AllowFocusOnInteraction = false,
        };
        FlattenButton(b);
        SetIconTip(b, $"Close {title}");
        b.Click += (_, _) => Guarded(() => Send(command));
        return b;
    }

    private static Grid PanelShell(string title, int closeCommand, out Grid body)
    {
        var root = new Grid
        {
            Background = Brush(PanelBg),
            RequestedTheme = IslandTheme,
            // No XY focus navigation: FocusManager.TryMoveFocus fail-fasts in these
            // islands (0xC000027B), so the arrows are handled explicitly per pane.
        };
        // docs/plans/edit-refresh.md S2: a right pane's left border is the column's
        // edge (the accent at 2 DIP while hot or dragged, Notify). The folder
        // tree is on the left and has none.
        if (closeCommand != Command.FolderTree) PaintPaneEdge(root);
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        var header = new Grid { Padding = Pad(14, 10, 6, 6) };
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        header.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        header.Children.Add(Text(title, Title, UiFontSize, bold: true));
        Button close = CloseButton(closeCommand, title);
        Grid.SetColumn(close, 1);
        header.Children.Add(close);
        root.Children.Add(header);
        body = new Grid();
        Grid.SetRow(body, 1);
        root.Children.Add(body);
        ThemeField.Lay(root);
        // Issue #224: every pane (metadata, folder tree, adjust, jobs) is an
        // island over the canvas's WM_DROPFILES, so it takes a file drop too.
        WireFileDrop(root);
        return root;
    }

    // ==== metadata pane ========================================================

    private enum MetaTab { Summary, Tags, Streams }

    // PR 29: `RawValue` is the value in the form an edit takes; `Access` is
    // what an edit may do (meta::access_of): "e" set and remove, "s" set only
    // (into the XMP sidecar), "r" read-only.
    private sealed record TagRow(string Space, string Group, string Label, string Value, string Raw,
                                 string RawValue, string Access)
    {
        public bool Editable => Access is "e" or "s";
        public bool Removable => Access == "e";
        public string LockReason => Space switch
        {
            "container" => "Stored in the file's container; container tags are read-only",
            "computed" => "Worked out by the viewer, not stored in the file",
            "c2pa" => "Content Credentials are signed by their maker; shown as stated, never changed",
            "png_text" => "A PNG text chunk; shown, never rewritten",
            "icc" => "Part of the embedded colour profile",
            "xmp_raw" => "An XMP property read as written; it is shown, not edited here",
            _ => "Describes the file itself (size, layout, maker note); changing it would break the file",
        };
    }

    private static List<(string Label, string Value)> _metaSummary = new();
    private static List<TagRow> _metaTags = new();
    // #290: the record's provenance and position as the core decided them. The
    // summary's "Made with" row already shows the first two; these are for the
    // map (#344) and the AI badge (#345).
    private static string _metaMadeWith = "";
    // The summary's header: the described file's name (native shell::pane_file_name).
    private static string _metaFileName = "";
    private static bool _metaAiGenerated;
    private static (double Lat, double Lon, double? AltitudeM)? _metaWhere;
    private static int _metaLocationFacts;  // #352: MetaFactLocation*
    private static List<string> _metaStreamLines = new();
    private static string _metaLast = "";
    private static FakeInput? _metaSearch;
    private static ScrollViewer? _metaScroll;
    private static bool _metaLoading;
    private static bool _metaIsClip;
    private static MetaTab _metaTab = MetaTab.Summary;
    private static string _metaQuery = "";

    private static Border? _metaContent;
    // docs/design/20 "Craft rules": the tabs are one segmented row (equal
    // columns, the Mac's maxWidth .infinity tabs) over one wash that slides to
    // the chosen tab. No "reading…" beside them: a tab's own body says
    // "Reading…" while there is nothing yet (say it once).
    private static Grid? _metaTabs;
    private static Grid? _metaTabHost;
    private static Border? _metaTabMark;
    private static TranslateTransform? _metaTabSlide;
    private static Storyboard? _metaTabEase;
    private static int _metaTabDrawn = -1;

    // PR 29: which editor is open. Kept across a rebuild (a record landing,
    // a search keystroke) so typing is not lost; dropped on another item, on
    // Esc (native's DropDraft) and once an edit is sent.
    private static string? _metaEditingKey;  // a tag row's raw key
    private static string _metaDraft = "";
    private static bool _metaEditingDate;
    // #352: the Location editor (its text is _metaDraft), and the in-pane
    // confirmation before a blank save removes the location.
    private static bool _metaEditingLocation;
    private static bool _metaConfirmLocation;
    private static bool _metaAddingTag;
    private static bool _metaEditingComment;  // Ctrl+I: the user comment, through PR 12's writer
    private static bool _metaCommentAsked;    // Ctrl+I came before the record it edits
    private static string _metaComment = "";  // native's comment for the item, pending write included
    private static string _metaNewKey = "";
    private static string _metaNewValue = "";
    private static FakeInput? _metaFocusField;  // the field to focus once built

    private static void DropMetaUi()
    {
        _metaLast = "";
        _metaContent = null;
        _metaSlots = null;
        _metaSlotsHost = null;
        _metaTabs = null;
        _metaTabHost = null;
        _metaTabMark = null;
        _metaTabSlide = null;
        _metaTabEase?.Stop();
        _metaTabEase = null;
        _metaTabDrawn = -1;
        _metaEditorDrawn = null;
        _metaFadeEditor = false;
        _metaRevert = null;
        _metaFocusField = null;
        _metaCommentAsked = false;
        CancelMetaEdits();
    }

    private static void CancelMetaEdits()
    {
        _metaEditingKey = null;
        _metaEditingDate = false;
        _metaEditingLocation = false;
        _metaConfirmLocation = false;
        _metaAddingTag = false;
        _metaEditingComment = false;
        _metaDraft = "";
        _metaNewKey = "";
        _metaNewValue = "";
    }

    private static UIElement BuildMetaPane()
    {
        Grid root = PanelShell("Metadata", Command.MetadataPane, out Grid body);
        body.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        body.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

        // The Mac's tab row: 10 from the pane's edges, the tabs sharing the width.
        var bar = new Grid { Padding = Pad(10, 0, 10, 8) };
        _metaTabSlide = new TranslateTransform();
        _metaTabMark = new Border
        {
            Background = Brush(ChromeColour.PressedWash),
            CornerRadius = Corner(RadiusButton),
            HorizontalAlignment = HorizontalAlignment.Left,
            VerticalAlignment = VerticalAlignment.Stretch,
            RenderTransform = _metaTabSlide,
            IsHitTestVisible = false,
            Width = 0,
        };
        _metaTabs = new Grid { ColumnSpacing = Space(4) };
        _metaTabHost = new Grid();
        _metaTabHost.Children.Add(_metaTabMark);
        _metaTabHost.Children.Add(_metaTabs);
        _metaTabHost.SizeChanged += (_, _) =>
        {
            try { PlaceMetaTabMark(animate: false); }
            catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
        };
        bar.Children.Add(_metaTabHost);
        body.Children.Add(bar);

        _metaContent = new Border { BorderBrush = Brush(Hairline), BorderThickness = new Thickness(0, 1, 0, 0) };
        Grid.SetRow(_metaContent, 1);
        body.Children.Add(_metaContent);
        // docs/design/25 PR 59 (owner, 2026-10-12): the add-ons' sections (Places' label,
        // coordinates and map), placed by each tab's builder as the last items of its
        // scrolling content (WithSlotSections); shown, never collapsed.
        _metaSlots = new StackPanel();
        _metaSlotsHost = null;
        // A wider or narrower pane: the sections are asked again at the new width
        // (AskSlotInfo keys on width, so a height change asks nothing).
        _metaSlots.SizeChanged += (_, _) => AskSlotInfo();
        FillSlotSections();

        RenderMeta();
        return root;
    }

    private static readonly List<Button> MetaTabButtons = new();

    private static void RenderMeta(bool refocusTab = false)
    {
        if (_metaContent is null || _metaTabs is null) return;
        // The record arrives after the pane is shown and this rebuilds the tab bar:
        // if the keyboard was on a tab, it must still be on one afterwards, or the
        // arrows go nowhere until the next Tab.
        foreach (Button old in MetaTabButtons)
        {
            if (old.FocusState != FocusState.Unfocused) refocusTab = true;
        }
        // A still has no streams: fall back if the tab it was on went away.
        if (!_metaIsClip && _metaTab == MetaTab.Streams) _metaTab = MetaTab.Summary;

        _metaTabs.Children.Clear();
        _metaTabs.ColumnDefinitions.Clear();
        MetaTabButtons.Clear();
        AddMetaTab("Summary", MetaTab.Summary);
        AddMetaTab("All tags", MetaTab.Tags);
        if (_metaIsClip) AddMetaTab("Streams", MetaTab.Streams);
        PlaceMetaTabMark(animate: true);

        // An editor that has just opened (not one rebuilt because a record
        // landed) fades in; the first builder that draws it takes the flag.
        string? editor = _metaEditingDate ? "date"
            : _metaEditingLocation ? (_metaConfirmLocation ? "location-confirm" : "location")
            : _metaAddingTag ? "add"
            : _metaEditingComment ? "comment"
            : _metaEditingKey is { } key ? "tag:" + key
            : null;
        _metaFadeEditor = editor is not null && editor != _metaEditorDrawn;
        _metaEditorDrawn = editor;

        _metaFocusField = null;
        _metaRevert = null;
        _metaContent.Child = _metaTab switch
        {
            MetaTab.Tags => BuildTagTree(),
            MetaTab.Streams => BuildStreams(),
            _ => BuildSummary(),
        };
        // Choosing a tab from the keyboard rebuilds the bar; keep the keyboard on it.
        if (refocusTab)
        {
            int at = _metaTab == MetaTab.Summary ? 0 : _metaTab == MetaTab.Tags ? 1 : 2;
            if (at < MetaTabButtons.Count) MetaTabButtons[at].Focus(FocusState.Keyboard);
        }
        else
        {
            FocusMetaFieldSoon();
        }
    }

    // An editor that just opened takes the keyboard once it is in the tree.
    private static void FocusMetaFieldSoon()
    {
        FakeInput? field = _metaFocusField;
        if (field is null) return;
        field.Loaded += (_, _) =>
        {
            try
            {
                field.Focus(FocusState.Keyboard);
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
            }
        };
    }

    private static void AddMetaTab(string label, MetaTab tab)
    {
        bool on = _metaTab == tab;
        // The Mac's compact FlatButtonStyle tab: 14 pt, 8 / 5 padding, its column's
        // full width with the words centred. The chosen tab's wash is
        // _metaTabMark, under the row, so it can slide.
        var b = new Button
        {
            Content = new TextBlock
            {
                Text = label, FontFamily = UiFont, FontSize = TypeBody,
                Foreground = Brush(on ? Title : Body),
            },
            Background = Brush(Colors.Transparent),
            BorderThickness = new Thickness(0),
            Padding = Pad(8, 5, 8, 5),
            HorizontalAlignment = HorizontalAlignment.Stretch,
            HorizontalContentAlignment = HorizontalAlignment.Center,
            AllowFocusOnInteraction = false,
        };
        FlattenButton(b);
        int index = MetaTabButtons.Count;
        _metaTabs!.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        Grid.SetColumn(b, index);
        b.Click += (_, _) =>
        {
            _metaTab = tab;
            CancelMetaEdits();
            RenderMeta(refocusTab: true);
        };
        // Left / Right walk the tabs, Down drops into the tab's content. Explicit,
        // because directional focus alone did not cross the bar reliably.
        b.KeyDown += (_, e) =>
        {
            if (e.Key == Windows.System.VirtualKey.Right && index + 1 < MetaTabButtons.Count)
            {
                MetaTabButtons[index + 1].Focus(FocusState.Keyboard);
                e.Handled = true;
            }
            else if (e.Key == Windows.System.VirtualKey.Left && index > 0)
            {
                MetaTabButtons[index - 1].Focus(FocusState.Keyboard);
                e.Handled = true;
            }
            else if (e.Key == Windows.System.VirtualKey.Down && _metaTab == MetaTab.Tags)
            {
                _metaSearch?.Focus(FocusState.Keyboard);
                e.Handled = true;
            }
        };
        MetaTabButtons.Add(b);
        _metaTabs!.Children.Add(b);
    }

    // The chosen tab's wash under its column. A new choice slides it there
    // (150 ms, ease out: the Mac's matchedGeometryEffect); a resize, the first
    // draw and Windows' animations off place it at once.
    private static void PlaceMetaTabMark(bool animate)
    {
        if (_metaTabHost is not { } host || _metaTabMark is not { } mark || _metaTabSlide is not { } slide) return;
        int count = MetaTabButtons.Count;
        double width = host.ActualWidth;
        if (count == 0 || width <= 0) return;
        int at = Math.Min(count - 1, _metaTab == MetaTab.Summary ? 0 : _metaTab == MetaTab.Tags ? 1 : 2);
        double gap = Space(4);
        double column = Math.Max(0, (width - gap * (count - 1)) / count);
        double x = at * (column + gap);
        mark.Width = column;
        bool move = animate && _metaTabDrawn >= 0 && _metaTabDrawn != at && HostAnimationsEnabled();
        _metaTabDrawn = at;
        _metaTabEase?.Stop();
        _metaTabEase = null;
        double from = slide.X;
        slide.X = x;
        if (!move || Math.Abs(from - x) < 0.5) return;
        try
        {
            var travel = new DoubleAnimation
            {
                From = from,
                To = x,
                Duration = new Duration(TimeSpan.FromMilliseconds(150)),
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
            };
            Storyboard.SetTarget(travel, slide);
            Storyboard.SetTargetProperty(travel, "X");
            var board = new Storyboard();
            board.Children.Add(travel);
            board.Completed += (_, _) =>
            {
                // Hand the end back to the local value, so a later resize places it.
                if (_metaTabEase != board) return;
                _metaTabEase = null;
                board.Stop();
            };
            _metaTabEase = board;
            board.Begin();
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            _metaTabEase = null;
        }
    }

    // ---- motion: nothing pops (docs/design/20 "Craft rules") -----------------
    //
    // The pane is rebuilt from state, so an editor's rows are new elements:
    // they arrive with a short fade and a few DIPs of travel (150 ms, the Mac's
    // .opacity + .offset(y: -4) transition) and leave with the rebuild. Only a
    // panel built for that purpose (never a button, whose opacity FlattenButton
    // owns for its disabled dim) is faded. With Windows' animations off nothing moves.
    private static string? _metaEditorDrawn;
    private static bool _metaFadeEditor;

    private static void Appear(FrameworkElement e, double rise = 4)
    {
        if (!HostAnimationsEnabled()) return;
        var shift = new TranslateTransform { Y = -rise };
        e.RenderTransform = shift;
        e.Opacity = 0;
        void Run(object sender, RoutedEventArgs args)
        {
            e.Loaded -= Run;
            try
            {
                var fade = new DoubleAnimation
                {
                    From = 0, To = 1,
                    Duration = new Duration(TimeSpan.FromMilliseconds(150)),
                    EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
                };
                Storyboard.SetTarget(fade, e);
                Storyboard.SetTargetProperty(fade, "Opacity");
                var travel = new DoubleAnimation
                {
                    From = -rise, To = 0,
                    Duration = new Duration(TimeSpan.FromMilliseconds(150)),
                    EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
                };
                Storyboard.SetTarget(travel, shift);
                Storyboard.SetTargetProperty(travel, "Y");
                var board = new Storyboard();
                board.Children.Add(fade);
                board.Children.Add(travel);
                board.Completed += (_, _) =>
                {
                    // The end becomes the local value; the board lets go of it.
                    e.Opacity = 1;
                    shift.Y = 0;
                    board.Stop();
                };
                board.Begin();
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
                e.Opacity = 1;
                shift.Y = 0;
            }
        }
        e.Loaded += Run;
    }

    // An editor's own rows, once, when it opens.
    private static void AppearIfNew(FrameworkElement e)
    {
        if (!_metaFadeEditor) return;
        _metaFadeEditor = false;
        Appear(e);
    }

    // A word that changes in place (a job's state) crossfades in its own slot.
    private static void Refade(UIElement e)
    {
        if (!HostAnimationsEnabled()) return;
        try
        {
            var fade = new DoubleAnimation
            {
                From = 0.2, To = 1,
                Duration = new Duration(TimeSpan.FromMilliseconds(150)),
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
            };
            Storyboard.SetTarget(fade, e);
            Storyboard.SetTargetProperty(fade, "Opacity");
            var board = new Storyboard();
            board.Children.Add(fade);
            board.Completed += (_, _) =>
            {
                e.Opacity = 1;
                board.Stop();
            };
            board.Begin();
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            e.Opacity = 1;
        }
    }

    // The summary's label column: the Mac's 100-wide labels (MetadataView.swift),
    // and the 10 DIP gap before the values (the Mac's HStack spacing). An
    // editor's rows start on the value column's edge.
    private const double MetaLabelWidth = 100;
    private static double MetaColumnGap => Space(10);
    private static Thickness MetaValueInset => new(MetaLabelWidth + MetaColumnGap, 0, 0, 0);

    private static Grid MetaRowGrid()
    {
        var row = new Grid { ColumnSpacing = MetaColumnGap };
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(MetaLabelWidth) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        return row;
    }

    // A small flat button for the pane's editors (the Edit workspace's look).
    private static Button MetaButton(string label, Action click, string? tip = null, bool enabled = true)
    {
        Button b = EditButton(label, click, tip: tip);
        b.IsEnabled = enabled;
        return b;
    }

    // An editor's Save: the selected wash at rest (the Mac's
    // FlatButtonStyle(selected: true)), a surface whose edge meets the field's.
    private static Button MetaSave(Action click)
    {
        Button b = MetaButton("Save", click, tip: "Enter");
        SetSelected(b, true);
        return b;
    }

    // A row's own action (Edit, Remove, Revert all): quiet, the body colour at
    // 12, so the tag and its value stay the heaviest marks (the Mac's QuietButton).
    private static Button MetaQuiet(string label, Action click, string? tip = null, bool enabled = true,
                                    string? name = null)
    {
        Button b = QuietButton(label, click);
        b.IsEnabled = enabled;
        if (tip is not null) ToolTipService.SetToolTip(b, tip);
        if (name is not null) AutomationProperties_SetName(b, name);
        return b;
    }

    // PR 29: tag edits go to native as parked lines; one Send is one queued write.
    private static void SendTagEdits(IEnumerable<(string Key, string? Value)> edits)
    {
        var sb = new System.Text.StringBuilder();
        foreach ((string key, string? value) in edits)
        {
            if (key.Length == 0) continue;
            // Tabs and newlines are the wire's separators; a one-line field has none.
            string v = (value ?? "").Replace('\t', ' ').Replace('\r', ' ').Replace('\n', ' ');
            sb.Append(value is null ? "R\t" + key : "S\t" + key + "\t" + v).Append('\n');
        }
        if (sb.Length == 0) return;
        _treePending = sb.ToString();
        Send(Command.MetaTags);
    }

    // A field the file does not have shows as a dash; nothing here is an error.
    private static UIElement BuildSummary()
    {
        if (_metaSummary.Count == 0)
        {
            var empty = new Border
            {
                Padding = Pad(14),
                Child = Text(_metaLoading ? "Reading…" : "Nothing selected", Body),
            };
            return new ScrollViewer { Content = WithSlotSections(empty), VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
        }
        // The Mac's card: 8 between rows, 14 all round.
        var rows = new StackPanel { Spacing = Space(8), Padding = Pad(14) };
        if (_metaFileName.Length > 0) rows.Children.Add(BuildFileNameHeader(rows));
        if (BuildPrivacyStrip() is FrameworkElement privacy) rows.Children.Add(privacy);  // #604
        foreach ((string label, string value) in _metaSummary)
        {
            if (IsDateRow(label))
            {
                rows.Children.Add(BuildDateRow(label, value));
                continue;
            }
            if (label == "Location")
            {
                rows.Children.Add(BuildLocationRow(value));
                continue;
            }
            if (label == "Label")
            {
                rows.Children.Add(BuildLabelRow(value));
                continue;
            }
            Grid row = MetaRowGrid();
            row.Children.Add(Text(label, Body, TypeBody));
            TextBlock v = Text(value.Length == 0 ? "—" : value, value.Length == 0 ? ChromeColour.Disabled : Title, TypeBody);
            if (value.Length > 0) Selectable(v);
            Grid.SetColumn(v, 1);
            row.Children.Add(v);
            rows.Children.Add(row);
        }
        rows.Children.Add(new Border { Height = 1, Background = Brush(Hairline), Margin = Pad(0, 4, 0, 4) });
        var foot = new Grid { ColumnSpacing = Space(8) };
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock hint = Text("Edit any tag under All tags.", Body, TypeCaption);
        hint.VerticalAlignment = VerticalAlignment.Center;
        foot.Children.Add(hint);
        _metaRevert = MetaQuiet("Revert all", () => Send(Command.MetaRevert),
                                tip: "Put every tag back to how this file was before this session's first change",
                                enabled: _metaCanRevert);
        Grid.SetColumn(_metaRevert, 1);
        foot.Children.Add(_metaRevert);
        rows.Children.Add(foot);
        return new ScrollViewer { Content = WithSlotSections(rows), VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
    }

    // The file the card describes, as the Edit pane names it (owner, 2026-12-22):
    // one line, cut in the middle (the Mac's .truncationMode(.middle)) so a
    // camera's number and the extension stay, cut again when the pane's width
    // moves; the whole name in the tooltip. Not selectable: a copy would take
    // the cut text.
    private static TextBlock BuildFileNameHeader(StackPanel card)
    {
        string full = _metaFileName;
        TextBlock name = Text(full, Title, UiFontSize - 1, maxLines: 1);
        name.TextWrapping = TextWrapping.NoWrap;
        name.TextTrimming = TextTrimming.CharacterEllipsis;  // if a measure cannot run
        name.Margin = Pad(0, 0, 0, 2);
        ToolTipService.SetToolTip(name, full);
        AutomationProperties_SetName(name, "File name: " + full);
        card.SizeChanged += (_, e) =>
        {
            SetMiddleTrimmed(name, full, e.NewSize.Width - card.Padding.Left - card.Padding.Right);
            AutomationProperties_SetName(name, "File name: " + full);
        };
        return name;
    }

    // Issue #207: the colour label, XMP xmp:Label, in Lightroom's words. A swatch
    // per label sets it (the same one again clears it, as the 6-9 keys do);
    // Clear removes it. One tag edit, through the same checked writer.
    private static readonly (string Name, Color Colour)[] LabelSwatches =
    {
        ("Red", Color.FromArgb(255, 0xE5, 0x48, 0x4D)),
        ("Yellow", Color.FromArgb(255, 0xF2, 0xC1, 0x2E)),
        ("Green", Color.FromArgb(255, 0x3C, 0xB3, 0x71)),
        ("Blue", Color.FromArgb(255, 0x3B, 0x82, 0xF6)),
        ("Purple", Color.FromArgb(255, 0x9B, 0x5D, 0xE5)),
    };
    private const string LabelTag = "Xmp.xmp.Label";

    private static UIElement BuildLabelRow(string value)
    {
        // The other rows' grid (it was 96 wide here, so its value sat 4 DIP off
        // the column) and their 14 DIP type.
        Grid row = MetaRowGrid();
        TextBlock name = Text("Label", Body, TypeBody);
        name.VerticalAlignment = VerticalAlignment.Center;
        row.Children.Add(name);
        TextBlock v = Text(value.Length == 0 ? "—" : value, value.Length == 0 ? ChromeColour.Disabled : Title, TypeBody);
        if (value.Length > 0) Selectable(v);
        v.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(v, 1);
        row.Children.Add(v);
        var swatches = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6) };
        foreach ((string label, Color colour) in LabelSwatches)
        {
            bool on = string.Equals(label, value, StringComparison.OrdinalIgnoreCase);
            // The fill alone marks a swatch; the one set wears a check, not a
            // ring (an outline means keyboard focus). Under the pointer it keeps
            // its own colour, one step of it, never Windows' grey.
            Color ink = label == "Yellow" ? Color.FromArgb(191, 0, 0, 0) : Colors.White;
            var dot = new Button
            {
                Width = 16,
                Height = 16,
                Padding = new Thickness(0),
                MinWidth = 0,
                MinHeight = 0,
                CornerRadius = new CornerRadius(8),  // a circle: half of 16, not a theme radius
                Background = Brush(colour),
                BorderThickness = new Thickness(0),
                IsEnabled = _metaCanEdit,
                Content = on
                    ? new FontIcon { Glyph = "", FontFamily = IconFont, FontSize = 9, Foreground = new SolidColorBrush(ink) }
                    : null,
            };
            dot.Resources["ButtonBackgroundPointerOver"] = new SolidColorBrush(colour) { Opacity = 0.85 };
            dot.Resources["ButtonBackgroundPressed"] = new SolidColorBrush(colour) { Opacity = 0.7 };
            dot.Resources["ButtonBackgroundDisabled"] = new SolidColorBrush(colour) { Opacity = 0.4 };
            foreach (string key in new[] { "ButtonBorderBrush", "ButtonBorderBrushPointerOver",
                                           "ButtonBorderBrushPressed", "ButtonBorderBrushDisabled" })
                dot.Resources[key] = Brush(Colors.Transparent);
            string target = label;
            dot.Click += (_, _) => SendTagEdits(new[] { (LabelTag, on ? (string?)null : target) });
            ToolTipService.SetToolTip(dot, on ? "Clear the " + label.ToLowerInvariant() + " label" : label);
            AutomationProperties_SetName(dot, on ? "Clear label" : "Label " + label.ToLowerInvariant());
            swatches.Children.Add(dot);
        }
        Grid.SetColumn(swatches, 2);
        row.Children.Add(swatches);
        return row;
    }

    // #415: Summary's one date row (native meta::summary_date). Without a
    // capture stamp it is a fallback — Created, Signed at or File created —
    // which is not when the picture was taken, so Edit opens an empty Date
    // taken field and nothing is written unless a date is typed.
    private static bool IsDateRow(string label) =>
        label is "Date taken" or "Created" or "Signed at" or "File created";

    // PR 29: the date taken moves every capture-time tag together (native's
    // write_fields::date_taken), so no reader sees two dates.
    private static UIElement BuildDateRow(string rowLabel, string value)
    {
        bool taken = rowLabel == "Date taken";
        var col = new StackPanel { Spacing = Space(6) };
        Grid row = MetaRowGrid();
        TextBlock label = Text(_metaEditingDate ? "Date taken" : rowLabel, Body, TypeBody);
        label.VerticalAlignment = VerticalAlignment.Center;
        row.Children.Add(label);
        if (_metaEditingDate)
        {
            // Not a TextBox: that control fail-fasts in these islands (see FakeInput).
            var box = new FakeInput("YYYY-MM-DD HH:MM:SS");
            box.SetText(_metaDraft);
            box.Changed += () => _metaDraft = box.Text;
            box.Submitted += () => SaveMetaDate(box.Text);
            AutomationProperties_SetName(box, "Date taken, year month day hours minutes seconds");
            Grid.SetColumn(box, 1);
            Grid.SetColumnSpan(box, 2);
            row.Children.Add(box);
            _metaFocusField = box;
            col.Children.Add(row);
            var actions = Row(
                MetaSave(() => SaveMetaDate(_metaDraft)),
                MetaButton("Remove", () =>
                {
                    CancelMetaEdits();
                    Send(Command.MetaDate, 1);
                    RenderMeta();
                }, tip: "Remove every date-taken tag", enabled: taken && value.Length > 0),
                MetaButton("Cancel", () =>
                {
                    CancelMetaEdits();
                    RenderMeta();
                }, tip: "Esc"));
            // Save's surface starts on the field's edge (the Mac's MetadataView).
            actions.Spacing = Space(6);
            actions.Margin = MetaValueInset;
            AppearIfNew(actions);
            col.Children.Add(actions);
            return col;
        }
        TextBlock v = Text(value.Length == 0 ? "—" : value, value.Length == 0 ? ChromeColour.Disabled : Title, TypeBody);
        if (value.Length > 0) Selectable(v);
        v.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(v, 1);
        row.Children.Add(v);
        Button edit = MetaQuiet("Edit", () =>
        {
            CancelMetaEdits();
            _metaEditingDate = true;
            _metaDraft = !taken ? "" : value.Length >= 19 ? value[..19] : value;
            RenderMeta();
        }, tip: taken ? "Change when this was taken; every date tag in the file moves together"
                      : "Set when this was taken; the date shown is not written", enabled: _metaCanEdit,
           name: "Edit date taken");
        Grid.SetColumn(edit, 2);
        row.Children.Add(edit);
        col.Children.Add(row);
        return col;
    }

    // ==== #352 (owner, 2026-10-12): the Location editor ========================
    //
    // Edit opens a field with the coordinates; the core reads the text on every
    // keystroke (MetaNative.ParseLocation, ABI mv_meta_parse_location) for the
    // preview line, and again natively when it is sent ("L\ttext" on MetaTags).
    // A blank save removes the location, after an in-pane confirmation: a
    // ContentDialog is a top-level-window control, and this pane is an island
    // (the Settings / Add-ons confirmations are in-pane for the same reason).
    // While the confirmation is up the pane reports text focus, so native hands
    // it Enter, Space and Tab and turns Esc into DropDraft: Esc = Cancel, which
    // closes the confirmation only (SetMetaEdit returns S_FALSE and native keeps
    // the keyboard in the pane); the next Esc leaves the field.

    private static bool LocationCanClear => (_metaLocationFacts & MetaFactLocationClear) != 0;

    private static string LocationStartText() => _metaWhere is { } w
        ? w.Lat.ToString("0.######", System.Globalization.CultureInfo.InvariantCulture) + ", " +
          w.Lon.ToString("0.######", System.Globalization.CultureInfo.InvariantCulture)
        : "";

    // One line under the field: the point Save writes, or why it will not.
    private static (string Text, bool Error) LocationNote(string draft)
    {
        (uint kind, _, _, string message) = MetaNative.ParseLocation(draft);
        if (kind == MetaNative.LocationPoint) return ("→ " + message, false);
        if (kind == MetaNative.LocationInvalid) return (message, true);
        if (LocationCanClear) return ("Saving an empty field removes the location", false);
        if ((_metaLocationFacts & MetaFactLocationInOriginal) != 0)
        {
            return ("This file's own location is in the original, which is never rewritten: change it, not remove it",
                    true);
        }
        return ("Enter latitude and longitude, e.g. 38.7979, -9.3907", false);
    }

    private static UIElement BuildLocationRow(string value)
    {
        var col = new StackPanel { Spacing = Space(6) };
        Grid row = MetaRowGrid();
        TextBlock label = Text("Location", Body, TypeBody);
        label.VerticalAlignment = VerticalAlignment.Center;
        row.Children.Add(label);
        if (_metaEditingLocation)
        {
            // Not a TextBox: that control fail-fasts in these islands (see FakeInput).
            var box = new FakeInput("38.7979, -9.3907");
            box.SetText(_metaDraft);
            AutomationProperties_SetName(box, "Location, latitude and longitude");
            Grid.SetColumn(box, 1);
            Grid.SetColumnSpan(box, 2);
            row.Children.Add(box);
            col.Children.Add(row);

            // The note under the field, on the value column's edge: an error
            // wears Segoe's warning glyph and the status red (the Mac's
            // exclamationmark.triangle.fill and systemRed), not a typed "⚠".
            var red = new SolidColorBrush(Color.FromArgb(255, 0xE5, 0x48, 0x4D));
            // A grid, not a horizontal stack, so a long reason wraps in the pane.
            var noteRow = new Grid { ColumnSpacing = Space(4), Margin = MetaValueInset };
            noteRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            noteRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            var warn = new FontIcon
            {
                Glyph = "", FontFamily = IconFont, FontSize = 11, Foreground = red,
                VerticalAlignment = VerticalAlignment.Top,
                Margin = Pad(0, 2, 0, 0),
            };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetAccessibilityView(
                warn, Microsoft.UI.Xaml.Automation.Peers.AccessibilityView.Raw);
            TextBlock note = Text("", Body, TypeCaption);
            Grid.SetColumn(note, 1);
            noteRow.Children.Add(warn);
            noteRow.Children.Add(note);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetLiveSetting(
                note, Microsoft.UI.Xaml.Automation.Peers.AutomationLiveSetting.Polite);
            void Refresh()
            {
                (string text, bool error) = LocationNote(_metaDraft);
                note.Text = text;
                note.Foreground = error ? red : Brush(Body);
                warn.Visibility = error ? Visibility.Visible : Visibility.Collapsed;
                noteRow.ColumnSpacing = error ? Space(4) : 0;  // no glyph: the words on the column's edge
                AutomationProperties_SetName(note, error ? "Error: " + text : text);
            }
            Refresh();
            box.Changed += () =>
            {
                try
                {
                    _metaDraft = box.Text;
                    Refresh();
                }
                catch (Exception ex)
                {
                    System.Diagnostics.Debug.WriteLine(ex);  // never out of a XAML event
                }
            };

            if (_metaConfirmLocation)
            {
                col.Children.Add(noteRow);
                FrameworkElement confirm = BuildLocationConfirm();
                AppearIfNew(confirm);
                col.Children.Add(confirm);
                return col;
            }
            box.Submitted += () => SaveMetaLocation(_metaDraft);
            var actions = Row(
                MetaSave(() => SaveMetaLocation(_metaDraft)),
                MetaButton("Cancel", () =>
                {
                    CancelMetaEdits();
                    RenderMeta();
                }, tip: "Esc"));
            actions.Spacing = Space(6);
            actions.Margin = MetaValueInset;
            // The note and the buttons arrive together, as one group.
            var extras = new StackPanel { Spacing = Space(6) };
            extras.Children.Add(noteRow);
            extras.Children.Add(actions);
            AppearIfNew(extras);
            col.Children.Add(extras);
            _metaFocusField = box;
            return col;
        }
        TextBlock v = Text(value.Length == 0 ? "—" : value, value.Length == 0 ? ChromeColour.Disabled : Title, TypeBody);
        if (value.Length > 0) Selectable(v);
        v.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(v, 1);
        row.Children.Add(v);
        bool canSet = _metaCanEdit && (_metaLocationFacts & MetaFactLocationSet) != 0;
        string tip = !canSet
            ? "This item cannot be written"
            : (_metaLocationFacts & MetaFactLocationInOriginal) != 0
                ? "Change where this was taken. The original keeps its own; the new one goes in the XMP sidecar, which wins"
                : "Change or remove where this was taken (decimal or degrees, minutes, seconds)";
        Button edit = MetaQuiet("Edit", () =>
        {
            CancelMetaEdits();
            _metaEditingLocation = true;
            _metaDraft = LocationStartText();
            RenderMeta();
        }, tip: tip, enabled: canSet, name: "Edit location");
        Grid.SetColumn(edit, 2);
        row.Children.Add(edit);
        col.Children.Add(row);
        return col;
    }

    // The confirmation's second line; the Mac says the same (MetadataView.swift).
    private const string RemoveLocationMessage =
        "Revert all can bring it back until you quit MediaViewer. It also undoes your other changes to this file.";

    // "Remove location from this file?" in the pane. Cancel is first and takes
    // the keyboard: Enter on it cancels, and Remove must be chosen.
    private static FrameworkElement BuildLocationConfirm()
    {
        var box = new StackPanel
        {
            Spacing = Space(8),
            Padding = Pad(12),
            Margin = MetaValueInset,
            Background = Brush(ChromeColour.Surface),
            CornerRadius = Corner(8),
        };
        // The pane's sizes: a 14 DIP question one weight step over a 13 DIP line.
        box.Children.Add(Text("Remove location from this file?", Title, TypeBody, bold: true));
        // Revert all restores every tag as it was before this session's first
        // write to the file, until the app quits (meta::revert, docs/design/06).
        box.Children.Add(Text(RemoveLocationMessage, Body, TypeSmall));
        AutomationProperties_SetName(box, "Remove location from this file? " + RemoveLocationMessage);
        Button cancel = MetaButton("Cancel", () =>
        {
            _metaConfirmLocation = false;
            RenderMeta();
        }, tip: "Esc");
        AutomationProperties_SetName(cancel, "Cancel, keep the location");
        Button remove = MetaButton("Remove", () =>
        {
            CancelMetaEdits();
            SendLocation("");
            RenderMeta();
        }, tip: "Remove every GPS tag from this file");
        AutomationProperties_SetName(remove, "Remove location");
        // Flat buttons with no surface at rest: pulled back by their inset so
        // Cancel's words line up with the question's.
        StackPanel buttons = Row(cancel, remove);
        buttons.Margin = new Thickness(-Space(8), 0, 0, 0);
        box.Children.Add(buttons);
        cancel.Loaded += (_, _) =>
        {
            try
            {
                cancel.Focus(FocusState.Keyboard);
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
            }
        };
        return box;
    }

    private static void SaveMetaLocation(string text)
    {
        (uint kind, double lat, double lon, _) = MetaNative.ParseLocation(text);
        if (kind == MetaNative.LocationInvalid) return;  // the note already says why
        if (kind == MetaNative.LocationBlank)
        {
            if (!LocationCanClear) return;
            _metaConfirmLocation = true;
            RenderMeta();
            return;
        }
        // Unchanged: no write, as an unchanged comment makes none. The starting
        // text is rounded to 6 decimals, so saving it untouched must not count as
        // an edit of a position the file holds more precisely.
        bool untouched = _metaWhere is not null && text.Trim() == LocationStartText();
        bool same = untouched ||
                    (_metaWhere is { } w && Math.Abs(w.Lat - lat) < 1e-9 && Math.Abs(w.Lon - lon) < 1e-9);
        CancelMetaEdits();
        if (!same) SendLocation(text);
        RenderMeta();
    }

    // Native reads the text again (main.cpp location_change); blank removes.
    private static void SendLocation(string text)
    {
        _treePending = "L\t" + text.Replace('\t', ' ').Replace('\r', ' ').Replace('\n', ' ') + "\n";
        Send(Command.MetaTags);
    }

    private static void SaveMetaDate(string text)
    {
        CancelMetaEdits();
        _treePending = text.Trim();
        Send(Command.MetaDate, 0);
        RenderMeta();
    }

    // The full tree: every EXIF / IPTC / XMP / container tag, grouped, with a
    // search box over label, value and the untranslated key. PR 29: each tag the
    // file allows can be edited or removed, and a tag can be added; a lock
    // marks the rows that describe the file itself.
    private static UIElement BuildTagTree()
    {
        var host = new Grid();
        host.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        host.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        host.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

        // Not a TextBox: that control fail-fasts in these islands (see FakeInput).
        var top = new Grid { Margin = Pad(10), ColumnSpacing = Space(6) };
        top.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        top.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var search = new FakeInput("Search tags and values");
        search.SetText(_metaQuery);
        _metaSearch = search;
        _metaScroll = null;
        top.Children.Add(search);
        Button add = MetaButton("Add tag", () =>
        {
            CancelMetaEdits();
            _metaAddingTag = true;
            RenderMeta();
        }, tip: "Add a tag by its key, e.g. Xmp.dc.subject or Exif.Image.Artist", enabled: _metaCanEdit);
        Grid.SetColumn(add, 1);
        top.Children.Add(add);
        host.Children.Add(top);

        if (_metaAddingTag)
        {
            var form = new StackPanel { Spacing = Space(6), Padding = Pad(10, 0, 10, 10) };
            var key = new FakeInput("Key (Xmp.dc.subject)");
            key.SetText(_metaNewKey);
            AutomationProperties_SetName(key, "New tag key");
            var value = new FakeInput("Value");
            value.SetText(_metaNewValue);
            // Add waits for a key and a value, as on the Mac (AddMetaTag
            // refuses either empty, so an enabled button did nothing).
            Button addButton = MetaButton("Add", AddMetaTag);
            void UpdateAdd() => addButton.IsEnabled = _metaNewKey.Trim().Length > 0 && _metaNewValue.Length > 0;
            key.Changed += () => { _metaNewKey = key.Text; UpdateAdd(); };
            value.Changed += () => { _metaNewValue = value.Text; UpdateAdd(); };
            UpdateAdd();
            AutomationProperties_SetName(value, "New tag value");
            key.Submitted += () => value.Focus(FocusState.Keyboard);
            key.MoveDown += () => value.Focus(FocusState.Keyboard);
            value.Submitted += AddMetaTag;
            form.Children.Add(key);
            form.Children.Add(value);
            StackPanel formButtons = Row(addButton, MetaButton("Cancel", () =>
            {
                CancelMetaEdits();
                RenderMeta();
            }, tip: "Esc"));
            formButtons.Spacing = Space(6);
            form.Children.Add(formButtons);
            AppearIfNew(form);
            Grid.SetRow(form, 1);
            host.Children.Add(form);
            _metaFocusField = key;
        }
        else if (_metaEditingComment)
        {
            StackPanel form = BuildCommentForm();
            AppearIfNew(form);
            Grid.SetRow(form, 1);
            host.Children.Add(form);
        }

        // #290: every row, virtualised. An ItemsRepeater realises only the rows near
        // the viewport, so a 2 000-tag file opens and scrolls without building 2 000
        // cells (the 400-row cap is gone). Not a ListView: clearing and refilling a
        // ListView of elements from a key event fail-fasts in these islands; a search
        // here replaces the repeater's ItemsSource with a new list instead.
        var list = new ItemsRepeater
        {
            Layout = new StackLayout(),
            ItemTemplate = new TagListFactory(),
            Margin = Pad(10, 0, 10, 10),
        };
        var scroll = new ScrollViewer
        {
            Content = WithSlotSections(list),  // Fill() clears `list` only
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
        };
        Grid.SetRow(scroll, 2);
        host.Children.Add(scroll);
        _metaScroll = scroll;
        search.MoveDown += () => scroll.ChangeView(null, scroll.VerticalOffset + 90, null);
        search.PreviewKeyDown += (_, e) =>
        {
            if (e.Key != Windows.System.VirtualKey.Up) return;
            if (scroll.VerticalOffset > 0) scroll.ChangeView(null, Math.Max(0, scroll.VerticalOffset - 90), null);
            else if (MetaTabButtons.Count > 1) MetaTabButtons[1].Focus(FocusState.Keyboard);
            e.Handled = true;
        };

        void Fill()
        {
            var items = new List<object>();
            if (_metaTags.Count == 0)
            {
                items.Add(new TagListNote(_metaLoading ? "Reading…" : "No metadata in this file"));
                list.ItemsSource = items;
                return;
            }
            string needle = _metaQuery.Trim();
            string? group = null;
            foreach (TagRow t in _metaTags)
            {
                if (needle.Length > 0 &&
                    !t.Label.Contains(needle, StringComparison.OrdinalIgnoreCase) &&
                    !t.Value.Contains(needle, StringComparison.OrdinalIgnoreCase) &&
                    !t.Raw.Contains(needle, StringComparison.OrdinalIgnoreCase)) continue;
                if (t.Group != group)
                {
                    group = t.Group;
                    items.Add(new TagListHeader(group));
                }
                items.Add(t);
            }
            if (items.Count == 0) items.Add(new TagListNote("No tag matches"));
            list.ItemsSource = items;
        }

        // Debounced like file search (~70 ms) so a typed word filters once, not once
        // per letter. Clearing the box is immediate.
        _metaSearchDebounce?.Stop();
        _metaFill = Fill;
        search.Changed += () =>
        {
            _metaQuery = search.Text;
            _metaSearchDebounce ??= CreateMetaSearchDebounce();
            _metaSearchDebounce?.Stop();
            if (_metaQuery.Trim().Length == 0 || _metaSearchDebounce is null)
            {
                Fill();
                return;
            }
            _metaSearchDebounce.Start();
        };
        // Bind once the repeater is in a XamlRoot: setting ItemsSource on an
        // unparented repeater is the native AV in set_ItemsSource that the
        // filmstrip and gallery hit (IslandHost.Filmstrip.cs BuildFilmstrip).
        list.Loaded += (_, _) => Fill();
        return host;
    }

    // #290: the All tags list's items besides TagRow, and the factory the
    // ItemsRepeater asks for a cell when a row scrolls into view.
    private sealed record TagListHeader(string Group);
    private sealed record TagListNote(string Text);

    private sealed partial class TagListFactory : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args)
        {
            switch (args.Data)
            {
                case TagRow t:
                    return BuildTagCell(t);
                case TagListHeader h:
                {
                    // The Mac's List section header: regular, not bold (issue #198).
                    var header = Text(h.Group, Body, TypeBody);
                    header.Margin = Pad(0, 10, 0, 2);
                    return header;
                }
                case TagListNote n:
                    return Text(n.Text, Body, TypeBody);
                default:
                    return new Grid();
            }
        }

        // Cells carry per-row editing state, so they are rebuilt, not reused.
        public void RecycleElement(ElementFactoryRecycleArgs args) { }
    }

    private static Action? _metaFill;
    private static Microsoft.UI.Dispatching.DispatcherQueueTimer? _metaSearchDebounce;

    private static Microsoft.UI.Dispatching.DispatcherQueueTimer? CreateMetaSearchDebounce()
    {
        Microsoft.UI.Dispatching.DispatcherQueueTimer? timer = _dispatcher?.DispatcherQueue.CreateTimer();
        if (timer is null) return null;
        timer.IsRepeating = false;
        timer.Interval = TimeSpan.FromMilliseconds(70);
        timer.Tick += (_, _) =>
        {
            try { _metaFill?.Invoke(); }
            catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
        };
        return timer;
    }

    private static UIElement BuildTagCell(TagRow t)
    {
        // A background so the whole row, not only its label, takes the hover
        // that shows the untranslated key (the Mac's .help on the row).
        // The tag's name over its value, 4 DIP apart; 4 DIP of padding above and
        // below keep the next tag further off than its value is (the Mac's row).
        var cell = new StackPanel { Padding = Pad(0, 4, 0, 4), Spacing = Space(4), Background = Brush(Colors.Transparent) };
        var head = new Grid { ColumnSpacing = Space(8) };
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock label = Text(t.Label, Title, TypeBody);
        label.VerticalAlignment = VerticalAlignment.Center;
        head.Children.Add(label);
        bool editing = _metaEditingKey == t.Raw;
        if (!t.Editable)
        {
            // Segoe Fluent's lock; the reason is one hover away and read aloud.
            var glyph = new FontIcon
            {
                Glyph = "",
                FontFamily = IconFont,
                FontSize = 11,
                Foreground = Brush(Body),
                VerticalAlignment = VerticalAlignment.Center,
            };
            ToolTipService.SetToolTip(glyph, t.LockReason);
            AutomationProperties_SetName(glyph, "Read-only: " + t.LockReason);
            Grid.SetColumn(glyph, 1);
            head.Children.Add(glyph);
        }
        else if (!editing)
        {
            // Quiet actions: the tag and its value are the heaviest marks.
            Button edit = MetaQuiet("Edit", () =>
            {
                CancelMetaEdits();
                _metaEditingKey = t.Raw;
                _metaDraft = t.RawValue;
                RenderMeta();
            }, tip: t.Access == "s" ? "Saved to the XMP sidecar; the original is never rewritten" : "Edit this tag",
               enabled: _metaCanEdit, name: "Edit " + t.Label);
            var buttons = Row(edit);
            if (t.Removable)
            {
                Button remove = MetaQuiet("Remove", () => SendTagEdits(new[] { (t.Raw, (string?)null) }),
                                          enabled: _metaCanEdit, name: "Remove " + t.Label);
                buttons.Children.Add(remove);
            }
            Grid.SetColumn(buttons, 1);
            head.Children.Add(buttons);
        }
        cell.Children.Add(head);
        if (editing)
        {
            var box = new FakeInput(t.Label);
            box.SetText(_metaDraft);
            box.Changed += () => _metaDraft = box.Text;
            box.Submitted += () =>
            {
                string text = box.Text;
                CancelMetaEdits();
                if (text != t.RawValue) SendTagEdits(new[] { (t.Raw, (string?)text) });
                RenderMeta();
            };
            AutomationProperties_SetName(box, "New value for " + t.Label);
            var editor = new StackPanel { Spacing = Space(4) };
            editor.Children.Add(box);
            editor.Children.Add(Text("Enter saves · Esc cancels", Body, TypeCaption));
            AppearIfNew(editor);
            cell.Children.Add(editor);
            // The repeater builds this cell during layout, after RenderMeta's
            // FocusMetaFieldSoon has run, so the cell asks for focus itself.
            _metaFocusField = box;
            FocusMetaFieldSoon();
        }
        else
        {
            // 13 DIP under the 14 DIP name, as on the Mac; a missing value is the
            // disabled dash every other empty field shows.
            TextBlock value = Text(t.Value.Length == 0 ? "—" : t.Value,
                                   t.Value.Length == 0 ? ChromeColour.Disabled : Body, TypeSmall, maxLines: 3);
            if (t.Value.Length > 0) Selectable(value);
            cell.Children.Add(value);
        }
        // The untranslated origin is always one hover away (docs/design/06).
        ToolTipService.SetToolTip(cell, t.Raw);
        return cell;
    }

    // Ctrl+I's comment editor (docs/design/16). The comment is one field over
    // several tags (EXIF UserComment, XMP exif:UserComment, a RAW's sidecar), so
    // it goes through native's comment write rather than as one tag, and it is
    // there whether or not the file has a comment yet.
    private static StackPanel BuildCommentForm()
    {
        var form = new StackPanel { Spacing = Space(6), Padding = Pad(10, 0, 10, 10) };
        // The tag rows' 14 DIP name, not a 16 DIP heading over them.
        form.Children.Add(Text("Comment", Title, TypeBody));
        var box = new FakeInput("Comment");
        box.SetText(_metaDraft);
        box.Changed += () => _metaDraft = box.Text;
        box.Submitted += () => SaveMetaComment(box.Text);
        AutomationProperties_SetName(box, "Comment");
        form.Children.Add(box);
        StackPanel buttons = Row(MetaSave(() => SaveMetaComment(_metaDraft)),
                                 MetaButton("Cancel", () =>
                                 {
                                     CancelMetaEdits();
                                     RenderMeta();
                                 }, tip: "Esc"));
        buttons.Spacing = Space(6);
        form.Children.Add(buttons);
        _metaFocusField = box;
        return form;
    }

    // Ctrl+I's ask, once there is a record to edit: All tags with the comment
    // editor open on the file's comment. The island's window takes the keyboard
    // now; the field takes it once it is in the tree (FocusMetaFieldSoon).
    private static bool OpenAskedComment()
    {
        if (!_metaCommentAsked || !_metaPaneVisible || !_metaCanEdit || _metaLoading ||
            _metaSummary.Count == 0) return false;
        _metaCommentAsked = false;
        CancelMetaEdits();
        _metaTab = MetaTab.Tags;
        _metaEditingComment = true;
        _metaDraft = _metaComment;
        bool tabHadKeyboard = MetaTabButtons.Any(b => b.FocusState != FocusState.Unfocused);
        RenderMeta();
        _metaPane?.NavigateFocus(new XamlSourceFocusNavigationRequest(
            XamlSourceFocusNavigationReason.First));
        // RenderMeta keeps the keyboard on the tab bar when it was there (`I`
        // then Ctrl+I); Ctrl+I wants it in the field regardless.
        if (tabHadKeyboard) FocusMetaFieldSoon();
        return true;
    }

    private static void SaveMetaComment(string text)
    {
        CancelMetaEdits();
        // Native leaves an unchanged comment alone; "" removes it.
        _treePending = text;
        Send(Command.MetaComment);
        RenderMeta();
    }

    private static void AddMetaTag()
    {
        string key = _metaNewKey.Trim();
        string value = _metaNewValue;
        if (key.Length == 0 || value.Length == 0) return;
        CancelMetaEdits();
        SendTagEdits(new[] { (key, (string?)value) });
        RenderMeta();
    }

    private static UIElement BuildStreams()
    {
        // The Mac's inspector: 14 between streams and all round.
        var col = new StackPanel { Spacing = Space(14), Padding = Pad(14) };
        StackPanel? current = null;
        StackPanel? chapters = null;
        int chapter = 0;
        foreach (string line in _metaStreamLines)
        {
            string[] f = line.Split('\t');
            switch (f[0])
            {
                case "S" when f.Length >= 4:
                    current = new StackPanel { Spacing = Space(6) };
                    current.Children.Add(Text($"#{f[1]}  {Capitalise(f[2])}  —  {f[3]}", Title, TypeBody));
                    col.Children.Add(current);
                    break;
                case "F" when f.Length >= 3 && current is not null:
                {
                    var row = new Grid { ColumnSpacing = MetaColumnGap };
                    row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(130) });
                    row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
                    row.Children.Add(Text(f[1], Body, TypeSmall));
                    TextBlock v = Selectable(Text(f[2], Title, TypeSmall));
                    Grid.SetColumn(v, 1);
                    row.Children.Add(v);
                    current.Children.Add(row);
                    break;
                }
                case "C" when f.Length >= 3:
                {
                    // One group: the heading close over its rows, the rows a
                    // list's pitch apart (not the 14 between streams).
                    if (chapters is null)
                    {
                        chapters = new StackPanel { Spacing = Space(4) };
                        TextBlock heading = Text("Chapters", Title, TypeBody);
                        heading.Margin = Pad(0, 0, 0, 2);
                        chapters.Children.Add(heading);
                        col.Children.Add(chapters);
                    }
                    long.TryParse(f[1], out long ms);
                    var s = TimeSpan.FromMilliseconds(ms);
                    string stamp = $"{(int)s.TotalHours}:{s.Minutes:00}:{s.Seconds:00}";
                    // An untitled chapter is numbered, as on the Mac ("Chapter 3").
                    ++chapter;
                    // The time and the title side by side, 10 apart (the Mac's
                    // HStack); Segoe's figures are tabular, so the titles share an edge.
                    var entry = new StackPanel { Orientation = Orientation.Horizontal, Spacing = MetaColumnGap };
                    entry.Children.Add(Text(stamp, Body, TypeSmall));
                    entry.Children.Add(Text(f[2].Length == 0 ? $"Chapter {chapter}" : f[2], Title, TypeSmall));
                    chapters.Children.Add(entry);
                    break;
                }
            }
        }
        if (_metaStreamLines.Count == 0)
        {
            col.Children.Add(Text(_metaLoading ? "Reading…" : "No streams", Body, TypeBody));
        }
        return new ScrollViewer { Content = WithSlotSections(col), VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
    }

    // docs/design/25 PR 59 (owner, 2026-10-12): the add-ons' sections are the last
    // items of the tab's scrolling content, after all the built-in metadata: they
    // scroll with it and never squeeze it. One panel, moved into whichever tab is built.
    private static StackPanel WithSlotSections(UIElement content)
    {
        var outer = new StackPanel();
        outer.Children.Add(content);
        StackPanel? slots = _metaSlots;
        if (slots is not null)
        {
            _metaSlotsHost?.Children.Remove(slots);
            outer.Children.Add(slots);
            _metaSlotsHost = outer;
        }
        return outer;
    }

    private static string Capitalise(string s) => s.Length == 0 ? s : char.ToUpperInvariant(s[0]) + s[1..];

    /// <summary>
    /// Native pushes the record's three tables (and whether a read is still in
    /// flight) whenever the record changes. In: ChromeMetaArgs.
    /// </summary>
    public static int SetMetaData(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < MetaDataArgsSize) return unchecked((int)0x80070057);
            ChromeMetaArgs a = Marshal.PtrToStructure<ChromeMetaArgs>(arg);
            static string Utf8(ulong ptr, int len) =>
                ptr == 0 || len <= 0 ? "" : Marshal.PtrToStringUTF8(checked((IntPtr)ptr), len) ?? "";
            string summary = Utf8(a.Summary, a.SummaryLen);
            string props = Utf8(a.Properties, a.PropertiesLen);
            string streams = Utf8(a.Streams, a.StreamsLen);
            _metaMadeWith = Utf8(a.MadeWith, a.MadeWithLen);
            string fileName = Utf8(a.FileName, a.FileNameLen);
            _metaAiGenerated = (a.Facts & MetaFactAiGenerated) != 0;
            _metaWhere = (a.Facts & MetaFactWhere) != 0
                ? (a.WhereLat, a.WhereLon, (a.Facts & MetaFactAltitude) != 0 ? a.WhereAltitudeM : null)
                : null;
            _metaLocationFacts = a.Facts & (MetaFactLocationSet | MetaFactLocationClear | MetaFactLocationInOriginal);

            // Native re-pushes on every layout; identical data must not rebuild the
            // pane, which would drop the keyboard focus sitting on one of its rows.
            string fingerprint = string.Concat(a.Loading.ToString(), "\u0001", fileName, "\u0001", summary, "\u0001",
                                               props, "\u0001", streams);
            if (fingerprint == _metaLast)
            {
                OpenAskedComment();
                return 0;
            }
            _metaLast = fingerprint;
            _metaFileName = fileName;
            // Another item (or a write landing, which re-reads): an editor open
            // on the old record would write the wrong file's value.
            if (summary.Length == 0) CancelMetaEdits();

            _metaSummary = summary.Split('\n', StringSplitOptions.RemoveEmptyEntries)
                .Select(l => l.Split('\t'))
                .Select(f => (f[0], f.Length > 1 ? f[1] : ""))
                .ToList();
            _metaTags = props.Split('\n', StringSplitOptions.RemoveEmptyEntries)
                .Select(l => l.Split('\t'))
                .Where(f => f.Length >= 5)
                .Select(f => new TagRow(f[0], f[1], f[2], f[3], f[4],
                                        f.Length > 5 ? f[5] : f[3], f.Length > 6 ? f[6] : "r"))
                .ToList();
            _metaStreamLines = streams.Split('\n', StringSplitOptions.RemoveEmptyEntries).ToList();
            _metaIsClip = _metaStreamLines.Count > 0;
            _metaLoading = a.Loading != 0;
            AskSlotInfo();
            if (_metaPaneVisible && !OpenAskedComment()) RenderMeta();
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // ==== PR 12 / 29: what may be edited, Revert ===============================
    //
    // Native owns the truth and pushes it (SetMetaEdit) whenever it may have
    // moved. PR 29 (owner, 2026-09-26) replaced the rating stars and comment box
    // with the tag editor above: the rating keys (0–5) still rate, and the
    // rating and comment are tags like any other here. Nothing in this pane
    // reads or writes a file: edits are parked for native (TakeTreePath) and
    // queued on its I/O pool.

    private static bool _metaCanEdit;
    private static bool _metaCanRevert;
    private static Button? _metaRevert;

    /// <summary>
    /// Native pushes what may be done (and, still, the rating and comment,
    /// which this pane now shows as rows) whenever any of it may have moved
    /// (every pane push). In: ChromeMetaEditArgs.
    /// </summary>
    public static int SetMetaEdit(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < MetaEditArgsSize) return unchecked((int)0x80070057);
            ChromeMetaEditArgs a = Marshal.PtrToStructure<ChromeMetaEditArgs>(arg);
            _metaComment = a.Comment == 0 || a.CommentLen <= 0
                ? ""
                : Marshal.PtrToStringUTF8(checked((IntPtr)a.Comment), a.CommentLen) ?? "";
            bool canEdit = (a.Flags & MetaEditFlags.CanEdit) != 0;
            bool canRevert = (a.Flags & MetaEditFlags.CanRevert) != 0;
            bool changed = canEdit != _metaCanEdit;
            _metaCanEdit = canEdit;
            _metaCanRevert = canRevert;
            if (!_metaPaneVisible) return 0;
            if (_metaRevert is not null) _metaRevert.IsEnabled = canRevert;
            // #352: Esc on the Location remove confirmation is its Cancel: it closes
            // and the field, still holding the draft, takes the keyboard back (as the
            // Mac's alert). S_FALSE tells native the pane kept the keyboard, so its
            // walk-back stops here instead of returning to the canvas.
            if ((a.Flags & MetaEditFlags.DropDraft) != 0 && DropPrivacyConfirm())  // #604
            {
                RenderMeta();
                return 1;
            }
            if ((a.Flags & MetaEditFlags.DropDraft) != 0 && _metaConfirmLocation)
            {
                _metaConfirmLocation = false;
                RenderMeta();
                return 1;
            }
            // Esc in a field: forget what was typed, show the file's.
            bool drop = (a.Flags & MetaEditFlags.DropDraft) != 0 &&
                        (_metaEditingKey is not null || _metaEditingDate || _metaAddingTag ||
                         _metaEditingComment || _metaEditingLocation);
            if (drop) CancelMetaEdits();
            if ((a.Flags & MetaEditFlags.DropDraft) != 0) _metaCommentAsked = false;
            // Ctrl+I: the comment editor opens once the item's record is in the
            // pane (SetMetaData follows every push of this), so its draft starts
            // from the file's comment, never from an empty "not read yet".
            if ((a.Flags & MetaEditFlags.Focus) != 0) _metaCommentAsked = _metaCanEdit;
            if (drop || changed) RenderMeta();
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // Mirrors kMetaEdit* in chrome_host.h.
    private static class MetaEditFlags
    {
        public const int CanEdit = 1;
        public const int CanRevert = 2;
        public const int Focus = 4;
        public const int DropDraft = 8;
    }

    // ==== folder tree ==========================================================
    //
    // Plain StackPanels and Buttons, not a TreeView: XAML controls that pull in
    // text services or their own scrolling machinery fail-fast (0xC000027B) in
    // these islands, TreeView did on first show, and the row count here is a
    // folder's subfolders, so virtualising buys nothing.

    // The open folder, as native pushes it (SetTreeRoot).
    private static string _treeCurrent = "";
    private static string _treePending = "";
    private static StackPanel? _treeList;
    private static Border? _treeUp;
    private static TreeNodeUi? _treeRootNode;
    private static TreeNodeUi? _treeCurrentNode;
    // Bumped by each reveal, so a listing that lands after the user has moved
    // on does not carry an old reveal down the tree.
    private static int _treeRevealGen;
    // The root and open folder last revealed: the trail is pushed again on
    // every gallery cursor move, and only a change is revealed (and the open
    // folder listed again), as on the Mac.
    private static string _treeRevealedKey = "";

    private static void DropTreeUi()
    {
        _treeList = null;
        _treeUp = null;
        _treeRootNode = null;
        _treeCurrentNode = null;
        _treeRevealedKey = "";
        DropRemoteUi();
    }

    private static UIElement BuildTree()
    {
        Grid root = PanelShell("Folders", Command.FolderTree, out Grid body);
        body.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        body.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        body.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        // The Mac's Divider under "Folders" (FolderTreeView.swift).
        body.Children.Add(new Border { Height = 1, Background = Brush(Hairline) });
        _treeUp = new Border { Padding = Pad(14, 8, 14, 6) };
        Grid.SetRow(_treeUp, 1);
        body.Children.Add(_treeUp);
        _treeList = new StackPanel { Padding = Pad(8, 0, 8, 12) };
        // docs/plans/desktop-client.md: other computers' folders, pinned above the tree.
        var content = new StackPanel();
        content.Children.Add(BuildRemoteSection());
        content.Children.Add(_treeList);
        var scroll = new ScrollViewer
        {
            Content = content,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
        };
        Grid.SetRow(scroll, 2);
        body.Children.Add(scroll);
        SyncTree();
        return root;
    }

    // Keyboard-focusable (arrows walk the rows), but a mouse click never moves
    // keyboard focus into the pane: the mouse user keeps the arrow keys on the canvas.
    // The visible folder rows, top to bottom: the "Up to" button, then each open
    // node's row and its expanded children. Arrows walk this list explicitly.
    private static List<Button> TreeButtons()
    {
        var all = new List<Button>();
        if (_treeUp?.Child is Button up) all.Add(up);
        if (_treeList is not null)
        {
            foreach (UIElement node in _treeList.Children) CollectTreeButtons(node, all);
        }
        return all;
    }

    private static void CollectTreeButtons(UIElement node, List<Button> into)
    {
        if (node is not StackPanel sp || sp.Children.Count < 2) return;
        if (sp.Children[0] is StackPanel row)
        {
            foreach (UIElement c in row.Children)
            {
                if (c is Button b && b.Tag is string tag && tag == "row") into.Add(b);
            }
        }
        if (sp.Children[1] is StackPanel kids && kids.Visibility == Visibility.Visible)
        {
            foreach (UIElement k in kids.Children) CollectTreeButtons(k, into);
        }
    }

    private static void TreeArrow(Button from, KeyRoutedEventArgs e)
    {
        int step = e.Key == Windows.System.VirtualKey.Down ? 1
                 : e.Key == Windows.System.VirtualKey.Up ? -1 : 0;
        if (step == 0) return;
        List<Button> all = TreeButtons();
        int at = all.IndexOf(from);
        if (at >= 0 && at + step >= 0 && at + step < all.Count)
        {
            all[at + step].Focus(FocusState.Keyboard);
            all[at + step].StartBringIntoView();
        }
        e.Handled = true;
    }

    // Folder paths compare as the shell's trail does (browse_path.h): either
    // separator, no trailing one, any case.
    private static string TreeKey(string path) =>
        path.Replace('/', '\\').TrimEnd('\\').ToUpperInvariant();

    private static bool TreeWithin(string childKey, string parentKey) =>
        childKey == parentKey || childKey.StartsWith(parentKey + "\\", StringComparison.Ordinal);

    // Issue #201: rooted at the highest crumb (the trail's root), as the Mac's
    // tree is, so opening a child keeps the tree and expands down to it. Until
    // the trail holds the open folder (its push may land after this one), the
    // tree already built if it holds it, else the open folder itself.
    private static string TreeRootPath()
    {
        if (_treeCurrent.Length == 0 || IsRemoteKey(_treeCurrent)) return "";
        string current = TreeKey(_treeCurrent);
        foreach (var (_, path) in Crumbs)
        {
            if (path.Length == 0) continue;
            if (TreeWithin(current, TreeKey(path))) return path;
            break;  // only the first crumb with a path is the root
        }
        if (_treeRootNode is not null && TreeWithin(current, TreeKey(_treeRootNode.Path))) return _treeRootNode.Path;
        return _treeCurrent;
    }

    // root … current, inclusive: the folders to expand to reach the open one.
    private static List<string> TreeChain(string root, string current)
    {
        var chain = new List<string>();
        string rootKey = TreeKey(root);
        string? p = current.Length > 3 ? current.TrimEnd('\\', '/') : current;
        for (; !string.IsNullOrEmpty(p); p = Path.GetDirectoryName(p))
        {
            chain.Add(p);
            if (TreeKey(p) == rootKey) break;
        }
        chain.Reverse();
        return chain;
    }

    // Puts the tree where the open folder and the trail say: a new root
    // rebuilds it; otherwise what is listed stays and the path down to the
    // open folder is expanded, the folder marked and centred.
    private static void SyncTree()
    {
        if (_treeList is null || _treeUp is null) return;
        string root = TreeRootPath();
        if (root.Length == 0)
        {
            _treeList.Children.Clear();
            _treeRootNode = null;
            _treeCurrentNode = null;
            // A remote folder on screen: its row above is the tree (no disk path to root at).
            _treeUp.Child = IsRemoteKey(_treeCurrent) ? null : Text("No folder open", Body);
            _treeRevealedKey = "";
            return;
        }
        if (_treeRootNode is null || TreeKey(_treeRootNode.Path) != TreeKey(root))
        {
            _treeList.Children.Clear();
            _treeCurrentNode = null;
            string label = Path.GetFileName(root.TrimEnd('\\', '/'));
            _treeRootNode = new TreeNodeUi(label.Length == 0 ? root : label, root, 0);
            _treeList.Children.Add(_treeRootNode.Node);
            _treeRevealedKey = "";
        }
        UpdateTreeUp();
        string key = TreeKey(root) + "|" + TreeKey(_treeCurrent);
        if (key == _treeRevealedKey) return;
        _treeRevealedKey = key;
        _treeRootNode.Reveal(TreeChain(root, _treeCurrent), 0, ++_treeRevealGen);
    }

    // "Up to" the open folder's parent, as on the Mac.
    private static void UpdateTreeUp()
    {
        if (_treeUp is null) return;
        string? parent = Path.GetDirectoryName(_treeCurrent.TrimEnd('\\', '/'));
        if (string.IsNullOrEmpty(parent))
        {
            _treeUp.Child = null;
            return;
        }
        string name = Path.GetFileName(parent.TrimEnd('\\', '/'));
        // The button is kept while it still says the same, so arrow-key focus
        // sitting on it survives a refresh.
        string label = "Up to " + (name.Length == 0 ? parent : name);
        if (_treeUp.Child is Button { Tag: string shown } && shown == label) return;
        string target = parent;
        // The icon set's Up arrow, not a typed "↑" (docs/design/20 "Craft rules"; the Mac's
        // arrow.up.left).
        var content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6) };
        content.Children.Add(new FontIcon
        {
            Glyph = "\uE74A",  // Up
            FontFamily = IconFont,
            FontSize = TypeSize(TypeSmall),
            Foreground = Brush(Body),
            VerticalAlignment = VerticalAlignment.Center,
        });
        content.Children.Add(Text(label, Body));
        Button up = FlatButton(content, Pad(0, 2, 8, 2));
        up.Tag = label;
        AutomationProperties_SetName(up, label);
        up.Click += (_, _) => OpenTreePath(target);
        up.KeyDown += (_, e) => TreeArrow(up, e);
        _treeUp.Child = up;
    }

    // One folder: a row (chevron, folder icon and name) and a children panel
    // that is filled on first expand. The listing is one directory read on a
    // pool thread; the rows are added back on the UI thread, so a slow disk
    // never freezes the chrome (CLAUDE.md rule 1). Refresh() re-lists an
    // already-listed folder and diffs it in place, so the tree follows the
    // watcher without collapsing what the user opened or dropping the keyboard
    // focus sitting on a row.
    private sealed class TreeNodeUi
    {
        // Segoe Fluent Icons: the Mac's chevrons and folder / folder.fill.
        private const string ChevronClosed = "";
        private const string ChevronOpen = "";
        private const string FolderGlyph = "";
        private const string FolderCurrentGlyph = "";

        public readonly string Path;
        public readonly int Depth;
        public string Label => _name.Text;
        public readonly StackPanel Node = new();
        public readonly StackPanel Children = new() { Visibility = Visibility.Collapsed };
        private readonly Dictionary<string, TreeNodeUi> _kids = new(StringComparer.OrdinalIgnoreCase);
        private readonly FontIcon _chevron;
        private readonly FontIcon _icon;
        private readonly TextBlock _name;
        private readonly StackPanel _row;
        private bool _open;
        private bool _loaded;
        private bool _listed;
        private bool _empty;
        // A reveal waiting for this folder's first listing: the chain, where
        // this node sits in it, and the reveal it belongs to.
        private (List<string> Chain, int At, int Gen)? _pendingReveal;

        public TreeNodeUi(string name, string path, int depth)
        {
            Path = path;
            Depth = depth;
            _chevron = new FontIcon
            {
                Glyph = ChevronClosed, FontSize = 10, Foreground = Brush(Body),
                Width = 16, HorizontalAlignment = HorizontalAlignment.Center,
            };
            Button toggle = FlatButton(_chevron, Pad(0, 2, 0, 2), tabStop: false);
            _icon = new FontIcon
            {
                Glyph = FolderGlyph, FontSize = 14, Foreground = Brush(Title),
                VerticalAlignment = VerticalAlignment.Center,
            };
            _name = Text(name, Title, UiFontSize);
            _name.TextWrapping = TextWrapping.NoWrap;
            _name.VerticalAlignment = VerticalAlignment.Center;
            var label = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6) };
            label.Children.Add(_icon);
            label.Children.Add(_name);
            Button open_folder = FlatButton(label, Pad(2, 2, 8, 2));
            AutomationProperties_SetName(open_folder, name);
            open_folder.Click += (_, _) => OpenTreePath(Path);
            toggle.Click += (_, _) => SetOpen(!_open);
            // Right opens a folder's children, Left closes them; Enter (the button's
            // own click) opens the folder itself; Up / Down walk the visible rows.
            open_folder.Tag = "row";
            open_folder.KeyDown += (_, e) =>
            {
                if (e.Key == Windows.System.VirtualKey.Right && !_open) { SetOpen(true); e.Handled = true; }
                else if (e.Key == Windows.System.VirtualKey.Left && _open) { SetOpen(false); e.Handled = true; }
                else TreeArrow(open_folder, e);
            };
            _row = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Margin = new Thickness(depth * 14, 0, 0, 0),
            };
            _row.Children.Add(toggle);
            _row.Children.Add(open_folder);
            Node.Children.Add(_row);
            Node.Children.Add(Children);
        }

        public void SetOpen(bool want)
        {
            if (want == _open) return;
            _open = want;
            ShowChevron();
            Children.Visibility = _open ? Visibility.Visible : Visibility.Collapsed;
            if (_open && !_loaded)
            {
                _loaded = true;
                List();
            }
        }

        private void ShowChevron() => _chevron.Glyph = _empty ? "" : _open ? ChevronOpen : ChevronClosed;

        // The Mac's current row: folder.fill, semibold, in the accent.
        private void SetCurrent(bool current)
        {
            _icon.Glyph = current ? FolderCurrentGlyph : FolderGlyph;
            _icon.Foreground = Brush(current ? ChromeColour.Accent : ChromeColour.Title);
            _name.Foreground = Brush(current ? ChromeColour.Accent : ChromeColour.Title);
            _name.FontWeight = current ? FontWeights.SemiBold : FontWeights.Normal;
        }

        // Expands this node and each descendant named by `chain` (chain[at] is
        // this node). The last is the open folder: expanded, listed again,
        // marked current and centred. A step whose folder is still being
        // listed resumes when the listing lands (Apply).
        public void Reveal(List<string> chain, int at, int gen)
        {
            if (at >= chain.Count || TreeKey(chain[at]) != TreeKey(Path)) return;
            _pendingReveal = null;
            if (at == chain.Count - 1)
            {
                if (_open) Refresh();
                else SetOpen(true);
                MakeCurrent();
                return;
            }
            SetOpen(true);
            if (!_listed)
            {
                _pendingReveal = (chain, at, gen);
                return;
            }
            RevealChild(chain, at, gen);
        }

        private void RevealChild(List<string> chain, int at, int gen)
        {
            string next = TreeKey(chain[at + 1]);
            foreach (TreeNodeUi kid in _kids.Values)
            {
                if (TreeKey(kid.Path) != next) continue;
                kid.Reveal(chain, at + 1, gen);
                return;
            }
        }

        private void MakeCurrent()
        {
            if (ReferenceEquals(_treeCurrentNode, this)) return;
            _treeCurrentNode?.SetCurrent(false);
            _treeCurrentNode = this;
            SetCurrent(true);
            // Centred once laid out: the row may have just been added, or its
            // parents just opened, so it has no place to scroll to yet.
            StackPanel row = _row;
            EventHandler<object>? once = null;
            once = (_, _) =>
            {
                row.LayoutUpdated -= once;
                row.StartBringIntoView(new BringIntoViewOptions
                {
                    AnimationDesired = false,
                    VerticalAlignmentRatio = 0.5,
                });
            };
            row.LayoutUpdated += once;
            row.InvalidateMeasure();
        }

        // Re-list a folder that has been listed before (the watcher saw a change).
        public void Refresh()
        {
            if (_loaded) List();
        }

        private void List()
        {
            string dir = Path;
            var queue = _dispatcher?.DispatcherQueue;
            _ = Task.Run(() =>
            {
                IReadOnlyList<(string Name, string Path)> subs = MediaViewerSession.ListSubdirectories(dir);
                queue?.TryEnqueue(() => Apply(subs));
            });
        }

        private void Apply(IReadOnlyList<(string Name, string Path)> subs)
        {
            if (_treeList is null) return;  // the pane was closed meanwhile
            var order = subs.Select(x => x.Path).ToList();
            var keep = new HashSet<string>(order, StringComparer.OrdinalIgnoreCase);
            // Only what changed is touched: a row that stays keeps its place in the
            // visual tree, and with it the keyboard focus and its expanded children.
            foreach (string gone in _kids.Keys.Where(k => !keep.Contains(k)).ToList())
            {
                if (ReferenceEquals(_treeCurrentNode, _kids[gone])) _treeCurrentNode = null;
                Children.Children.Remove(_kids[gone].Node);
                _kids.Remove(gone);
            }
            for (int i = 0; i < subs.Count; i++)
            {
                if (_kids.ContainsKey(subs[i].Path)) continue;
                var kid = new TreeNodeUi(subs[i].Name, subs[i].Path, Depth + 1);
                _kids[subs[i].Path] = kid;
                Children.Children.Insert(Math.Min(i, Children.Children.Count), kid.Node);
            }
            _listed = true;
            _empty = subs.Count == 0;
            ShowChevron();
            if (_pendingReveal is { } pending)
            {
                _pendingReveal = null;
                if (pending.Gen == _treeRevealGen) RevealChild(pending.Chain, pending.At, pending.Gen);
            }
        }
    }

    // The watcher saw the open folder change (a subfolder came or went): re-list
    // it and diff. Other folders are not watched, so they refresh when opened.
    private static void RefreshTreeCurrent() => (_treeCurrentNode ?? _treeRootNode)?.Refresh();

    // Choosing a folder opens it exactly as Open Folder does. Native asks for the
    // path with TakeTreePath: the command callback carries only a float.
    private static void OpenTreePath(string path)
    {
        _treePending = path;
        Send(Command.TreeOpen);
    }

    /// <summary>Native pulls the folder the user chose. In/out: ChromeTableArgs (buffer, capacity).
    /// Returns the byte count written, or a negative HRESULT.</summary>
    public static int TakeTreePath(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < TableArgsSize) return unchecked((int)0x80070057);
            ChromeTableArgs a = Marshal.PtrToStructure<ChromeTableArgs>(arg);
            byte[] bytes = System.Text.Encoding.UTF8.GetBytes(_treePending);
            _treePending = "";
            if (a.Utf8 == 0 || a.Length <= bytes.Length) return -1;  // room for the NUL
            IntPtr buf = checked((IntPtr)a.Utf8);
            Marshal.Copy(bytes, 0, buf, bytes.Length);
            Marshal.WriteByte(buf, bytes.Length, 0);
            return bytes.Length;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    /// <summary>Native tells the tree which folder is open. In: ChromeTableArgs (UTF-8 path).</summary>
    public static int SetTreeRoot(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < TableArgsSize) return unchecked((int)0x80070057);
            ChromeTableArgs a = Marshal.PtrToStructure<ChromeTableArgs>(arg);
            string path = a.Utf8 == 0 || a.Length <= 0
                ? ""
                : Marshal.PtrToStringUTF8(checked((IntPtr)a.Utf8), a.Length) ?? "";
            if (path == _treeCurrent)
            {
                // Same folder pushed again: native saw the listing change, so a
                // subfolder may have come or gone (io::directory_watcher).
                if (_treeVisible) RefreshTreeCurrent();
                return 0;
            }
            _treeCurrent = path;
            if (_treeVisible) SyncTree();
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // The trail moved (ApplyBrowse): its root may be higher now.
    private static void SyncTreeToTrail()
    {
        if (_treeVisible) SyncTree();
    }
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromePanelArgs
{
    public int Visible;
    public int X;
    public int Y;
    public int Width;
    public int Height;
    public int Focus;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeMetaArgs
{
    public ulong Summary;
    public ulong Properties;
    public ulong Streams;
    public int SummaryLen;
    public int PropertiesLen;
    public int StreamsLen;
    public int Loading;
    // #290: provenance and position as numbers (chrome_host.h kMetaFact*).
    public double WhereLat;
    public double WhereLon;
    public double WhereAltitudeM;
    public ulong MadeWith;
    public int MadeWithLen;
    public int Facts;
    // The summary's header: the described file's name (chrome_host.h).
    public ulong FileName;
    public int FileNameLen;
    public int Reserved;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChromeMetaEditArgs
{
    public ulong Comment;
    public int CommentLen;
    public int Rating;
    public int Flags;
    public int Reserved;
}

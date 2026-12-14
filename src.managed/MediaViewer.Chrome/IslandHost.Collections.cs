// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using MediaViewer.Interop;
using MediaViewer.Shared;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.System;

namespace MediaViewer.Chrome;

/// <summary>
/// docs/plans/albums.md (#819) on Windows: the Collections sheet, the twin of the Mac's
/// CollectionsView.swift. The owner's albums and the kept collections (pinned first, then their
/// order), the suggestions on offer with Keep and Dismiss (and a name to edit first), and Recently
/// deleted. A collection opens in the viewer as a list (mv_folder_open_list, as a search result:
/// Back to folder returns), as the gallery, or as a slideshow. Its items page lists every
/// reference, a file that is gone included (Missing, never dropped).
///
/// Native opens it (ShowCollections) for Ctrl+L, for Ctrl+Shift+L with the selection to add, and
/// for "Album from folder…" with the folder on screen. Every read and edit is one mv_albums_call
/// verb on a worker (AlbumsNative.Call). Keyboard: Tab and the arrows move between rows and
/// buttons; on a collection's row Enter opens it, F2 renames, Delete deletes, Ctrl+Up / Ctrl+Down
/// reorder, the menu key (or Shift+F10) shows the rest; on an item's row Delete removes it and
/// Ctrl+Up / Ctrl+Down reorder. Backspace goes back a page; Esc closes.
/// </summary>
public static partial class IslandHost
{
    private sealed class CollectionsSheet
    {
        public required StackPanel Root;
        public Flyout? Flyout;
        public bool Closed;
        public bool Busy;
        public string Page = "list";  // list, items, add, folder
        public bool Direct;           // opened straight into add / folder: their Cancel closes
        public List<CollectionRow> Rows = new();
        public List<DeletedCollection> Deleted = new();
        public bool ReadOnly;
        public string SuggestionState = "unavailable";
        public List<SuggestionCard> Cards = new();
        public CollectionItems? Items;
        public string ItemsId = "";
        public List<string> AddPaths = new();
        public string Folder = "";
        public string Message = "";
        public string Editing = "";  // "new", "rename:<id>", "keep:<id>", "addnew"
        public bool Follow;
        public bool Subfolders;
        public ulong Generation = ulong.MaxValue;
        public long SuggestionsAskedAt;
        public Microsoft.UI.Dispatching.DispatcherQueueTimer? Timer;
        public readonly Dictionary<string, Control> Focusable = new(StringComparer.Ordinal);
        public Control? FocusFirst;
        public string FocusNext = "";
    }

    private static CollectionsSheet? _collections;
    // A collection opened as a slideshow starts once its list has loaded (ApplyPendingListView).
    private static bool _pendingListSlideshow;

    /// <summary>
    /// Native: Ctrl+L (kind 0), Ctrl+Shift+L (1, the selection to add) or Album from folder (2).
    /// In: { int32 kind; int32 bytes; UTF-8 JSON {"paths":[…],"folder":"…"} }. 0 back: shown.
    /// </summary>
    public static int ShowCollections(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 8) return unchecked((int)0x80070057);
            int kind = System.Runtime.InteropServices.Marshal.ReadInt32(arg);
            int len = System.Runtime.InteropServices.Marshal.ReadInt32(arg, 4);
            if (len < 0 || 8 + len > sizeBytes) return unchecked((int)0x80070057);
            byte[] bytes = new byte[len];
            System.Runtime.InteropServices.Marshal.Copy(arg + 8, bytes, 0, len);
            string json = System.Text.Encoding.UTF8.GetString(bytes);
            return OpenCollections(kind, json) ? 0 : 1;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    private static bool OpenCollections(int kind, string json)
    {
        if (_collections is { Closed: false } open && kind == 0)
        {
            // Ctrl+L again: the sheet goes, as the Mac's toggle.
            open.Flyout?.Hide();
            return true;
        }
        ClosePopup();
        if (_source?.Content is not FrameworkElement anchor) return false;
        var sheet = new CollectionsSheet { Root = new StackPanel { Spacing = Space(10), Width = 600 } };
        try
        {
            using var doc = System.Text.Json.JsonDocument.Parse(json.Length == 0 ? "{}" : json);
            if (doc.RootElement.TryGetProperty("paths", out var paths))
            {
                foreach (var p in paths.EnumerateArray())
                {
                    string? s = p.GetString();
                    if (!string.IsNullOrEmpty(s)) sheet.AddPaths.Add(s);
                }
            }
            if (doc.RootElement.TryGetProperty("folder", out var folder)) sheet.Folder = folder.GetString() ?? "";
        }
        catch (System.Text.Json.JsonException) { }
        sheet.Page = kind == 1 ? "add" : kind == 2 ? "folder" : "list";
        sheet.Direct = kind != 0;
        if (sheet.Page == "folder") sheet.Editing = "folder";
        AutomationProperties.SetName(sheet.Root, "Collections");
        sheet.Root.XYFocusKeyboardNavigation = XYFocusKeyboardNavigationMode.Enabled;
        sheet.Root.KeyDown += (_, e) => Guarded(() =>
        {
            // Backspace (outside a name being typed) goes back a page.
            if (e.Key == VirtualKey.Back && e.OriginalSource is not FakeInput && sheet.Page != "list" && !sheet.Direct)
            {
                sheet.Page = "list";
                sheet.Editing = "";
                RenderCollections(sheet);
                e.Handled = true;
            }
        });
        _collections = sheet;
        var flyout = new Flyout
        {
            ShouldConstrainToRootBounds = false,
            FlyoutPresenterStyle = SheetPresenterStyle(),
            Placement = FlyoutPlacementMode.BottomEdgeAlignedLeft,
            Content = sheet.Root,
        };
        sheet.Flyout = flyout;
        // As the admin sheet: every key but Esc is the sheet's while it is up.
        flyout.Opened += (_, _) =>
        {
            Send(Command.Popup, 1);
            Send(Command.FocusChanged, FocusKind.Text);
            sheet.FocusFirst?.Focus(FocusState.Keyboard);
        };
        flyout.Closed += (_, _) =>
        {
            sheet.Closed = true;
            sheet.Timer?.Stop();
            if (ReferenceEquals(_collections, sheet)) _collections = null;
            if (_popup is null || ReferenceEquals(_popup, flyout))
            {
                _popup = null;
                _popupTakesText = false;
                Send(Command.Popup, 0);
                RestoreCanvasFocus();
            }
        };
        _popup = flyout;
        _popupTakesText = true;
        RenderCollections(sheet);
        if (SheetOrigin(anchor, sheet.Root) is Point origin)
            flyout.ShowAt(anchor, new FlyoutShowOptions { Position = origin, Placement = FlyoutPlacementMode.Bottom });
        else
            flyout.ShowAt(anchor);

        // Re-read whenever the albums change (another window, a keep from elsewhere); ask again
        // for suggestions while they are computing.
        Microsoft.UI.Dispatching.DispatcherQueue? queue = Microsoft.UI.Dispatching.DispatcherQueue.GetForCurrentThread();
        if (queue is not null)
        {
            sheet.Timer = queue.CreateTimer();
            sheet.Timer.Interval = TimeSpan.FromMilliseconds(700);
            sheet.Timer.Tick += (_, _) => Guarded(() => CollectionsPoll(sheet));
            sheet.Timer.Start();
        }
        CollectionsPoll(sheet);
        return true;
    }

    private static void CollectionsPoll(CollectionsSheet sheet)
    {
        if (sheet.Closed) return;
        ulong g = AlbumsNative.Generation();
        if (g != sheet.Generation)
        {
            sheet.Generation = g;
            CollectionsReload(sheet);
        }
        long now = Environment.TickCount64;
        if (sheet.SuggestionsAskedAt == 0 || (sheet.SuggestionState == "computing" && now - sheet.SuggestionsAskedAt > 2000))
        {
            sheet.SuggestionsAskedAt = now;
            CollectionsWork(sheet, () => CollectionWords.Suggestions(AlbumsNative.Call(CollectionWords.Request("suggestions"))),
                            got =>
                            {
                                sheet.SuggestionState = got.State;
                                sheet.Cards = got.Cards;
                            }, quiet: true);
        }
    }

    private static void CollectionsReload(CollectionsSheet sheet)
    {
        string itemsId = sheet.Page == "items" ? sheet.ItemsId : "";
        CollectionsWork(sheet, () => (
            list: CollectionWords.Listing(AlbumsNative.Call(CollectionWords.Request("list"))),
            items: itemsId.Length > 0 ? CollectionWords.ItemsOf(AlbumsNative.Call(CollectionWords.Request("items", ("id", itemsId)))) : null),
            got =>
            {
                sheet.Rows = got.list.Rows;
                sheet.Deleted = got.list.Deleted;
                sheet.ReadOnly = got.list.ReadOnly;
                if (got.items is not null) sheet.Items = got.items;
            }, quiet: true);
        sheet.SuggestionsAskedAt = 0;  // answered suggestions drop out of the offer
    }

    // `work` on a worker (each call reads or writes the albums file), `then` back here unless the
    // sheet closed meanwhile; the sheet re-renders after.
    private static void CollectionsWork<T>(CollectionsSheet sheet, Func<T> work, Action<T> then, bool quiet = false)
    {
        Microsoft.UI.Dispatching.DispatcherQueue? queue = Microsoft.UI.Dispatching.DispatcherQueue.GetForCurrentThread();
        if (!quiet)
        {
            sheet.Busy = true;
            RenderCollections(sheet);
        }
        _ = Task.Run(() =>
        {
            T result;
            try
            {
                result = work();
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
                queue?.TryEnqueue(() => Guarded(() =>
                {
                    sheet.Busy = false;
                    sheet.Message = CollectionWords.Error("");
                    RenderCollections(sheet);
                }));
                return;
            }
            queue?.TryEnqueue(() => Guarded(() =>
            {
                if (!quiet) sheet.Busy = false;
                if (sheet.Closed) return;
                then(result);
                RenderCollections(sheet);
            }));
        });
    }

    /// <summary>One edit; a refusal is said in the sheet. The poll re-reads once the generation moves.</summary>
    private static void CollectionsChange(CollectionsSheet sheet, string request, Action<string>? done = null)
    {
        sheet.Message = "";
        CollectionsWork(sheet, () => AlbumsNative.Call(request), answer =>
        {
            if (CollectionWords.ErrorOf(answer) is string error)
            {
                sheet.Message = CollectionWords.Error(error);
                return;
            }
            done?.Invoke(answer);
            CollectionsPoll(sheet);
        });
    }

    /// <summary>Opens a collection in the viewer: its items read now, those gone left out and counted
    /// in the title. how: 0 the canvas, 1 the gallery, 2 a slideshow.</summary>
    private static void CollectionOpen(CollectionsSheet sheet, string id, int how, string entry = "")
    {
        CollectionsWork(sheet, () => CollectionWords.ItemsOf(AlbumsNative.Call(CollectionWords.Request("items", ("id", id)))), got =>
        {
            if (got is null)
            {
                sheet.Message = CollectionWords.Error("MV_ERR_INVALID_ARG");
                return;
            }
            var shown = got.Items.Where(i => !i.Missing && i.Path.Length > 0).ToList();
            if (shown.Count == 0)
            {
                sheet.Message = got.Items.Count == 0 ? $"{got.Name} has nothing in it yet." : $"None of {got.Name}'s items can be found.";
                return;
            }
            int select = Math.Max(0, shown.FindIndex(i => i.Entry == entry));
            string title = CollectionWords.ListTitle(got.Name, got.Items.Count - shown.Count);
            sheet.Flyout?.Hide();
            HostOpenList(title, shown.Select(i => i.Path).ToList(), null, select, how == 1);
            // Only a list that is on its way starts a slideshow when it lands.
            _pendingListSlideshow = how == 2 && _pendingListGallery is not null;
        });
    }

    // ---- the sheet ------------------------------------------------------------------------------

    private static void RenderCollections(CollectionsSheet sheet)
    {
        if (sheet.Closed) return;
        string? focusedTag = sheet.FocusNext.Length > 0 ? sheet.FocusNext
            : sheet.Root.XamlRoot is XamlRoot root ? (FocusManager.GetFocusedElement(root) as FrameworkElement)?.Tag as string : null;
        sheet.FocusNext = "";
        sheet.Focusable.Clear();
        sheet.FocusFirst = null;
        StackPanel r = sheet.Root;
        r.Children.Clear();

        var head = new Grid { ColumnSpacing = Space(8) };
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        if (sheet.Page != "list" && !sheet.Direct)
        {
            Button back = CollectionsButton(sheet, "back", "‹ Collections", () =>
            {
                sheet.Page = "list";
                sheet.Editing = "";
            });
            AutomationProperties.SetName(back, "Back to Collections");
            head.Children.Add(back);
        }
        TextBlock title = Text(CollectionsTitle(sheet), Title, TypeSize(TypeHeading));
        title.TextWrapping = TextWrapping.NoWrap;
        title.TextTrimming = TextTrimming.CharacterEllipsis;
        title.VerticalAlignment = VerticalAlignment.Center;
        AutomationProperties.SetHeadingLevel(title, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level1);
        Grid.SetColumn(title, 1);
        head.Children.Add(title);
        var spinner = new Spinner(14) { Active = sheet.Busy };
        Grid.SetColumn(spinner.Root, 2);
        head.Children.Add(spinner.Root);
        r.Children.Add(head);

        var body = new StackPanel { Spacing = Space(6), XYFocusKeyboardNavigation = XYFocusKeyboardNavigationMode.Enabled };
        switch (sheet.Page)
        {
            case "items": CollectionsItemsPage(sheet, body); break;
            case "add": CollectionsAddPage(sheet, body); break;
            case "folder": CollectionsFolderPage(sheet, body); break;
            default: CollectionsListPage(sheet, body); break;
        }
        r.Children.Add(new ScrollViewer
        {
            Content = body,
            MaxHeight = 560,
            Padding = Pad(0, 0, 12, 0),
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
        });

        if (sheet.Message.Length > 0)
        {
            TextBlock words = Text(sheet.Message, ChromeColour.Accent, TypeSize(TypeNote));
            MarkLive(words);
            r.Children.Add(words);
        }

        var foot = new Grid { ColumnSpacing = Space(8) };
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        if (sheet.Page == "list")
        {
            var left = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
            left.Children.Add(CollectionsButton(sheet, "new", "New Album", () => sheet.Editing = "new", enabled: !sheet.ReadOnly));
            Button fromFolder = CollectionsButton(sheet, "from-folder", "Album from Folder…", () =>
            {
                sheet.Page = "folder";
                sheet.Editing = "folder";
            }, enabled: sheet.Folder.Length > 0 && !sheet.ReadOnly);
            ToolTipService.SetToolTip(fromFolder, sheet.Folder.Length > 0 ? $"Make an album from {CollectionWords.Leaf(sheet.Folder)}"
                                                                          : "Open a folder on this PC first");
            left.Children.Add(fromFolder);
            foot.Children.Add(left);
        }
        Button done = CollectionsButton(sheet, "done", "Done", () => sheet.Flyout?.Hide(), render: false);
        Grid.SetColumn(done, 1);
        foot.Children.Add(done);
        r.Children.Add(foot);

        Control? target = focusedTag is not null && sheet.Focusable.TryGetValue(focusedTag, out Control? again)
            ? again : sheet.FocusFirst ?? done;
        target.Focus(FocusState.Keyboard);
    }

    private static string CollectionsTitle(CollectionsSheet sheet) => sheet.Page switch
    {
        "items" => sheet.Items?.Name is { Length: > 0 } n ? n : "Collection",
        "add" => $"Add {CollectionWords.Items(sheet.AddPaths.Count)} to an album",
        "folder" => "Album from folder",
        _ => "Collections",
    };

    // A sheet button kept by tag across rebuilds; the sheet re-renders after its click.
    private static Button CollectionsButton(CollectionsSheet sheet, string tag, string label, Action click, bool accent = false,
                                            bool enabled = true, bool render = true)
    {
        Button b = SettingsButton(label, () =>
        {
            click();
            if (render) RenderCollections(sheet);
        }, accent);
        b.IsEnabled = enabled && !sheet.Busy;
        CollectionsKeep(sheet, tag, b);
        return b;
    }

    private static void CollectionsKeep(CollectionsSheet sheet, string tag, Control c)
    {
        c.Tag = tag;
        sheet.Focusable[tag] = c;
    }

    private static TextBlock CollectionsHeading(string text)
    {
        TextBlock t = Text(text, Title, TypeSize(TypeBody), bold: true);
        t.Margin = Pad(0, 8, 0, 0);
        AutomationProperties.SetHeadingLevel(t, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level2);
        return t;
    }

    private static UIElement CollectionsThumb(string path, double size, bool missing = false)
    {
        var box = new Border
        {
            Width = size,
            Height = size,
            CornerRadius = Corner(6),
            Background = Brush(ChromeColour.Placeholder),
            VerticalAlignment = VerticalAlignment.Center,
        };
        if (missing)
        {
            box.Child = new FontIcon
            {
                Glyph = "", FontFamily = IconFont, FontSize = TypeSize(TypeBody), Foreground = Brush(Body),
            };
        }
        else if (path.Length > 0)
        {
            var img = new Image { Stretch = Stretch.UniformToFill, Width = size, Height = size };
            box.Child = img;
            LoadSlotThumb(path, img, size);
        }
        AutomationProperties.SetAccessibilityView(box, Microsoft.UI.Xaml.Automation.Peers.AccessibilityView.Raw);
        return box;
    }

    // One row: a cover, the name over a note, then the row's own buttons. The row is a button
    // itself (Enter / a click does its main thing; the menu key opens `menu`).
    private static Button CollectionsRow(CollectionsSheet sheet, string tag, string cover, double size, string name, string note,
                                         Action open, MenuFlyout? menu, bool missing = false,
                                         Func<VirtualKey, bool, bool>? keys = null)
    {
        var grid = new Grid { ColumnSpacing = Space(10) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.Children.Add(CollectionsThumb(cover, size, missing));
        var words = new StackPanel { Spacing = 1, VerticalAlignment = VerticalAlignment.Center };
        TextBlock t = Text(name, missing ? Body : Title, TypeSize(TypeBody));
        t.TextWrapping = TextWrapping.NoWrap;
        t.TextTrimming = TextTrimming.CharacterEllipsis;
        words.Children.Add(t);
        if (note.Length > 0)
        {
            TextBlock n = Text(note, Body, TypeSize(TypeCaption));
            n.TextWrapping = TextWrapping.NoWrap;
            n.TextTrimming = TextTrimming.CharacterEllipsis;
            words.Children.Add(n);
        }
        Grid.SetColumn(words, 1);
        grid.Children.Add(words);
        Button b = ChromeButton(grid, Pad(8, 6, 8, 6), () => open(), align: HorizontalAlignment.Stretch,
                                contentAlign: HorizontalAlignment.Stretch, name: $"{name}, {note}");
        b.AllowFocusOnInteraction = true;
        b.IsEnabled = !sheet.Busy;
        if (menu is not null) b.ContextFlyout = menu;
        if (keys is not null)
        {
            b.KeyDown += (_, e) => Guarded(() =>
            {
                bool ctrl = (Microsoft.UI.Input.InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Control)
                             & Windows.UI.Core.CoreVirtualKeyStates.Down) != 0;
                if (keys(e.Key, ctrl)) e.Handled = true;
            });
        }
        CollectionsKeep(sheet, tag, b);
        return b;
    }

    // An inline name to type (the Mac's TextField): the field, then Cancel and the default button.
    private static UIElement CollectionsAsk(CollectionsSheet sheet, string tag, string placeholder, string start, string verb,
                                            Action<string> answer)
    {
        var line = new Grid { ColumnSpacing = Space(8) };
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var field = new FakeInput(placeholder) { MaxUtf8Bytes = 256 };
        field.SetText(start);
        field.SelectAll();
        AutomationProperties.SetName(field, placeholder);
        CollectionsKeep(sheet, tag, field);
        void Answer()
        {
            string name = field.Text.Trim();
            if (name.Length == 0) return;
            sheet.Editing = "";
            answer(name);
            RenderCollections(sheet);
        }
        field.Submitted += () => Guarded(Answer);
        line.Children.Add(field);
        Button no = CollectionsButton(sheet, tag + ":cancel", "Cancel", () =>
        {
            sheet.Editing = "";
            if (sheet.Direct && sheet.Page == "folder") sheet.Flyout?.Hide();
        });
        Grid.SetColumn(no, 1);
        line.Children.Add(no);
        Button yes = CollectionsButton(sheet, tag + ":ok", verb, Answer, accent: true, render: false);
        Grid.SetColumn(yes, 2);
        line.Children.Add(yes);
        sheet.FocusFirst = field;
        sheet.FocusNext = tag;
        return line;
    }

    // ---- the list ----

    private static void CollectionsListPage(CollectionsSheet sheet, StackPanel body)
    {
        if (sheet.ReadOnly)
        {
            body.Children.Add(Text("The albums file can't be read just now, so nothing here can be changed.",
                                   ChromeColour.Accent, TypeSize(TypeNote)));
        }
        if (sheet.Cards.Count > 0)
        {
            body.Children.Add(CollectionsHeading("Suggested"));
            foreach (SuggestionCard card in sheet.Cards) body.Children.Add(CollectionsSuggestion(sheet, card));
        }
        else if (sheet.SuggestionState == "computing")
        {
            body.Children.Add(CollectionsHeading("Suggested"));
            body.Children.Add(Text("Looking through your library for suggestions…", Body, TypeSize(TypeNote)));
        }
        else
        {
            body.Children.Add(Text("Suggested collections (trips, people, places) come from Local search when it is installed.",
                                   Body, TypeSize(TypeCaption)));
        }

        body.Children.Add(CollectionsHeading("Albums and collections"));
        if (sheet.Editing == "new")
        {
            body.Children.Add(CollectionsAsk(sheet, "new-name", "Album name", "", "Create", name =>
                CollectionsChange(sheet, CollectionWords.Request("create", ("name", name)), answer =>
                    sheet.FocusNext = "row:" + CollectionWords.IdOf(answer))));
        }
        if (sheet.Rows.Count == 0)
        {
            body.Children.Add(Text("No albums yet. New Album makes one; Ctrl+Shift+L adds the photos you've marked to an album.",
                                   Body, TypeSize(TypeNote)));
        }
        foreach (CollectionRow row in sheet.Rows) body.Children.Add(CollectionsCollectionRow(sheet, row));

        if (sheet.Deleted.Count > 0)
        {
            body.Children.Add(CollectionsHeading("Recently deleted"));
            foreach (DeletedCollection d in sheet.Deleted)
            {
                var line = new Grid { ColumnSpacing = Space(8) };
                line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
                line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                var words = new StackPanel { Spacing = 1, VerticalAlignment = VerticalAlignment.Center };
                words.Children.Add(Text(d.Name, Title, TypeSize(TypeBody)));
                words.Children.Add(Text(CollectionWords.Items(d.Count), Body, TypeSize(TypeCaption)));
                line.Children.Add(words);
                string id = d.Id;
                Button restore = CollectionsButton(sheet, "restore:" + id, "Restore", () =>
                    CollectionsChange(sheet, CollectionWords.Request("restore", ("id", id)), _ => sheet.FocusNext = "row:" + id),
                    enabled: !sheet.ReadOnly);
                AutomationProperties.SetName(restore, "Restore " + d.Name);
                Grid.SetColumn(restore, 1);
                line.Children.Add(restore);
                body.Children.Add(line);
            }
        }
        if (sheet.FocusFirst is null && sheet.Rows.Count > 0) sheet.FocusFirst = sheet.Focusable.GetValueOrDefault("row:" + sheet.Rows[0].Id);
    }

    private static UIElement CollectionsSuggestion(CollectionsSheet sheet, SuggestionCard card)
    {
        var col = new StackPanel { Spacing = Space(4) };
        var line = new Grid { ColumnSpacing = Space(8) };
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        string note = card.Reason.Length > 0 ? card.Reason : $"{CollectionWords.Items(card.Count)} · {CollectionWords.Kind(card.Kind)}";
        Button row = CollectionsRow(sheet, "card:" + card.Id, card.CoverPath, 48, card.Name, note,
                                    () => CollectionsChange(sheet, CollectionWords.Answer(card, keep: true)), null,
                                    keys: (key, _) =>
                                    {
                                        if (key != VirtualKey.Delete) return false;
                                        CollectionsChange(sheet, CollectionWords.Answer(card, keep: false));
                                        return true;
                                    });
        ToolTipService.SetToolTip(row, "Enter keeps it; Delete dismisses it");
        line.Children.Add(row);
        var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6), VerticalAlignment = VerticalAlignment.Center };
        buttons.Children.Add(CollectionsButton(sheet, "keep:" + card.Id, "Keep", () =>
            CollectionsChange(sheet, CollectionWords.Answer(card, keep: true)), enabled: !sheet.ReadOnly));
        buttons.Children.Add(CollectionsButton(sheet, "rename-keep:" + card.Id, "Rename and Keep…", () =>
            sheet.Editing = "keep:" + card.Id, enabled: !sheet.ReadOnly));
        buttons.Children.Add(CollectionsButton(sheet, "dismiss:" + card.Id, "Dismiss", () =>
            CollectionsChange(sheet, CollectionWords.Answer(card, keep: false)), enabled: !sheet.ReadOnly));
        Grid.SetColumn(buttons, 1);
        line.Children.Add(buttons);
        col.Children.Add(line);
        if (sheet.Editing == "keep:" + card.Id)
        {
            col.Children.Add(CollectionsAsk(sheet, "keep-name:" + card.Id, "Name", card.Name, "Keep", name =>
                CollectionsChange(sheet, CollectionWords.Answer(card, keep: true, name: name))));
        }
        return col;
    }

    private static UIElement CollectionsCollectionRow(CollectionsSheet sheet, CollectionRow row)
    {
        string id = row.Id;
        int index = sheet.Rows.IndexOf(row);
        void Move(int delta)
        {
            var ids = sheet.Rows.Select(x => x.Id).ToList();
            int pinnedEnd = sheet.Rows.FindIndex(x => !x.Pinned);
            if (pinnedEnd < 0) pinnedEnd = sheet.Rows.Count;
            string? before = row.Pinned ? CollectionWords.Before(ids, index, delta, 0, pinnedEnd)
                                        : CollectionWords.Before(ids, index, delta, pinnedEnd);
            if (before is null) return;
            sheet.FocusNext = "row:" + id;
            CollectionsChange(sheet, CollectionWords.Request("order", ("id", id), ("before", before)));
        }
        var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
        menu.Items.Add(Item("Open", "Enter", () => CollectionOpen(sheet, id, 0)));
        menu.Items.Add(Item("Open as Gallery", null, () => CollectionOpen(sheet, id, 1)));
        menu.Items.Add(Item("Slideshow", null, () => CollectionOpen(sheet, id, 2)));
        menu.Items.Add(Item("Items…", null, () => CollectionsShowItems(sheet, id)));
        if (!sheet.ReadOnly)
        {
            menu.Items.Add(Sep());
            menu.Items.Add(Item("Rename…", "F2", () =>
            {
                sheet.Editing = "rename:" + id;
                RenderCollections(sheet);
            }));
            menu.Items.Add(Item(row.Pinned ? "Unpin" : "Pin to Top", null, () =>
                CollectionsChange(sheet, CollectionWords.Request("pin", ("id", id), ("pinned", !row.Pinned)))));
            menu.Items.Add(Item("Move Up", "Ctrl+Up", () => Move(-1)));
            menu.Items.Add(Item("Move Down", "Ctrl+Down", () => Move(1)));
            menu.Items.Add(Sep());
            menu.Items.Add(Item("Delete", "Delete", () =>
                CollectionsChange(sheet, CollectionWords.Request("delete", ("id", id)), _ =>
                    sheet.Message = $"Deleted {row.Name}. It stays in Recently deleted for 30 days.")));
        }
        string note = row.Detail + (row.Pinned ? " · Pinned" : "");
        var col = new StackPanel { Spacing = Space(4) };
        var line = new Grid { ColumnSpacing = Space(6) };
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        line.Children.Add(CollectionsRow(sheet, "row:" + id, row.Cover, 56, row.Name, note, () => CollectionOpen(sheet, id, 0), menu,
                                         keys: (key, ctrl) =>
                                         {
                                             if (sheet.ReadOnly && key != VirtualKey.Right) return false;
                                             switch (key)
                                             {
                                                 case VirtualKey.F2:
                                                     sheet.Editing = "rename:" + id;
                                                     RenderCollections(sheet);
                                                     return true;
                                                 case VirtualKey.Delete:
                                                     CollectionsChange(sheet, CollectionWords.Request("delete", ("id", id)));
                                                     return true;
                                                 case VirtualKey.Up when ctrl: Move(-1); return true;
                                                 case VirtualKey.Down when ctrl: Move(1); return true;
                                                 case VirtualKey.Right: CollectionsShowItems(sheet, id); return true;
                                                 default: return false;
                                             }
                                         }));
        Button slideshow = CollectionsButton(sheet, "slideshow:" + id, "Slideshow", () => CollectionOpen(sheet, id, 2), render: false);
        AutomationProperties.SetName(slideshow, "Slideshow of " + row.Name);
        Grid.SetColumn(slideshow, 1);
        line.Children.Add(slideshow);
        var more = ChromeButton(new FontIcon { Glyph = "", FontFamily = IconFont, FontSize = TypeSize(TypeBody), Foreground = Brush(Title) },
                                Pad(8, 6, 8, 6), name: "More for " + row.Name, tip: "More for " + row.Name);
        more.AllowFocusOnInteraction = true;
        more.Flyout = menu;
        CollectionsKeep(sheet, "more:" + id, more);
        Grid.SetColumn(more, 2);
        line.Children.Add(more);
        col.Children.Add(line);
        if (sheet.Editing == "rename:" + id)
        {
            col.Children.Add(CollectionsAsk(sheet, "rename-name:" + id, "Name", row.Name, "Rename", name =>
                CollectionsChange(sheet, CollectionWords.Request("rename", ("id", id), ("name", name)))));
        }
        return col;
    }

    private static void CollectionsShowItems(CollectionsSheet sheet, string id)
    {
        sheet.Page = "items";
        sheet.ItemsId = id;
        sheet.Items = null;
        sheet.Editing = "";
        sheet.Message = "";
        CollectionsReload(sheet);
        RenderCollections(sheet);
    }

    // ---- a collection's items ----

    private static void CollectionsItemsPage(CollectionsSheet sheet, StackPanel body)
    {
        string id = sheet.ItemsId;
        CollectionRow? row = sheet.Rows.Find(x => x.Id == id);
        bool follows = row?.Follows ?? false;
        CollectionItems? items = sheet.Items;
        if (items is null)
        {
            body.Children.Add(Text("Reading…", Body, TypeSize(TypeNote)));
            return;
        }
        string summary = CollectionWords.Items(items.Items.Count) + (items.Missing > 0 ? $" · {items.Missing} missing" : "");
        if (follows) summary += $" · kept in step with {row!.Folder}{(row.Subfolders ? " and its subfolders" : "")}";
        body.Children.Add(Text(summary, Body, TypeSize(TypeNote)));
        var bar = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
        bar.Children.Add(CollectionsButton(sheet, "items-open", "Open", () => CollectionOpen(sheet, id, 0), render: false));
        bar.Children.Add(CollectionsButton(sheet, "items-gallery", "Gallery", () => CollectionOpen(sheet, id, 1), render: false));
        bar.Children.Add(CollectionsButton(sheet, "items-slideshow", "Slideshow", () => CollectionOpen(sheet, id, 2), render: false));
        if (follows)
        {
            bar.Children.Add(CollectionsButton(sheet, "stop-follow", "Stop Following Folder", () =>
                CollectionsChange(sheet, CollectionWords.Request("follow", ("id", id), ("follow", false)), _ =>
                    sheet.Message = "Now an album of its own: the folder's files as they are now."), enabled: !sheet.ReadOnly));
        }
        body.Children.Add(bar);
        if (items.FolderMissing)
        {
            body.Children.Add(Text("The folder can't be read just now (a drive unplugged, or the folder renamed). These are the items it had.",
                                   ChromeColour.Accent, TypeSize(TypeNote)));
        }
        if (items.Items.Count == 0)
        {
            body.Children.Add(Text("Nothing in it yet. In the viewer, Ctrl+Shift+L adds the marked photos, or the one on screen.",
                                   Body, TypeSize(TypeNote)));
        }
        var entries = items.Items.Select(i => i.Entry).ToList();
        for (int i = 0; i < items.Items.Count; ++i)
        {
            CollectionItem item = items.Items[i];
            int at = i;
            void Move(int delta)
            {
                if (follows) return;
                string? before = CollectionWords.Before(entries, at, delta);
                if (before is null) return;
                sheet.FocusNext = "item:" + item.Entry;
                CollectionsChange(sheet, CollectionWords.Request("move", ("id", id), ("entry", item.Entry), ("before", before)));
            }
            void Remove() => CollectionsChange(sheet, CollectionWords.Request("remove", ("id", id), ("entries", new[] { item.Entry })));
            void Cover() => CollectionsChange(sheet, CollectionWords.Request("cover", ("id", id), ("entry", item.Entry)), _ =>
                sheet.Message = $"{item.Name} is the cover.");
            MenuFlyout? menu = null;
            if (!follows && !sheet.ReadOnly)
            {
                menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
                if (!item.Missing) menu.Items.Add(Item("Make Cover", null, Cover));
                menu.Items.Add(Item("Move Up", "Ctrl+Up", () => Move(-1)));
                menu.Items.Add(Item("Move Down", "Ctrl+Down", () => Move(1)));
                menu.Items.Add(Sep());
                menu.Items.Add(Item("Remove from Album", "Delete", Remove));
            }
            string note = item.Missing ? "Missing · " + item.Path
                : item.State == "moved" ? "Found at its new place · " + item.Path : item.Path;
            body.Children.Add(CollectionsRow(sheet, "item:" + item.Entry, item.Path, 40, item.Name, note, () =>
            {
                if (!item.Missing) CollectionOpen(sheet, id, 0, item.Entry);
            }, menu, item.Missing, keys: (key, ctrl) =>
            {
                if (follows || sheet.ReadOnly) return false;
                switch (key)
                {
                    case VirtualKey.Delete: Remove(); return true;
                    case VirtualKey.Up when ctrl: Move(-1); return true;
                    case VirtualKey.Down when ctrl: Move(1); return true;
                    default: return false;
                }
            }));
        }
        if (items.Items.Count > 0) sheet.FocusFirst ??= sheet.Focusable.GetValueOrDefault("item:" + items.Items[0].Entry);
    }

    // ---- adding the selection ----

    private static void CollectionsAddPage(CollectionsSheet sheet, StackPanel body)
    {
        int asked = sheet.AddPaths.Count;
        // The island has no notice of its own to post to: the sheet stays, on the list, saying
        // what was added (Esc or Done closes it).
        void Finish(string words)
        {
            sheet.Message = words;
            sheet.Direct = false;
            sheet.Page = "list";
        }
        if (sheet.Editing == "addnew")
        {
            body.Children.Add(CollectionsAsk(sheet, "addnew-name", "New album name", "", "Create and Add", name =>
                CollectionsChange(sheet, CollectionWords.Request("create", ("name", name), ("items", sheet.AddPaths)), _ =>
                    Finish(CollectionWords.Added(asked, asked, name)))));
        }
        else
        {
            body.Children.Add(CollectionsButton(sheet, "addnew", "New Album…", () => sheet.Editing = "addnew", enabled: !sheet.ReadOnly));
        }
        foreach (CollectionRow row in sheet.Rows.Where(x => !x.Follows))
        {
            string id = row.Id;
            string name = row.Name;
            body.Children.Add(CollectionsRow(sheet, "add:" + id, row.Cover, 40, row.Name, row.Detail, () =>
                CollectionsChange(sheet, CollectionWords.Request("add", ("id", id), ("items", sheet.AddPaths)), answer =>
                    Finish(CollectionWords.Added(CollectionWords.EntriesOf(answer), asked, name))), null));
        }
        if (sheet.Editing != "addnew")
        {
            CollectionRow? first = sheet.Rows.Find(x => !x.Follows);
            sheet.FocusFirst ??= first is not null ? sheet.Focusable.GetValueOrDefault("add:" + first.Id)
                                                   : sheet.Focusable.GetValueOrDefault("addnew");
        }
    }

    // ---- a folder as an album ----

    private static void CollectionsFolderPage(CollectionsSheet sheet, StackPanel body)
    {
        body.Children.Add(Text(sheet.Folder, Body, TypeSize(TypeNote)));
        var name = new FakeInput("Album name") { MaxUtf8Bytes = 256 };
        if (sheet.Editing == "folder")
        {
            name.SetText(CollectionWords.Leaf(sheet.Folder));
            name.SelectAll();
            sheet.Editing = "folder-shown";
        }
        AutomationProperties.SetName(name, "Album name");
        CollectionsKeep(sheet, "folder-name", name);
        sheet.FocusFirst = name;
        void Make()
        {
            string typed = name.Text.Trim();
            bool follow = sheet.Follow;
            var fields = new List<(string, object)> { ("path", sheet.Folder), ("follow", follow), ("subfolders", sheet.Subfolders) };
            if (typed.Length > 0) fields.Add(("name", typed));
            string called = typed.Length > 0 ? typed : CollectionWords.Leaf(sheet.Folder);
            CollectionsChange(sheet, CollectionWords.Request("from_folder", fields.ToArray()), answer =>
            {
                sheet.Direct = false;
                sheet.Page = "list";
                sheet.Editing = "";
                sheet.FocusNext = "row:" + CollectionWords.IdOf(answer);
                sheet.Message = follow ? $"Made {called}, kept in step with its folder." : $"Made {called} from the folder's files.";
            });
        }
        name.Submitted += () => Guarded(Make);
        body.Children.Add(name);
        body.Children.Add(CollectionsCheck(sheet, "follow", "Keep in step with the folder", sheet.Follow,
            sheet.Follow ? "New files in the folder appear in the album and deleted ones go. While it follows, the folder decides what is in it."
                         : "Off: the album gets the folder's files as they are now, and is then an album like any other.",
            on => sheet.Follow = on));
        body.Children.Add(CollectionsCheck(sheet, "subfolders", "Include subfolders", sheet.Subfolders, "Their photos and videos too.",
                                           on => sheet.Subfolders = on));
        body.Children.Add(Text("No file is moved, copied or changed: an album only points at them.", Body, TypeSize(TypeCaption)));
        Button cancel = CollectionsButton(sheet, "folder-cancel", "Cancel", () =>
        {
            sheet.Editing = "";
            if (sheet.Direct) sheet.Flyout?.Hide();
            else sheet.Page = "list";
        });
        Button make = CollectionsButton(sheet, "folder-make", "Make Album", Make, accent: true, enabled: !sheet.ReadOnly, render: false);
        body.Children.Add(SheetButtons(cancel, make));
    }

    private static UIElement CollectionsCheck(CollectionsSheet sheet, string tag, string label, bool on, string note, Action<bool> set)
    {
        var col = new StackPanel { Spacing = 2 };
        var box = new CheckBox
        {
            Content = Text(label, Title, TypeSize(TypeBody)),
            IsChecked = on,
            Foreground = Brush(Title),
        };
        box.Click += (_, _) => Guarded(() =>
        {
            set(box.IsChecked == true);
            sheet.FocusNext = tag;
            RenderCollections(sheet);
        });
        AutomationProperties.SetName(box, label);
        CollectionsKeep(sheet, tag, box);
        col.Children.Add(box);
        TextBlock n = Text(note, Body, TypeSize(TypeCaption));
        n.Margin = Pad(28, 0, 0, 0);
        col.Children.Add(n);
        return col;
    }
}

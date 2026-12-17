// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using MediaViewer.Interop;
using MediaViewer.Shared;
using System.Text.Json;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Windows.Foundation;

namespace MediaViewer.Chrome;

/// <summary>
/// docs/plans/remote-admin.md §3 on Windows: a paired server administered from this PC, behind
/// the owner's passphrase, as the Mac's ServerAdminSheet.swift. The folder tree's server row →
/// right-click (or Shift+F10 / the menu key) → "Administer This Server…" opens it, centred like
/// the export sheet. It sends the same {"do":…} verbs the host's own Phone access card sends,
/// through mv_remote_admin_* (ABI 0.47); every one of those blocks, so each runs on a worker and
/// only its answer comes back to the UI thread. The passphrase is never kept here: the field is
/// cleared as Unlock is pressed, and the core keeps only the key made from it, for the unlock's
/// ten minutes. Lock, Done, Esc or any other close forgets it.
/// </summary>
public static partial class IslandHost
{
    private sealed class AdminSheet
    {
        public required string Key;
        public required string Name;
        public required StackPanel Root;
        public Flyout? Flyout;
        public bool? Offered;  // null while asking
        public string Refusal = "";  // why not (ServerAdminWords.RefusalWords): "" unknown or an older server
        public bool Unlocked;
        public bool Busy;
        public bool Closed;
        public string Message = "";
        public List<AdminDevice> Devices = new();
        public List<AdminPerson> People = new();
        public string OwnKey = "";
        public long LockedUntil;  // unix seconds; 0 not locked out
        // In-sheet questions (a ContentDialog cannot open in an island): the row being renamed or
        // removed, and the person being added.
        public string Renaming = "";
        public string Removing = "";
        public bool AddingPerson;
        // Render's focusable controls by tag, so a rebuild puts focus back where it was.
        public readonly Dictionary<string, Control> Focusable = new(StringComparer.Ordinal);
        public Control? FocusFirst;

        public bool LockedOut => LockedUntil > DateTimeOffset.UtcNow.ToUnixTimeSeconds();
        // The shared folders' trash (#834): IslandHost.ServerTrash.cs.
        public TrashView Trash = new();
    }

    private static AdminSheet? _adminSheet;

    /// <summary>The server row's right-click menu: Administer (while it answers) and Forget.</summary>
    private static void AttachServerRowMenu(FrameworkElement row, string key, string name, string state)
    {
        row.ContextRequested += (_, e) =>
        {
            Guarded(() =>
            {
                var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
                if (state == "online") menu.Items.Add(Item("Administer This Server…", null, () => OpenServerAdmin(key, name)));
                menu.Items.Add(Item("Forget", null, () =>
                {
                    RemoteNative.Forget(key);
                    _remoteGen = ulong.MaxValue;
                }));
                if (e.TryGetPosition(row, out Point at)) menu.ShowAt(row, new FlyoutShowOptions { Position = at });
                else menu.ShowAt(row);
            });
            e.Handled = true;
        };
    }

    /// <summary>One field of a server's row in mv_remote_servers_json ("" when not there). Never blocks.</summary>
    private static string ServerAdminField(string key, string field)
    {
        try
        {
            using JsonDocument doc = JsonDocument.Parse(RemoteNative.ServersJson());
            foreach (JsonElement e in doc.RootElement.EnumerateArray())
            {
                if (e.TryGetProperty("key", out JsonElement k) && k.GetString() == key &&
                    e.TryGetProperty(field, out JsonElement v) && v.ValueKind == JsonValueKind.String)
                {
                    return v.GetString() ?? "";
                }
            }
        }
        catch (JsonException) { }
        return "";
    }

    private static void OpenServerAdmin(string key, string name)
    {
        ClosePopup();
        if (_source?.Content is not FrameworkElement anchor) return;
        var sheet = new AdminSheet
        {
            Key = key,
            Name = name,
            Root = new StackPanel { Spacing = Space(14), Width = 560 },
        };
        AutomationProperties.SetName(sheet.Root, "Administer " + name);
        _adminSheet = sheet;
        RenderAdmin(sheet);
        var flyout = new Flyout
        {
            ShouldConstrainToRootBounds = false,
            FlyoutPresenterStyle = SheetPresenterStyle(),
            Placement = FlyoutPlacementMode.BottomEdgeAlignedLeft,
            Content = sheet.Root,
        };
        sheet.Flyout = flyout;
        // As the export sheet: the sheet takes every key but Esc while it is up, so Tab, Enter and
        // Space work its controls, and Esc (the native router's popup close) closes it.
        flyout.Opened += (_, _) =>
        {
            Send(Command.Popup, 1);
            Send(Command.FocusChanged, FocusKind.Text);
            sheet.FocusFirst?.Focus(FocusState.Keyboard);
        };
        flyout.Closed += (_, _) =>
        {
            CloseAdmin(sheet);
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
        if (SheetOrigin(anchor, sheet.Root) is Point origin)
            flyout.ShowAt(anchor, new FlyoutShowOptions { Position = origin, Placement = FlyoutPlacementMode.Bottom });
        else
            flyout.ShowAt(anchor);

        // This PC's own row, whether the server offers it, and an unlock still alive from the last
        // ten minutes (the core kept the key): straight in.
        AdminWork(sheet, () =>
        {
            string own = RemoteNative.AdminOwnKey(key);
            bool offered = RemoteNative.AdminOffered(key);
            AdminAnswer? probe = offered ? AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.List("devices"))) : null;
            string refusal = offered ? "" : ServerAdminField(key, "admin");
            return (own, offered, probe, refusal);
        }, got =>
        {
            sheet.OwnKey = got.own;
            sheet.Offered = got.offered;
            sheet.Refusal = got.refusal;
            if (got.probe is { Ok: true })
            {
                sheet.Unlocked = true;
                AdminRefresh(sheet);
            }
        });
    }

    private static void CloseAdmin(AdminSheet sheet)
    {
        if (sheet.Closed) return;
        sheet.Closed = true;
        if (ReferenceEquals(_adminSheet, sheet)) _adminSheet = null;
        string key = sheet.Key;
        _ = Task.Run(() => RemoteNative.AdminLock(key));
    }

    // `work` on a worker (each native call blocks), `then` back on the UI thread unless the sheet
    // closed meanwhile; the sheet says it is busy in between.
    private static void AdminWork<T>(AdminSheet sheet, Func<T> work, Action<T> then)
    {
        Microsoft.UI.Dispatching.DispatcherQueue? queue = Microsoft.UI.Dispatching.DispatcherQueue.GetForCurrentThread();
        sheet.Busy = true;
        RenderAdmin(sheet);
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
                    sheet.Message = AdminAnswer.Parse("").Words();
                    if (!sheet.Closed) RenderAdmin(sheet);
                }));
                return;
            }
            queue?.TryEnqueue(() => Guarded(() =>
            {
                sheet.Busy = false;
                if (sheet.Closed) return;
                then(result);
                RenderAdmin(sheet);
            }));
        });
    }

    private static void AdminUnlock(AdminSheet sheet, FakeInput field)
    {
        if (sheet.LockedOut || sheet.Busy) return;
        string typed = field.Text;
        field.SetText("");
        if (typed.Length == 0) return;
        sheet.Message = "";
        string key = sheet.Key;
        AdminWork(sheet, () => AdminAnswer.Parse(RemoteNative.AdminUnlock(key, typed)), got =>
        {
            if (!got.Ok)
            {
                sheet.Message = got.Words();
                if (got.Why == "locked-out")
                {
                    sheet.LockedUntil = got.Until > 0 ? got.Until : DateTimeOffset.UtcNow.ToUnixTimeSeconds() + 15 * 60;
                }
                return;
            }
            sheet.LockedUntil = 0;
            sheet.Unlocked = true;
            AdminRefresh(sheet);
        });
    }

    private static void AdminLock(AdminSheet sheet)
    {
        sheet.Unlocked = false;
        sheet.Devices = new();
        sheet.People = new();
        sheet.Trash = new();
        sheet.Renaming = sheet.Removing = "";
        sheet.AddingPerson = false;
        string key = sheet.Key;
        _ = Task.Run(() => RemoteNative.AdminLock(key));
        RenderAdmin(sheet);
    }

    /// <summary>One change, then the lists again. A refusal is said; one for want of an unlock
    /// locks the sheet.</summary>
    private static void AdminChange(AdminSheet sheet, string request)
    {
        sheet.Message = "";
        sheet.Renaming = sheet.Removing = "";
        sheet.AddingPerson = false;
        string key = sheet.Key;
        AdminWork(sheet, () => AdminAnswer.Parse(RemoteNative.AdminRequest(key, request)), got =>
        {
            if (!got.Ok)
            {
                sheet.Message = got.Words();
                if (got.Relocks) sheet.Unlocked = false;
                return;
            }
            AdminRefresh(sheet);
        });
    }

    private static void AdminRefresh(AdminSheet sheet)
    {
        string key = sheet.Key;
        AdminWork(sheet, () => (
            phones: AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.List("devices"))),
            limited: AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.List("grants"))),
            folk: AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.List("people")))), got =>
        {
            if (!got.phones.Ok)
            {
                sheet.Message = got.phones.Words();
                if (got.phones.Why == "needs-unlock") sheet.Unlocked = false;
                return;
            }
            sheet.Devices = ServerAdminWords.Devices(got.phones.Answer, got.limited.Answer);
            sheet.People = ServerAdminWords.People(got.folk.Answer);
            TrashRefresh(sheet);  // the shared folders' trash (#834)
        });
    }

    // ---- the sheet ------------------------------------------------------------------------------

    private static void RenderAdmin(AdminSheet sheet)
    {
        if (sheet.Closed) return;
        // Where focus was, by tag, so the rebuilt sheet keeps it.
        string? focusedTag = sheet.Root.XamlRoot is XamlRoot root
            ? (FocusManager.GetFocusedElement(root) as FrameworkElement)?.Tag as string
            : null;
        sheet.Focusable.Clear();
        sheet.FocusFirst = null;
        StackPanel r = sheet.Root;
        r.Children.Clear();

        var head = new Grid { ColumnSpacing = Space(8) };
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock title = Text("Administer " + sheet.Name, Title, TypeSize(TypeHeading));
        title.TextWrapping = TextWrapping.NoWrap;
        title.TextTrimming = TextTrimming.CharacterEllipsis;
        AutomationProperties.SetHeadingLevel(title, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level1);
        head.Children.Add(title);
        var spinner = new Spinner(14);
        Grid.SetColumn(spinner.Root, 1);
        head.Children.Add(spinner.Root);
        spinner.Active = sheet.Busy;
        r.Children.Add(head);

        if (sheet.Offered is null)
        {
            r.Children.Add(Text("Asking the server…", Body, TypeSize(TypeNote)));
        }
        else if (sheet.Offered == false)
        {
            r.Children.Add(Text(ServerAdminWords.RefusalWords(sheet.Refusal, sheet.Name), Body, TypeSize(TypeNote)));
        }
        else if (!sheet.Unlocked)
        {
            AdminUnlockView(sheet, r);
        }
        else
        {
            AdminManageView(sheet, r);
        }

        if (sheet.Message.Length > 0)
        {
            // A refusal: the warning triangle in the accent, as the bar's warnings are.
            var note = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6) };
            note.Children.Add(new FontIcon
            {
                Glyph = "", FontFamily = IconFont, FontSize = TypeSize(TypeCaption),
                Foreground = Brush(ChromeColour.Accent), VerticalAlignment = VerticalAlignment.Top,
                Margin = Pad(0, 3, 0, 0),
            });
            TextBlock words = Text(sheet.Message, ChromeColour.Accent, TypeSize(TypeNote));
            words.MaxWidth = 530;
            note.Children.Add(words);
            MarkLive(words);
            r.Children.Add(note);
        }

        var foot = new Grid { ColumnSpacing = Space(8) };
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        if (sheet.Unlocked)
        {
            Button lockButton = AdminButton(sheet, "lock", "Lock", () => AdminLock(sheet));
            ToolTipService.SetToolTip(lockButton, "Forget the passphrase on this PC now");
            foot.Children.Add(lockButton);
        }
        Button done = AdminButton(sheet, "done", "Done", () => sheet.Flyout?.Hide());
        Grid.SetColumn(done, 2);
        foot.Children.Add(done);
        r.Children.Add(foot);

        Control? target = focusedTag is not null && sheet.Focusable.TryGetValue(focusedTag, out Control? again)
            ? again : sheet.FocusFirst ?? done;
        sheet.FocusFirst ??= done;
        if (focusedTag is not null || sheet.FocusFirst is FakeInput) target.Focus(FocusState.Keyboard);
    }

    // A sheet button: the Settings fill, focusable by keyboard and kept by tag across rebuilds.
    private static Button AdminButton(AdminSheet sheet, string tag, string label, Action click, bool accent = false,
                                      bool enabled = true)
    {
        Button b = SettingsButton(label, click, accent);
        b.IsEnabled = enabled && !sheet.Busy;
        AdminKeep(sheet, tag, b);
        return b;
    }

    private static void AdminKeep(AdminSheet sheet, string tag, Control c)
    {
        c.Tag = tag;
        sheet.Focusable[tag] = c;
    }

    private static void AdminUnlockView(AdminSheet sheet, StackPanel r)
    {
        r.Children.Add(Text("Enter the server's admin passphrase to manage its phones, computers and people from this PC. "
                            + "It's checked by the server and never kept here.", Body, TypeSize(TypeNote)));
        var line = new Grid { ColumnSpacing = Space(8) };
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        // Not a PasswordBox: it fail-fasts in these islands. FakeInput's Secret draws dots and
        // never copies or exposes the text.
        var field = new FakeInput("Admin passphrase") { Secret = true, MaxUtf8Bytes = 1024 };
        field.IsEnabled = !sheet.LockedOut && !sheet.Busy;
        AutomationProperties.SetName(field, "Admin passphrase");
        AdminKeep(sheet, "passphrase", field);
        Button unlock = AdminButton(sheet, "unlock", "Unlock", () => AdminUnlock(sheet, field), accent: true,
                                    enabled: !sheet.LockedOut);
        field.Submitted += () => Guarded(() => AdminUnlock(sheet, field));
        line.Children.Add(field);
        Grid.SetColumn(unlock, 1);
        line.Children.Add(unlock);
        r.Children.Add(line);
        if (field.IsEnabled) sheet.FocusFirst = field;
    }

    private static void AdminManageView(AdminSheet sheet, StackPanel r)
    {
        var list = new StackPanel { Spacing = Space(6) };
        list.Children.Add(AdminHeading("Phones and computers"));
        if (sheet.Devices.Count == 0) list.Children.Add(Text("Nothing is paired.", Body, TypeSize(TypeNote)));
        foreach (AdminDevice d in sheet.Devices) list.Children.Add(AdminDeviceRow(sheet, d));
        if (sheet.Devices.Any(d => d.Computer && !d.Unlimited))
        {
            list.Children.Add(Text("A computer's role reaches its shared folders once someone presses Finish… on the server "
                                   + "itself.", Body, TypeSize(TypeCaption)));
        }

        var people = new Grid { Margin = Pad(0, 10, 0, 0) };
        people.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        people.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock heading = AdminHeading("People");
        heading.VerticalAlignment = VerticalAlignment.Center;
        people.Children.Add(heading);
        Button add = AdminButton(sheet, "add-person", "Add Person…", () =>
        {
            sheet.AddingPerson = true;
            sheet.Renaming = sheet.Removing = "";
            RenderAdmin(sheet);
            sheet.Focusable.GetValueOrDefault("person-name")?.Focus(FocusState.Keyboard);
        });
        Grid.SetColumn(add, 1);
        people.Children.Add(add);
        list.Children.Add(people);
        if (sheet.AddingPerson)
        {
            list.Children.Add(AdminAsk(sheet, "person-name", "Name", "", "Their devices can change files. You can change that after.",
                                       "Add", name => AdminChange(sheet, ServerAdminWords.PersonSet(name, "change")),
                                       () => sheet.AddingPerson = false));
        }
        if (sheet.People.Count == 0)
        {
            list.Children.Add(Text("No one yet. A person's role is every one of their devices' role.", Body, TypeSize(TypeNote)));
        }
        foreach (AdminPerson p in sheet.People) list.Children.Add(AdminPersonRow(sheet, p));
        AdminTrashSection(sheet, list);  // #834: IslandHost.ServerTrash.cs

        // A short list sits at its own height; only a long one scrolls in a box.
        if (sheet.Devices.Count + sheet.People.Count + sheet.Trash.Folders.Count > 4 || sheet.Trash.Open.Count > 0)
        {
            r.Children.Add(new ScrollViewer
            {
                Content = list,
                MaxHeight = 460,
                Padding = Pad(0, 0, 12, 0),
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            });
        }
        else
        {
            r.Children.Add(list);
        }
    }

    private static TextBlock AdminHeading(string text)
    {
        TextBlock t = Text(text, Title, TypeSize(TypeBody), bold: true);
        AutomationProperties.SetHeadingLevel(t, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level2);
        return t;
    }

    // One row: an icon, the name over a note, then the role and the row's own controls.
    private static Grid AdminRow(string glyph, string name, string note)
    {
        var row = new Grid { ColumnSpacing = Space(8), Padding = Pad(0, 3, 0, 3) };
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(18) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        row.Children.Add(new FontIcon
        {
            Glyph = glyph, FontFamily = IconFont, FontSize = TypeSize(TypeBody), Foreground = Brush(Body),
            VerticalAlignment = VerticalAlignment.Center,
        });
        var words = new StackPanel { Spacing = 1, VerticalAlignment = VerticalAlignment.Center };
        TextBlock title = Text(name, Title, TypeSize(TypeBody));
        title.TextWrapping = TextWrapping.NoWrap;
        title.TextTrimming = TextTrimming.CharacterEllipsis;
        words.Children.Add(title);
        if (note.Length > 0)
        {
            TextBlock n = Text(note, Body, TypeSize(TypeCaption));
            n.TextWrapping = TextWrapping.NoWrap;
            n.TextTrimming = TextTrimming.CharacterEllipsis;
            words.Children.Add(n);
        }
        Grid.SetColumn(words, 1);
        row.Children.Add(words);
        return row;
    }

    // "Can view files ⌄": a button whose menu holds the two roles, the chosen one checked
    // (a Button with a Flyout, the chrome's drop-down; DropDownButton fail-fasts here).
    private static Button AdminRoleButton(AdminSheet sheet, string tag, string role, string what, Action<string> choose)
    {
        var label = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6) };
        label.Children.Add(ButtonLabel(ServerAdminWords.RoleWords(role), TypeSize(TypeNote)));
        label.Children.Add(new FontIcon
        {
            Glyph = "", FontFamily = IconFont, FontSize = TypeSize(10), Foreground = Brush(Body),
            VerticalAlignment = VerticalAlignment.Center,
        });
        Button b = ChromeButton(label, CompactButtonPadding, name: $"Role for {what}: {ServerAdminWords.RoleWords(role)}");
        b.AllowFocusOnInteraction = true;
        FillSettingsButton(b, accent: false);
        b.Padding = Pad(10, 5, 8, 5);
        b.MinWidth = 150;
        b.HorizontalContentAlignment = HorizontalAlignment.Left;
        b.IsEnabled = !sheet.Busy;
        var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
        foreach (string r in new[] { "view", "change" })
        {
            string pick = r;
            menu.Items.Add(CheckItem(ServerAdminWords.RoleWords(r), r == role, () =>
            {
                if (pick != role) choose(pick);
            }));
        }
        b.Flyout = menu;
        AdminKeep(sheet, tag, b);
        return b;
    }

    private static Button AdminIconButton(AdminSheet sheet, string tag, string glyph, string name)
    {
        var b = ChromeButton(new FontIcon
        {
            Glyph = glyph, FontFamily = IconFont, FontSize = TypeSize(TypeBody), Foreground = Brush(Title),
        }, Pad(8, 6, 8, 6), name: name, tip: name);
        b.AllowFocusOnInteraction = true;
        b.IsEnabled = !sheet.Busy;
        AdminKeep(sheet, tag, b);
        return b;
    }

    private static UIElement AdminDeviceRow(AdminSheet sheet, AdminDevice d)
    {
        var col = new StackPanel { Spacing = Space(6) };
        Grid row = AdminRow(d.Computer ? "" : "", d.Name, ServerAdminWords.DeviceNote(d, sheet.OwnKey));
        if (d.Unlimited)
        {
            // A phone that backs up: no view/change here; its backup is turned off on the server's own card.
            TextBlock fixedRole = Text("Can change files", Body, TypeSize(TypeNote));
            fixedRole.VerticalAlignment = VerticalAlignment.Center;
            ToolTipService.SetToolTip(fixedRole, "A phone that backs up. Its backup is turned off on the server's own card.");
            Grid.SetColumn(fixedRole, 2);
            row.Children.Add(fixedRole);
        }
        else if (d.Person.Length == 0)
        {
            Button role = AdminRoleButton(sheet, "role:" + d.Key, d.Role, d.Name,
                                          r => AdminChange(sheet, ServerAdminWords.Grant(d.Key, r)));
            Grid.SetColumn(role, 2);
            row.Children.Add(role);
        }

        Button more = AdminIconButton(sheet, "more:" + d.Key, Glyph.More, "More for " + d.Name);
        var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
        menu.Items.Add(Item("Rename…", null, () =>
        {
            sheet.Renaming = d.Key;
            sheet.Removing = "";
            sheet.AddingPerson = false;
            RenderAdmin(sheet);
            sheet.Focusable.GetValueOrDefault("rename:" + d.Key)?.Focus(FocusState.Keyboard);
        }));
        if (sheet.People.Count > 0)
        {
            var belongs = new MenuFlyoutSubItem { Text = "Belongs To" };
            belongs.Items.Add(CheckItem("Nobody", d.Person.Length == 0,
                                        () => AdminChange(sheet, ServerAdminWords.DevicePerson(d.Key, ""))));
            foreach (AdminPerson p in sheet.People)
            {
                string person = p.Name;
                belongs.Items.Add(CheckItem(person, d.Person == person,
                                            () => AdminChange(sheet, ServerAdminWords.DevicePerson(d.Key, person))));
            }
            menu.Items.Add(belongs);
        }
        if (d.Key != sheet.OwnKey)
        {
            menu.Items.Add(Sep());
            menu.Items.Add(Item("Remove…", null, () =>
            {
                sheet.Removing = d.Key;
                sheet.Renaming = "";
                sheet.AddingPerson = false;
                RenderAdmin(sheet);
                sheet.Focusable.GetValueOrDefault("remove-cancel:" + d.Key)?.Focus(FocusState.Keyboard);
            }));
        }
        more.Flyout = menu;
        Grid.SetColumn(more, 3);
        row.Children.Add(more);
        col.Children.Add(row);

        if (sheet.Renaming == d.Key)
        {
            col.Children.Add(AdminAsk(sheet, "rename:" + d.Key, "Name", d.Name,
                                      $"The name this device is listed under on {sheet.Name}.", "Rename",
                                      name => AdminChange(sheet, ServerAdminWords.Rename(d.Key, name)),
                                      () => sheet.Renaming = ""));
        }
        else if (sheet.Removing == d.Key)
        {
            var ask = new StackPanel { Spacing = Space(8), Margin = Pad(26, 0, 0, 6) };
            ask.Children.Add(Text($"Remove “{d.Name}”? " + (d.AdminNow
                                      ? "It is signed in as admin right now. It loses access at once and has to be paired again."
                                      : "It loses access at once and has to be paired again."),
                                  Title, TypeSize(TypeNote)));
            var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
            buttons.Children.Add(AdminButton(sheet, "remove-cancel:" + d.Key, "Cancel", () =>
            {
                sheet.Removing = "";
                RenderAdmin(sheet);
            }));
            buttons.Children.Add(AdminButton(sheet, "remove:" + d.Key, "Remove", () =>
                AdminChange(sheet, ServerAdminWords.Revoke(d.Key)), accent: true));
            ask.Children.Add(buttons);
            col.Children.Add(ask);
        }
        return col;
    }

    private static UIElement AdminPersonRow(AdminSheet sheet, AdminPerson p)
    {
        Grid row = AdminRow("", p.Name, ServerAdminWords.DevicesWords(p.Devices));
        Button role = AdminRoleButton(sheet, "person-role:" + p.Name, p.Role, p.Name,
                                      r => AdminChange(sheet, ServerAdminWords.PersonSet(p.Name, r)));
        Grid.SetColumn(role, 2);
        row.Children.Add(role);
        Button remove = AdminIconButton(sheet, "person-remove:" + p.Name, "", "Remove " + p.Name);
        ToolTipService.SetToolTip(remove, $"Remove {p.Name}. Their devices keep the access they have.");
        remove.Click += (_, _) => Guarded(() => AdminChange(sheet, ServerAdminWords.PersonRemove(p.Name)));
        Grid.SetColumn(remove, 3);
        row.Children.Add(remove);
        return row;
    }

    // An in-sheet question with one name to type (the Mac's alert with a TextField): the field,
    // what it is for, Cancel and the default button. Enter answers it.
    private static UIElement AdminAsk(AdminSheet sheet, string tag, string placeholder, string start, string note,
                                      string verb, Action<string> answer, Action cancel)
    {
        var ask = new StackPanel { Spacing = Space(8), Margin = Pad(26, 0, 0, 6) };
        ask.Children.Add(Text(note, Body, TypeSize(TypeCaption)));
        var line = new Grid { ColumnSpacing = Space(8) };
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var field = new FakeInput(placeholder) { MaxUtf8Bytes = 256 };
        field.SetText(start);
        field.SelectAll();
        AutomationProperties.SetName(field, placeholder);
        AdminKeep(sheet, tag, field);
        void Answer()
        {
            string name = field.Text.Trim();
            if (name.Length > 0) answer(name);
        }
        field.Submitted += () => Guarded(Answer);
        line.Children.Add(field);
        Button no = AdminButton(sheet, tag + ":cancel", "Cancel", () =>
        {
            cancel();
            RenderAdmin(sheet);
        });
        Grid.SetColumn(no, 1);
        line.Children.Add(no);
        Button yes = AdminButton(sheet, tag + ":ok", verb, Answer, accent: true);
        Grid.SetColumn(yes, 2);
        line.Children.Add(yes);
        ask.Children.Add(line);
        return ask;
    }
}

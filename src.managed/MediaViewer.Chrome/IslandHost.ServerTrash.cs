// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using MediaViewer.Interop;
using MediaViewer.Shared;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;

namespace MediaViewer.Chrome;

/// <summary>
/// Issue #834 on Windows: the Server admin sheet's Trash section, as the Mac's
/// ServerAdminTrash.swift. Each shared folder's trash by the day things were deleted, newest
/// first, with Restore per file; "Empty Trash…" asks inside the sheet with the count and size;
/// and the server's automatic emptying (Never, 30, 90 or 365 days). Every native call runs on a
/// worker through AdminWork; values, words and verbs are ServerAdminWords' trash block.
/// </summary>
public static partial class IslandHost
{
    private sealed class TrashView
    {
        public List<AdminFolder> Folders = new();
        public long? AutoDays;  // null: a server too old to have it
        public readonly Dictionary<string, TrashPage> Pages = new(StringComparer.Ordinal);
        public readonly HashSet<string> Open = new(StringComparer.Ordinal);
        public string Emptying = "";  // the folder whose "Empty Trash…" question is up
        public string Note = "";      // what the last restore or empty did
    }

    /// <summary>The folders and their trash sizes, then each opened folder's list again.</summary>
    private static void TrashRefresh(AdminSheet sheet)
    {
        string key = sheet.Key;
        string[] open = sheet.Trash.Open.ToArray();
        AdminWork(sheet, () =>
        {
            AdminAnswer roots = AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.List("roots")));
            var pages = new Dictionary<string, AdminAnswer>(StringComparer.Ordinal);
            if (roots.Ok)
            {
                foreach (string id in open) pages[id] = AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.TrashList(id)));
            }
            return (roots, pages);
        }, got =>
        {
            if (!TrashOk(sheet, got.roots)) return;
            sheet.Trash.Folders = ServerAdminWords.Folders(got.roots.Answer);
            sheet.Trash.AutoDays = ServerAdminWords.TrashDays(got.roots.Answer);
            foreach ((string id, AdminAnswer page) in got.pages)
            {
                if (page.Ok) sheet.Trash.Pages[id] = ServerAdminWords.Trash(page.Answer);
            }
        });
    }

    // A refusal said; one for want of an unlock locks the sheet. False when it was one.
    private static bool TrashOk(AdminSheet sheet, AdminAnswer got)
    {
        if (got.Ok) return true;
        sheet.Message = got.Words();
        if (got.Relocks) sheet.Unlocked = false;
        return false;
    }

    private static void TrashLoad(AdminSheet sheet, string id, bool more)
    {
        string key = sheet.Key;
        long offset = more && sheet.Trash.Pages.TryGetValue(id, out TrashPage? had) ? Math.Max(0, had.Next) : 0;
        AdminWork(sheet, () => AdminAnswer.Parse(RemoteNative.AdminRequest(key, ServerAdminWords.TrashList(id, offset))), got =>
        {
            if (!TrashOk(sheet, got)) return;
            TrashPage page = ServerAdminWords.Trash(got.Answer);
            if (more && sheet.Trash.Pages.TryGetValue(id, out TrashPage? before))
                page = page with { Items = before.Items.Concat(page.Items).ToList() };
            sheet.Trash.Pages[id] = page;
        });
    }

    // One trash change (restore, empty, the automatic emptying), what it did said, then the lists again.
    private static void TrashChange(AdminSheet sheet, string request, Func<AdminAnswer, string> said)
    {
        sheet.Message = "";
        sheet.Trash.Note = "";
        sheet.Trash.Emptying = "";
        string key = sheet.Key;
        AdminWork(sheet, () => AdminAnswer.Parse(RemoteNative.AdminRequest(key, request)), got =>
        {
            if (!TrashOk(sheet, got)) return;
            sheet.Trash.Note = said(got);
            TrashRefresh(sheet);
        });
    }

    private static long AnswerLong(AdminAnswer a, string name)
    {
        try
        {
            using var doc = System.Text.Json.JsonDocument.Parse(a.Answer);
            return doc.RootElement.TryGetProperty(name, out var v) && v.TryGetInt64(out long n) ? n : 0;
        }
        catch (System.Text.Json.JsonException)
        {
            return 0;
        }
    }

    private static string AnswerText(AdminAnswer a, string name)
    {
        try
        {
            using var doc = System.Text.Json.JsonDocument.Parse(a.Answer);
            return doc.RootElement.TryGetProperty(name, out var v) && v.ValueKind == System.Text.Json.JsonValueKind.String
                ? v.GetString() ?? "" : "";
        }
        catch (System.Text.Json.JsonException)
        {
            return "";
        }
    }

    // ---- the section ----------------------------------------------------------------------------

    private static void AdminTrashSection(AdminSheet sheet, StackPanel list)
    {
        TrashView t = sheet.Trash;
        list.Children.Add(new Border { Height = Space(10) });
        list.Children.Add(AdminHeading("Trash"));
        list.Children.Add(Text("What phones and computers delete in a shared folder waits here until you empty it.",
                               Body, TypeSize(TypeCaption)));
        if (t.AutoDays is long days)
        {
            var line = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
            TextBlock label = Text("Empty automatically", Title, TypeSize(TypeNote));
            label.VerticalAlignment = VerticalAlignment.Center;
            line.Children.Add(label);
            line.Children.Add(TrashDaysButton(sheet, days));
            list.Children.Add(line);
        }
        foreach (AdminFolder f in t.Folders) list.Children.Add(TrashFolderView(sheet, f));
        if (t.Note.Length > 0)
        {
            TextBlock note = Text(t.Note, Body, TypeSize(TypeNote));
            MarkLive(note);
            list.Children.Add(note);
        }
    }

    // "Never ⌄": a button whose menu holds the choices, the chosen one checked (the chrome's drop-down).
    private static Button TrashDaysButton(AdminSheet sheet, long days)
    {
        var label = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(6) };
        label.Children.Add(ButtonLabel(ServerAdminWords.TrashDaysWords(days), TypeSize(TypeNote)));
        label.Children.Add(new FontIcon
        {
            Glyph = "", FontFamily = IconFont, FontSize = TypeSize(10), Foreground = Brush(Body),
            VerticalAlignment = VerticalAlignment.Center,
        });
        Button b = ChromeButton(label, CompactButtonPadding,
                                name: "Empty the trash automatically: " + ServerAdminWords.TrashDaysWords(days));
        b.AllowFocusOnInteraction = true;
        FillSettingsButton(b, accent: false);
        b.Padding = Pad(10, 5, 8, 5);
        b.MinWidth = 150;
        b.HorizontalContentAlignment = HorizontalAlignment.Left;
        b.IsEnabled = !sheet.Busy;
        ToolTipService.SetToolTip(b, "Deletes for good what has been in the trash this long, once a day on the server.");
        var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
        foreach (long choice in ServerAdminWords.TrashDaysChoices)
        {
            long pick = choice;
            menu.Items.Add(CheckItem(ServerAdminWords.TrashDaysWords(pick), pick == days, () =>
            {
                if (pick != days) TrashChange(sheet, ServerAdminWords.SetTrashDays(pick), _ => "");
            }));
        }
        b.Flyout = menu;
        AdminKeep(sheet, "trash-days", b);
        return b;
    }

    private static UIElement TrashFolderView(AdminSheet sheet, AdminFolder f)
    {
        TrashView t = sheet.Trash;
        var col = new StackPanel { Spacing = Space(4) };
        Grid row = AdminRow("", f.Label, ServerAdminWords.TrashSummary(f.TrashFiles, f.TrashBytes));
        if (f.TrashFiles > 0)
        {
            bool open = t.Open.Contains(f.Id);
            Button show = AdminButton(sheet, "trash-show:" + f.Id, open ? "Hide" : "Show", () =>
            {
                if (t.Open.Remove(f.Id))
                {
                    RenderAdmin(sheet);
                    return;
                }
                t.Open.Add(f.Id);
                TrashLoad(sheet, f.Id, more: false);
            });
            AutomationProperties.SetName(show, (open ? "Hide" : "Show") + " the trash of " + f.Label);
            Grid.SetColumn(show, 2);
            row.Children.Add(show);
            Button empty = AdminButton(sheet, "trash-empty:" + f.Id, "Empty Trash…", () =>
            {
                t.Emptying = f.Id;
                RenderAdmin(sheet);
                sheet.Focusable.GetValueOrDefault("trash-empty-cancel:" + f.Id)?.Focus(FocusState.Keyboard);
            });
            AutomationProperties.SetName(empty, "Empty the trash of " + f.Label);
            Grid.SetColumn(empty, 3);
            row.Children.Add(empty);
        }
        col.Children.Add(row);

        if (t.Emptying == f.Id)
        {
            // Asked inside the sheet (a ContentDialog cannot open in an island), as Remove is.
            var ask = new StackPanel { Spacing = Space(8), Margin = Pad(26, 0, 0, 6) };
            ask.Children.Add(Text(ServerAdminWords.EmptyQuestion(f.Label, f.TrashFiles, f.TrashBytes), Title, TypeSize(TypeNote)));
            var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
            buttons.Children.Add(AdminButton(sheet, "trash-empty-cancel:" + f.Id, "Cancel", () =>
            {
                t.Emptying = "";
                RenderAdmin(sheet);
            }));
            buttons.Children.Add(AdminButton(sheet, "trash-empty-ok:" + f.Id, "Empty Trash", () =>
                TrashChange(sheet, ServerAdminWords.TrashEmpty(f.Id),
                            got => ServerAdminWords.EmptiedWords(AnswerLong(got, "count"), AnswerLong(got, "bytes"),
                                                                 AnswerLong(got, "left"))), accent: true));
            ask.Children.Add(buttons);
            col.Children.Add(ask);
        }

        if (t.Open.Contains(f.Id) && t.Pages.TryGetValue(f.Id, out TrashPage? page))
        {
            var items = new StackPanel { Spacing = Space(2), Margin = Pad(26, 0, 0, 4) };
            // Days newest first, as the server sends them; each day's files by where they were.
            foreach (TrashDay day in page.Days)
            {
                List<TrashItem> those = page.Items.Where(i => i.Day == day.Day).ToList();
                if (those.Count == 0) continue;
                TextBlock heading = Text(ServerAdminWords.DayWords(day.Day), Body, TypeSize(TypeCaption), bold: true);
                heading.Margin = Pad(0, 4, 0, 0);
                items.Children.Add(heading);
                foreach (TrashItem item in those) items.Children.Add(TrashItemRow(sheet, f, item));
            }
            if (page.Next >= 0)
                items.Children.Add(AdminButton(sheet, "trash-more:" + f.Id, "Show More", () => TrashLoad(sheet, f.Id, more: true)));
            if (page.Capped)
                items.Children.Add(Text("This trash is very large; only part of it is listed.", Body, TypeSize(TypeCaption)));
            col.Children.Add(items);
        }
        return col;
    }

    private static UIElement TrashItemRow(AdminSheet sheet, AdminFolder f, TrashItem item)
    {
        (string name, string folder) = ServerAdminWords.ItemWords(item);
        var row = new Grid { ColumnSpacing = Space(8) };
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var words = new StackPanel { Spacing = 1, VerticalAlignment = VerticalAlignment.Center };
        TextBlock title = Text(name, Title, TypeSize(TypeNote));
        title.TextWrapping = TextWrapping.NoWrap;
        title.TextTrimming = TextTrimming.CharacterEllipsis;
        words.Children.Add(title);
        if (folder.Length > 0)
        {
            TextBlock where = Text(folder, Body, TypeSize(TypeCaption));
            where.TextWrapping = TextWrapping.NoWrap;
            where.TextTrimming = TextTrimming.CharacterEllipsis;
            words.Children.Add(where);
        }
        row.Children.Add(words);
        TextBlock size = Text(ByteSize.Text(item.Size), Body, TypeSize(TypeCaption));
        size.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(size, 1);
        row.Children.Add(size);
        Button restore = AdminButton(sheet, "trash-restore:" + f.Id + ":" + item.Day + "/" + item.Rel, "Restore", () =>
            TrashChange(sheet, ServerAdminWords.TrashRestore(f.Id, item.Day, item.Rel),
                        got => ServerAdminWords.RestoredWords(item.Rel, AnswerText(got, "rel"))));
        AutomationProperties.SetName(restore, "Restore " + name);
        ToolTipService.SetToolTip(restore, "Put it back where it was. A name taken since gets a number; nothing is replaced.");
        Grid.SetColumn(restore, 2);
        row.Children.Add(restore);
        return row;
    }
}

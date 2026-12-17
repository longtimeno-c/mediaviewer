// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #834: the Server admin sheet's Trash section (src.managed/Shared/ServerAdminWords.cs):
// each shared folder's trash from `roots`, a `trash_list` page, the words the sheet says, and
// the trash verbs as the Mac's ServerAdminSheet.swift sends them.
using System.Globalization;
using System.Text.Json;
using MediaViewer.Shared;

namespace MediaViewer.Chrome.Tests;

public class ServerAdminTrashTests
{
    private static T InCulture<T>(string name, Func<T> f)
    {
        CultureInfo was = CultureInfo.CurrentCulture;
        CultureInfo.CurrentCulture = CultureInfo.GetCultureInfo(name);
        try { return f(); }
        finally { CultureInfo.CurrentCulture = was; }
    }

    [Fact]
    public void FoldersCarryTheirTrashSize()
    {
        List<AdminFolder> f = ServerAdminWords.Folders(
            """{"roots":[{"id":"a1","label":"Photos","path":"D:\\P","trash":{"bytes":4210000,"files":12}},{"id":"b2","label":"Video"},{"label":"no id"}],"trash_days":30}""");
        Assert.Equal(2, f.Count);
        Assert.Equal(new AdminFolder("a1", "Photos", 4210000, 12), f[0]);
        Assert.Equal(new AdminFolder("b2", "Video", 0, 0), f[1]);
        Assert.Empty(ServerAdminWords.Folders("not json"));
    }

    [Fact]
    public void APageOfTheTrashKeepsItsDaysAndWhereTheNextStarts()
    {
        TrashPage p = ServerAdminWords.Trash(
            """{"count":3,"bytes":12,"listed":3,"capped":false,"days":[{"day":"2026-12-14","count":2,"bytes":10},{"day":"2026-12-01","count":1,"bytes":2}],"entries":[{"day":"2026-12-14","rel":"Trips/a.jpg","size":5,"mtime":1797249600},{"day":"2026-12-14","rel":"b.jpg","size":5,"mtime":1},{"day":"","rel":"x"}],"next":2}""");
        Assert.Equal(3, p.Count);
        Assert.Equal(12, p.Bytes);
        Assert.False(p.Capped);
        Assert.Equal(new[] { "2026-12-14", "2026-12-01" }, p.Days.Select(d => d.Day));
        Assert.Equal(2, p.Items.Count);
        Assert.Equal(new TrashItem("2026-12-14", "Trips/a.jpg", 5, 1797249600), p.Items[0]);
        Assert.Equal(2, p.Next);

        TrashPage last = ServerAdminWords.Trash("""{"count":0,"bytes":0,"days":[],"entries":[]}""");
        Assert.Equal(-1, last.Next);
        Assert.Empty(last.Items);
        Assert.Equal(0, ServerAdminWords.Trash("{").Count);
    }

    [Fact]
    public void TheSheetSaysCountsSizesAndDays()
    {
        InCulture("en-GB", () =>
        {
            Assert.Equal("Empty", ServerAdminWords.TrashSummary(0, 0));
            Assert.Equal("1 item · 850 bytes", ServerAdminWords.TrashSummary(1, 850));
            Assert.Equal("12 items · 4.21 MB", ServerAdminWords.TrashSummary(12, 4_210_000));
            Assert.Equal("Permanently delete 12 items (4.21 MB) from the trash of “Photos”? This can't be undone.",
                         ServerAdminWords.EmptyQuestion("Photos", 12, 4_210_000));
            Assert.Equal("Deleted 1 item (850 bytes) for good.", ServerAdminWords.EmptiedWords(1, 850, 0));
            Assert.Equal("Nothing was deleted. Some of it is in use and was left; try again later.",
                         ServerAdminWords.EmptiedWords(0, 0, 1));
            string day = ServerAdminWords.DayWords("2026-12-14");
            Assert.StartsWith("Deleted Monday", day);
            Assert.Contains("14 December 2026", day);
            return 0;
        });
        Assert.Equal("not-a-day", ServerAdminWords.DayWords("not-a-day"));
        Assert.Equal(("a.jpg", "Trips/2026"), ServerAdminWords.ItemWords(new TrashItem("d", "Trips/2026/a.jpg", 0, 0)));
        Assert.Equal(("top.jpg", ""), ServerAdminWords.ItemWords(new TrashItem("d", "top.jpg", 0, 0)));
        Assert.Equal("Put back “a.jpg”.", ServerAdminWords.RestoredWords("a.jpg", "a.jpg"));
        Assert.Equal("Put back as “a (2).jpg”: “a.jpg” was taken.", ServerAdminWords.RestoredWords("a.jpg", "a (2).jpg"));
    }

    [Fact]
    public void TheAutomaticEmptyingIsOffUnlessTheServerSaysOtherwise()
    {
        Assert.Equal(new long[] { 0, 30, 90, 365 }, ServerAdminWords.TrashDaysChoices);
        Assert.Equal(30, ServerAdminWords.TrashDays("""{"roots":[],"trash_days":30}"""));
        Assert.Equal(0, ServerAdminWords.TrashDays("""{"roots":[],"trash_days":0}"""));
        Assert.Null(ServerAdminWords.TrashDays("""{"roots":[]}"""));  // a server from before
        Assert.Null(ServerAdminWords.TrashDays("nope"));
        Assert.Equal("Never", ServerAdminWords.TrashDaysWords(0));
        Assert.Equal("After 90 days", ServerAdminWords.TrashDaysWords(90));
        Assert.Equal("After 1 year", ServerAdminWords.TrashDaysWords(365));
    }

    [Fact]
    public void TheTrashVerbsAreWhatTheServerAsks()
    {
        static JsonElement Parse(string json) => JsonDocument.Parse(json).RootElement.Clone();
        JsonElement list = Parse(ServerAdminWords.TrashList("a1"));
        Assert.Equal("trash_list", list.GetProperty("do").GetString());
        Assert.Equal("a1", list.GetProperty("root").GetString());
        Assert.False(list.TryGetProperty("offset", out _));
        Assert.Equal(200, Parse(ServerAdminWords.TrashList("a1", 200)).GetProperty("offset").GetInt64());
        JsonElement restore = Parse(ServerAdminWords.TrashRestore("a1", "2026-12-14", "Café/a \"b\".jpg"));
        Assert.Equal("trash_restore", restore.GetProperty("do").GetString());
        Assert.Equal("2026-12-14", restore.GetProperty("day").GetString());
        Assert.Equal("Café/a \"b\".jpg", restore.GetProperty("rel").GetString());
        Assert.Equal("trash_empty", Parse(ServerAdminWords.TrashEmpty("a1")).GetProperty("do").GetString());
        JsonElement days = Parse(ServerAdminWords.SetTrashDays(90));
        Assert.Equal("set_trash_days", days.GetProperty("do").GetString());
        Assert.Equal(90, days.GetProperty("days").GetInt64());
    }

    // The Mac's sheet sends the same trash verbs.
    [Fact]
    public void TheMacSheetSendsTheSameTrashVerbs()
    {
        string swift = Repo.Read("src.swift", "MediaViewerChrome", "Sources", "MediaViewerChrome", "ServerTrashWords.swift");
        foreach (string verb in new[] { "\"roots\"", "\"trash_list\"", "\"trash_restore\"", "\"trash_empty\"", "\"set_trash_days\"" })
        {
            Assert.Contains("\"do\": " + verb, swift);
        }
        Assert.Contains("This can't be undone.", swift);
    }
}

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/remote-admin.md: the Windows sheet that administers a paired server
// (src.managed/Shared/ServerAdminWords.cs). The core's answer line parsed, the lists it
// carries, a refusal in the person's words, and the verbs as the host's own card and the
// Mac's ServerAdminSheet.swift send them.
using System.Text.Json;
using MediaViewer.Shared;

namespace MediaViewer.Chrome.Tests;

public class ServerAdminWordsTests
{
    [Fact]
    public void AnAnswerLineKeepsItsObject()
    {
        AdminAnswer a = AdminAnswer.Parse("""{"ok":true,"answer":{"devices":[{"key":"ab","name":"Pixel"}]}}""");
        Assert.True(a.Ok);
        Assert.Contains("\"Pixel\"", a.Answer);
        Assert.Equal("", a.Why);
    }

    [Fact]
    public void ARefusalSaysWhyInWords()
    {
        AdminAnswer wrong = AdminAnswer.Parse(
            """{"ok":false,"error":"permission_denied","why":"passphrase","refusal":{"why":"passphrase"}}""");
        Assert.False(wrong.Ok);
        Assert.Equal("That isn't the admin passphrase.", wrong.Words());
        Assert.False(wrong.Relocks);

        AdminAnswer none = AdminAnswer.Parse("""{"ok":false,"error":"permission_denied","why":"no-passphrase","refusal":{}}""");
        Assert.StartsWith("This server has no admin passphrase yet.", none.Words());

        AdminAnswer again = AdminAnswer.Parse("""{"ok":false,"error":"permission_denied","why":"needs-unlock","refusal":{}}""");
        Assert.True(again.Relocks);
        Assert.True(AdminAnswer.Parse("""{"ok":false,"why":"passphrase-changed"}""").Relocks);
    }

    [Fact]
    public void ALockOutSaysUntilWhen()
    {
        AdminAnswer a = AdminAnswer.Parse(
            """{"ok":false,"error":"permission_denied","why":"locked-out","refusal":{"why":"locked-out","until":1765000000}}""");
        Assert.Equal(1765000000, a.Until);
        Assert.Equal("Too many wrong passphrases. Try again after T1765000000.", a.Words(t => "T" + t));
        Assert.Equal("Too many wrong passphrases. Try again later.",
                     AdminAnswer.Parse("""{"ok":false,"why":"locked-out","refusal":{}}""").Words());
    }

    [Fact]
    public void NoReasonFallsBackOnTheStatus()
    {
        Assert.Equal("The server didn't answer. Check that it's on and connected.",
                     AdminAnswer.Parse("""{"ok":false,"error":"io","why":"","refusal":{}}""").Words());
        Assert.Equal("The server no longer lists that.",
                     AdminAnswer.Parse("""{"ok":false,"error":"not_found","why":"","refusal":{}}""").Words());
        Assert.Equal("The server couldn't do that (busy).",
                     AdminAnswer.Parse("""{"ok":false,"error":"busy","why":"","refusal":{}}""").Words());
        // Not a line at all (a cut one, an older core): not ok, said as no answer.
        AdminAnswer junk = AdminAnswer.Parse("{\"ok\":tr");
        Assert.False(junk.Ok);
        Assert.Equal("{}", junk.Answer);
        Assert.Equal("The server didn't answer. Check that it's on and connected.", junk.Words());
    }

    private const string DevicesAnswer = """
        {"devices":[{"key":"k2","name":"zed's iPhone","desktop":false,"person":"Zed","admin_now":false},
                    {"key":"","name":"keyless"}]}
        """;
    private const string GrantsAnswer = """
        {"grants":[{"key":"k1","name":"Studio PC","desktop":true,"backup":false,"person":"","guest":false,
                    "expires":0,"admin_now":true},
                   {"key":"k3","name":"Guest tablet","desktop":false,"backup":true,"person":"","guest":true,
                    "expires":1765000000,"admin_now":false}]}
        """;

    [Fact]
    public void DevicesComeFromBothListsByName()
    {
        List<AdminDevice> d = ServerAdminWords.Devices(DevicesAnswer, GrantsAnswer);
        Assert.Equal(new[] { "Guest tablet", "Studio PC", "zed's iPhone" }, d.Select(x => x.Name));
        AdminDevice phone = d[2];
        Assert.True(phone.Unlimited);
        Assert.Equal("change", phone.Role);  // a phone that backs up always changes
        Assert.Equal("Zed", phone.Person);
        AdminDevice pc = d[1];
        Assert.True(pc.Computer);
        Assert.False(pc.Unlimited);
        Assert.Equal("view", pc.Role);
        Assert.True(pc.AdminNow);
        Assert.Equal("change", d[0].Role);  // a limited grant that may back up
        Assert.True(d[0].Guest);
        Assert.Equal(1765000000, d[0].Expires);
    }

    [Fact]
    public void ARefusedListGivesNoRows()
    {
        Assert.Empty(ServerAdminWords.Devices("{}", "not json"));
        Assert.Empty(ServerAdminWords.People("{\"people\":7}"));
    }

    [Fact]
    public void PeopleCountTheirDevices()
    {
        List<AdminPerson> p = ServerAdminWords.People(
            """{"people":[{"name":"Zed","role":"change","devices":["k2","k5"]},{"name":"Amy","devices":[]}]}""");
        Assert.Equal(2, p.Count);
        Assert.Equal(new AdminPerson("Zed", "change", 2), p[0]);
        Assert.Equal(new AdminPerson("Amy", "view", 0), p[1]);
        Assert.Equal("2 devices", ServerAdminWords.DevicesWords(p[0].Devices));
        Assert.Equal("1 device", ServerAdminWords.DevicesWords(1));
    }

    [Fact]
    public void ADevicesNoteMarksThisPcAndOthersSignedIn()
    {
        List<AdminDevice> d = ServerAdminWords.Devices(DevicesAnswer, GrantsAnswer);
        // This PC's own row: said so, and not "signed in as admin" (it is this sheet).
        Assert.Equal("This PC", ServerAdminWords.DeviceNote(d[1], "k1"));
        Assert.Equal("Signed in as admin", ServerAdminWords.DeviceNote(d[1], "k9"));
        Assert.Equal("Zed's · Can change files", ServerAdminWords.DeviceNote(d[2], "k1"));
        Assert.Equal("Guest · Until D1765000000", ServerAdminWords.DeviceNote(d[0], "", t => "D" + t));
        // An unknown own key ("") marks nothing.
        Assert.Equal("Signed in as admin", ServerAdminWords.DeviceNote(d[1], ""));
    }

    [Fact]
    public void VerbsAreTheHostCardsOwn()
    {
        static Dictionary<string, string> Fields(string json) =>
            JsonSerializer.Deserialize<Dictionary<string, string>>(json)!;

        Assert.Equal(new Dictionary<string, string> { ["do"] = "devices" }, Fields(ServerAdminWords.List("devices")));
        Assert.Equal(new Dictionary<string, string> { ["do"] = "rename", ["key"] = "k1", ["name"] = "Café PC" },
                     Fields(ServerAdminWords.Rename("k1", "Café PC")));
        Assert.Equal(new Dictionary<string, string> { ["do"] = "revoke", ["key"] = "k1" }, Fields(ServerAdminWords.Revoke("k1")));
        Assert.Equal(new Dictionary<string, string> { ["do"] = "grant", ["key"] = "k1", ["role"] = "change" },
                     Fields(ServerAdminWords.Grant("k1", "change")));
        Assert.Equal(new Dictionary<string, string> { ["do"] = "device_person", ["key"] = "k1", ["person"] = "" },
                     Fields(ServerAdminWords.DevicePerson("k1", "")));
        Assert.Equal(new Dictionary<string, string> { ["do"] = "person_set", ["name"] = "Amy", ["role"] = "view" },
                     Fields(ServerAdminWords.PersonSet("Amy", "view")));
        Assert.Equal(new Dictionary<string, string> { ["do"] = "person_remove", ["name"] = "Amy" },
                     Fields(ServerAdminWords.PersonRemove("Amy")));
        // A typed name goes as UTF-8, quotes escaped.
        Assert.Contains("Café \\\"Z\\\"", ServerAdminWords.Rename("k", "Café \"Z\""));
    }

    // The Mac's sheet sends the same verbs: a drift there is caught here.
    [Fact]
    public void TheMacSheetSendsTheSameVerbs()
    {
        string swift = Repo.Read("src.swift", "MediaViewerChrome", "Sources", "MediaViewerChrome", "ServerAdminSheet.swift");
        foreach (string verb in new[] { "\"rename\"", "\"revoke\"", "\"grant\"", "\"device_person\"", "\"person_set\"",
                                        "\"person_remove\"", "\"devices\"", "\"grants\"", "\"people\"" })
        {
            Assert.Contains("\"do\": " + verb, swift);
        }
        Assert.Contains("That isn't the admin passphrase.", swift);
        Assert.Contains("Too many wrong passphrases. Try again later.", swift);
    }

    [Fact]
    public void RefusalWordsSayWhyAndWhatToDoOnTheServer()
    {
        string phone = ServerAdminWords.RefusalWords("not-computer", "FamilyNas");
        Assert.Contains("knows this PC as a phone", phone);
        Assert.Contains("0.1.48", phone);
        Assert.Contains("This is a computer", phone);
        Assert.Contains("No time limit", ServerAdminWords.RefusalWords("limited", "FamilyNas"));
        Assert.Contains("guest code", ServerAdminWords.RefusalWords("guest", "FamilyNas"));
        // An older server gives no reason: said so, never guessed.
        Assert.Equal(ServerAdminWords.RefusalWords("", "FamilyNas"), ServerAdminWords.RefusalWords("older", "FamilyNas"));
        Assert.Contains("latest update", ServerAdminWords.RefusalWords("older", "FamilyNas"));
    }

    [Fact]
    public void ServerRowDetailNamesStateRoleAndAdmin()
    {
        Assert.Equal("Online · Can change files · Known there as a phone",
                     ServerAdminWords.ServerRowDetail("online", "change", "not-computer"));
        Assert.Equal("Online · Can change files · Can be administered from here",
                     ServerAdminWords.ServerRowDetail("online", "change", "offered"));
        Assert.Equal("Not answering", ServerAdminWords.ServerRowDetail("unreachable", "", ""));
    }
}

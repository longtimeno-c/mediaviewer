// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace MediaViewer.Shared;

/// <summary>One phone or computer a server lists (its <c>devices</c> and <c>grants</c>), as the
/// Mac's ServerAdminSheet.swift AdminDevice.</summary>
/// <param name="Role">"change" or "view": a phone on the unlimited list always changes (it backs up).</param>
/// <param name="Unlimited">On the unlimited list (<c>devices</c>): a phone that backs up. It has no
/// view/change choice here; the host's own card turns its backup off.</param>
/// <param name="AdminNow">Signed in as admin from it right now (this PC, or another).</param>
public sealed record AdminDevice(string Key, string Name, bool Computer, string Role, bool Unlimited,
                                 string Person, bool Guest, long Expires, bool AdminNow);

/// <summary>A person the server's devices may belong to (<c>people</c>).</summary>
public sealed record AdminPerson(string Name, string Role, int Devices);

/// <summary>A shared folder the server lists (<c>roots</c>), with what its trash holds (#834).</summary>
public sealed record AdminFolder(string Id, string Label, long TrashBytes, long TrashFiles);

/// <summary>One file in a shared folder's trash: the day it was deleted (UTC, "2026-12-14") and
/// where it was in the folder.</summary>
public sealed record TrashItem(string Day, string Rel, long Size, long Mtime);

/// <summary>One day of a shared folder's trash: its files and bytes, all of them (not one page).</summary>
public sealed record TrashDay(string Day, long Count, long Bytes);

/// <summary>One page of <c>trash_list</c>: the whole trash's count and size, its days newest
/// first, this page's files, and where the next page starts (-1: none).</summary>
public sealed record TrashPage(long Count, long Bytes, bool Capped, IReadOnlyList<TrashDay> Days,
                               IReadOnlyList<TrashItem> Items, long Next);

/// <summary>
/// docs/plans/remote-admin.md: one answer of mv_remote_admin_unlock / _request (the core's one JSON
/// line, <c>remote::admin_line</c>), the lists it carries, the refusal in the person's words, and
/// the <c>{"do":…}</c> verbs the sheet sends. The same words and verbs as the Mac's sheet
/// (ServerAdminSheet.swift), "this Mac" said as "this PC".
/// </summary>
public sealed class AdminAnswer
{
    public bool Ok { get; private init; }
    /// <summary>The answer's object ("{}" when none), as JSON text.</summary>
    public string Answer { get; private init; } = "{}";
    public string Error { get; private init; } = "io";
    public string Why { get; private init; } = "";
    /// <summary>A lock-out's end (unix seconds; 0 not said).</summary>
    public long Until { get; private init; }

    public static AdminAnswer Parse(string line)
    {
        try
        {
            using JsonDocument doc = JsonDocument.Parse(line);
            JsonElement root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object) return new AdminAnswer();
            long until = 0;
            if (root.TryGetProperty("refusal", out JsonElement refusal) && refusal.ValueKind == JsonValueKind.Object &&
                refusal.TryGetProperty("until", out JsonElement u) && u.ValueKind == JsonValueKind.Number)
            {
                until = u.TryGetInt64(out long whole) ? whole : (long)u.GetDouble();
            }
            return new AdminAnswer
            {
                Ok = root.TryGetProperty("ok", out JsonElement ok) && ok.ValueKind == JsonValueKind.True,
                Answer = root.TryGetProperty("answer", out JsonElement a) && a.ValueKind == JsonValueKind.Object
                    ? a.GetRawText() : "{}",
                Error = Str(root, "error", "io"),
                Why = Str(root, "why", ""),
                Until = until,
            };
        }
        catch (JsonException)
        {
            return new AdminAnswer();
        }
    }

    /// <summary>What the sheet says about a refusal. `time` writes a lock-out's end (local short
    /// time by default).</summary>
    public string Words(Func<long, string>? time = null)
    {
        switch (Why)
        {
            case "no-passphrase":
                return "This server has no admin passphrase yet. Set one on the server first (Settings → Add-ons → Phone access).";
            case "needs-unlock": return "Unlock again with the admin passphrase.";
            case "passphrase": return "That isn't the admin passphrase.";
            case "passphrase-changed": return "The admin passphrase was changed on the server. Unlock with the new one.";
            case "locked-out":
                if (Until > 0)
                {
                    string when = (time ?? ShortTime)(Until);
                    return $"Too many wrong passphrases. Try again after {when}.";
                }
                return "Too many wrong passphrases. Try again later.";
            case "slow-down": return "Wait a moment, then try again.";
        }
        return Error switch
        {
            "permission_denied" => "The server refused that.",
            "not_found" => "The server no longer lists that.",
            "timeout" or "io" or "unreachable" => "The server didn't answer. Check that it's on and connected.",
            _ => $"The server couldn't do that ({Error}).",
        };
    }

    /// <summary>A refusal that means the sheet must ask for the passphrase again.</summary>
    public bool Relocks => Why is "needs-unlock" or "passphrase-changed";

    public static string ShortTime(long unix) =>
        DateTimeOffset.FromUnixTimeSeconds(unix).ToLocalTime().ToString("t", CultureInfo.CurrentCulture);

    private static string Str(JsonElement o, string name, string fallback) =>
        o.TryGetProperty(name, out JsonElement e) && e.ValueKind == JsonValueKind.String ? e.GetString() ?? fallback : fallback;
}

public static class ServerAdminWords
{
    /// <summary>The phones and computers from <c>devices</c> (the unlimited list) and <c>grants</c>,
    /// by name. A row without a key is left out.</summary>
    public static List<AdminDevice> Devices(string devicesAnswer, string grantsAnswer)
    {
        var list = new List<AdminDevice>();
        foreach (JsonElement d in Rows(devicesAnswer, "devices"))
        {
            list.Add(new AdminDevice(Str(d, "key"), Str(d, "name"), Bool(d, "desktop"), "change", true,
                                     Str(d, "person"), false, 0, Bool(d, "admin_now")));
        }
        foreach (JsonElement g in Rows(grantsAnswer, "grants"))
        {
            list.Add(new AdminDevice(Str(g, "key"), Str(g, "name"), Bool(g, "desktop"),
                                     Bool(g, "backup") ? "change" : "view", false, Str(g, "person"),
                                     Bool(g, "guest"), Long(g, "expires"), Bool(g, "admin_now")));
        }
        return list.Where(d => d.Key.Length > 0)
                   .OrderBy(d => d.Name, StringComparer.CurrentCultureIgnoreCase)
                   .ToList();
    }

    public static List<AdminPerson> People(string peopleAnswer) =>
        Rows(peopleAnswer, "people")
            .Select(p => new AdminPerson(Str(p, "name"), p.TryGetProperty("role", out JsonElement r) &&
                                                         r.ValueKind == JsonValueKind.String
                                             ? r.GetString() ?? "view" : "view",
                                         p.TryGetProperty("devices", out JsonElement ds) &&
                                         ds.ValueKind == JsonValueKind.Array ? ds.GetArrayLength() : 0))
            .ToList();

    public static string RoleWords(string role) => role == "change" ? "Can change files" : "Can view files";

    /// <summary>Why a server does not offer its admin to this PC, and what to do (the Mac's
    /// ServerAdminRefusal.words): <paramref name="why"/> is mv_remote_servers_json's "admin".</summary>
    public static string RefusalWords(string why, string server, string computer = "this PC") => why switch
    {
        "not-computer" => $"{server} knows {computer} as a phone, not a computer: it was paired before {server} "
                          + "kept a list of its computers (version 0.1.48). On " + server + "'s own computer, open "
                          + $"MediaViewer → Phone access, find {computer} under the devices and choose This is a "
                          + "computer (it asks for your passphrase). Then choose Administer again here.",
        "limited" => $"{server} gave {computer} access with an end date or to only some folders, and only a computer "
                     + $"with no limit may administer it. On {server}'s own computer, open MediaViewer → Phone "
                     + $"access and give {computer} No time limit and every folder.",
        "guest" => $"{computer} was paired with a guest code, which never administers a server. Pair it again "
                   + $"with an ordinary code from {server}'s Phone access → Pair a device.",
        _ => $"{server} can't be administered from {computer}. It may need the latest update (0.1.53 or later "
             + "says why), or it may be offline.",
    };

    /// <summary>The line under a server in Settings → Servers (the Mac's ServerAdminRefusal.rowDetail).</summary>
    public static string ServerRowDetail(string state, string role, string admin)
    {
        var parts = new List<string>
        {
            state switch
            {
                "online" => "Online",
                "unreachable" => "Not answering",
                "access_ended" => "Access ended",
                "wrong_service" => "Not the paired server",
                "too_old" => "Needs an update",
                _ => "Not asked yet",
            },
        };
        string can = role switch { "admin" => "Admin", "change" => "Can change files", "view" => "Can view files", _ => "" };
        if (can.Length > 0) parts.Add(can);
        string adm = admin switch
        {
            "offered" => "Can be administered from here",
            "not-computer" => "Known there as a phone",
            "limited" => "Limited access",
            "guest" => "Guest",
            _ => "",
        };
        if (adm.Length > 0) parts.Add(adm);
        return string.Join(" · ", parts);
    }

    public static string DevicesWords(int n) => n == 1 ? "1 device" : $"{n} devices";

    /// <summary>The line under a device's name, or "" (the Mac's deviceNote). `time` writes an
    /// end date (local, abbreviated, by default).</summary>
    public static string DeviceNote(AdminDevice d, string ownKey, Func<long, string>? time = null)
    {
        var parts = new List<string>();
        bool own = ownKey.Length > 0 && d.Key == ownKey;
        if (own) parts.Add("This PC");
        if (d.Person.Length > 0) parts.Add($"{d.Person}'s · {RoleWords(d.Role)}");
        if (d.Guest) parts.Add("Guest");
        if (d.Expires > 0) parts.Add("Until " + (time ?? ShortDate)(d.Expires));
        if (d.AdminNow && !own) parts.Add("Signed in as admin");
        return string.Join(" · ", parts);
    }

    public static string ShortDate(long unix) =>
        DateTimeOffset.FromUnixTimeSeconds(unix).ToLocalTime().ToString("g", CultureInfo.CurrentCulture);

    // ---- a shared folder's trash (#834) ------------------------------------------------------

    /// <summary>The shared folders from <c>roots</c>, as listed, with their trash's size.</summary>
    public static List<AdminFolder> Folders(string rootsAnswer) =>
        Rows(rootsAnswer, "roots")
            .Select(r =>
            {
                long bytes = 0, files = 0;
                if (r.TryGetProperty("trash", out JsonElement t) && t.ValueKind == JsonValueKind.Object)
                {
                    bytes = Long(t, "bytes");
                    files = Long(t, "files");
                }
                return new AdminFolder(Str(r, "id"), Str(r, "label"), bytes, files);
            })
            .Where(f => f.Id.Length > 0)
            .ToList();

    /// <summary>One <c>trash_list</c> answer. Anything unreadable is an empty trash.</summary>
    public static TrashPage Trash(string listAnswer)
    {
        var days = Rows(listAnswer, "days").Select(d => new TrashDay(Str(d, "day"), Long(d, "count"), Long(d, "bytes")))
                                           .Where(d => d.Day.Length > 0).ToList();
        var items = Rows(listAnswer, "entries")
                        .Select(e => new TrashItem(Str(e, "day"), Str(e, "rel"), Long(e, "size"), Long(e, "mtime")))
                        .Where(e => e.Day.Length > 0 && e.Rel.Length > 0).ToList();
        long count = 0, bytes = 0, next = -1;
        bool capped = false;
        try
        {
            using JsonDocument doc = JsonDocument.Parse(listAnswer);
            if (doc.RootElement.ValueKind == JsonValueKind.Object)
            {
                count = Long(doc.RootElement, "count");
                bytes = Long(doc.RootElement, "bytes");
                capped = Bool(doc.RootElement, "capped");
                if (doc.RootElement.TryGetProperty("next", out JsonElement n) && n.ValueKind == JsonValueKind.Number &&
                    n.TryGetInt64(out long at)) next = at;
            }
        }
        catch (JsonException)
        {
        }
        return new TrashPage(count, bytes, capped, days, items, next);
    }

    /// <summary>"Empty", "1 item · 850 bytes", "12 items · 4.21 MB".</summary>
    public static string TrashSummary(long files, long bytes) =>
        files <= 0 && bytes <= 0 ? "Empty" : $"{ItemsWords(files)} · {ByteSize.Text(bytes)}";

    public static string ItemsWords(long n) => n == 1 ? "1 item" : $"{n} items";

    /// <summary>A trash day's heading: "Deleted Monday 14 December 2026" in the person's own
    /// date words. The day is UTC, as the server files it.</summary>
    public static string DayWords(string day, CultureInfo? culture = null)
    {
        if (!DateOnly.TryParseExact(day, "yyyy-MM-dd", CultureInfo.InvariantCulture, DateTimeStyles.None, out DateOnly d))
            return day;
        return "Deleted " + d.ToString("D", culture ?? CultureInfo.CurrentCulture);
    }

    /// <summary>The name a trash item is shown by: its file name, with the folder it was in
    /// as the note ("" at the top of the shared folder).</summary>
    public static (string Name, string Folder) ItemWords(TrashItem item)
    {
        int slash = item.Rel.LastIndexOf('/');
        return slash < 0 ? (item.Rel, "") : (item.Rel[(slash + 1)..], item.Rel[..slash]);
    }

    /// <summary>What "Empty Trash…" asks, with the count and size it deletes.</summary>
    public static string EmptyQuestion(string folder, long files, long bytes) =>
        $"Permanently delete {ItemsWords(files)} ({ByteSize.Text(bytes)}) from the trash of “{folder}”? "
        + "This can't be undone.";

    /// <summary>What a restore says: where the file went back to, and that it was renamed
    /// when its name was taken.</summary>
    public static string RestoredWords(string asked, string placed) =>
        placed.Length == 0 || placed == asked
            ? $"Put back “{asked}”."
            : $"Put back as “{placed}”: “{asked}” was taken.";

    /// <summary>What emptying says it did.</summary>
    public static string EmptiedWords(long files, long bytes, long left) =>
        (files <= 0 ? "Nothing was deleted." : $"Deleted {ItemsWords(files)} ({ByteSize.Text(bytes)}) for good.")
        + (left > 0 ? " Some of it is in use and was left; try again later." : "");

    public static string TrashList(string root, long offset = 0) =>
        offset > 0
            ? new JsonObject { ["do"] = "trash_list", ["root"] = root, ["offset"] = offset }.ToJsonString(VerbJson)
            : Verb("trash_list", ("root", root));
    public static string TrashRestore(string root, string day, string rel) =>
        Verb("trash_restore", ("root", root), ("day", day), ("rel", rel));
    public static string TrashEmpty(string root) => Verb("trash_empty", ("root", root));

    /// <summary>The automatic emptying's choices (<c>set_trash_days</c>): 0 is off.</summary>
    public static readonly long[] TrashDaysChoices = { 0, 30, 90, 365 };

    /// <summary>The server's automatic emptying from <c>roots</c>: days, 0 off; null from a
    /// server too old to have it (the sheet then shows no choice).</summary>
    public static long? TrashDays(string rootsAnswer)
    {
        try
        {
            using JsonDocument doc = JsonDocument.Parse(rootsAnswer);
            return doc.RootElement.ValueKind == JsonValueKind.Object &&
                   doc.RootElement.TryGetProperty("trash_days", out JsonElement d) &&
                   d.ValueKind == JsonValueKind.Number && d.TryGetInt64(out long days)
                ? days : null;
        }
        catch (JsonException)
        {
            return null;
        }
    }

    /// <summary>"Never", "After 30 days", "After 1 year".</summary>
    public static string TrashDaysWords(long days) => days switch
    {
        <= 0 => "Never",
        365 => "After 1 year",
        _ => $"After {days} days",
    };

    public static string SetTrashDays(long days) =>
        new JsonObject { ["do"] = "set_trash_days", ["days"] = days }.ToJsonString(VerbJson);

    // ---- the verbs, as the host's own card sends them ----------------------------------------

    public static string List(string what) => Verb(what);
    public static string Rename(string key, string name) => Verb("rename", ("key", key), ("name", name));
    public static string Revoke(string key) => Verb("revoke", ("key", key));
    public static string Grant(string key, string role) => Verb("grant", ("key", key), ("role", role));
    public static string DevicePerson(string key, string person) => Verb("device_person", ("key", key), ("person", person));
    public static string PersonSet(string name, string role) => Verb("person_set", ("name", name), ("role", role));
    public static string PersonRemove(string name) => Verb("person_remove", ("name", name));

    private static string Verb(string what, params (string Name, string Value)[] fields)
    {
        var o = new JsonObject { ["do"] = what };
        foreach ((string name, string value) in fields) o[name] = value;
        return o.ToJsonString(VerbJson);
    }

    // Names as typed (UTF-8, not escaped), as the Mac's JSONSerialization writes them.
    private static readonly JsonSerializerOptions VerbJson =
        new() { Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping };

    private static IEnumerable<JsonElement> Rows(string answer, string name)
    {
        try
        {
            using JsonDocument doc = JsonDocument.Parse(answer);
            if (doc.RootElement.ValueKind != JsonValueKind.Object ||
                !doc.RootElement.TryGetProperty(name, out JsonElement rows) || rows.ValueKind != JsonValueKind.Array)
            {
                return Array.Empty<JsonElement>();
            }
            return rows.EnumerateArray().Where(e => e.ValueKind == JsonValueKind.Object).Select(e => e.Clone()).ToList();
        }
        catch (JsonException)
        {
            return Array.Empty<JsonElement>();
        }
    }

    private static string Str(JsonElement o, string name) =>
        o.TryGetProperty(name, out JsonElement e) && e.ValueKind == JsonValueKind.String ? e.GetString() ?? "" : "";

    private static bool Bool(JsonElement o, string name) =>
        o.TryGetProperty(name, out JsonElement e) && e.ValueKind == JsonValueKind.True;

    private static long Long(JsonElement o, string name) =>
        o.TryGetProperty(name, out JsonElement e) && e.ValueKind == JsonValueKind.Number && e.TryGetInt64(out long v) ? v : 0;
}

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Text.Json;
using System.Text.Json.Nodes;

namespace MediaViewer.Shared;

/// <summary>A live collection: an owner's album or a kept suggestion (mv_albums_call <c>list</c>).</summary>
/// <param name="Folder">The folder it is kept in step with (docs/plans/albums.md §1.1); "" for an ordinary album.</param>
public sealed record CollectionRow(string Id, string Name, int Count, string Cover, string Kind, bool Pinned,
                                   string Folder, bool Subfolders)
{
    public bool Follows => Folder.Length > 0;

    /// <summary>"12 items · Trip", "12 items · Kept in step with Holiday".</summary>
    public string Detail
    {
        get
        {
            string items = CollectionWords.Items(Count);
            if (Follows) return $"{items} · Kept in step with {CollectionWords.Leaf(Folder)}";
            string what = CollectionWords.Kind(Kind);
            return what == "Album" ? items : $"{items} · {what}";
        }
    }
}

/// <summary>An album in Recently deleted (kept 30 days).</summary>
public sealed record DeletedCollection(string Id, string Name, int Count);

/// <summary>One reference in a collection, as <c>items</c> resolved it: here, moved, missing or remote.</summary>
public sealed record CollectionItem(string Entry, string Path, string Name, string State)
{
    public bool Missing => State == "missing";
    /// <summary>What keys its row: the entry, or for a followed folder's file (no entry) its path.</summary>
    public string Key => Entry.Length > 0 ? Entry : "path:" + Path;
}

public sealed record CollectionItems(string Id, string Name, IReadOnlyList<CollectionItem> Items, int Missing,
                                     string Folder, bool FolderMissing);

/// <summary>An offer from a producer. <paramref name="Json"/> is the object exactly as <c>suggestions</c>
/// gave it: keep and dismiss pass it back, the name edited if wanted.</summary>
public sealed record SuggestionCard(string Id, string Kind, string Name, string Reason, int Count, string CoverPath,
                                    string Json);

/// <summary>
/// docs/plans/albums.md (#819): what mv_albums_call's answers (mediaviewer.h 0.49) read as in the
/// Collections sheet, the requests it sends, where a move puts a row, and its words. The twin of
/// the Mac's CollectionsModel.swift.
/// </summary>
public static class CollectionWords
{
    public static string Items(int n) => n == 1 ? "1 item" : $"{n} items";

    public static string Leaf(string path)
    {
        string trimmed = path.TrimEnd('/', '\\');
        int cut = Math.Max(trimmed.LastIndexOf('/'), trimmed.LastIndexOf('\\'));
        return cut >= 0 ? trimmed[(cut + 1)..] : trimmed;
    }

    public static string Kind(string kind) => kind switch
    {
        "trip" => "Trip",
        "on-this-day" => "On this day",
        "person" => "Person",
        "place" => "Place",
        "event" => "Event",
        "highlights" => "Highlights",
        _ => "Album",
    };

    /// <summary>The viewer's list title: the name, and how many items could not be found.</summary>
    public static string ListTitle(string name, int missing) => missing == 0 ? name : $"{name} ({missing} missing)";

    public static string Added(int added, int asked, string name)
    {
        if (added == 0) return asked == 1 ? $"Already in {name}" : $"Already all in {name}";
        return $"Added {Items(added)} to {name}";
    }

    public static string Error(string status) => status switch
    {
        "MV_ERR_PERMISSION_DENIED" => "The albums file can't be read, so nothing was changed.",
        "MV_ERR_INVALID_ARG" => "That couldn't be done (the album or a file may be gone).",
        _ => "That couldn't be done.",
    };

    // ---- answers ----

    private static JsonObject Object(string text)
    {
        try
        {
            return JsonNode.Parse(text.Length == 0 ? "{}" : text) as JsonObject ?? new JsonObject();
        }
        catch (JsonException)
        {
            return new JsonObject();
        }
    }

    private static string Str(JsonNode? o, string key) =>
        o?[key] is JsonValue v && v.TryGetValue(out string? s) ? s ?? "" : "";

    private static int Int(JsonNode? o, string key) =>
        o?[key] is JsonValue v && v.TryGetValue(out double d) ? (int)d : 0;

    private static bool Bool(JsonNode? o, string key) =>
        o?[key] is JsonValue v && v.TryGetValue(out bool b) && b;

    /// <summary>The core's refusal, when the answer is one (<c>{"error":"&lt;status&gt;"}</c>).</summary>
    public static string? ErrorOf(string answer)
    {
        string e = Str(Object(answer), "error");
        return e.Length > 0 ? e : null;
    }

    public static string IdOf(string answer) => Str(Object(answer), "id");

    public static int EntriesOf(string answer)
    {
        var o = Object(answer);
        return o["count"] is JsonValue c && c.TryGetValue<int>(out int n) ? n : (o["entries"] as JsonArray)?.Count ?? 0;
    }

    public static (List<CollectionRow> Rows, List<DeletedCollection> Deleted, bool ReadOnly) Listing(string text)
    {
        JsonObject o = Object(text);
        var rows = new List<CollectionRow>();
        foreach (JsonNode? a in o["albums"] as JsonArray ?? new JsonArray())
        {
            string id = Str(a, "id");
            if (id.Length == 0) continue;
            string kind = Str(a, "kind");
            rows.Add(new CollectionRow(id, Str(a, "name"), Int(a, "count"), Str(a, "cover"),
                                       kind.Length == 0 ? "album" : kind, Bool(a, "pinned"), Str(a, "folder"),
                                       Bool(a, "subfolders")));
        }
        var deleted = new List<DeletedCollection>();
        foreach (JsonNode? a in o["deleted"] as JsonArray ?? new JsonArray())
        {
            string id = Str(a, "id");
            if (id.Length > 0) deleted.Add(new DeletedCollection(id, Str(a, "name"), Int(a, "count")));
        }
        return (rows, deleted, Bool(o, "read_only"));
    }

    public static CollectionItems? ItemsOf(string text)
    {
        JsonObject o = Object(text);
        string id = Str(o, "id");
        if (id.Length == 0) return null;
        var items = new List<CollectionItem>();
        foreach (JsonNode? r in o["items"] as JsonArray ?? new JsonArray())
        {
            string entry = Str(r, "entry");
            string path = Str(r, "path");
            if (entry.Length == 0 && path.Length == 0) continue;  // a followed folder's file has a path and no entry
            string name = Str(r, "name");
            string state = Str(r, "state");
            items.Add(new CollectionItem(entry, path, name.Length > 0 ? name : Leaf(path), state.Length > 0 ? state : "here"));
        }
        return new CollectionItems(id, Str(o, "name"), items, Int(o, "missing"), Str(o, "folder"), Bool(o, "folder_missing"));
    }

    /// <summary>"ready", "computing" or "unavailable" (also for anything unreadable), and the cards.</summary>
    public static (string State, List<SuggestionCard> Cards) Suggestions(string text)
    {
        JsonObject o = Object(text);
        string state = Str(o, "state");
        if (state != "ready" && state != "computing") state = "unavailable";
        var cards = new List<SuggestionCard>();
        foreach (JsonNode? s in o["suggestions"] as JsonArray ?? new JsonArray())
        {
            string id = Str(s, "id");
            if (id.Length == 0 || s is null) continue;
            cards.Add(new SuggestionCard(id, Str(s, "kind"), Str(s, "name"), Str(s, "reason"), Int(s, "count"),
                                         Str(s, "cover_path"), s.ToJsonString()));
        }
        return (state, cards);
    }

    // ---- requests ----

    /// <summary>{"do":verb, …fields}; a field's value is a string, a bool or a list of strings.</summary>
    public static string Request(string verb, params (string Key, object Value)[] fields)
    {
        var o = new JsonObject { ["do"] = verb };
        foreach ((string key, object value) in fields)
        {
            o[key] = value switch
            {
                string s => JsonValue.Create(s),
                bool b => JsonValue.Create(b),
                IEnumerable<string> list => new JsonArray(list.Select(x => (JsonNode?)JsonValue.Create(x)).ToArray()),
                JsonNode node => node,
                _ => null,
            };
        }
        return o.ToJsonString();
    }

    /// <summary>keep (with the name as edited; empty keeps the producer's) or dismiss.</summary>
    public static string Answer(SuggestionCard card, bool keep, string name = "")
    {
        JsonObject s = Object(card.Json);
        string trimmed = name.Trim();
        if (keep && trimmed.Length > 0) s["name"] = trimmed;
        return Request(keep ? "keep" : "dismiss", ("suggestion", s));
    }

    /// <summary>
    /// The <c>before</c> that moves <paramref name="ids"/>[index] one place up (-1) or down (+1), as the
    /// <c>move</c> and <c>order</c> verbs take it ("" is the end); null when it cannot go that way.
    /// [groupStart, groupEnd) keeps pinned collections among themselves.
    /// </summary>
    public static string? Before(IReadOnlyList<string> ids, int index, int delta, int groupStart = 0, int? groupEnd = null)
    {
        int end = Math.Min(groupEnd ?? ids.Count, ids.Count);
        if (index < groupStart || index >= end) return null;
        if (delta < 0) return index - 1 >= groupStart ? ids[index - 1] : null;
        if (index + 1 >= end) return null;
        return index + 2 < ids.Count ? ids[index + 2] : "";
    }
}

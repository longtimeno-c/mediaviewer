// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Text.Json;
using MediaViewer.Interop;

namespace MediaViewer.Ai.Chrome;

/// <summary>
/// Ctrl+Shift+T (#814, docs/design/16 "Gallery"): All photos, every indexed photo and clip
/// newest first with No date last, and its Memories row (On this day, trips), for the
/// host's gallery to group by date. The Mac's AIChrome builds the same from the same calls.
/// </summary>
/// <remarks>
/// [worker]: <see cref="Read"/> runs the pack's timeline_items_json and moments_json, both
/// reads of the index; never on the UI thread. Rule 6: no path or name reaches a log.
/// </remarks>
internal static class AllPhotos
{
    internal const string Title = "All photos";
    internal const int Months = 2;  // io::date_group::months: the gallery's Group when it is None

    // The timeline's scope: every indexed root, photos and clips.
    private const uint Kinds = (uint)(MvAiKinds.Photos | MvAiKinds.Videos);
    private const MvAiScope Scope = MvAiScope.All;
    // Every day there is, and No date (timeline::parse_ranges).
    private const string Everything = "00010101-99991231,none";

    internal sealed record Listing(List<string> Paths, List<int> Days, string MemoriesJson);

    internal static int TodayKey()
    {
        DateTime now = DateTime.Now;
        return now.Year * 10000 + now.Month * 100 + now.Day;
    }

    /// <summary>The list and its Memories, or null when the pack could not answer.</summary>
    internal static Listing? Read(AiApi api, int today)
    {
        var paths = new List<string>();
        var ids = new List<long>();
        var days = new List<int>();
        try
        {
            using JsonDocument doc = JsonDocument.Parse(api.TimelineItemsJson(Everything, null, Scope, Kinds));
            JsonElement root = doc.RootElement;
            JsonElement p = root.GetProperty("paths"), i = root.GetProperty("ids");
            bool hasDays = root.TryGetProperty("days", out JsonElement d) && d.ValueKind == JsonValueKind.Array;
            int n = p.GetArrayLength();
            for (int k = 0; k < n; ++k)
            {
                string? path = p[k].GetString();
                if (string.IsNullOrEmpty(path)) continue;
                paths.Add(path);
                ids.Add(k < i.GetArrayLength() ? i[k].GetInt64() : 0);
                days.Add(hasDays && k < d.GetArrayLength() ? d[k].GetInt32() : 0);
            }
        }
        catch (Exception ex) when (ex is MediaViewerException or JsonException or InvalidOperationException
                                       or KeyNotFoundException or FormatException or IndexOutOfRangeException)
        {
            return null;
        }
        // On this day and trips are extras: without them All photos still opens.
        string memories = "[]";
        try
        {
            memories = Memories(api.MomentsJson(today, null, Scope, Kinds), today, ids, days);
        }
        catch (Exception ex) when (ex is MediaViewerException or JsonException or InvalidOperationException
                                       or FormatException)
        {
        }
        return new Listing(paths, days, memories);
    }

    /// <summary>
    /// moments_json's On this day and trips as the gallery's cards: each memory's days are
    /// contiguous in All photos (newest first), so it is a first position, a count and a
    /// cover position there.
    /// </summary>
    internal static string Memories(string momentsJson, int today, IReadOnlyList<long> ids, IReadOnlyList<int> days)
    {
        var at = new Dictionary<long, int>(ids.Count);
        for (int k = 0; k < ids.Count; ++k) at.TryAdd(ids[k], k);
        using JsonDocument doc = JsonDocument.Parse(momentsJson);
        JsonElement root = doc.RootElement;
        using var buffer = new MemoryStream();
        using (var w = new Utf8JsonWriter(buffer))
        {
            w.WriteStartArray();
            if (root.TryGetProperty("on_this_day", out JsonElement otd) && otd.ValueKind == JsonValueKind.Array)
            {
                foreach (JsonElement o in otd.EnumerateArray())
                {
                    int day = (int)Long(o, "day");
                    if (!Span(days, day, day, out int first, out int count)) continue;
                    int years = today / 10000 - day / 10000;
                    string title = years == 1 ? "A year ago" : $"{years.ToString(CultureInfo.CurrentCulture)} years ago";
                    Write(w, title, $"{DayText(day)} · {Count(count)}", first, count,
                          Cover(at, Long(o, "cover"), first, count));
                }
            }
            if (root.TryGetProperty("trips", out JsonElement trips) && trips.ValueKind == JsonValueKind.Array)
            {
                foreach (JsonElement o in trips.EnumerateArray())
                {
                    int a = (int)Long(o, "first"), b = (int)Long(o, "last");
                    if (!Span(days, a, b, out int first, out int count)) continue;
                    string name = o.TryGetProperty("name", out JsonElement n) && n.ValueKind == JsonValueKind.String
                        ? n.GetString() ?? "" : "";
                    Write(w, name.Length == 0 ? "A trip" : name, $"{RangeText(a, b)} · {Count(count)}", first, count,
                          Cover(at, Long(o, "cover"), first, count));
                }
            }
            w.WriteEndArray();
        }
        return System.Text.Encoding.UTF8.GetString(buffer.ToArray());
    }

    // The positions whose day is in [a, b]: the first, and how many.
    private static bool Span(IReadOnlyList<int> days, int a, int b, out int first, out int count)
    {
        first = -1;
        count = 0;
        if (a <= 0 || b < a) return false;
        for (int k = 0; k < days.Count; ++k)
        {
            if (days[k] < a || days[k] > b) continue;
            if (first < 0) first = k;
            ++count;
        }
        return first >= 0;
    }

    private static int Cover(Dictionary<long, int> at, long id, int first, int count) =>
        at.TryGetValue(id, out int k) && k >= first && k < first + count ? k : first;

    private static void Write(Utf8JsonWriter w, string title, string detail, int first, int count, int cover)
    {
        w.WriteStartObject();
        w.WriteString("title", title);
        w.WriteString("detail", detail);
        w.WriteNumber("first", first);
        w.WriteNumber("count", count);
        w.WriteNumber("cover", cover);
        w.WriteEndObject();
    }

    private static long Long(JsonElement o, string name) =>
        o.TryGetProperty(name, out JsonElement v) && v.ValueKind == JsonValueKind.Number ? v.GetInt64() : 0;

    private static string Count(int n) => n.ToString("N0", CultureInfo.CurrentCulture);

    private static DateTime? Date(int key)
    {
        int y = key / 10000, m = key / 100 % 100, d = key % 100;
        if (y is < 1 or > 9999 || m is < 1 or > 12 || d < 1 || d > DateTime.DaysInMonth(y, m)) return null;
        return new DateTime(y, m, d);
    }

    // "Sat 14 Dec 2024".
    private static string DayText(int key) =>
        Date(key) is DateTime d ? d.ToString("ddd d MMM yyyy", CultureInfo.CurrentCulture) : "";

    // "29 – 31 Dec 2025", "29 Nov – 3 Dec 2025", "29 Dec 2024 – 2 Jan 2025".
    private static string RangeText(int first, int last)
    {
        if (Date(first) is not DateTime a || Date(last) is not DateTime b) return "";
        CultureInfo c = CultureInfo.CurrentCulture;
        if (first == last) return DayText(first);
        if (a.Year != b.Year) return $"{a.ToString("d MMM yyyy", c)} – {b.ToString("d MMM yyyy", c)}";
        if (a.Month != b.Month) return $"{a.ToString("d MMM", c)} – {b.ToString("d MMM yyyy", c)}";
        return $"{a.Day.ToString(c)} – {b.ToString("d MMM yyyy", c)}";
    }
}

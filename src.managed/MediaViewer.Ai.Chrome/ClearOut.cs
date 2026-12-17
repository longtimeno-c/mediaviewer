// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 S2: Clear out on Windows, the twin of src.swift/AIChrome/ClearOut.swift.
// The pile summary is a small owned window; a pile is reviewed one item at a
// time on the viewer's own canvas: the chrome opens it as a result list and
// tells the host (IClearOutHost) so the native router is in mode::review
// (X / ← bin, K / → keep, ↓ / S skip, Ctrl+Z undo, Shift+K keep all like this,
// Esc leave; all rebindable). The keys come back as SearchCommand kinds. A
// panel over the canvas that never takes focus shows the reasons and progress.
//
// Nothing here moves, bins or writes a file: a bin is staged in the pack's
// clearout.db; moving it is S3. Every ClearoutJson call runs on the thread pool.
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Nodes;
using MediaViewer.Interop;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;

namespace MediaViewer.Ai.Chrome;

/// <summary>What the pack answers, parsed; the review's state. UI thread only.</summary>
internal sealed class ClearOutModel
{
    internal sealed record Pile(string Id, long Count, long Bytes, IReadOnlyList<string> Sample);
    internal sealed record Item(string Key, string Kind, long Bytes, long When, string Screen, IReadOnlyList<string> Reasons);
    internal sealed record Staged(string Key, string Pile, string Place, long Bytes, bool Gone, bool Changed,
                                  IReadOnlyList<string> ProtectedBy);
    internal sealed record PileRule(string Place, string Pile);

    private readonly AiChrome _chrome;
    private int _generation;
    // This pile's decisions, newest last, so Ctrl+Z moves back to them; Rule is
    // the "keep all like this" rule a keep came with ("" none, "pile", "like").
    private readonly List<(string Key, string Decision, long Bytes, string Rule)> _steps = new();
    // One per review: an answer for a review that ended is dropped.
    private int _reviewGen;
    // The review asked the viewer for Index; until the viewer's selection
    // lands (a FolderSelected completion), Index is the item on the canvas.
    private bool _selectPending;

    internal event Action? Changed;

    internal ClearOutModel(AiChrome chrome) => _chrome = chrome;

    internal string Session { get; private set; } = Guid.NewGuid().ToString();
    internal bool Loading { get; private set; }
    internal bool Failed { get; private set; }
    internal bool Busy { get; private set; }
    internal bool StagedScreen { get; private set; }
    internal bool ScopeFolder { get; set; }
    internal List<Pile> Piles { get; } = new();
    internal HashSet<string> SkippedPiles { get; } = new();
    internal long ProtectedCount { get; private set; }
    internal long StagedCount { get; private set; }
    internal long StagedBytes { get; private set; }
    internal bool Looks { get; private set; }
    internal List<Staged> StagedItems { get; } = new();
    internal List<PileRule> Rules { get; } = new();
    internal List<string> LikeRules { get; } = new();

    internal bool Reviewing { get; private set; }
    internal string PileId { get; private set; } = "";
    internal List<Item> Items { get; } = new();
    internal int Index { get; private set; }
    internal int Total { get; private set; }
    internal int Decided { get; private set; }
    internal long BinnedBytes { get; private set; }
    internal Item? Current => Index >= 0 && Index < Items.Count ? Items[Index] : null;
    internal IEnumerable<Pile> ShownPiles => Piles.Where(p => !SkippedPiles.Contains(p.Id));
    internal IEnumerable<Staged> Movable => StagedItems.Where(s => !s.Gone && !s.Changed && s.ProtectedBy.Count == 0);

    // ---- the pack, off the UI thread ----------------------------------------------------

    private void Ask(string op, JsonObject? extra, Action<JsonObject?> done)
    {
        var r = new JsonObject { ["do"] = op, ["session"] = Session };
        string? folder = _chrome.Folder;
        if (ScopeFolder && !string.IsNullOrEmpty(folder)) r["dir"] = folder;
        if (extra is not null)
        {
            foreach (KeyValuePair<string, JsonNode?> kv in extra.ToList())
            {
                extra.Remove(kv.Key);
                r[kv.Key] = kv.Value;
            }
        }
        string request = r.ToJsonString();
        AiApi api = _chrome.Api;
        _ = Task.Run(() =>
        {
            JsonObject? answer = null;
            try
            {
                answer = JsonNode.Parse(api.ClearoutJson(request)) as JsonObject;
                if (answer?["error"] is not null) answer = null;
            }
            catch (Exception) { answer = null; }  // detached, malformed, …: the callback still runs
            try { _chrome.Host.Post(() => done(answer)); }
            catch (InvalidOperationException) { }  // the chrome detached meanwhile
        });
    }

    private static long L(JsonNode? n) => n is JsonValue v && v.TryGetValue(out long l) ? l : 0;
    private static string S(JsonNode? n) => n is JsonValue v && v.TryGetValue(out string? s) ? s ?? "" : "";
    private static bool B(JsonNode? n) => n is JsonValue v && v.TryGetValue(out bool b) && b;
    private static List<string> Strings(JsonNode? n) =>
        n is JsonArray a ? a.Select(S).Where(s => s.Length > 0).ToList() : new List<string>();

    // ---- the summary ----------------------------------------------------------------------

    internal void Opened()
    {
        Session = Guid.NewGuid().ToString();
        _steps.Clear();
        SkippedPiles.Clear();
        StagedScreen = false;
        if (string.IsNullOrEmpty(_chrome.Folder)) ScopeFolder = false;
        Refresh();
    }

    internal void Refresh()
    {
        int g = ++_generation;
        Loading = true;
        Changed?.Invoke();
        Ask("summary", null, s =>
        {
            if (g != _generation) return;
            Loading = false;
            Failed = s is null;
            if (s is not null)
            {
                Piles.Clear();
                if (s["piles"] is JsonArray piles)
                {
                    foreach (JsonNode? p in piles)
                    {
                        if (L(p?["count"]) <= 0) continue;
                        Piles.Add(new Pile(S(p?["id"]), L(p?["count"]), L(p?["bytes"]), Strings(p?["sample"])));
                    }
                }
                ProtectedCount = L(s["protected"]);
                StagedCount = L(s["staged"]);
                StagedBytes = L(s["staged_bytes"]);
                Looks = B(s["looks"]);
            }
            Changed?.Invoke();
        });
        Ask("rules", null, r =>
        {
            if (g != _generation || r is null) return;
            Rules.Clear();
            if (r["piles"] is JsonArray piles)
            {
                foreach (JsonNode? p in piles) Rules.Add(new PileRule(S(p?["place"]), S(p?["pile"])));
            }
            LikeRules.Clear();
            LikeRules.AddRange(Strings(r["like"]));
            Changed?.Invoke();
        });
    }

    internal void SkipPile(string id)
    {
        SkippedPiles.Add(id);
        Changed?.Invoke();
    }

    internal void RemoveRule(PileRule rule) =>
        Ask("keep_pile", new JsonObject { ["place"] = rule.Place, ["pile"] = rule.Pile, ["keep"] = false }, _ => Refresh());

    internal void RemoveLike(string key) =>
        Ask("keep_like", new JsonObject { ["key"] = key, ["keep"] = false }, _ => Refresh());

    // ---- the review -------------------------------------------------------------------------

    /// <summary>Every item of the pile is decided: the last stays, so Ctrl+Z still works, until Done or Esc.</summary>
    internal bool Finished { get; private set; }

    private static List<Item> ItemsOf(JsonObject? j) =>
        j?["items"] is JsonArray a
            ? a.Select(i => new Item(S(i?["key"]), S(i?["kind"]), L(i?["bytes"]), L(i?["when"]), S(i?["screen"]),
                                     Strings(i?["reasons"]))).Where(i => i.Key.Length > 0).ToList()
            : new List<Item>();

    private bool Live(int gen) => Reviewing && gen == _reviewGen;

    private void Say(string text)
    {
        try { _chrome.Host.SetStatus(text); }
        catch (InvalidOperationException) { }
    }

    internal void Review(string pile)
    {
        if (Busy) return;
        Busy = true;
        Changed?.Invoke();
        Ask("pile", new JsonObject { ["pile"] = pile, ["limit"] = 500 }, j =>
        {
            Busy = false;
            List<Item> list = ItemsOf(j);
            if (list.Count == 0)
            {
                Refresh();
                return;
            }
            _reviewGen++;
            PileId = pile;
            Items.Clear();
            Items.AddRange(list);
            Total = (int)L(j?["total"]);
            Index = 0;
            Decided = 0;
            BinnedBytes = 0;
            Finished = false;
            _selectPending = false;
            _steps.Clear();
            Reviewing = true;
            _chrome.ClearOutOpenList(ClearOutText.Pile(pile), list.Select(i => i.Key).ToList(), 0);
            Changed?.Invoke();
        });
    }

    /// <summary>
    /// The item on the canvas: the viewer's (a filmstrip click moves it),
    /// unless the review's own step there has not landed. False when the viewer
    /// shows nothing of this pile: nothing is decided for an item not on screen.
    /// </summary>
    private bool SyncIndex()
    {
        string path = _chrome.Host.CurrentItem().Path;
        if (Current is Item c && string.Equals(c.Key, path, StringComparison.OrdinalIgnoreCase))
        {
            _selectPending = false;
            return true;
        }
        int i = Items.FindIndex(it => string.Equals(it.Key, path, StringComparison.OrdinalIgnoreCase));
        if (i < 0) return false;
        if (!_selectPending) Index = i;
        return true;
    }

    /// <summary>The item decisions apply to, or null (and why, said once).</summary>
    private Item? Target()
    {
        if (!SyncIndex())
        {
            Leave(leaveList: false);
            return null;
        }
        if (Finished || Current is not Item item)
        {
            Say("Every item in this pile is decided. Done or Esc goes back.");
            return null;
        }
        return item;
    }

    internal void Decide(string decision)
    {
        if (!Reviewing || Busy) return;
        if (Target() is not Item item) return;
        int gen = _reviewGen;
        Busy = true;
        Changed?.Invoke();
        Ask("decide", new JsonObject { ["key"] = item.Key, ["decision"] = decision, ["pile"] = PileId }, ok =>
        {
            Busy = false;
            if (!Live(gen)) return;
            if (ok is null)
            {
                Say("Clear out could not save that decision.");
                Changed?.Invoke();
                return;
            }
            _steps.Add((item.Key, decision, item.Bytes, ""));
            Decided++;
            if (decision == "bin") BinnedBytes += item.Bytes;
            Advance();
        });
    }

    private void Advance()
    {
        if (Index + 1 < Items.Count)
        {
            Index++;
            _selectPending = true;
            _chrome.ClearOutSelect(Index);
        }
        else
        {
            Finished = true;
        }
        Changed?.Invoke();
    }

    internal void Undo()
    {
        if (!Reviewing || Busy) return;
        if (_steps.Count == 0)
        {
            Say("Nothing to undo in this pile.");
            return;
        }
        (string stepKey, string _, long _, string rule) = _steps[^1];
        int gen = _reviewGen;
        Busy = true;
        Changed?.Invoke();
        Ask("undo", null, j =>
        {
            void Done()
            {
                Busy = false;
                if (!Live(gen)) return;
                string key = S(j?["key"]);
                if (key.Length > 0)
                {
                    int last = _steps.FindLastIndex(s => s.Key == key);
                    if (last >= 0)
                    {
                        (string _, string decision, long bytes, string _) = _steps[last];
                        _steps.RemoveAt(last);
                        Decided = Math.Max(0, Decided - 1);
                        if (decision == "bin") BinnedBytes = Math.Max(0, BinnedBytes - bytes);
                    }
                    Finished = false;
                    int i = Items.FindIndex(it => it.Key == key);
                    if (i >= 0)
                    {
                        Index = i;
                        _selectPending = true;
                        _chrome.ClearOutSelect(i);
                    }
                }
                Changed?.Invoke();
            }
            // The rule a keep came with is taken back with it.
            if (rule == "pile") Ask("keep_pile", new JsonObject { ["key"] = stepKey, ["pile"] = PileId, ["keep"] = false }, _ => Done());
            else if (rule == "like") Ask("keep_like", new JsonObject { ["key"] = stepKey, ["keep"] = false }, _ => Done());
            else Done();
        });
    }

    /// <summary>Shift+K's two scopes: this pile in this place, or ones that look like this one.</summary>
    internal void KeepAllLikeThis(bool byPile)
    {
        if (!Reviewing || Busy) return;
        if (Target() is not Item item) return;
        int gen = _reviewGen;
        Busy = true;
        Changed?.Invoke();
        JsonObject rule = byPile ? new JsonObject { ["key"] = item.Key, ["pile"] = PileId } : new JsonObject { ["key"] = item.Key };
        Ask(byPile ? "keep_pile" : "keep_like", rule, ruled =>
        {
            if (ruled is null)
            {
                // The keep only with its rule: a refused rule leaves the item undecided.
                Busy = false;
                Say("Clear out could not save that rule.");
                Changed?.Invoke();
                return;
            }
            Ask("decide", new JsonObject { ["key"] = item.Key, ["decision"] = "keep", ["pile"] = PileId }, kept =>
            {
                if (kept is null)
                {
                    Busy = false;
                    Say("Clear out could not save that decision.");
                    Changed?.Invoke();
                    return;
                }
                if (Live(gen))
                {
                    _steps.Add((item.Key, "keep", item.Bytes, byPile ? "pile" : "like"));
                    Decided++;
                }
                // What the rule now keeps leaves the review: read the pile again.
                Ask("pile", new JsonObject { ["pile"] = PileId, ["limit"] = 500 }, j =>
                {
                    Busy = false;
                    if (!Live(gen)) return;
                    List<Item> list = ItemsOf(j);
                    if (list.Count == 0)
                    {
                        Finished = true;
                        Changed?.Invoke();
                        return;
                    }
                    Items.Clear();
                    Items.AddRange(list);
                    Total = Decided + (int)L(j?["total"]);
                    Index = 0;
                    _selectPending = false;
                    _chrome.ClearOutOpenList(ClearOutText.Pile(PileId), list.Select(i => i.Key).ToList(), 0);
                    Changed?.Invoke();
                });
            });
        });
    }

    /// <summary>Esc (the host left mode::review already), the list closed another way, or Done.</summary>
    internal void Leave(bool leaveList)
    {
        if (!Reviewing) return;
        Reviewing = false;
        _reviewGen++;
        Finished = false;
        Items.Clear();
        _chrome.ClearOutReviewEnded(leaveList);
        Refresh();
    }

    // ---- the final summary -----------------------------------------------------------------

    internal void OpenStaged()
    {
        StagedScreen = true;
        Changed?.Invoke();
        Ask("staged", null, j =>
        {
            StagedItems.Clear();
            if (j?["items"] is JsonArray a)
            {
                foreach (JsonNode? i in a)
                {
                    StagedItems.Add(new Staged(S(i?["key"]), S(i?["pile"]), S(i?["place"]), L(i?["bytes"]),
                                               B(i?["gone"]), B(i?["changed"]), Strings(i?["protected"])));
                }
            }
            Changed?.Invoke();
        });
    }

    internal void BackToSummary()
    {
        StagedScreen = false;
        Refresh();
    }

    internal void Unstage(string key) =>
        Ask("forget", new JsonObject { ["keys"] = new JsonArray(key) }, ok =>
        {
            if (ok is null) return;
            StagedItems.RemoveAll(s => s.Key == key);
            Changed?.Invoke();
        });
}

/// <summary>The words the review shows (the Mac's ClearOutText).</summary>
internal static class ClearOutText
{
    internal static string Pile(string id) => id switch
    {
        "likely_junk" => "Likely junk",
        "old_screenshots" => "Screenshots older than a year",
        "recent_screenshots" => "Recent screenshots",
        "screen_recordings" => "Screen recordings",
        "downloaded_clips" => "Downloaded clips",
        "short_clips" => "Clips under 3 seconds",
        "black_shots" => "Black, blank and pocket shots",
        "saved_from_apps" => "Saved from messages and apps",
        "memes_and_apps" => "Memes and app screens",
        "rejected" => "Things you rejected",
        "old_documents" => "Old receipts and documents",
        _ => id,
    };

    internal static string Why(string id) => id switch
    {
        "likely_junk" => "Several strong signs at once: the surest of every pile.",
        "old_screenshots" => "Screenshots you took more than a year ago.",
        "recent_screenshots" => "Screenshots from the last year, past their first month.",
        "screen_recordings" => "Recordings of a phone or computer screen.",
        "downloaded_clips" => "Clips saved from TikTok, Reels, Shorts and the like.",
        "short_clips" => "Clips under 3 seconds, often started by accident.",
        "black_shots" => "Nearly black or blank pictures, and shots from a pocket.",
        "saved_from_apps" => "Pictures saved from WhatsApp, Telegram and other apps.",
        "memes_and_apps" => "Memes, chats and app screens with no camera behind them.",
        "rejected" => "Things you marked as rejected.",
        "old_documents" => "Receipts, tickets and documents over 7 years old. Never picked for you.",
        _ => "",
    };

    internal static string Reason(string id, string screen) => id switch
    {
        "screenshot" => "Screenshot",
        "screenshot_name" => "Named as a screenshot",
        "screen_size" => screen.Length == 0 ? "Screen size" : $"At {screen} size",
        "png" => "PNG",
        "no_camera" => "No camera",
        "screen_recording" => "Screen recording",
        "screen_recording_name" => "Named as a recording",
        "short" => "Very short",
        "vertical" => "Vertical",
        "reencoded" => "Re-encoded",
        "downloaded_name" => "Downloader's name",
        "app_handle" => "An app's handle",
        "black" => "Nearly black",
        "blank" => "Blank",
        "pocket" => "Looks like a pocket",
        "blurry" => "Blurry",
        "messaging_name" => "Saved from a chat app",
        "messaging_size" => "A chat app's size",
        "no_date" => "No date taken",
        "looks_app" => "Looks like an app",
        "looks_chat" => "Looks like a chat",
        "looks_meme" => "Looks like a meme",
        "text" => "Mostly text",
        "over_a_year" => "Over a year old",
        "rejected" => "Rejected",
        "document" => "A document",
        "app_name" => "An app's name",
        _ => id.Replace('_', ' '),
    };

    internal static string Protection(string id) => id switch
    {
        "favourite" => "now a favourite",
        "rated" => "now rated",
        "labelled" => "now labelled",
        "in_album" => "now in an album",
        "named_person" => "has someone you named",
        "identity" => "looks like an ID",
        "document" => "looks like a document",
        "edited" => "now edited",
        "too_young" => "under a month old",
        "kept" => "kept since",
        "pile_kept" or "like_kept" => "kept by a rule since",
        "not_read" => "not read yet",
        _ => id.Replace('_', ' '),
    };

    internal static string? Age(long when)
    {
        if (when <= 0) return null;
        long days = (DateTimeOffset.UtcNow.ToUnixTimeSeconds() - when) / 86_400;
        if (days >= 730) return $"{days / 365} years old";
        if (days >= 365) return "1 year old";
        if (days >= 60) return $"{days / 30} months old";
        return null;
    }

    internal static string PlaceLine(string place) =>
        $"{place}: moved to the Recycle Bin. Restore it from there.";

    internal static string Count(long n) => n.ToString("N0", CultureInfo.CurrentCulture);

    internal static string Bytes(long n)
    {
        string[] units = { "bytes", "KB", "MB", "GB", "TB" };
        double v = n;
        int u = 0;
        while (v >= 1000 && u < units.Length - 1)
        {
            v /= 1000;
            u++;
        }
        return u == 0 ? $"{n} bytes" : $"{v.ToString(v < 10 ? "0.#" : "0", CultureInfo.CurrentCulture)} {units[u]}";
    }
}

/// <summary>A pile's sample or a staged item: the shell's thumbnail, read off the UI thread.</summary>
internal static class ClearOutThumb
{
    internal static Border Make(Look look, string path, double side)
    {
        var image = new Image { Stretch = Stretch.UniformToFill, Width = side, Height = side };
        var tile = new Border
        {
            Width = side,
            Height = side,
            CornerRadius = new CornerRadius(6),
            Background = look.Tint(AddonColour.Hairline, 0x60),
            Child = image,
        };
        AutomationProperties.SetName(tile, System.IO.Path.GetFileName(path));
        _ = LoadAsync(image, path, (uint)Math.Ceiling(side * 2));
        return tile;
    }

    private static async Task LoadAsync(Image target, string path, uint px)
    {
        try
        {
            Windows.Storage.StorageFile file = await Windows.Storage.StorageFile.GetFileFromPathAsync(path);
            using Windows.Storage.FileProperties.StorageItemThumbnail thumb =
                await file.GetThumbnailAsync(Windows.Storage.FileProperties.ThumbnailMode.SingleItem, px);
            if (thumb is null) return;
            var bitmap = new BitmapImage { DecodePixelWidth = (int)px };
            await bitmap.SetSourceAsync(thumb);
            target.Source = bitmap;
        }
        catch (Exception ex) when (ex is UnauthorizedAccessException or System.IO.IOException or ArgumentException or COMException)
        {
            // Gone, offline or unreadable: the tile stays blank.
        }
    }
}

/// <summary>The pile summary and the final summary, in one small owned window.</summary>
internal sealed class ClearOutWindow : Window
{
    private readonly AiChrome _chrome;
    private readonly Look _look;
    private readonly ClearOutModel _model;
    private readonly Grid _root = new() { Padding = new Thickness(20), RowSpacing = 12 };
    private bool _closed;

    internal ClearOutWindow(AiChrome chrome, ClearOutModel model)
    {
        _chrome = chrome;
        _look = chrome.Look;
        _model = model;
        Title = "Clear out";
        if (AppWindow.Presenter is not OverlappedPresenter) AppWindow.SetPresenter(OverlappedPresenter.Create());
        if (AppWindow.Presenter is OverlappedPresenter p) p.IsMaximizable = false;
        Native.Adopt(WinRT.Interop.WindowNative.GetWindowHandle(this), chrome.Host.MainWindow);
        Closed += (_, _) =>
        {
            _closed = true;
            _model.Changed -= Render;
        };
        _root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        _root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        _root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        _look.Dress(this, _root);
        Content = _root;
        _model.Changed += Render;
    }

    internal bool IsClosed => _closed;

    internal void Present()
    {
        AppWindow.MoveAndResize(Native.CentreOver(_chrome.Host.MainWindow, 720, 640));
        Render();
        Activate();
    }

    internal void Hide() => AppWindow.Hide();

    private void Render()
    {
        if (_closed) return;
        _root.Children.Clear();
        if (_model.StagedScreen) RenderStaged();
        else RenderSummary();
    }

    private void Put(UIElement e, int row)
    {
        Grid.SetRow((FrameworkElement)e, row);
        _root.Children.Add(e);
    }

    private ScrollViewer Scroll(UIElement content) => new()
    {
        Content = content,
        HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
        VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
    };

    private void RenderSummary()
    {
        var head = new Grid { ColumnSpacing = 8 };
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var words = new StackPanel { Spacing = 4 };
        TextBlock title = _look.Text("Clear out", 20, AddonColour.Title);
        title.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        AutomationProperties.SetHeadingLevel(title, Microsoft.UI.Xaml.Automation.Peers.AutomationHeadingLevel.Level1);
        words.Children.Add(title);
        words.Children.Add(_look.Text(
            "Review likely junk one at a time. Nothing moves until you confirm the final summary.", 13));
        head.Children.Add(words);
        if (!string.IsNullOrEmpty(_chrome.Folder))
        {
            var scope = new CheckBox { Content = "This folder only", IsChecked = _model.ScopeFolder, FontFamily = _look.Font };
            scope.Click += (_, _) =>
            {
                _model.ScopeFolder = scope.IsChecked == true;
                _model.Refresh();
            };
            Grid.SetColumn(scope, 1);
            head.Children.Add(scope);
        }
        Put(head, 0);

        var body = new StackPanel { Spacing = 10, Padding = new Thickness(0, 0, 12, 0) };
        if (_model.Loading && _model.Piles.Count == 0) body.Children.Add(_look.Text("Reading the index…", 13));
        else if (_model.Failed) body.Children.Add(_look.Text("Clear out could not read the index. Try again when indexing is done.", 13));
        else if (!_model.ShownPiles.Any()) body.Children.Add(_look.Text("Nothing to clear out here. Protected items are never suggested.", 13));
        foreach (ClearOutModel.Pile pile in _model.ShownPiles) body.Children.Add(PileCard(pile));
        if (_model.ProtectedCount > 0)
        {
            body.Children.Add(_look.Text(
                $"{ClearOutText.Count(_model.ProtectedCount)} more are protected and never shown: ratings, labels, " +
                "people you named, IDs and recent documents.", 12));
        }
        if (_model.Rules.Count > 0 || _model.LikeRules.Count > 0) body.Children.Add(RulesCard());
        Put(Scroll(body), 1);

        var foot = new Grid { ColumnSpacing = 8 };
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock staged = _look.Text(_model.StagedCount > 0
            ? $"{ClearOutText.Count(_model.StagedCount)} staged · {ClearOutText.Bytes(_model.StagedBytes)}"
            : "Nothing staged yet", 12);
        staged.VerticalAlignment = VerticalAlignment.Center;
        foot.Children.Add(staged);
        Button final = _look.Button("Final summary…", _model.OpenStaged, accent: true);
        final.IsEnabled = _model.StagedCount > 0;
        Grid.SetColumn(final, 1);
        foot.Children.Add(final);
        Put(foot, 2);
    }

    private Border PileCard(ClearOutModel.Pile pile)
    {
        var stack = new StackPanel { Spacing = 6 };
        var top = new Grid { ColumnSpacing = 8 };
        top.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        top.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        top.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock name = _look.Text($"{ClearOutText.Pile(pile.Id)}   {ClearOutText.Count(pile.Count)} · {ClearOutText.Bytes(pile.Bytes)}",
                                    15, AddonColour.Title, wrap: false);
        name.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        top.Children.Add(name);
        Button skip = _look.Button("Skip this pile", () => _model.SkipPile(pile.Id));
        Grid.SetColumn(skip, 1);
        top.Children.Add(skip);
        Button review = _look.Button("Review", () => _model.Review(pile.Id), accent: true);
        review.IsEnabled = !_model.Busy;
        Grid.SetColumn(review, 2);
        top.Children.Add(review);
        stack.Children.Add(top);
        stack.Children.Add(_look.Text(ClearOutText.Why(pile.Id), 12));
        var strip = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
        foreach (string key in pile.Sample) strip.Children.Add(ClearOutThumb.Make(_look, key, 72));
        stack.Children.Add(strip);
        Border card = _look.Card(stack);
        AutomationProperties.SetName(card, $"{ClearOutText.Pile(pile.Id)}, {pile.Count} items");
        return card;
    }

    private Border RulesCard()
    {
        var stack = new StackPanel { Spacing = 6 };
        stack.Children.Add(_look.Text("Kept by your rules", 14, AddonColour.Title));
        foreach (ClearOutModel.PileRule rule in _model.Rules)
        {
            var row = new Grid { ColumnSpacing = 8 };
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            row.Children.Add(_look.Text($"{ClearOutText.Pile(rule.Pile)} in {rule.Place}", 12, wrap: false));
            Button remove = _look.Button("Remove", () => _model.RemoveRule(rule));
            Grid.SetColumn(remove, 1);
            row.Children.Add(remove);
            stack.Children.Add(row);
        }
        foreach (string key in _model.LikeRules)
        {
            var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
            row.Children.Add(ClearOutThumb.Make(_look, key, 40));
            row.Children.Add(_look.Button("Stop keeping ones like this", () => _model.RemoveLike(key)));
            stack.Children.Add(row);
        }
        return _look.Card(stack);
    }

    private void RenderStaged()
    {
        var head = new StackPanel { Spacing = 4 };
        Button back = _look.Button("‹ Piles", _model.BackToSummary);
        back.HorizontalAlignment = HorizontalAlignment.Left;
        head.Children.Add(back);
        TextBlock title = _look.Text("Final summary", 20, AddonColour.Title);
        title.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        head.Children.Add(title);
        head.Children.Add(_look.Text("Untick anything you want to keep.", 13));
        Put(head, 0);

        var body = new StackPanel { Spacing = 14, Padding = new Thickness(0, 0, 12, 0) };
        foreach (IGrouping<string, ClearOutModel.Staged> place in _model.StagedItems.GroupBy(s => s.Place))
        {
            var group = new StackPanel { Spacing = 6 };
            group.Children.Add(_look.Text(ClearOutText.PlaceLine(place.Key), 12));
            group.Children.Add(_look.Text(
                $"{place.Count()} items · {ClearOutText.Bytes(place.Sum(s => s.Bytes))}", 13, AddonColour.Title));
            var grid = new VariableSizedWrapGrid { Orientation = Orientation.Horizontal, ItemWidth = 112, ItemHeight = 134 };
            foreach (ClearOutModel.Staged item in place) grid.Children.Add(StagedTile(item));
            group.Children.Add(grid);
            body.Children.Add(group);
        }
        Put(Scroll(body), 1);

        var foot = new Grid { ColumnSpacing = 8 };
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        TextBlock note = _look.Text("Moving items arrives in the next update. Until then nothing leaves its place.", 12);
        note.VerticalAlignment = VerticalAlignment.Center;
        foot.Children.Add(note);
        Button move = _look.Button($"Move {ClearOutText.Count(_model.Movable.Count())} items to the Recycle Bin", () => { }, accent: true);
        move.IsEnabled = false;
        ToolTipService.SetToolTip(move, "Comes with Clear out's next step (#832 S3)");
        Grid.SetColumn(move, 1);
        foot.Children.Add(move);
        Put(foot, 2);
    }

    private StackPanel StagedTile(ClearOutModel.Staged item)
    {
        bool blocked = item.Gone || item.Changed || item.ProtectedBy.Count > 0;
        var tile = new StackPanel { Spacing = 2 };
        var check = new CheckBox { IsChecked = true, FontFamily = _look.Font, Content = ClearOutThumb.Make(_look, item.Key, 96) };
        if (blocked) check.Opacity = 0.5;
        AutomationProperties.SetName(check, $"Staged {System.IO.Path.GetFileName(item.Key)}; untick to keep");
        check.Click += (_, _) =>
        {
            if (check.IsChecked == false) _model.Unstage(item.Key);
        };
        tile.Children.Add(check);
        if (blocked)
        {
            tile.Children.Add(_look.Text(item.Gone ? "gone" : item.Changed ? "changed since"
                                         : ClearOutText.Protection(item.ProtectedBy[0]), 11, wrap: false));
        }
        return tile;
    }
}

/// <summary>
/// The reasons as chips, the progress and the buttons, over the canvas while
/// a review is on it. Never activated (WS_EX_NOACTIVATE), so the canvas keeps
/// the keys and the native router's mode::review.
/// </summary>
internal sealed class ClearOutHud : Window
{
    private const int GwlExStyle = -20;
    private const long WsExNoActivate = 0x08000000L, WsExToolWindow = 0x00000080L;

    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW")]
    private static extern IntPtr GetWindowLongPtr(IntPtr hwnd, int index);

    private readonly AiChrome _chrome;
    private readonly Look _look;
    private readonly ClearOutModel _model;
    private readonly StackPanel _root = new() { Spacing = 8, Padding = new Thickness(14) };
    private bool _closed;

    internal ClearOutHud(AiChrome chrome, ClearOutModel model)
    {
        _chrome = chrome;
        _look = chrome.Look;
        _model = model;
        Title = "Clear out review";
        if (AppWindow.Presenter is not OverlappedPresenter) AppWindow.SetPresenter(OverlappedPresenter.Create());
        if (AppWindow.Presenter is OverlappedPresenter p)
        {
            p.IsResizable = false;
            p.IsMaximizable = false;
            p.IsMinimizable = false;
            p.SetBorderAndTitleBar(false, false);
            p.IsAlwaysOnTop = false;
        }
        AppWindow.IsShownInSwitchers = false;
        IntPtr hwnd = WinRT.Interop.WindowNative.GetWindowHandle(this);
        Native.Adopt(hwnd, chrome.Host.MainWindow);
        long ex = GetWindowLongPtr(hwnd, GwlExStyle).ToInt64();
        Native.SetWindowLongPtr(hwnd, GwlExStyle, new IntPtr(ex | WsExNoActivate | WsExToolWindow));
        Closed += (_, _) =>
        {
            _closed = true;
            _model.Changed -= Render;
        };
        var frame = new Grid();
        frame.Children.Add(_root);
        _look.Dress(this, frame);
        Content = frame;
        _model.Changed += Render;
    }

    internal bool IsClosed => _closed;

    internal void ShowOverCanvas()
    {
        Render();
        Native.GetWindowRect(_chrome.Host.MainWindow, out Native.Rect r);
        double scale = Native.GetDpiForWindow(_chrome.Host.MainWindow) / 96.0;
        int w = (int)Math.Min(640 * scale, (r.Right - r.Left) - 40 * scale);
        int h = (int)(120 * scale);
        AppWindow.MoveAndResize(new Windows.Graphics.RectInt32(r.Left + ((r.Right - r.Left) - w) / 2,
                                                               r.Bottom - h - (int)(96 * scale), w, h));
        AppWindow.Show(false);  // never takes focus from the canvas
    }

    internal void Hide() => AppWindow.Hide();

    /// <summary>
    /// Shift+K: the two scopes, in a small activated window (the panel never
    /// takes focus, so a menu on it could not be reached from the keyboard).
    /// Tab moves, Enter picks, Esc cancels; the canvas gets the keys back.
    /// </summary>
    internal void OfferKeepLike()
    {
        if (!_model.Reviewing || _model.Busy) return;
        new KeepLikeChooser(_chrome, _model).Present();
    }

    private void Render()
    {
        if (_closed || !_model.Reviewing) return;
        _root.Children.Clear();
        var chips = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
        if (_model.Current is ClearOutModel.Item item)
        {
            var words = item.Reasons.Take(5).Select(r => ClearOutText.Reason(r, item.Screen)).ToList();
            if (ClearOutText.Age(item.When) is string age && !item.Reasons.Contains("over_a_year")) words.Add(age);
            foreach (string w in words)
            {
                chips.Children.Add(new Border
                {
                    CornerRadius = new CornerRadius(10),
                    Padding = new Thickness(8, 2, 8, 3),
                    Background = _look.Tint(AddonColour.Accent, 0x30),
                    Child = _look.Text(w, 12, AddonColour.Title, wrap: false),
                });
            }
            AutomationProperties.SetName(chips, string.Join(", ", words));
        }
        _root.Children.Add(chips);

        int n = Math.Min(_model.Index + 1, Math.Max(_model.Items.Count, 1));
        int of = Math.Max(_model.Total, _model.Items.Count);
        string line = $"{ClearOutText.Count(n)} of {ClearOutText.Count(of)} in {ClearOutText.Pile(_model.PileId)}";
        if (_model.BinnedBytes > 0) line += $" · {ClearOutText.Bytes(_model.BinnedBytes)} to free so far";
        if (_model.Finished) line = $"All of {ClearOutText.Pile(_model.PileId)} decided. Done (Esc) to go back, or Ctrl+Z to change the last.";
        _root.Children.Add(_look.Text(line, 13));

        var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        buttons.Children.Add(Hud("Bin  X", () => _model.Decide("bin")));
        buttons.Children.Add(Hud("Keep  K", () => _model.Decide("keep")));
        buttons.Children.Add(Hud("Skip  S", () => _model.Decide("skip")));
        buttons.Children.Add(Hud("Undo  Ctrl+Z", _model.Undo));
        buttons.Children.Add(Hud("Keep all like this  Shift+K", OfferKeepLike));
        buttons.Children.Add(Hud("Done  Esc", () => _model.Leave(leaveList: true)));
        _root.Children.Add(buttons);
    }

    private Button Hud(string label, Action click)
    {
        Button b = _look.Button(label, click);
        b.IsEnabled = !_model.Busy;
        return b;
    }
}

/// <summary>"Keep all like this": this pile here, or ones like this (the Mac's alert).</summary>
internal sealed class KeepLikeChooser : Window
{
    [DllImport("user32.dll")]
    private static extern bool SetForegroundWindow(IntPtr hwnd);

    private readonly AiChrome _chrome;

    internal KeepLikeChooser(AiChrome chrome, ClearOutModel model)
    {
        _chrome = chrome;
        Look look = chrome.Look;
        Title = "Keep all like this?";
        if (AppWindow.Presenter is not OverlappedPresenter) AppWindow.SetPresenter(OverlappedPresenter.Create());
        if (AppWindow.Presenter is OverlappedPresenter p)
        {
            p.IsResizable = false;
            p.IsMaximizable = false;
            p.IsMinimizable = false;
        }
        AppWindow.IsShownInSwitchers = false;
        Native.Adopt(WinRT.Interop.WindowNative.GetWindowHandle(this), chrome.Host.MainWindow);
        var root = new StackPanel { Spacing = 10, Padding = new Thickness(20) };
        TextBlock title = look.Text("Keep all like this?", 17, AddonColour.Title);
        title.FontWeight = Microsoft.UI.Text.FontWeights.SemiBold;
        root.Children.Add(title);
        root.Children.Add(look.Text(
            $"This pile: {ClearOutText.Pile(model.PileId)} is never suggested again in this place. " +
            "Ones like this: anything that looks like this one is not suggested." +
            (model.Looks ? "" : " Ones like this needs Local search's picture model; it waits until that is installed."), 13));
        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, HorizontalAlignment = HorizontalAlignment.Right };
        Button pile = look.Button("Keep this pile here", () => Pick(() => model.KeepAllLikeThis(byPile: true)), accent: true);
        row.Children.Add(pile);
        row.Children.Add(look.Button("Keep ones like this", () => Pick(() => model.KeepAllLikeThis(byPile: false))));
        row.Children.Add(look.Button("Cancel", () => Pick(null)));
        root.Children.Add(row);
        root.KeyDown += (_, e) =>
        {
            if (e.Key != Windows.System.VirtualKey.Escape) return;
            e.Handled = true;
            Pick(null);
        };
        pile.Loaded += (_, _) => pile.Focus(FocusState.Programmatic);
        var frame = new Grid();
        frame.Children.Add(root);
        look.Dress(this, frame);
        Content = frame;
    }

    internal void Present()
    {
        AppWindow.MoveAndResize(Native.CentreOver(_chrome.Host.MainWindow, 460, 200));
        Activate();
    }

    private void Pick(Action? then)
    {
        Close();
        SetForegroundWindow(_chrome.Host.MainWindow);  // the canvas, and mode::review, have the keys again
        then?.Invoke();
    }
}

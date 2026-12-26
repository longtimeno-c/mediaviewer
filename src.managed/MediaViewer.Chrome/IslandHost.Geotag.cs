// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: geotag from a GPX track (docs/design/06 "Geotagging from a GPX
// track"; the Mac twin is GeotagSheet.swift). Ctrl+Shift+G hands the files
// here (ShowGeotag); every read and write runs on a worker through
// GeotagNative (mv_geotag_*), and what a write or an undo changed is parked
// for native (Command.GeotagChanged) so it drops what it cached.
//
// The sheet's state lives in _geo, not in the flyout: a flyout closes when the
// file picker takes the window, and the sheet opens again where it was.
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using MediaViewer.Interop;
using Windows.Storage.Pickers;
using Windows.System;

namespace MediaViewer.Chrome;

public static partial class IslandHost
{
    private sealed class GeotagState
    {
        public string[] Files = Array.Empty<string>();
        public string Scope = "";
        public string Gpx = "";
        public string Offset = "";
        public int? ZoneMin;          // null: this PC's zone at the track's start
        public int GapMinutes = 5;
        public bool Overwrite;
        public int PhotoIndex;
        public string PhotoPlace = "";

        public bool Busy;
        public bool Writing;  // a write or an undo: nothing may restart the preview, whose cancel would stop it
        public int Generation;
        public string Message = "";
        public string Result = "";
        public JsonDocument? Preview;
        public bool CanUndo;
    }

    private static GeotagState? _geo;
    private static Flyout? _geoFlyout;
    private static bool _geoPicking;
    private static DispatcherTimer? _geoTicker;
    private static string _geoProgress = "";
    private static TextBlock? _geoStatus;
    private static readonly List<UIElement> _geoStops = new();  // the sheet's tab stops, in order

    /// <summary>
    /// Native: Ctrl+Shift+G. In: { int32 bytes; UTF-8 JSON {"files": [...], "scope": "..."} }.
    /// </summary>
    public static int ShowGeotag(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < 4) return unchecked((int)0x80070057);
            int len = Marshal.ReadInt32(arg);
            if (len < 0 || 4 + len > sizeBytes) return unchecked((int)0x80070057);
            byte[] bytes = new byte[len];
            Marshal.Copy(arg + 4, bytes, 0, len);
            var state = new GeotagState();
            using (JsonDocument doc = JsonDocument.Parse(bytes))
            {
                if (doc.RootElement.TryGetProperty("files", out JsonElement files))
                {
                    state.Files = files.EnumerateArray().Select(e => e.GetString() ?? "")
                        .Where(s => s.Length > 0).ToArray();
                }
                if (doc.RootElement.TryGetProperty("scope", out JsonElement scope)) state.Scope = scope.GetString() ?? "";
            }
            if (state.Files.Length == 0) return 1;
            // The same files again keep what was set (the track, the offset).
            if (_geo is not null && _geo.Files.SequenceEqual(state.Files))
            {
                state = _geo;
            }
            else
            {
                GeotagNative.Cancel();
                _geo = state;
            }
            state.CanUndo = GeotagNative.CanUndo();  // a write from an earlier sheet
            if (!OpenGeotagSheet()) return 1;
            if (state.Gpx.Length > 0) RefreshGeotag();  // the files may have changed since
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    private static bool OpenGeotagSheet()
    {
        if (_geo is null || _source?.Content is not FrameworkElement anchor) return false;
        ClosePopup();
        UIElement content = BuildGeotag(out UIElement focusTarget);
        var flyout = new Flyout
        {
            ShouldConstrainToRootBounds = false,
            FlyoutPresenterStyle = SheetPresenterStyle(),
            Placement = FlyoutPlacementMode.Bottom,
            Content = content,
        };
        flyout.Opened += (_, _) =>
        {
            Send(Command.Popup, 1);
            Send(Command.FocusChanged, FocusKind.Text);
            focusTarget.Focus(FocusState.Keyboard);
        };
        flyout.Closed += (_, _) =>
        {
            if (!ReferenceEquals(_geoFlyout, flyout)) return;
            _geoFlyout = null;
            if (_popup is null || ReferenceEquals(_popup, flyout))
            {
                _popup = null;
                _popupTakesText = false;
                Send(Command.Popup, 0);
                if (!_geoPicking) RestoreCanvasFocus();
            }
            // Closed by the user (not by the picker): a preview still reading stops.
            if (!_geoPicking)
            {
                GeotagNative.Cancel();
                StopGeotagTicker();
            }
        };
        _popup = flyout;
        _geoFlyout = flyout;
        _popupTakesText = true;
        if (SheetOrigin(anchor, content) is Windows.Foundation.Point origin)
            flyout.ShowAt(anchor, new FlyoutShowOptions { Position = origin, Placement = FlyoutPlacementMode.Bottom });
        else
            flyout.ShowAt(anchor);
        return true;
    }

    /// <summary>Draws the sheet again from _geo, where it is open.</summary>
    private static void RedrawGeotag()
    {
        if (_geoFlyout is null || _geo is null) return;
        // Tab stops are in a fixed order, so the same one keeps the focus: "+" can be pressed
        // again, and a preview landing does not move the keyboard.
        int at = -1;
        if (_geoFlyout.Content is UIElement { XamlRoot: XamlRoot root } &&
            FocusManager.GetFocusedElement(root) is DependencyObject focused)
        {
            at = _geoStops.FindIndex(c => ReferenceEquals(c, focused));
        }
        UIElement next = BuildGeotag(out UIElement focusTarget);
        _geoFlyout.Content = next;
        UIElement target = at >= 0 && at < _geoStops.Count && _geoStops[at] is not Control { IsEnabled: false }
            ? _geoStops[at] : focusTarget;
        target.Focus(FocusState.Programmatic);
    }

    private static UIElement BuildGeotag(out UIElement focusTarget)
    {
        GeotagState g = _geo!;
        var panel = new StackPanel { Spacing = Space(8), Margin = Pad(4), MinWidth = 520, MaxWidth = 600 };

        var head = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(10) };
        head.Children.Add(Label("Geotag from GPX track", UiFontSize + 4));
        head.Children.Add(Label(g.Scope, UiFontSize - 2, mute: true));
        panel.Children.Add(head);

        // Track.
        string trackName = g.Gpx.Length == 0 ? "No track chosen" : System.IO.Path.GetFileName(g.Gpx);
        Button choose = EditButton(g.Gpx.Length == 0 ? "Choose Track…" : "Change…", ChooseGeotagTrack, compact: true,
                                   tip: "Ctrl+O");
        panel.Children.Add(GeotagRow("Track", Label(trackName, UiFontSize), choose));

        // Camera clock offset: what to add to the camera's clock to get the right time.
        var offset = new FakeInput("+0:00:00", 140);
        offset.SetText(g.Offset);
        offset.Changed += () => g.Offset = offset.Text;
        offset.Submitted += () =>
        {
            g.Offset = offset.Text.Trim();
            RefreshGeotag();
        };
        AutomationProperties_SetName(offset, "Camera clock offset");
        panel.Children.Add(GeotagRow("Camera clock offset", offset,
                                     Label("added to its time; Enter applies", UiFontSize - 2, mute: true)));

        // Set the offset from a photo taken where the track was: its name, and where it was taken.
        if (g.PhotoIndex >= g.Files.Length) g.PhotoIndex = 0;
        string photoName = g.Files.Length > 0 ? System.IO.Path.GetFileName(g.Files[g.PhotoIndex]) : "";
        var photoRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(4) };
        photoRow.Children.Add(EditButton("◀", () => StepGeotagPhoto(-1), tip: "Previous file"));
        TextBlock photoLabel = Label(photoName, UiFontSize);
        photoLabel.MaxWidth = 280;
        photoLabel.TextTrimming = TextTrimming.CharacterEllipsis;
        photoRow.Children.Add(photoLabel);
        photoRow.Children.Add(EditButton("▶", () => StepGeotagPhoto(1), tip: "Next file"));
        panel.Children.Add(GeotagRow("Set from a photo", photoRow, null));
        var placeRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(4) };
        var place = new FakeInput("Where it was taken: 51.5072, -0.1276", 260);
        place.SetText(g.PhotoPlace);
        place.Changed += () => g.PhotoPlace = place.Text;
        place.Submitted += () =>
        {
            g.PhotoPlace = place.Text.Trim();
            SetGeotagOffsetFromPhoto();
        };
        AutomationProperties_SetName(place, "Where " + photoName + " was taken");
        placeRow.Children.Add(place);
        placeRow.Children.Add(EditButton("Set", SetGeotagOffsetFromPhoto, tip: "Set the offset from this photo"));
        panel.Children.Add(GeotagRow("", placeRow, null));

        // Camera time zone, for stamps that state none.
        string zone = g.ZoneMin is int z ? ZoneName(z) : "This PC's" + PreviewZoneSuffix(g);
        var zoneRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(4) };
        zoneRow.Children.Add(EditButton("−", () => StepGeotagZone(-15), tip: "15 minutes west"));
        zoneRow.Children.Add(Label(zone, UiFontSize));
        zoneRow.Children.Add(EditButton("+", () => StepGeotagZone(15), tip: "15 minutes east"));
        Button pcZone = EditButton("This PC's", () => { g.ZoneMin = null; RefreshGeotag(); });
        pcZone.IsEnabled = g.ZoneMin is not null;
        zoneRow.Children.Add(pcZone);
        panel.Children.Add(GeotagRow("Camera time zone", zoneRow,
                                     Label("for files that do not say", UiFontSize - 2, mute: true)));

        // Furthest from a fix.
        var gapRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(4) };
        gapRow.Children.Add(EditButton("−", () => StepGeotagGap(-1)));
        gapRow.Children.Add(Label(g.GapMinutes == 1 ? "1 minute" : $"{g.GapMinutes} minutes", UiFontSize));
        gapRow.Children.Add(EditButton("+", () => StepGeotagGap(1)));
        panel.Children.Add(GeotagRow("Furthest from a fix", gapRow, null));

        var overwrite = new CheckBox
        {
            Content = "Replace positions files already have",
            IsChecked = g.Overwrite,
            FontFamily = UiFont,
            FontSize = UiFontSize,
            Foreground = Brush(Title),
        };
        overwrite.Click += (_, _) => Guarded(() =>
        {
            g.Overwrite = overwrite.IsChecked == true;
            RefreshGeotag();
        });
        panel.Children.Add(overwrite);

        // The preview.
        int toWrite = 0;
        if (g.Preview is JsonDocument preview)
        {
            JsonElement r = preview.RootElement;
            toWrite = GInt(r, "matched");
            if (r.TryGetProperty("track", out JsonElement t))
            {
                string span = t.TryGetProperty("start_local", out JsonElement a) && t.TryGetProperty("end_local", out JsonElement b)
                    ? $"{a.GetString()} – {b.GetString()} ({GStr(r, "zone")})" : "";
                string what = t.TryGetProperty("waypoints", out JsonElement w) && w.GetBoolean() ? "waypoints" : "points";
                panel.Children.Add(Label($"{GInt(t, "points")} {what}  {span}", UiFontSize - 2, mute: true));
            }
            string counts = $"{GInt(r, "matched")} to write ({GInt(r, "replace")} replacing)   " +
                            $"{GInt(r, "located")} already located   {GInt(r, "unmatched")} unmatched   " +
                            $"{GInt(r, "no_time")} no time   {GInt(r, "unreadable")} unreadable";
            TextBlock countLine = Label(counts, UiFontSize);
            countLine.TextWrapping = TextWrapping.Wrap;
            panel.Children.Add(countLine);
            if (r.TryGetProperty("zones", out JsonElement zones))
            {
                panel.Children.Add(Label(
                    $"Times: {GInt(zones, "file")} state their zone, {GInt(zones, "clip")} clips in UTC, " +
                    $"{GInt(zones, "assumed")} read as {GStr(r, "zone")}", UiFontSize - 2, mute: true));
            }
            if (r.TryGetProperty("groups", out JsonElement groups))
            {
                int shown = 0;
                foreach (JsonElement grp in groups.EnumerateArray())
                {
                    if (++shown > 8) break;
                    string placeName = GStr(grp, "place");
                    if (placeName.Length == 0) placeName = r.TryGetProperty("places", out JsonElement p) && p.GetBoolean()
                        ? "Unnamed place" : "Place names need the Places add-on";
                    panel.Children.Add(Label($"{GInt(grp, "count")}  {placeName}   {GStr(grp, "from")} – {GStr(grp, "to")}",
                                             UiFontSize - 2));
                }
            }
            if (r.TryGetProperty("files", out JsonElement files))
            {
                var list = new StackPanel { Spacing = Space(2) };
                int shown = 0;
                foreach (JsonElement f in files.EnumerateArray())
                {
                    if (++shown > 300) break;
                    list.Children.Add(Label($"{GStr(f, "name")}   {GStr(f, "when")} {GStr(f, "zone")}   {FileState(f)}",
                                            UiFontSize - 3, mute: GStr(f, "state") is not ("matched" or "replace")));
                }
                panel.Children.Add(new ScrollViewer { Content = list, MaxHeight = 180 });
            }
        }
        TextBlock line = Label(GeotagStatus(g), UiFontSize - 1);
        line.TextWrapping = TextWrapping.Wrap;
        MarkLive(line);
        panel.Children.Add(line);
        _geoStatus = line;

        Button undo = EditButton("Undo Geotag", UndoGeotag, compact: false, tip: "Ctrl+Z");
        undo.IsEnabled = g.CanUndo && !g.Busy;
        Button close = TextButton("Done", ClosePopup);
        Button write = TextButton(toWrite == 1 ? "Write 1 Location" : $"Write {toWrite} Locations", WriteGeotag);
        write.IsEnabled = toWrite > 0 && !g.Busy;
        ToolTipService.SetToolTip(write, "Ctrl+Enter");
        StackPanel buttons = SheetButtons(close, write);
        buttons.Children.Insert(0, undo);
        panel.Children.Add(buttons);

        // Keys: Ctrl+O choose, Ctrl+Enter write, Ctrl+Z undo; Esc closes (the flyout's own).
        panel.KeyDown += (_, e) => Guarded(() =>
        {
            bool ctrl = Microsoft.UI.Input.InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Control)
                .HasFlag(Windows.UI.Core.CoreVirtualKeyStates.Down);
            if (!ctrl) return;
            if (e.Key == VirtualKey.O) { ChooseGeotagTrack(); e.Handled = true; }
            else if (e.Key == VirtualKey.Enter) { WriteGeotag(); e.Handled = true; }
            else if (e.Key == VirtualKey.Z) { UndoGeotag(); e.Handled = true; }
        });
        _geoStops.Clear();
        CollectGeotagStops(panel);
        focusTarget = g.Gpx.Length == 0 ? choose : offset;
        return panel;
    }

    private static void CollectGeotagStops(Panel panel)
    {
        foreach (UIElement child in panel.Children)
        {
            if (child is FakeInput or ButtonBase) _geoStops.Add(child);
            else if (child is Panel inner) CollectGeotagStops(inner);
        }
    }

    private static string GeotagStatus(GeotagState g) =>
        string.Join("   ", new[] { _geoProgress, g.Result, g.Message }.Where(s => s.Length > 0));

    private static FrameworkElement GeotagRow(string label, UIElement field, UIElement? after)
    {
        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
        TextBlock name = Label(label, UiFontSize, mute: true);
        name.Width = 160;
        name.VerticalAlignment = VerticalAlignment.Center;
        row.Children.Add(name);
        row.Children.Add(field);
        if (after is not null) row.Children.Add(after);
        return row;
    }

    private static int GInt(JsonElement e, string key) =>
        e.TryGetProperty(key, out JsonElement v) && v.ValueKind == JsonValueKind.Number && v.TryGetInt32(out int n) ? n : 0;

    private static string GStr(JsonElement e, string key) =>
        e.TryGetProperty(key, out JsonElement v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    private static string FileState(JsonElement f)
    {
        string place = GStr(f, "place");
        string at = f.TryGetProperty("at", out JsonElement a)
            ? $"{a.GetProperty("lat").GetDouble():0.00000}, {a.GetProperty("lon").GetDouble():0.00000}" : "";
        return GStr(f, "state") switch
        {
            "matched" => place.Length > 0 ? $"{place}  {at}" : at,
            "replace" => "replaces its position: " + (place.Length > 0 ? place : at),
            "located" => "already located (skipped)",
            "no_time" => "no capture time",
            "outside" => "outside the track",
            "gap" => $"in a gap in the track ({GInt(f, "gap_s") / 60} min from a fix)",
            "unreadable" => "cannot be read",
            _ => "",
        };
    }

    private static string ZoneName(int m)
    {
        if (m == 0) return "UTC";
        int a = Math.Abs(m);
        return $"UTC{(m < 0 ? "-" : "+")}{a / 60:00}:{a % 60:00}";
    }

    private static string PreviewZoneSuffix(GeotagState g) =>
        g.Preview is JsonDocument p && GStr(p.RootElement, "zone") is { Length: > 0 } z ? $" ({z})" : "";

    private static void StepGeotagZone(int minutes)
    {
        if (_geo is null) return;
        int from = _geo.ZoneMin ?? (_geo.Preview is JsonDocument p ? GInt(p.RootElement, "zone_min") : 0);
        _geo.ZoneMin = Math.Clamp(from + minutes, -12 * 60, 14 * 60);
        RefreshGeotag();
    }

    private static void StepGeotagGap(int minutes)
    {
        if (_geo is null) return;
        int[] steps = { 1, 2, 5, 10, 15, 30, 60, 120 };
        int i = Array.IndexOf(steps, _geo.GapMinutes);
        if (i < 0) i = 2;
        _geo.GapMinutes = steps[Math.Clamp(i + minutes, 0, steps.Length - 1)];
        RefreshGeotag();
    }

    private static void StepGeotagPhoto(int by)
    {
        if (_geo is null || _geo.Files.Length == 0) return;
        _geo.PhotoIndex = ((_geo.PhotoIndex + by) % _geo.Files.Length + _geo.Files.Length) % _geo.Files.Length;
        RedrawGeotag();
    }

    private static Dictionary<string, object?> GeotagRequest(GeotagState g)
    {
        var r = new Dictionary<string, object?>
        {
            ["gpx"] = g.Gpx,
            ["files"] = g.Files,
            ["offset"] = g.Offset,
            ["max_gap_s"] = g.GapMinutes * 60,
            ["overwrite"] = g.Overwrite,
        };
        if (g.ZoneMin is int z) r["zone_min"] = z;
        return r;
    }

    private static async void ChooseGeotagTrack()
    {
        try
        {
            if (_geo is null || _geoPicking || _geo.Writing) return;
            _geoPicking = true;
            Windows.Storage.StorageFile? file;
            try
            {
                var picker = new FileOpenPicker();
                picker.FileTypeFilter.Add(".gpx");
                WinRT.Interop.InitializeWithWindow.Initialize(picker, _themeWindow);
                file = await picker.PickSingleFileAsync();
            }
            finally
            {
                _geoPicking = false;
            }
            if (file is not null) _geo.Gpx = file.Path;
            if (_geoFlyout is null) OpenGeotagSheet();  // the picker closed it
            if (file is not null) RefreshGeotag();
        }
        catch (Exception ex)
        {
            // Never let an exception out of a XAML event: that is a fail-fast.
            System.Diagnostics.Debug.WriteLine(ex);
        }
    }

    /// <summary>Previews again after a change; the newest request wins.</summary>
    /// <param name="keepNotes">What the last action said stays up.</param>
    private static void RefreshGeotag(bool keepNotes = false)
    {
        GeotagState? g = _geo;
        if (g is null || g.Writing) return;
        if (g.Gpx.Length == 0)
        {
            RedrawGeotag();
            return;
        }
        int mine = ++g.Generation;
        if (!keepNotes) g.Result = "";
        GeotagNative.Cancel();  // a preview still reading is not wanted any more
        g.Busy = true;
        StartGeotagTicker();
        RedrawGeotag();
        string request = JsonSerializer.Serialize(GeotagRequest(g));
        _ = Task.Run(() =>
        {
            string answer = GeotagNative.Run(GeotagNative.Preview, request);
            DispatcherQueueControllerTryEnqueue(() =>
            {
                if (!ReferenceEquals(_geo, g) || mine != g.Generation) return;
                g.Busy = false;
                StopGeotagTicker();
                JsonDocument doc = JsonDocument.Parse(answer);
                string error = GStr(doc.RootElement, "error");
                if (error.Length == 0)
                {
                    if (!keepNotes) g.Message = "";
                    g.Preview?.Dispose();
                    g.Preview = doc;
                    g.CanUndo = doc.RootElement.TryGetProperty("can_undo", out JsonElement u) && u.GetBoolean();
                }
                else
                {
                    doc.Dispose();
                    if (error != "Cancelled")
                    {
                        g.Message = error;
                        g.Preview?.Dispose();
                        g.Preview = null;
                    }
                }
                RedrawGeotag();
            });
        });
    }

    private static void SetGeotagOffsetFromPhoto()
    {
        GeotagState? g = _geo;
        if (g is null || g.Busy || g.Gpx.Length == 0 || g.Files.Length == 0) return;
        Dictionary<string, object?> r = GeotagRequest(g);
        r["file"] = g.Files[g.PhotoIndex];
        r["point"] = g.PhotoPlace;
        string request = JsonSerializer.Serialize(r);
        g.Busy = true;
        RedrawGeotag();
        _ = Task.Run(() =>
        {
            string answer = GeotagNative.Run(GeotagNative.OffsetFrom, request);
            DispatcherQueueControllerTryEnqueue(() =>
            {
                if (!ReferenceEquals(_geo, g)) return;
                g.Busy = false;
                using JsonDocument doc = JsonDocument.Parse(answer);
                JsonElement a = doc.RootElement;
                string error = GStr(a, "error");
                if (error.Length == 0)
                {
                    g.Offset = GStr(a, "offset");
                    g.Message = $"{GStr(a, "name")}: the track passed {GInt(a, "distance_m")} m from there at " +
                                $"{GStr(a, "track_utc")} UTC; its clock said {GStr(a, "photo_utc")} UTC ({GStr(a, "zone")}).";
                    RefreshGeotag(keepNotes: true);
                }
                else
                {
                    g.Message = error;
                    RedrawGeotag();
                }
            });
        });
    }

    private static void WriteGeotag()
    {
        GeotagState? g = _geo;
        if (g is null || g.Busy || g.Preview is null || GInt(g.Preview.RootElement, "matched") == 0) return;
        string request = JsonSerializer.Serialize(GeotagRequest(g));
        g.Busy = g.Writing = true;
        StartGeotagTicker();
        RedrawGeotag();
        _ = Task.Run(() =>
        {
            string answer = GeotagNative.Run(GeotagNative.Write, request);
            DispatcherQueueControllerTryEnqueue(() =>
            {
                g.Busy = g.Writing = false;
                StopGeotagTicker();
                using JsonDocument doc = JsonDocument.Parse(answer);
                JsonElement a = doc.RootElement;
                ParkGeotagChanged(a);
                string error = GStr(a, "error");
                int written = GInt(a, "written");
                int failed = a.TryGetProperty("failed", out JsonElement f) ? f.GetArrayLength() : 0;
                if (error.Length > 0 && written == 0)
                {
                    g.Message = error;
                }
                else
                {
                    g.Result = written == 1 ? "Wrote the location of 1 file." : $"Wrote the location of {written} files.";
                    g.Message = failed > 0 ? $"{failed} not written: {GStr(f[0], "name")} ({GStr(f[0], "why")})" : error;
                }
                g.CanUndo = a.TryGetProperty("can_undo", out JsonElement u) && u.GetBoolean();
                if (ReferenceEquals(_geo, g)) RefreshGeotag(keepNotes: true);
            });
        });
    }

    private static void UndoGeotag()
    {
        GeotagState? g = _geo;
        if (g is null || g.Busy || !g.CanUndo) return;
        g.Busy = g.Writing = true;
        RedrawGeotag();
        _ = Task.Run(() =>
        {
            string answer = GeotagNative.Run(GeotagNative.Undo, "{}");
            DispatcherQueueControllerTryEnqueue(() =>
            {
                g.Busy = g.Writing = false;
                g.CanUndo = false;
                using JsonDocument doc = JsonDocument.Parse(answer);
                JsonElement a = doc.RootElement;
                ParkGeotagChanged(a);
                string error = GStr(a, "error");
                int undone = GInt(a, "undone");
                int failed = a.TryGetProperty("failed", out JsonElement f) ? f.GetArrayLength() : 0;
                g.Result = error.Length == 0 ? $"Undone: {undone} file{(undone == 1 ? "" : "s")} back as they were." : "";
                g.Message = error.Length > 0 ? error : failed > 0 ? $"{failed} could not be undone: {GStr(f[0], "why")}" : "";
                if (ReferenceEquals(_geo, g)) RefreshGeotag(keepNotes: true);
            });
        });
    }

    // What a write or an undo changed goes to native, one file per line: its size and time
    // before and after, then its path, so native reads no stamp itself.
    private static void ParkGeotagChanged(JsonElement answer)
    {
        if (!answer.TryGetProperty("changed", out JsonElement files) || files.GetArrayLength() == 0) return;
        _treePending = string.Join("\n", files.EnumerateArray().Select(f => string.Join("\t",
            new[] { "old_size", "old_mtime", "size", "mtime" }
                .Select(k => f.GetProperty(k).GetInt64().ToString(System.Globalization.CultureInfo.InvariantCulture))
                .Append(GStr(f, "path")))));
        Send(Command.GeotagChanged);
    }

    private static void StartGeotagTicker()
    {
        _geoTicker ??= new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
        _geoTicker.Tick -= OnGeotagTick;
        _geoTicker.Tick += OnGeotagTick;
        _geoTicker.Start();
    }

    private static void StopGeotagTicker()
    {
        _geoTicker?.Stop();
        _geoProgress = "";
    }

    private static void OnGeotagTick(object? sender, object e)
    {
        try
        {
            (uint done, uint total) = GeotagNative.Progress();
            string now = total > 0 ? $"{done} of {total}" : "";
            if (now == _geoProgress || _geo is null) return;
            _geoProgress = now;
            if (_geoStatus is not null) _geoStatus.Text = GeotagStatus(_geo);
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
        }
    }
}

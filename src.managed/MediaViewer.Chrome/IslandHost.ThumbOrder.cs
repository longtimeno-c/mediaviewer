// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using MediaViewer.Interop;
using MediaViewer.Shared;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Foundation;

namespace MediaViewer.Chrome;

/// <summary>
/// docs/design/04 "Thumbnails / filmstrip": the filmstrip's and the gallery's tiles on screen
/// get their thumbnails first. Opening a folder queues one per file in folder order, so in a
/// big folder opened in the middle the tiles in view waited behind every file ahead of them.
/// The tiles realised without a thumbnail are followed here; once per dispatcher tick (after
/// layout), the ones inside their scroller's viewport are reported to the core, which puts
/// them ahead of that backlog. Tiles the repeater realised for its scroll cache are not: the
/// cache grows a little each frame, and each report jumps the queue, so they would overtake
/// the tiles in view. They are reported when they scroll in.
/// </summary>
public static partial class IslandHost
{
    private static readonly Dictionary<UIElement, (FolderItemVm Vm, ScrollViewer? Scroll)> _thumbTiles = new();
    private static readonly OnScreenThumbs _onScreenThumbs = new();
    private static bool _thumbFlushQueued;

    /// <summary>A filmstrip or gallery tile was realised for <paramref name="vm"/>.</summary>
    private static void TrackThumbTile(UIElement tile, FolderItemVm vm, ScrollViewer? scroll)
    {
        _thumbTiles[tile] = (vm, scroll);
        if (vm.ThumbPath.Length == 0) QueueThumbFlush();
    }

    private static void UntrackThumbTile(UIElement tile) => _thumbTiles.Remove(tile);

    /// <summary>A new listing: the indices already reported were other files.</summary>
    private static void ResetThumbOrder() => _onScreenThumbs.Reset();

    /// <summary>The tiles moved (scroll, resize) or were realised: report the ones in view.</summary>
    private static void QueueThumbFlush()
    {
        if (_thumbFlushQueued || _dispatcher is null) return;
        // Low: after this tick's layout, so new tiles have their places.
        _thumbFlushQueued = _dispatcher.DispatcherQueue.TryEnqueue(DispatcherQueuePriority.Low, FlushThumbRequests);
    }

    private static void FlushThumbRequests()
    {
        _thumbFlushQueued = false;
        if (_folderSession is null) return;
        var onScreen = new List<int>();
        List<UIElement>? stale = null;
        foreach (var (tile, (vm, scroll)) in _thumbTiles)
        {
            // A tile of an older listing (Items replaced), or of a strip or grid
            // since rebuilt without recycling its tiles.
            if (vm.Index < 0 || vm.Index >= Items.Count || !ReferenceEquals(Items[vm.Index], vm))
            {
                (stale ??= new()).Add(tile);
                continue;
            }
            if (vm.ThumbPath.Length > 0) continue;
            if (TileInView(tile, scroll)) onScreen.Add(vm.Index);
        }
        if (stale is not null)
        {
            foreach (UIElement tile in stale) _thumbTiles.Remove(tile);
        }
        foreach (var (first, count) in _onScreenThumbs.Next(onScreen))
        {
            try
            {
                _folderSession.FolderThumbsVisible(first, count);
            }
            catch (MediaViewerException)
            {
                return;  // a closed session; the backfill makes them all the same
            }
        }
    }

    private static bool TileInView(UIElement tile, ScrollViewer? scroll)
    {
        if (tile is not FrameworkElement element || element.XamlRoot is null) return false;
        // No scroller to measure against, or nothing laid out yet: in view, as the
        // realised tile most likely is.
        if (scroll is null || scroll.XamlRoot is null || scroll.ViewportWidth <= 0 || scroll.ViewportHeight <= 0 ||
            element.ActualWidth <= 0)
            return true;
        try
        {
            Rect r = element.TransformToVisual(scroll)
                            .TransformBounds(new Rect(0, 0, element.ActualWidth, element.ActualHeight));
            return r.Right > 0 && r.Left < scroll.ViewportWidth && r.Bottom > 0 && r.Top < scroll.ViewportHeight;
        }
        catch (ArgumentException)
        {
            return false;  // not under this scroller any more
        }
    }
}

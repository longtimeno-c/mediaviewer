// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
namespace MediaViewer.Shared;

/// <summary>
/// docs/design/04 "Thumbnails / filmstrip": the tiles on screen are made before the rest of
/// the folder. Opening a folder queues a thumbnail per file in folder order; the chrome then
/// asks for the tiles it shows (mv_folder_thumbs_visible), and each call goes to the front of
/// the core's queue, so the call made last runs first.
///
/// Given the tiles on screen without a thumbnail, <see cref="Next"/> says which calls to make:
/// only for tiles that came on screen since the last time (a tile stays queued once asked for),
/// one call per contiguous run of indices, highest run first so the lowest index runs first.
/// </summary>
public sealed class OnScreenThumbs
{
    private HashSet<int> _asked = new();

    /// <summary>A new listing: its indices are other files, so everything is asked for again.</summary>
    public void Reset() => _asked.Clear();

    /// <summary>The (first, count) calls to make now, in the order to make them.</summary>
    public List<(uint First, uint Count)> Next(IEnumerable<int> onScreenWithoutThumb)
    {
        var now = new HashSet<int>();
        foreach (int i in onScreenWithoutThumb)
        {
            if (i >= 0) now.Add(i);
        }
        var fresh = new List<int>();
        foreach (int i in now)
        {
            if (!_asked.Contains(i)) fresh.Add(i);
        }
        // What left the screen is forgotten: scrolled back to, it is asked for again,
        // ahead of whatever was asked for meanwhile.
        _asked = now;
        return Runs(fresh);
    }

    /// <summary>
    /// <paramref name="indices"/> as contiguous runs, highest first. Duplicates and negative
    /// indices are dropped.
    /// </summary>
    public static List<(uint First, uint Count)> Runs(IEnumerable<int> indices)
    {
        var sorted = new SortedSet<int>();
        foreach (int i in indices)
        {
            if (i >= 0) sorted.Add(i);
        }
        var runs = new List<(uint First, uint Count)>();
        int start = -1;
        int prev = -1;
        foreach (int i in sorted.Reverse())
        {
            if (start >= 0 && i == prev - 1)
            {
                prev = i;
                continue;
            }
            if (start >= 0) runs.Add(((uint)prev, (uint)(start - prev + 1)));
            start = prev = i;
        }
        if (start >= 0) runs.Add(((uint)prev, (uint)(start - prev + 1)));
        return runs;
    }
}

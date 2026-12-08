// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// src.managed/Shared/OnScreenThumbs.cs: which mv_folder_thumbs_visible calls the filmstrip and
// gallery make, so the tiles on screen are made before the rest of a big folder.
using MediaViewer.Shared;

namespace MediaViewer.Chrome.Tests;

public class OnScreenThumbsTests
{
    [Fact]
    public void RunsAreContiguousAndHighestFirst()
    {
        var runs = OnScreenThumbs.Runs(new[] { 4, 5, 6, 20, 21, 9, 5, -1 });
        Assert.Equal(new (uint, uint)[] { (20, 2), (9, 1), (4, 3) }, runs);
    }

    [Fact]
    public void NoIndicesNoCalls()
    {
        Assert.Empty(OnScreenThumbs.Runs(Array.Empty<int>()));
        Assert.Empty(new OnScreenThumbs().Next(Array.Empty<int>()));
    }

    [Fact]
    public void AskedOnceWhileOnScreen()
    {
        var thumbs = new OnScreenThumbs();
        Assert.Equal(new (uint, uint)[] { (100, 3) }, thumbs.Next(new[] { 100, 101, 102 }));
        // Scrolled one tile on: only the newcomer is asked for.
        Assert.Equal(new (uint, uint)[] { (103, 1) }, thumbs.Next(new[] { 101, 102, 103 }));
        Assert.Empty(thumbs.Next(new[] { 101, 102, 103 }));
    }

    [Fact]
    public void ScrolledBackToIsAskedAgain()
    {
        var thumbs = new OnScreenThumbs();
        thumbs.Next(new[] { 10, 11 });
        thumbs.Next(new[] { 50, 51 });
        Assert.Equal(new (uint, uint)[] { (10, 2) }, thumbs.Next(new[] { 10, 11 }));
    }

    [Fact]
    public void ResetAsksForEverythingAgain()
    {
        var thumbs = new OnScreenThumbs();
        thumbs.Next(new[] { 1, 2 });
        thumbs.Reset();
        Assert.Equal(new (uint, uint)[] { (1, 2) }, thumbs.Next(new[] { 1, 2 }));
    }
}

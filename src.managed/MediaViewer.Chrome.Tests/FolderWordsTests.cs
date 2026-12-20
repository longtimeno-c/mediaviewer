// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/design/10 folder tiles and "Other files": the line under a tile and the
// Files header (src.managed/Shared/FolderWords.cs). The Mac's copy
// (FolderWords.swift) is read as text: every phrase here is one of its own.
using MediaViewer.Shared;

namespace MediaViewer.Chrome.Tests;

public class FolderWordsTests
{
    private static string Status(int media = 0, int subfolders = 0, bool photosInside = false,
                                 bool otherFiles = false) =>
        FolderWords.Status(loaded: true, searchStopped: false, media, subfolders, photosInside, otherFiles);

    [Fact]
    public void AFolderOfOtherFilesIsNotEmpty()
    {
        Assert.Equal("No photos", Status(otherFiles: true));
        Assert.Equal("No photos", Status(subfolders: 2, otherFiles: true));
        Assert.Equal("Folders only", Status(subfolders: 2));
        Assert.Equal("Empty", Status());
    }

    [Fact]
    public void PhotosStillCountFirst()
    {
        Assert.Equal("3 items", Status(media: 3, otherFiles: true));
        Assert.Equal("1 item, 1 folder", Status(media: 1, subfolders: 1));
        Assert.Equal("Photos inside", Status(photosInside: true, otherFiles: true));
        Assert.Equal("", FolderWords.Status(false, false, 3, 0, false, true));
        Assert.Equal("Search stopped", FolderWords.Status(true, true, 0, 0, false, true));
    }

    [Fact]
    public void FilesHeaderCountsThem() => Assert.Equal("Files  3", FolderWords.FilesHeader(3));

    [Fact]
    public void TheMacSaysTheSame()
    {
        string swift = Repo.Read("src.swift", "MediaViewerChrome", "Sources", "MediaViewerChrome", "FolderWords.swift");
        foreach (string phrase in new[] { "\"Search stopped\"", "\"Photos inside\"", "\"No photos\"",
                                          "\"Folders only\"", "\"Empty\"", "\"1 item\"", "\"1 folder\"",
                                          "\"Files  \\(count)\"" })
        {
            Assert.Contains(phrase, swift);
        }
    }

    [Fact]
    public void FilesRowsOwnTheirArrows()
    {
        // Under the grid (and its date groups): Up from the first row goes back
        // to the photos, Down from the last stays, the rows between step by one.
        Assert.Equal(OtherFilesKeys.BackToGrid, OtherFilesKeys.Step(0, -1, 3));
        Assert.Equal(0, OtherFilesKeys.Step(1, -1, 3));
        Assert.Equal(1, OtherFilesKeys.Step(0, 1, 3));
        Assert.Equal(2, OtherFilesKeys.Step(2, 1, 3));
        Assert.Equal(1, OtherFilesKeys.Step(1, 0, 3));
        // A relist that shrank the rows under the focused one clamps first.
        Assert.Equal(0, OtherFilesKeys.Step(5, -1, 2));
        Assert.Equal(OtherFilesKeys.BackToGrid, OtherFilesKeys.Step(0, 1, 0));
        string swift = Repo.Read("src.swift", "MediaViewerChrome", "Sources", "MediaViewerChrome", "FolderWords.swift");
        Assert.Contains("enum OtherFilesKeys", swift);
    }
}

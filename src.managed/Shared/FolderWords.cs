// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
namespace MediaViewer.Shared;

/// <summary>
/// docs/design/10 folder tiles: the line under a tile's cover. Pure, so
/// MediaViewer.Chrome.Tests checks it; the Mac's FolderCard.status says the same.
/// </summary>
public static class FolderWords
{
    public static string Status(bool loaded, bool searchStopped, int media, int subfolders,
                                bool photosInside, bool otherFiles)
    {
        if (!loaded) return "";
        if (searchStopped) return "Search stopped";
        if (media > 0)
        {
            string items = media == 1 ? "1 item" : $"{media} items";
            if (subfolders == 0) return items;
            string folders = subfolders == 1 ? "1 folder" : $"{subfolders} folders";
            return $"{items}, {folders}";
        }
        if (photosInside) return "Photos inside";
        // ABI 0.50: files the viewer does not show (an installer, a PDF) make
        // the folder anything but empty.
        if (otherFiles) return "No photos";
        if (subfolders > 0) return "Folders only";
        return "Empty";
    }

    /// <summary>The Files section's header: "Files  3".</summary>
    public static string FilesHeader(int count) => $"Files  {count}";
}

/// <summary>
/// docs/design/10 "Other files": the arrow keys on a Files row. The rows sit
/// under the photos (and, with Group on, under the last date group), outside
/// the grid native steps with io::step_row, so a row owns its arrows: Up and
/// Down walk the rows, Up on the first row hands the keyboard back to the grid
/// (<see cref="BackToGrid"/>), Down on the last stays, and Left / Right do
/// nothing (they would move the photo cursor out from under the row).
/// The Mac's OtherFilesKeys (FolderWords.swift) is the same rule.
/// </summary>
public static class OtherFilesKeys
{
    public const int BackToGrid = -1;

    /// <summary>The row after an Up (dir &lt; 0) or Down (dir &gt; 0) on row
    /// <paramref name="row"/> of <paramref name="count"/>.</summary>
    public static int Step(int row, int dir, int count)
    {
        if (count <= 0) return BackToGrid;
        row = Math.Clamp(row, 0, count - 1);
        if (dir < 0) return row == 0 ? BackToGrid : row - 1;
        if (dir > 0) return Math.Min(row + 1, count - 1);
        return row;
    }
}

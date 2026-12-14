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
        // ABI 0.48: files the viewer does not show (an installer, a PDF) make
        // the folder anything but empty.
        if (otherFiles) return "No photos";
        if (subfolders > 0) return "Folders only";
        return "Empty";
    }

    /// <summary>The Files section's header: "Files  3".</summary>
    public static string FilesHeader(int count) => $"Files  {count}";
}

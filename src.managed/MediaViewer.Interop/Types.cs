// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;

namespace MediaViewer.Interop;

/// <summary>Mirrors <c>mv_status</c>. The values are part of the ABI.</summary>
public enum MvStatus
{
    Ok = 0,
    InvalidArg = 1,
    OutOfMemory = 2,
    Io = 3,
    UnsupportedFormat = 4,
    Corrupt = 5,
    Cancelled = 6,
    DeviceLost = 7,
    Internal = 8,
    /// <summary>Added for issue #42 (Import eject error categories).</summary>
    Busy = 9,
    NotRemovable = 10,
    PermissionDenied = 11,
    NotFound = 12,
    Timeout = 13,
}

/// <summary>Mirrors <c>mv_completion_kind</c>.</summary>
public enum MvCompletionKind : uint
{
    None = 0,
    Echo = 1,
    ImageOpened = 2,
    FolderReady = 3,
    FolderChanged = 4,
    ThumbReady = 5,
    FolderSelected = 6,
    VideoOpened = 7,
    VideoEnded = 8,
    VideoState = 9,
    FolderSummary = 10,  // PR 26: payload = subfolder index
    ClipIndex = 11,      // PR 13 (mediaviewer_clip.h): job id = request id, payload = keyframe count
    ClipJob = 12,        // PR 13 / 14: job id = clip job, payload = MvClipJobState
    PageThumbReady = 13, // 0.32, issue #429: payload = page, generation = mv_folder_page_thumbs' serial
}

/// <summary>Mirrors <c>mv_session_config</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvSessionConfig
{
    /// <summary>0 selects max(1, cores - 2).</summary>
    public uint WorkerCount;
    public uint EnableEtw;
}

/// <summary>
/// Mirrors <c>mv_completion</c> field for field, including the explicit padding.
/// </summary>
/// <remarks>
/// The size is asserted at startup against the native <c>sizeof</c>. A silent
/// layout change here reads as corrupted job ids rather than as an error, which
/// is precisely the class of bug docs/design/14-abi.md exists to prevent.
/// </remarks>
[StructLayout(LayoutKind.Sequential)]
public struct MvCompletion
{
    public MvCompletionKind Kind;
    public MvStatus Status;
    public ulong JobId;
    public ulong CorrelationId;
    public uint Generation;
    public uint Reserved;
    public long Payload;
}

/// <summary>Mirrors <c>mv_job_stats</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvJobStats
{
    public ulong Submitted;
    public ulong Completed;
    public ulong Cancelled;
    public ulong QueueDepth;
    public uint WorkerCount;
    public uint Generation;
}

/// <summary>Mirrors <c>mv_image_info</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvImageInfo
{
    public uint Width;
    public uint Height;
    public uint Format;
    public uint IccTagged;
    public uint TransferIntent;
    /// <summary>ABI 0.16: pages in the file; 1 for a single-page still.</summary>
    public uint PageCount;
}

/// <summary>Mirrors <c>mv_pair_kind</c> (ABI 0.5).</summary>
public enum MvPairKind : uint
{
    None = 0,
    RawJpeg = 1,
    LivePhoto = 2,
}

/// <summary>Mirrors <c>mv_folder_summary</c> (PR 26 folder tiles).</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvFolderSummary
{
    public const uint FlagLoaded = 1;
    public const uint FlagHasCover = 2;
    public const uint FlagPhotosInside = 4;
    public const uint FlagSearchIncomplete = 8;
    public const uint FlagOtherFiles = 16;  // ABI 0.50: holds files that are not media
    public uint MediaCount;
    public uint SubdirCount;
    public uint Flags;
    public uint CoverCount;  // ABI 0.42, was Reserved: covers ready, the big one first
}

/// <summary>Mirrors <c>mv_folder_file</c> (ABI 0.50): one of the folder's other files.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvFolderFile
{
    public ulong Size;
    public long MtimeUnix;
}

/// <summary>Mirrors <c>mv_folder_item</c>: one navigation stop.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvFolderItem
{
    public const uint FlagSelected = 1;
    public const uint FlagPrimaryRaw = 2;
    public const uint FlagClip = 4;  // ABI 0.15: the primary is a video (by extension)
    public const uint FlagSensitive = 8;  // ABI 0.51 (#833): blurred now; its thumb is the blurred copy
    public const uint FlagRevealed = 16;  // in the sensitive set, shown this run

    public uint Index;
    public uint Flags;
    public ulong SizeBytes;
    public long MtimeUnix;
    public MvPairKind PairKind;  // was Reserved0 before ABI 0.5
    public uint Reserved1;
}

/// <summary>
/// Mirrors <c>mv_folder_entry</c> (ABI 0.20, issue #226): one stop of the
/// one-call listing. The offsets index the string block the same call filled.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvFolderEntry
{
    public MvFolderItem Item;
    public long MomentMs;
    public uint NameOffset;
    public uint PathOffset;
    public uint ThumbOffset;
    public uint PairOffset;
}

/// <summary>
/// Thrown when a core call fails. Carries the correlation id, which is what ties
/// this exception to the native minidump that produced it
/// (docs/design/13-updates-and-telemetry.md).
/// </summary>
public sealed class MediaViewerException : Exception
{
    public MediaViewerException(MvStatus status, string message, ulong correlationId)
        : base($"{status}: {message} [correlation {correlationId}]")
    {
        Status = status;
        CorrelationId = correlationId;
        Detail = message;
    }

    public MvStatus Status { get; }
    public ulong CorrelationId { get; }

    /// <summary>The native side's own words (mv_last_error_message), or the
    /// call's name when it gave none. Never holds a path (rule 6).</summary>
    public string Detail { get; }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MvVideoInfo
{
    public long DurationNs;
    public uint Width, Height;
    public double FrameRate;
    public uint AudioTracks, VideoTracks, Decoder, Flags;
    public fixed byte CodecName[32];
}

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace MediaViewer.Interop;

/// <summary>Mirrors <c>mv_ai_backend</c> (mediaviewer_ai.h).</summary>
public enum MvAiBackend : uint
{
    Cpu = 0,
    Cuda = 1,
    OpenVino = 2,
    CoreMl = 3,
}

/// <summary>Mirrors <c>mv_ai_compute</c>: Settings → Local search → Compute.</summary>
public enum MvAiCompute : uint
{
    Auto = 0,
    CpuOnly = 1,
    Cuda = 2,
    OpenVino = 3,
    CoreMl = 4,
}

/// <summary>Mirrors <c>mv_ai_quality</c>.</summary>
public enum MvAiQuality : uint
{
    Auto = 0,
    Fast = 1,
    High = 2,
}

/// <summary>Mirrors <c>mv_ai_state</c>.</summary>
/// <summary>Mirrors <c>mv_ai_icloud_fetch</c>, which the cloud-file fetch shares (2026-10-05).</summary>
public enum MvAiCloudFetch : uint
{
    Off = 0,
    Downloading = 1,
    WaitNetwork = 2,  // offline, or a metered connection
    WaitPower = 3,
    WaitIndexer = 4,  // two files are down and waiting to be indexed
    LowDisk = 5,
    Paused = 6,
    Done = 7,
    RetryLater = 8,
}

/// <summary>Mirrors <c>mv_ai_fetch_state</c>: the model downloader (#482 T3), <see cref="MvAiStatus.FetchState"/>.</summary>
public enum MvAiFetchState : uint
{
    Idle = 0,
    Downloading = 1,
    Waiting = 2,  // Hugging Face did not answer: retrying by itself (FetchRetrySeconds)
    Gone = 3,     // a pinned file is gone (404): needs an app update
    Failed = 4,   // a file never matched its SHA-256
    Done = 5,
}

public enum MvAiState : uint
{
    Idle = 0,
    Indexing = 1,
    Paused = 2,
    Yielding = 3,
    Loading = 4,
    Error = 5,
}

/// <summary>Mirrors <c>mv_ai_yield</c>.</summary>
public enum MvAiYield : uint
{
    None = 0,
    Viewer = 1,
    Battery = 2,
    Frames = 3,
}

/// <summary>Mirrors <c>mv_ai_scope</c>.</summary>
public enum MvAiScope : uint
{
    Folder = 0,
    Tree = 1,
    All = 2,
}

/// <summary>Mirrors <c>MV_AI_KIND_*</c>.</summary>
[Flags]
public enum MvAiKinds : uint
{
    Photos = 1,
    Videos = 2,
    // #354: documents (PDF, DOCX), while "document_files" is on; a result's
    // PtsMs is then the page that matched.
    Documents = 4,
    // #355: standalone audio files (MP3, M4A, M4P), while "audio_files" is on.
    // All widened from 3 to 11, then 15.
    Audio = 8,
    All = 15,

    // MV_AI_FIND_* (audio, 2026-09-27), OR'ed in: what to look for. None = all.
    FindPictures = 0x10,
    FindSounds = 0x20,
    FindSpeech = 0x40,
    // #354: a document's words.
    FindText = 0x80,
}

/// <summary>Mirrors <c>MV_AI_DOCS_*</c>: what a folder's documents are indexed for (#354).</summary>
public enum MvAiDocs : uint
{
    Default = 0,   // per folder: follow Settings "doc_index"
    Off = 1,
    Words = 2,
    Pages = 3,     // Words and pages: page pictures too (slice D2)
}

/// <summary>Mirrors <c>MV_AI_MEDIA_*</c>: what a folder's videos are indexed for.</summary>
public enum MvAiMedia : uint
{
    Default = 0,   // per folder: follow the setting
    Pictures = 1,
    Sound = 2,     // sounds and speech; needs the ai-audio piece
    Both = 3,
}

/// <summary>Mirrors <c>MV_AI_TRANSFER_*</c> (docs/design/17 "Sharing an index").</summary>
[Flags]
public enum MvAiTransfer : uint
{
    None = 0,
    People = 1,   // face vectors, people and names: the file then identifies them
    Thumbs = 2,   // the viewer's cached JPEG-512 tiles
    Documents = 4, // #354 D3: documents' text, passage vectors and page pictures: the file holds what they say
}

/// <summary>Mirrors <c>MV_AI_MATCH_*</c>: why a result matched.</summary>
[Flags]
public enum MvAiMatch : uint
{
    None = 0,
    Picture = 1,
    Sound = 2,
    Speech = 4,
    // #291: the file's tags matched; ResultSnippet is the tag.
    Tags = 8,
    // #406: text the file carries (a chapter title, a subtitle line);
    // ResultSnippet names which ("Chapter: …").
    Text = 16,
}

/// <summary>
/// Mirrors <c>mv_ai_status</c> field for field (1720 bytes with the meaning
/// counts). Append with the header: the ABI smoke test compares every field's
/// offset and size with tools/abi-layout's dump of the native struct.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MvAiStatus
{
    public const uint FlagIndexFull = 1;    // "Index is full — raise the cap or remove a folder"
    public const uint FlagFacesOn = 2;      // the people opt-in is on
    public const uint FlagFacesReady = 4;   // ai-faces is installed and loaded
    public const uint FlagNoModels = 8;     // the pack is installed without its model files
    public const uint FlagAudioReady = 16;  // ai-audio is installed and loaded
    public const uint FlagFirstCompile = 32; // loading, and compiling the model for this machine the first
                                             // time (Core ML on a Mac; never set on Windows today)
    public const uint FlagPeopleRerun = 64;     // People is re-analysing every photo and clip (2026-10-03)
    public const uint FlagPeopleSettling = 128; // ...all analysed: filing the faces into people
    public const uint FlagDocsReady = 512;      // ai-docs is loaded: document words also match by meaning (#354 D3)
    public const uint FlagTierUnchosen = 1024;  // no model tier chosen yet: open the picker (#482)
    public const uint FlagFetching = 2048;      // the chosen tier's models are still arriving (#482 T3)
    public const uint FlagModelsHeld = 4096;    // Settings attached without opening the towers (issue #292, 2026-11-14)

    public uint StructSize;
    public MvAiState State;
    public MvAiYield YieldReason;
    public MvAiBackend Backend;
    /// <summary>0 none, 1 not in this build, 2 runtime missing, 3 failed, 4 mismatch vs CPU, 5 slower than CPU.</summary>
    public uint ProviderFault;
    public MvAiQuality Quality;
    public ulong AssetsTotal;
    public ulong AssetsDone;
    public ulong AssetsFailed;
    public ulong FramesIndexed;
    public double AssetsPerSecond;
    public double FramesPerSecond;
    public double EtaLowSeconds;
    public double EtaHighSeconds;
    public ulong IndexBytes;
    public ulong MigrateTotal;
    public ulong MigrateDone;
    public ulong FacesTotal;
    public uint People;
    /// <summary>MV_AI_STATUS_* bits: <see cref="FlagIndexFull"/> and friends.</summary>
    public uint Flags;
    public fixed byte ActiveRoot[1024];
    public fixed byte Model[64];
    // Audio (2026-09-27), appended: clips to index for sound / speech, and done.
    public ulong SoundTotal;
    public ulong SoundDone;
    public ulong SpeechTotal;
    public ulong SpeechDone;
    // The Mac's Photos library (issue #72), appended: iCloud-only assets.
    public ulong AssetsUnavailable;
    // People (2026-10-03, docs/design/17 "People model"), appended: assets the People
    // pass must (re-)analyse and has; the face model in use.
    public ulong PeopleScanTotal;
    public ulong PeopleScanDone;
    public fixed byte PeopleModel[64];
    // The Mac's opt-in iCloud fetch (2026-10-05), appended: kept so the fields
    // after it line up; 0 on Windows.
    public ulong IcloudVideosLeft;
    public ulong IcloudVideosFetched;
    public uint IcloudFetch;
    public float IcloudFetchProgress;
    // The accelerated provider's own message (2026-10-05, main), appended:
    // display only; kept so the fields after it line up.
    public fixed byte ProviderDetail[256];
    // Cloud files in indexed folders (2026-10-05), appended: OneDrive online-only
    // files listed but not yet indexed, those fetched to index them since the
    // pack started, and the fetch's state (MvAiCloudFetch) and progress. Zero
    // from a pack before them.
    public ulong CloudFilesLeft;
    public ulong CloudFilesFetched;
    public MvAiCloudFetch CloudFetch;
    public float CloudFetchProgress;
    // The text passes (2026-10-15), appended: a clip's own text (chapters,
    // subtitles; #406) and text the OS reads in photos and on clip moments
    // (#403), assets to do and done. Zero from a pack before them.
    public ulong CuesTotal;
    public ulong CuesDone;
    public ulong TextTotal;
    public ulong TextDone;
    // Documents (#354), appended: PDFs and DOCX files to read for their words
    // and those read (locked and failed counted as read); the locked
    // (password-protected) and the ones that did not open. Zero from a pack
    // before them, and while "document_files" is off.
    public ulong DocsTotal;
    public ulong DocsDone;
    public ulong DocsLocked;
    public ulong DocsFailed;
    // Page pictures (#354 D2), appended: documents at Words and pages whose
    // words are read, and those whose pages are pictured. Zero from a pack
    // before them, and while no folder is at Words and pages.
    public ulong PagesTotal;
    public ulong PagesDone;
    // Meaning (#354 D3), appended: with the ai-docs piece, documents whose words
    // are read, and those whose passages its text model has embedded (failed
    // counted as done). Zero from a pack before them, and without the piece.
    public ulong MeaningTotal;
    public ulong MeaningDone;
    // Scanned pages (#354 D4), appended: documents whose words are read, and
    // those whose pages with no text layer the OS has read. Zero from a pack
    // before them, and where Windows has no OCR language.
    public ulong ScansTotal;
    public ulong ScansDone;
    // Model tiers (#482), appended: the tier in force and the downloader's
    // progress (MvAiFetchState). Zero / empty from a pack before them.
    public fixed byte Tier[32];
    public uint FetchState;
    public uint FetchFilesDone;
    public uint FetchFilesTotal;
    public uint FetchRetrySeconds;
    public ulong FetchDoneBytes;
    public ulong FetchTotalBytes;

    public readonly string TierText
    {
        get { fixed (byte* p = Tier) return Marshal.PtrToStringUTF8((IntPtr)p) ?? ""; }
    }

    /// <summary>Display only (rule 6: never logged).</summary>
    public readonly string ActiveRootText
    {
        get { fixed (byte* p = ActiveRoot) return Marshal.PtrToStringUTF8((IntPtr)p) ?? ""; }
    }

    public readonly string ModelText
    {
        get { fixed (byte* p = Model) return Marshal.PtrToStringUTF8((IntPtr)p) ?? ""; }
    }

    /// <summary>"AdaFace IR-50": the face model in use; "" none.</summary>
    public readonly string PeopleModelText
    {
        get { fixed (byte* p = PeopleModel) return Marshal.PtrToStringUTF8((IntPtr)p) ?? ""; }
    }
}

/// <summary>Mirrors <c>mv_ai_result</c>: a photo, or a clip's best moment.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MvAiResult
{
    public ulong AssetId;
    /// <summary>-1 for a photo.</summary>
    public long PtsMs;
    public float Score;
    public MvAiKinds Kind;
    public uint MoreInClip;
    /// <summary>Why it matched at <see cref="PtsMs"/> (was reserved before audio).</summary>
    public MvAiMatch Match;
}

/// <summary>
/// Mirrors <c>mv_ai_api</c> (mediaviewer_ai.h, interface "mv.ai.1"). Field
/// order is the ABI; <see cref="AiApi"/> wraps it with the buffer rules.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MvAiApi
{
    public uint StructSize;
    public uint Reserved;
    public IntPtr Ctx;

    // state and settings (PR 20, 23)
    public delegate* unmanaged[Cdecl]<IntPtr, MvAiStatus*, MvStatus> Status;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> SettingsJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, MvStatus> SetSetting;
    public delegate* unmanaged[Cdecl]<IntPtr, uint, MvStatus> Pause;

    // remembered roots (PR 21, 23)
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> RootsJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, ulong*, MvStatus> IndexFolder;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, MvStatus> RootSetEnabled;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> RootRescan;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> RootRemove;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint*, MvStatus> FolderCoverage;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> NoteFolderOpened;
    public delegate* unmanaged[Cdecl]<IntPtr, MvStatus> ClearIndex;

    // search (PR 22, 23)
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, uint, ulong*, MvStatus> SearchText;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, long, byte*, uint, uint, ulong*, MvStatus> SearchSimilar;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint*, MvStatus> ResultCount;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, MvAiResult*, MvStatus> ResultAt;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, byte*, uint, MvStatus> ResultPath;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, byte*, uint, MvStatus> ResultThumb;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, long*, float*, uint, uint*, MvStatus> ClipMatches;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> SearchRelease;

    // people (PR 24)
    public delegate* unmanaged[Cdecl]<IntPtr, uint, MvStatus> FacesEnable;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> PeopleJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, uint*, MvStatus> PersonFacesJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, MvStatus> PersonRename;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, ulong, MvStatus> PersonMerge;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> FaceReject;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong*, uint, ulong*, MvStatus> FaceSplit;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, ulong*, MvStatus> SearchPerson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, long, ulong*, MvStatus> SearchThisPerson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, MvStatus> FaceThumb;

    // audio (2026-09-27)
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, MvStatus> RootSetMedia;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, byte*, uint, MvStatus> ResultSnippet;

    // query language (2026-09-28, docs/design/17 "Query syntax")
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, uint*, MvStatus> SuggestJson;

    // people refinement on request (2026-09-28, docs/design/17 "People refinement")
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint*, MvStatus> PersonRefine;

    // appended 2026-09-28 (docs/design/23): a result clip's length for an NLE hand-off
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, long*, MvStatus> ResultDuration;
    // sharing an index (2026-09-28, docs/design/17 "Sharing an index")
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, ulong*, uint, uint, ulong*, MvStatus> ExportIndex;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, uint*, MvStatus> InspectExport;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, ulong*, MvStatus> ImportIndex;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> TransferJson;
    public delegate* unmanaged[Cdecl]<IntPtr, MvStatus> TransferCancel;

    // the Mac's Photos library source (issue #72): the slots, so what follows
    // lines up; a Windows pack answers UNSUPPORTED and this chrome never calls them
    public delegate* unmanaged[Cdecl]<IntPtr, ulong*, MvStatus> IndexPhotosLibrary;
    public delegate* unmanaged[Cdecl]<IntPtr, uint*, MvStatus> PhotosAccess;

    // people in the open folder (2026-09-28, docs/design/17 "People in the open folder")
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, byte*, uint, uint*, MvStatus> PeopleInJson;

    // merge duplicates on request (2026-10-03, docs/design/17 "Merge duplicates")
    public delegate* unmanaged[Cdecl]<IntPtr, uint*, uint*, MvStatus> PeopleDedupe;

    // re-analysing people (2026-10-03, docs/design/17 "People model")
    public delegate* unmanaged[Cdecl]<IntPtr, MvStatus> PeopleReanalyse;

    // #398, the index's coordinates: the host serves it; this chrome never calls it.
    public IntPtr EachLocation;

    // #354, a folder's Documents choice. Appended: read only when StructSize covers it.
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, MvStatus> RootSetDocuments;

    // edit-adjust slice 6, closed eyes: the host serves it; this chrome never calls it.
    public IntPtr EyesJson;

    // correcting people (2026-11-02, docs/design/17 "People"). Appended: each is read
    // only when StructSize covers it and it is non-null (AiApi.Has*).
    public delegate* unmanaged[Cdecl]<IntPtr, ulong*, uint, ulong, uint, MvStatus> FacesAssign;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong*, uint, uint, MvStatus> FacesPin;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong*, uint, byte*, uint, uint*, MvStatus> FacesRejectJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, ulong, MvStatus> PersonRenameCover;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, ulong, ulong, ulong, ulong*, MvStatus> PersonMergeCovers;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, MvStatus> PersonMergeUndo;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, uint*, MvStatus> PersonReviewJson;
    public delegate* unmanaged[Cdecl]<IntPtr, uint, uint, byte*, uint, uint*, MvStatus> UnknownFacesJson;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, byte*, uint, uint*, MvStatus> PersonSuggestJson;

    // Refine / Merge duplicates in detail (2026-11-02, docs/design/17). Appended.
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, uint, byte*, uint, uint*, MvStatus> PersonRefineJson;
    public delegate* unmanaged[Cdecl]<IntPtr, uint, byte*, uint, uint*, MvStatus> PeopleDedupeJson;

    // edit-refresh S10, faces in a picture: the host serves it; this chrome never calls it.
    public IntPtr FacesJson;

    // Phone access (docs/plans/mobile.md §5–§7): appended. Each is read only when
    // StructSize covers it and it is non-null (AiApi.HasPhone, HasPhoneLink).
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> PhonePublish;
    public delegate* unmanaged[Cdecl]<IntPtr, MvStatus> PhoneCancel;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> PhoneJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, MvStatus> PhoneLink;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> PhoneLinkJson;

    // Timeline, On this day, trips (#814, #815; docs/design/17 "Timeline"): appended.
    // Each is read only when StructSize covers it and it is non-null (AiApi.HasTimeline).
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint, byte*, uint, uint*, MvStatus> TimelineJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, uint, byte*, uint, uint*, MvStatus> TimelineItemsJson;
    public delegate* unmanaged[Cdecl]<IntPtr, int, byte*, uint, uint, byte*, uint, uint*, MvStatus> MomentsJson;
    public delegate* unmanaged[Cdecl]<IntPtr, long, byte*, uint, MvStatus> AssetThumb;

    // Albums (docs/plans/albums.md §1, §8): appended after the timeline's. The core calls them
    // (album_abi.cpp); the chrome reads none, but the struct's size must match the pack's.
    public delegate* unmanaged[Cdecl]<IntPtr, ulong, byte*, uint, uint*, MvStatus> AssetsOfSizeJson;
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, uint, uint*, MvStatus> AlbumSuggestionsJson;

    // Sensitive content (#833): appended after the albums'. The core reads them (the add-on
    // host's sensitive set); the chrome reads none, but the struct's size must match the pack's.
    public delegate* unmanaged[Cdecl]<IntPtr, IntPtr, IntPtr, ulong*, MvStatus> EachSensitive;
    public delegate* unmanaged[Cdecl]<IntPtr, ulong> SensitiveGeneration;

    // Clear-out (#832): appended after SensitiveGeneration (#833). Read only when StructSize covers it and it is non-null (AiApi.HasClearout).
    public delegate* unmanaged[Cdecl]<IntPtr, byte*, byte*, uint, uint*, MvStatus> ClearoutJson;
}

/// <summary>Mirrors <c>MV_AI_DRY_RUN</c>: person_refine_json / people_dedupe_json look first.</summary>
[Flags]
public enum MvAiRefine : uint
{
    None = 0,
    DryRun = 1, // nothing changes: the answer says what would
}

/// <summary>Mirrors <c>MV_AI_ASSIGN_*</c>: faces_assign's flags.</summary>
[Flags]
public enum MvAiAssign : uint
{
    None = 0,
    Pin = 1,  // the faces become the user's: anchors the refinement never moves
    Undo = 2, // putting faces back: nothing recorded against where they are; person 0 = nobody
}

/// <summary>
/// The AI pack's table with the buffer rules applied: UTF-8 in, strings out,
/// <see cref="MediaViewerException"/> on a failed status. Methods marked
/// "worker" read the index and must not run on the UI thread. Nothing here
/// logs a path, a query or a name (rule 6).
/// </summary>
public sealed unsafe class AiApi
{
    public const string InterfaceId = "mv.ai.1";

    private readonly MvAiApi* _api;

    public AiApi(IntPtr table)
    {
        if (table == IntPtr.Zero) throw new ArgumentNullException(nameof(table));
        // mv_ai_result comes back as an array, so its size is the stride: pinned.
        // MvAiStatus is not: it carries struct_size, the pack fills only what this
        // chrome declared and Status() zeroes the rest, so a pack with fields
        // appended (or one from before them) still attaches. Field for field
        // against mediaviewer_ai.h is the ABI smoke test's job in CI.
        if (sizeof(MvAiResult) != 32)
            throw new InvalidOperationException("mv_ai_result layout drifted");
        _api = (MvAiApi*)table;
        // Every entry up to people_reanalyse is required; the ones after it
        // are appended and each is checked where it is used (HasRootSetDocuments).
        if (_api->StructSize < RequiredSize)
            throw new InvalidOperationException("AI add-on table is older than this chrome");
    }

    // The offset of each_location, the first appended entry. Measured on a real
    // (default) table, never as &((MvAiApi*)null)->EachLocation: that is a field
    // address through a null pointer, which the JIT may check, and on Windows
    // did — a NullReferenceException on every attach (issue #509).
    private static readonly uint RequiredSize = OffsetOfEachLocation();

    private static uint OffsetOfEachLocation()
    {
        MvAiApi table = default;
        return (uint)((byte*)&table.EachLocation - (byte*)&table);
    }

    private delegate byte* FieldAt(MvAiApi* table);

    // Where an appended entry ends: a pack whose StructSize reaches it has it.
    // Measured on a real (default) table, as RequiredSize is (issue #509).
    private static uint EndOf(FieldAt at)
    {
        MvAiApi table = default;
        return (uint)(at(&table) - (byte*)&table) + (uint)sizeof(IntPtr);
    }

    private static readonly uint EndRootSetDocuments = EndOf(t => (byte*)&t->RootSetDocuments);
    private static readonly uint EndFacesAssign = EndOf(t => (byte*)&t->FacesAssign);
    private static readonly uint EndFacesPin = EndOf(t => (byte*)&t->FacesPin);
    private static readonly uint EndFacesRejectJson = EndOf(t => (byte*)&t->FacesRejectJson);
    private static readonly uint EndPersonRenameCover = EndOf(t => (byte*)&t->PersonRenameCover);
    private static readonly uint EndPersonMergeCovers = EndOf(t => (byte*)&t->PersonMergeCovers);
    private static readonly uint EndPersonMergeUndo = EndOf(t => (byte*)&t->PersonMergeUndo);
    private static readonly uint EndPersonReviewJson = EndOf(t => (byte*)&t->PersonReviewJson);
    private static readonly uint EndUnknownFacesJson = EndOf(t => (byte*)&t->UnknownFacesJson);
    private static readonly uint EndPersonSuggestJson = EndOf(t => (byte*)&t->PersonSuggestJson);
    private static readonly uint EndPersonRefineJson = EndOf(t => (byte*)&t->PersonRefineJson);
    private static readonly uint EndPeopleDedupeJson = EndOf(t => (byte*)&t->PeopleDedupeJson);
    private static readonly uint EndPhoneJson = EndOf(t => (byte*)&t->PhoneJson);
    private static readonly uint EndPhoneLinkJson = EndOf(t => (byte*)&t->PhoneLinkJson);
    private static readonly uint EndTimelineJson = EndOf(t => (byte*)&t->TimelineJson);
    private static readonly uint EndTimelineItemsJson = EndOf(t => (byte*)&t->TimelineItemsJson);
    private static readonly uint EndMomentsJson = EndOf(t => (byte*)&t->MomentsJson);
    private static readonly uint EndAssetThumb = EndOf(t => (byte*)&t->AssetThumb);
    private static readonly uint EndClearoutJson = EndOf(t => (byte*)&t->ClearoutJson);

    private static MediaViewerException Missing(string what) => new(MvStatus.UnsupportedFormat, $"ai.{what}", 0);

    private IntPtr Ctx => _api->Ctx;

    private static byte[] Z(string? s) => s is null ? Array.Empty<byte>() : Encoding.UTF8.GetBytes(s + "\0");

    private static void Check(MvStatus s, [CallerMemberName] string what = "")
    {
        // The operation's name only: never its arguments (rule 6).
        if (s != MvStatus.Ok) throw new MediaViewerException(s, $"ai.{what}", 0);
    }

    private delegate MvStatus JsonCall(byte* buf, uint cap, uint* needed);

    private static string ReadJson(JsonCall call, [CallerMemberName] string what = "")
    {
        uint cap = 64 * 1024;
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            byte[] buf = new byte[cap];
            uint needed = 0;
            MvStatus s;
            fixed (byte* p = buf) s = call(p, cap, &needed);
            if (s == MvStatus.Ok) return Encoding.UTF8.GetString(buf, 0, (int)Math.Max(0, needed - 1));
            if (s != MvStatus.InvalidArg || needed <= cap) Check(s, what);
            cap = needed + 1024;
        }
        throw new MediaViewerException(MvStatus.Internal, $"ai.{what}", 0);
    }

    private static string ReadPath(Func<IntPtr, uint, MvStatus> call, [CallerMemberName] string what = "")
    {
        byte[] buf = new byte[32 * 1024];
        fixed (byte* p = buf) Check(call((IntPtr)p, (uint)buf.Length), what);
        int end = Array.IndexOf(buf, (byte)0);
        return Encoding.UTF8.GetString(buf, 0, end < 0 ? buf.Length : end);
    }

    private static byte* Opt(byte[] bytes, byte* pinned) => bytes.Length == 0 ? null : pinned;

    // ---- state and settings (no-block) ----
    public MvAiStatus Status()
    {
        // Zeroed, so the fields an older pack does not fill read as 0.
        MvAiStatus s = default;
        s.StructSize = (uint)sizeof(MvAiStatus);
        Check(_api->Status(Ctx, &s));
        return s;
    }

    public string SettingsJson() => ReadJson((b, c, n) => _api->SettingsJson(Ctx, b, c, n));

    public void SetSetting(string key, string valueJson)
    {
        fixed (byte* k = Z(key))
        fixed (byte* v = Z(valueJson))
        {
            Check(_api->SetSetting(Ctx, k, v));
        }
    }

    public void Pause(bool paused) => Check(_api->Pause(Ctx, paused ? 1u : 0u));

    // ---- roots ----
    /// <summary>Worker: reads the index.</summary>
    public string RootsJson() => ReadJson((b, c, n) => _api->RootsJson(Ctx, b, c, n));

    public ulong IndexFolder(string dir, bool recursive)
    {
        ulong id;
        fixed (byte* p = Z(dir)) Check(_api->IndexFolder(Ctx, p, recursive ? 1u : 0u, &id));
        return id;
    }

    public void RootSetEnabled(ulong root, bool enabled) => Check(_api->RootSetEnabled(Ctx, root, enabled ? 1u : 0u));
    public void RootRescan(ulong root) => Check(_api->RootRescan(Ctx, root));
    public void RootRemove(ulong root) => Check(_api->RootRemove(Ctx, root));

    /// <summary>0 not covered, 1 covered and indexing, 2 covered and complete.</summary>
    public uint FolderCoverage(string dir)
    {
        uint state;
        fixed (byte* p = Z(dir)) Check(_api->FolderCoverage(Ctx, p, &state));
        return state;
    }

    public void NoteFolderOpened(string dir) { fixed (byte* p = Z(dir)) Check(_api->NoteFolderOpened(Ctx, p)); }
    public void ClearIndex() => Check(_api->ClearIndex(Ctx));

    // ---- search ----
    public ulong SearchText(string query, string? scopeDir, MvAiScope scope, MvAiKinds kinds)
    {
        ulong id;
        byte[] dir = Z(scopeDir);
        fixed (byte* q = Z(query))
        fixed (byte* d = dir)
        {
            Check(_api->SearchText(Ctx, q, Opt(dir, d), (uint)scope, (uint)kinds, &id));
        }
        return id;
    }

    public ulong SearchSimilar(string path, long ptsMs, string? scopeDir, MvAiScope scope, MvAiKinds kinds)
    {
        ulong id;
        byte[] dir = Z(scopeDir);
        fixed (byte* p = Z(path))
        fixed (byte* d = dir)
        {
            Check(_api->SearchSimilar(Ctx, p, ptsMs, Opt(dir, d), (uint)scope, (uint)kinds, &id));
        }
        return id;
    }

    public uint ResultCount(ulong search)
    {
        uint n;
        Check(_api->ResultCount(Ctx, search, &n));
        return n;
    }

    public MvAiResult ResultAt(ulong search, uint index)
    {
        MvAiResult r;
        Check(_api->ResultAt(Ctx, search, index, &r));
        return r;
    }

    public string ResultPath(ulong search, uint index) =>
        ReadPath((b, c) => _api->ResultPath(Ctx, search, index, (byte*)b, c));

    /// <summary>Worker: may make the moment's JPEG on a cache miss.</summary>
    public string ResultThumb(ulong search, uint index) =>
        ReadPath((b, c) => _api->ResultThumb(Ctx, search, index, (byte*)b, c));

    /// <summary>Every matching moment of the clip at <paramref name="path"/>, in time order.</summary>
    public long[] ClipMatches(ulong search, string path)
    {
        byte[] p = Z(path);
        uint count = 0;
        fixed (byte* pp = p) Check(_api->ClipMatches(Ctx, search, pp, null, null, 0, &count));
        if (count == 0) return Array.Empty<long>();
        long[] ms = new long[count];
        float[] scores = new float[count];
        fixed (byte* pp = p)
        fixed (long* m = ms)
        fixed (float* s = scores)
        {
            Check(_api->ClipMatches(Ctx, search, pp, m, s, count, &count));
        }
        return count == ms.Length ? ms : ms.AsSpan(0, (int)Math.Min(count, (uint)ms.Length)).ToArray();
    }

    public void SearchRelease(ulong search) => Check(_api->SearchRelease(Ctx, search));

    // ---- people (PR 24) ----
    public void FacesEnable(bool enable) => Check(_api->FacesEnable(Ctx, enable ? 1u : 0u));
    /// <summary>Worker.</summary>
    public string PeopleJson() => ReadJson((b, c, n) => _api->PeopleJson(Ctx, b, c, n));
    /// <summary>
    /// Worker: the people with a face in <paramref name="scopeDir"/> under
    /// <paramref name="scope"/>, their faces there counted and covered there
    /// (docs/design/17 "People in the open folder"). No folder, or All, is everyone.
    /// </summary>
    public string PeopleJson(string? scopeDir, MvAiScope scope)
    {
        if (scopeDir is null || scope == MvAiScope.All) return PeopleJson();
        byte[] dir = Z(scopeDir);
        return ReadJson((b, c, n) =>
        {
            fixed (byte* d = dir) return _api->PeopleInJson(Ctx, d, (uint)scope, b, c, n);
        });
    }
    /// <summary>Worker.</summary>
    public string PersonFacesJson(ulong person) => ReadJson((b, c, n) => _api->PersonFacesJson(Ctx, person, b, c, n));
    public void PersonRename(ulong person, string name) { fixed (byte* p = Z(name)) Check(_api->PersonRename(Ctx, person, p)); }
    public void PersonMerge(ulong into, ulong from) => Check(_api->PersonMerge(Ctx, into, from));
    public void FaceReject(ulong face) => Check(_api->FaceReject(Ctx, face));

    /// <summary>
    /// Worker: "Refine faces". Re-checks this person's faces and files the
    /// misplaced ones out; returns how many left the person. Only on request.
    /// </summary>
    public uint PersonRefine(ulong person)
    {
        uint removed;
        Check(_api->PersonRefine(Ctx, person, &removed));
        return removed;
    }

    /// <summary>
    /// "Merge duplicates": every face re-checked, then people who are the same
    /// person merged. People merged away, and faces that moved. Worker.
    /// </summary>
    public (uint Merged, uint Moved) PeopleDedupe()
    {
        uint merged, moved;
        Check(_api->PeopleDedupe(Ctx, &merged, &moved));
        return (merged, moved);
    }

    /// <summary>
    /// No-block: "Re-analyse faces". Every photo and clip goes through the
    /// People pass again with the pack's face model; the user's people carry
    /// over. Progress: <see cref="MvAiStatus.FlagPeopleRerun"/> and
    /// <see cref="MvAiStatus.PeopleScanDone"/>.
    /// </summary>
    public void PeopleReanalyse() => Check(_api->PeopleReanalyse(Ctx));

    public ulong FaceSplit(IReadOnlyList<ulong> faces)
    {
        ulong[] ids = faces.ToArray();
        ulong person;
        fixed (ulong* p = ids) Check(_api->FaceSplit(Ctx, p, (uint)ids.Length, &person));
        return person;
    }

    public ulong SearchPerson(ulong person, string? scopeDir, MvAiScope scope)
    {
        ulong id;
        byte[] dir = Z(scopeDir);
        fixed (byte* d = dir) Check(_api->SearchPerson(Ctx, person, Opt(dir, d), (uint)scope, &id));
        return id;
    }

    // ---- audio (2026-09-27) ----
    /// <summary>What a folder's videos are indexed for; Default follows "video_index".</summary>
    public void RootSetMedia(ulong root, MvAiMedia media) => Check(_api->RootSetMedia(Ctx, root, (uint)media));

    /// <summary>#354: whether this pack has a folder's Documents choice.</summary>
    public bool HasRootSetDocuments => _api->StructSize >= EndRootSetDocuments && _api->RootSetDocuments != null;

    /// <summary>#354: what a folder's documents are indexed for (no-block).</summary>
    public void RootSetDocuments(ulong root, MvAiDocs docs)
    {
        if (!HasRootSetDocuments) throw new MediaViewerException(MvStatus.UnsupportedFormat, "ai.RootSetDocuments", 0);
        Check(_api->RootSetDocuments(Ctx, root, (uint)docs));
    }

    /// <summary>Worker: the words that matched, for a speech result; "" otherwise.</summary>
    public string ResultSnippet(ulong search, uint index) =>
        ReadPath((b, c) => _api->ResultSnippet(Ctx, search, index, (byte*)b, c));

    /// <summary>
    /// Worker: a result clip's length in ms as the index recorded it (0 for a
    /// still or an unknown length), for an FCPXML hand-off (docs/design/23). 0 from an
    /// older pack whose table stops before the field.
    /// </summary>
    public long ResultDurationMs(ulong search, uint index)
    {
        // Within the required table (the constructor checked StructSize).
        if (_api->ResultDuration == null) return 0;
        long ms = 0;
        Check(_api->ResultDuration(Ctx, search, index, &ms));
        return ms;
    }

    /// <summary>
    /// Worker (reads faces.db): named people for the word being typed, as
    /// <c>[{"id":1,"name":"Tristan","completion":"Tristan "}]</c>. Pass the
    /// field untrimmed: a trailing space means the word is finished.
    /// </summary>
    public string SuggestJson(string query)
    {
        byte[] q = Z(query);
        return ReadJson((b, c, n) =>
        {
            fixed (byte* p = q) return _api->SuggestJson(Ctx, p, b, c, n);
        });
    }

    /// <summary>Worker: the JPEG a face was found in (made on a miss); crop it in the view with the face's box.</summary>
    public string FaceThumb(ulong face) =>
        ReadPath((b, c) => _api->FaceThumb(Ctx, face, (byte*)b, c));

    /// <summary>After a piece (ai-faces, ai-cuda) is installed or removed while Core is loaded.</summary>
    public void Reload() => SetSetting("reload", "1");

    /// <summary>"Index anyway": ignore the battery pause until the machine is next on AC
    /// (or the app restarts). Never saved; the threshold setting is unchanged.</summary>
    public void IndexAnyway() => SetSetting("battery_override", "1");

    // ---- sharing an index (docs/design/17 "Sharing an index") ----
    /// <summary>
    /// Queues an export of <paramref name="roots"/> (empty: every root) to
    /// <paramref name="dest"/>. Runs on the pack's own thread; progress and the
    /// outcome through <see cref="TransferJson"/>. Throws Busy while another
    /// export or import runs.
    /// </summary>
    public ulong ExportIndex(string dest, IReadOnlyList<ulong> roots, MvAiTransfer flags)
    {
        ulong job;
        ulong[] ids = roots.ToArray();
        fixed (byte* d = Z(dest))
        fixed (ulong* r = ids)
        {
            Check(_api->ExportIndex(Ctx, d, ids.Length == 0 ? null : r, (uint)ids.Length, (uint)flags, &job));
        }
        return job;
    }

    /// <summary>Worker (reads the file): what it holds and whether it can answer here.</summary>
    public string InspectExport(string file)
    {
        byte[] f = Z(file);
        return ReadJson((b, c, n) =>
        {
            fixed (byte* p = f) return _api->InspectExport(Ctx, p, b, c, n);
        });
    }

    /// <summary>Queues an import. <paramref name="mapJson"/>: <c>[{"id":root in the file,"path":"folder here"}]</c>.</summary>
    public ulong ImportIndex(string file, string mapJson, MvAiTransfer flags)
    {
        ulong job;
        fixed (byte* f = Z(file))
        fixed (byte* m = Z(mapJson))
        {
            Check(_api->ImportIndex(Ctx, f, m, (uint)flags, &job));
        }
        return job;
    }

    /// <summary>No-block: the last export / import, its progress and outcome.</summary>
    public string TransferJson() => ReadJson((b, c, n) => _api->TransferJson(Ctx, b, c, n));

    public void TransferCancel() => Check(_api->TransferCancel(Ctx));

    // ---- correcting people (2026-11-02, docs/design/17 "People") ----
    // Appended entries: each Has* says whether this pack has it; without it the
    // chrome falls back to person_faces_json / person_rename / person_merge /
    // face_reject. Every one is [worker-thread] and every write posts AI_PEOPLE.

    public bool HasFacesAssign => _api->StructSize >= EndFacesAssign && _api->FacesAssign != null;
    public bool HasFacesPin => _api->StructSize >= EndFacesPin && _api->FacesPin != null;
    public bool HasFacesRejectJson => _api->StructSize >= EndFacesRejectJson && _api->FacesRejectJson != null;
    public bool HasPersonRenameCover => _api->StructSize >= EndPersonRenameCover && _api->PersonRenameCover != null;
    public bool HasPersonMergeCovers => _api->StructSize >= EndPersonMergeCovers && _api->PersonMergeCovers != null;
    public bool HasPersonMergeUndo => _api->StructSize >= EndPersonMergeUndo && _api->PersonMergeUndo != null;
    public bool HasPersonReviewJson => _api->StructSize >= EndPersonReviewJson && _api->PersonReviewJson != null;
    public bool HasUnknownFacesJson => _api->StructSize >= EndUnknownFacesJson && _api->UnknownFacesJson != null;
    public bool HasPersonSuggestJson => _api->StructSize >= EndPersonSuggestJson && _api->PersonSuggestJson != null;
    public bool HasPersonRefineJson => _api->StructSize >= EndPersonRefineJson && _api->PersonRefineJson != null;
    public bool HasPeopleDedupeJson => _api->StructSize >= EndPeopleDedupeJson && _api->PeopleDedupeJson != null;

    /// <summary>Worker: "Move to": the faces are <paramref name="person"/>'s; <paramref name="pin"/> makes them the user's.</summary>
    /// <remarks><paramref name="undo"/>: putting faces back (MV_AI_ASSIGN_UNDO): nothing is recorded
    /// against where they are now, and person 0 returns them to nobody.</remarks>
    public void FacesAssign(IReadOnlyList<ulong> faces, ulong person, bool pin, bool undo = false)
    {
        if (!HasFacesAssign) throw Missing(nameof(FacesAssign));
        ulong[] ids = faces.ToArray();
        if (ids.Length == 0) return;
        uint flags = (pin ? (uint)MvAiAssign.Pin : 0u) | (undo ? (uint)MvAiAssign.Undo : 0u);
        fixed (ulong* p = ids)
            Check(_api->FacesAssign(Ctx, p, (uint)ids.Length, person, flags));
    }

    /// <summary>Worker: "Yes, this is …" (true) / "Unpin" (false).</summary>
    public void FacesPin(IReadOnlyList<ulong> faces, bool pinned)
    {
        if (!HasFacesPin) throw Missing(nameof(FacesPin));
        ulong[] ids = faces.ToArray();
        if (ids.Length == 0) return;
        fixed (ulong* p = ids) Check(_api->FacesPin(Ctx, p, (uint)ids.Length, pinned ? 1u : 0u));
    }

    /// <summary>
    /// Worker: "Not this person" for several faces, and where they went:
    /// <c>{"unassigned":N,"spread":N,"to":[{"id":7,"name":"Ben","faces":2}]}</c>.
    /// A write: the pack keeps its answer, so the buffer retry does not reject twice.
    /// </summary>
    public string FacesRejectJson(IReadOnlyList<ulong> faces)
    {
        if (!HasFacesRejectJson) throw Missing(nameof(FacesRejectJson));
        ulong[] ids = faces.ToArray();
        return ReadJson((b, c, n) =>
        {
            fixed (ulong* p = ids) return _api->FacesRejectJson(Ctx, p, (uint)ids.Length, b, c, n);
        });
    }

    /// <summary>Worker: person_rename, pinning the cover the user saw (0: the grid's).</summary>
    public void PersonRenameCover(ulong person, string name, ulong coverFace)
    {
        if (!HasPersonRenameCover) throw Missing(nameof(PersonRenameCover));
        fixed (byte* p = Z(name)) Check(_api->PersonRenameCover(Ctx, person, p, coverFace));
    }

    /// <summary>Worker: person_merge with the covers the user saw; the token <see cref="PersonMergeUndo"/> takes.</summary>
    public ulong PersonMergeCovers(ulong into, ulong from, ulong coverInto, ulong coverFrom)
    {
        if (!HasPersonMergeCovers) throw Missing(nameof(PersonMergeCovers));
        ulong token = 0;
        Check(_api->PersonMergeCovers(Ctx, into, from, coverInto, coverFrom, &token));
        return token;
    }

    /// <summary>Worker: puts a merge of this session back. NotFound when it no longer can be.</summary>
    public void PersonMergeUndo(ulong token)
    {
        if (!HasPersonMergeUndo) throw Missing(nameof(PersonMergeUndo));
        Check(_api->PersonMergeUndo(Ctx, token));
    }

    /// <summary>Worker: a person's faces for the sheet, doubtful first, with pin, support and rival.</summary>
    public string PersonReviewJson(ulong person)
    {
        if (!HasPersonReviewJson) throw Missing(nameof(PersonReviewJson));
        return ReadJson((b, c, n) => _api->PersonReviewJson(Ctx, person, b, c, n));
    }

    /// <summary>Worker: unassigned faces clear enough to name, clearest first (<paramref name="limit"/> ≤ 200).</summary>
    public string UnknownFacesJson(uint offset, uint limit)
    {
        if (!HasUnknownFacesJson) throw Missing(nameof(UnknownFacesJson));
        return ReadJson((b, c, n) => _api->UnknownFacesJson(Ctx, offset, Math.Min(limit, 200u), b, c, n));
    }

    /// <summary>Worker: "Might also be …": unnamed people and unknown faces like this person.</summary>
    public string PersonSuggestJson(ulong person, uint limit)
    {
        if (!HasPersonSuggestJson) throw Missing(nameof(PersonSuggestJson));
        return ReadJson((b, c, n) => _api->PersonSuggestJson(Ctx, person, limit, b, c, n));
    }

    /// <summary>
    /// Worker: person_refine saying which faces left and where. <paramref name="dry"/> looks
    /// first and changes nothing. A real run's answer is kept by the pack for the buffer
    /// retry, so it is not run twice.
    /// </summary>
    public string PersonRefineJson(ulong person, bool dry)
    {
        if (!HasPersonRefineJson) throw Missing(nameof(PersonRefineJson));
        uint flags = dry ? (uint)MvAiRefine.DryRun : 0u;
        return ReadJson((b, c, n) => _api->PersonRefineJson(Ctx, person, flags, b, c, n));
    }

    /// <summary>Worker: people_dedupe saying who merges into whom; <paramref name="dry"/> looks first.</summary>
    public string PeopleDedupeJson(bool dry)
    {
        if (!HasPeopleDedupeJson) throw Missing(nameof(PeopleDedupeJson));
        uint flags = dry ? (uint)MvAiRefine.DryRun : 0u;
        return ReadJson((b, c, n) => _api->PeopleDedupeJson(Ctx, flags, b, c, n));
    }

    /// <summary>Worker: "This person": a search for the person whose face is in the picture on screen.</summary>
    public ulong SearchThisPerson(string path, long ptsMs)
    {
        ulong id;
        fixed (byte* p = Z(path)) Check(_api->SearchThisPerson(Ctx, p, ptsMs, &id));
        return id;
    }
    // ---- phone access (docs/plans/mobile.md §5–§7; no-block: the pack's own thread does the work) ----

    /// <summary>A pack with phone_publish, phone_cancel and phone_json (the catalogue rows).</summary>
    public bool HasPhone => _api->StructSize >= EndPhoneJson &&
                            _api->PhonePublish != null && _api->PhoneCancel != null && _api->PhoneJson != null;

    /// <summary>A pack with phone_link and phone_link_json (the service, the code, the phones).</summary>
    public bool HasPhoneLink => _api->StructSize >= EndPhoneLinkJson && _api->PhoneLink != null && _api->PhoneLinkJson != null;

    /// <summary>Builds a catalogue generation and delivers it to <paramref name="destination"/>\.mediaviewer. Busy while one runs.</summary>
    public void PhonePublish(string destination)
    {
        if (!HasPhone) throw Missing(nameof(PhonePublish));
        fixed (byte* d = Z(destination)) Check(_api->PhonePublish(Ctx, d));
    }

    public void PhoneCancel()
    {
        if (!HasPhone) throw Missing(nameof(PhoneCancel));
        Check(_api->PhoneCancel(Ctx));
    }

    /// <summary>{"running","phase","fraction","error","destination","generation","published","assets"}.</summary>
    public string PhoneJson()
    {
        if (!HasPhone) throw Missing(nameof(PhoneJson));
        return ReadJson((b, c, n) => _api->PhoneJson(Ctx, b, c, n));
    }

    /// <summary>One request <c>{"do": …}</c>, queued for the pack's thread; watched through <see cref="PhoneLinkJson"/>.</summary>
    public void PhoneLink(string requestJson)
    {
        if (!HasPhoneLink) throw Missing(nameof(PhoneLink));
        fixed (byte* r = Z(requestJson)) Check(_api->PhoneLink(Ctx, r));
    }

    public string PhoneLinkJson()
    {
        if (!HasPhoneLink) throw Missing(nameof(PhoneLinkJson));
        return ReadJson((b, c, n) => _api->PhoneLinkJson(Ctx, b, c, n));
    }

    // ---- timeline, On this day, trips (#814, #815; worker: each reads the index) ----

    /// <summary>A pack with timeline_json (the day counts). The other three are checked each on its own.</summary>
    public bool HasTimeline => _api->StructSize >= EndTimelineJson && _api->TimelineJson != null;

    private bool HasTimelineItems => _api->StructSize >= EndTimelineItemsJson && _api->TimelineItemsJson != null;
    private bool HasMoments => _api->StructSize >= EndMomentsJson && _api->MomentsJson != null;
    private bool HasAssetThumb => _api->StructSize >= EndAssetThumb && _api->AssetThumb != null;

    /// <summary>Worker: {"total","undated":{"count","cover"},"days":[[yyyymmdd,count,cover],…]}, newest first.</summary>
    public string TimelineJson(string? scopeDir, MvAiScope scope, uint kinds)
    {
        if (!HasTimeline) throw Missing(nameof(TimelineJson));
        byte[] dir = Z(scopeDir);
        return ReadJson((b, c, n) =>
        {
            fixed (byte* d = dir) return _api->TimelineJson(Ctx, Opt(dir, d), (uint)scope, kinds, b, c, n);
        });
    }

    /// <summary>Worker: {"paths":[…],"ids":[…]} for <paramref name="ranges"/> ("20240601-20240630,20230614", or "none").</summary>
    public string TimelineItemsJson(string ranges, string? scopeDir, MvAiScope scope, uint kinds)
    {
        if (!HasTimelineItems) throw Missing(nameof(TimelineItemsJson));
        byte[] r = Z(ranges);
        byte[] dir = Z(scopeDir);
        return ReadJson((b, c, n) =>
        {
            fixed (byte* rp = r)
            fixed (byte* d = dir)
            {
                return _api->TimelineItemsJson(Ctx, rp, Opt(dir, d), (uint)scope, kinds, b, c, n);
            }
        });
    }

    /// <summary>Worker: {"today","places","on_this_day":[…],"trips":[…]}; <paramref name="today"/> is the local yyyymmdd.</summary>
    public string MomentsJson(int today, string? scopeDir, MvAiScope scope, uint kinds)
    {
        if (!HasMoments) throw Missing(nameof(MomentsJson));
        byte[] dir = Z(scopeDir);
        return ReadJson((b, c, n) =>
        {
            fixed (byte* d = dir) return _api->MomentsJson(Ctx, today, Opt(dir, d), (uint)scope, kinds, b, c, n);
        });
    }

    /// <summary>Worker: an indexed item's tile JPEG by asset id; may make it on a cache miss.</summary>
    public string AssetThumb(long assetId)
    {
        if (!HasAssetThumb) throw Missing(nameof(AssetThumb));
        return ReadPath((b, c) => _api->AssetThumb(Ctx, assetId, (byte*)b, c));
    }

    // ---- Clear-out (#832; worker) ----

    /// <summary>A pack with Clear-out's piles and decisions (#832).</summary>
    public bool HasClearout => _api->StructSize >= EndClearoutJson && _api->ClearoutJson != null;

    /// <summary>One Clear-out request <c>{"do": …}</c> and its answer (mediaviewer_ai.h clearout_json). [worker-thread]</summary>
    public string ClearoutJson(string requestJson)
    {
        if (!HasClearout) throw Missing(nameof(ClearoutJson));
        var r = Z(requestJson);
        return ReadJson((b, c, n) => { fixed (byte* p = r) return _api->ClearoutJson(Ctx, p, b, c, n); });
    }
}

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace MediaViewer.Interop;

/// <summary>
/// Issue #813: geotagging from a GPX track (mv_geotag_*, ABI 0.48). Every op
/// reads or writes files: call <see cref="Run"/> from a worker, never the UI
/// thread. The requests and answers are JSON (src/abi/geotag_session.h); the
/// Mac sheet speaks the same.
/// </summary>
public static unsafe partial class GeotagNative
{
    private const string Library = NativeMethods.Library;

    public const uint Preview = 0;
    public const uint OffsetFrom = 1;
    public const uint Write = 2;
    public const uint Undo = 3;

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_geotag_run(uint op, byte* request, uint* answerBytes);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_geotag_answer(byte* utf8, uint cap);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_geotag_cancel();

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_geotag_progress(uint* done, uint* total);

    [LibraryImport(Library)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial MvStatus mv_geotag_can_undo(uint* canUndo);

    /// <summary>
    /// Runs <paramref name="op"/> on <paramref name="requestJson"/> and returns
    /// the answer's JSON; a core that cannot be called answers with an error.
    /// [worker-only][blocking]
    /// </summary>
    public static string Run(uint op, string requestJson)
    {
        byte[] z = Encoding.UTF8.GetBytes(requestJson + "\0");
        try
        {
            uint bytes = 0;
            MvStatus status;
            fixed (byte* p = z)
            {
                status = mv_geotag_run(op, p, &bytes);
            }
            if (status != MvStatus.Ok) return "{\"error\":\"Bad request\"}";
            byte[] buffer = new byte[bytes + 1];
            fixed (byte* b = buffer)
            {
                if (mv_geotag_answer(b, (uint)buffer.Length) != MvStatus.Ok) return "{\"error\":\"Bad request\"}";
            }
            return Encoding.UTF8.GetString(buffer, 0, (int)bytes);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return "{\"error\":\"This version cannot geotag\"}";  // an older core
        }
    }

    /// <summary>Stops the running op between files. [any-thread]</summary>
    public static void Cancel()
    {
        try { _ = mv_geotag_cancel(); }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException) { }
    }

    /// <summary>How far the running op is. [any-thread]</summary>
    public static (uint Done, uint Total) Progress()
    {
        try
        {
            uint done = 0, total = 0;
            _ = mv_geotag_progress(&done, &total);
            return (done, total);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return (0, 0);
        }
    }

    /// <summary>The last write can be taken back. [any-thread]</summary>
    public static bool CanUndo()
    {
        try
        {
            uint can = 0;
            return mv_geotag_can_undo(&can) == MvStatus.Ok && can != 0;
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return false;
        }
    }
}

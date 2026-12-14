// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Text;

namespace MediaViewer.Interop;

/// <summary>
/// Albums and collections (ABI 0.48, docs/plans/albums.md): one <c>{"do":…}</c> verb of
/// mv_albums_call, and the generation that moves on every change. <see cref="Call"/> reads and
/// writes the albums file and reads media files: a worker only, never the UI thread.
/// </summary>
public static partial class AlbumsNative
{
    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_albums_call(string requestJson, byte* utf8, uint cap, out uint needed);

    [LibraryImport(NativeMethods.Library)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static partial ulong mv_albums_generation();

    /// <summary>
    /// The verb's JSON answer, or <c>{"error":"&lt;status&gt;"}</c> when the core refuses it (or is
    /// older than 0.48). A read whose answer outgrows the buffer is asked again with room (reads
    /// change nothing); an edit's answer is never cut by the core, so no edit runs twice. BLOCKS.
    /// </summary>
    public static unsafe string Call(string requestJson)
    {
        try
        {
            uint cap = 64 * 1024;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                byte[] buf = new byte[cap];
                MvStatus s;
                uint need;
                fixed (byte* p = buf) s = mv_albums_call(requestJson, p, cap, out need);
                if (s == MvStatus.Ok) return Encoding.UTF8.GetString(buf, 0, (int)Math.Max(0, Math.Min(need, cap) - 1));
                if (s != MvStatus.InvalidArg || need <= cap) return Refusal(s);
                cap = need + 1024;
            }
            return Refusal(MvStatus.OutOfMemory);
        }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException)
        {
            return Refusal(MvStatus.Internal);
        }
    }

    private static string Refusal(MvStatus s) => "{\"error\":\"" + s switch
    {
        MvStatus.InvalidArg => "MV_ERR_INVALID_ARG",
        MvStatus.PermissionDenied => "MV_ERR_PERMISSION_DENIED",
        MvStatus.Io => "MV_ERR_IO",
        MvStatus.OutOfMemory => "MV_ERR_OUT_OF_MEMORY",
        _ => "MV_ERR_INTERNAL",
    } + "\"}";

    /// <summary>Moves on every change to the albums; 0 before the first call or without the core.</summary>
    public static ulong Generation()
    {
        try { return mv_albums_generation(); }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { return 0; }
    }
}

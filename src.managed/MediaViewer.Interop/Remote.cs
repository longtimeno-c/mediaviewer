// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Text;

namespace MediaViewer.Interop;

/// <summary>
/// Another computer's folders (ABI 0.44, docs/plans/desktop-client.md): the paired
/// servers the folder tree pins, a pasted code's preview, pairing on a worker, and
/// Forget. Every call is [no-block]; a server's folders are listed and opened through
/// mv_list_subdirectories and the tree's open, as a disk folder is. Nothing here
/// logs a name, an address or a key (rule 6).
/// </summary>
public static partial class RemoteNative
{
    private unsafe delegate MvStatus JsonFn(byte* utf8, uint cap, out uint outBytes);

    [LibraryImport(NativeMethods.Library)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_remote_servers_json(byte* utf8, uint cap, out uint outBytes);

    [LibraryImport(NativeMethods.Library)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static partial MvStatus mv_remote_generation(out ulong generation);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_remote_preview_json(string code, byte* utf8, uint cap, out uint outBytes);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static partial MvStatus mv_remote_pair_start(string code);

    [LibraryImport(NativeMethods.Library)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_remote_pair_state_json(byte* utf8, uint cap, out uint outBytes);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static partial MvStatus mv_remote_forget(string serverKey);

    private static unsafe string Read(JsonFn fn, string fallback)
    {
        try
        {
            uint cap = 8 * 1024;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                byte[] buf = new byte[cap];
                MvStatus s;
                uint need;
                fixed (byte* p = buf) s = fn(p, cap, out need);
                if (s == MvStatus.Ok) return Encoding.UTF8.GetString(buf, 0, (int)Math.Max(0, need - 1));
                if (s != MvStatus.InvalidArg || need <= cap) return fallback;
                cap = need + 1024;
            }
        }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { }
        return fallback;
    }

    /// <summary>[{"name","key","state"}]; "[]" when none or no core.</summary>
    public static unsafe string ServersJson() => Read(mv_remote_servers_json, "[]");

    public static ulong Generation()
    {
        try { return mv_remote_generation(out ulong g) == MvStatus.Ok ? g : 0; }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { return 0; }
    }

    /// <summary>{"name","fingerprint","paired"} or {"error":"words"}.</summary>
    public static unsafe string PreviewJson(string code) =>
        Read((byte* p, uint cap, out uint need) => mv_remote_preview_json(code, p, cap, out need), "{}");

    /// <summary>False while a pairing is already running.</summary>
    public static bool PairStart(string code)
    {
        try { return mv_remote_pair_start(code) == MvStatus.Ok; }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { return false; }
    }

    /// <summary>{"busy","ok","words"}.</summary>
    public static unsafe string PairStateJson() => Read(mv_remote_pair_state_json, "{}");

    public static void Forget(string serverKey)
    {
        try { _ = mv_remote_forget(serverKey); }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { }
    }

    // ---- ABI 0.47: administering a paired server (docs/plans/remote-admin.md) ----------------
    // Offered, unlock, request and lock BLOCK (a round trip; unlock runs Argon2id): a worker only.

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static partial MvStatus mv_remote_admin_offered(string serverKey, out byte offered);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_remote_admin_unlock(string serverKey, byte* passphrase, byte* utf8, uint cap,
                                                                  out uint outBytes);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_remote_admin_request(string serverKey, string requestJson, byte* utf8,
                                                                   uint cap, out uint outBytes);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static partial MvStatus mv_remote_admin_lock(string serverKey);

    [LibraryImport(NativeMethods.Library, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static unsafe partial MvStatus mv_remote_admin_own_key(string serverKey, byte* utf8, uint cap, out uint outBytes);

    // A core older than 0.47, or no core: said as a server that did not answer.
    private const string AdminNoCore = "{\"ok\":false,\"error\":\"io\",\"why\":\"\",\"refusal\":{}}";
    // The core cuts a longer line rather than be asked again (a request may have changed something).
    private const int AdminLineBytes = 256 * 1024;

    private unsafe delegate MvStatus AdminFn(byte* utf8, uint cap, out uint outBytes);

    private static unsafe string AdminLine(AdminFn fn)
    {
        try
        {
            byte[] buf = new byte[AdminLineBytes];
            MvStatus s;
            fixed (byte* b = buf) s = fn(b, (uint)buf.Length, out _);
            if (s != MvStatus.Ok) return AdminNoCore;
            int n = Array.IndexOf(buf, (byte)0);
            return Encoding.UTF8.GetString(buf, 0, n < 0 ? buf.Length : n);
        }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { return AdminNoCore; }
    }

    /// <summary>Whether the server lets this PC administer it (connects if needed). BLOCKS.</summary>
    public static bool AdminOffered(string serverKey)
    {
        try { return mv_remote_admin_offered(serverKey, out byte on) == MvStatus.Ok && on != 0; }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { return false; }
    }

    /// <summary>
    /// Unlocks with the owner's passphrase: {"ok":true,…} or a refusal line. BLOCKS (Argon2id).
    /// The passphrase is normalised to NFC here, as the Mac's bridge and the host's own card do
    /// (owner_pass.h: the caller normalises), and its UTF-8 copy is zeroed after the call. A
    /// managed string cannot be wiped; the caller keeps none.
    /// </summary>
    public static unsafe string AdminUnlock(string serverKey, string passphrase)
    {
        string nfc = passphrase.Normalize(NormalizationForm.FormC);
        byte[] pass = new byte[Encoding.UTF8.GetMaxByteCount(nfc.Length) + 1];  // zeroed: NUL-ended
        try
        {
            Encoding.UTF8.GetBytes(nfc, 0, nfc.Length, pass, 0);
            fixed (byte* p = pass)
            {
                byte* pp = p;
                return AdminLine((byte* b, uint cap, out uint need) => mv_remote_admin_unlock(serverKey, pp, b, cap, out need));
            }
        }
        finally
        {
            System.Security.Cryptography.CryptographicOperations.ZeroMemory(pass);
        }
    }

    /// <summary>One {"do":…} verb as the host's own card sends it; the answer line. BLOCKS.</summary>
    public static unsafe string AdminRequest(string serverKey, string requestJson) =>
        AdminLine((byte* b, uint cap, out uint need) => mv_remote_admin_request(serverKey, requestJson, b, cap, out need));

    /// <summary>Forgets the unlock here and tells the server. BLOCKS (a send).</summary>
    public static void AdminLock(string serverKey)
    {
        try { _ = mv_remote_admin_lock(serverKey); }
        catch (Exception ex) when (ex is EntryPointNotFoundException or DllNotFoundException) { }
    }

    /// <summary>This PC's own device key on the server's lists (64 hex; "" unknown). Never blocks.</summary>
    public static unsafe string AdminOwnKey(string serverKey) =>
        Read((byte* p, uint cap, out uint need) => mv_remote_admin_own_key(serverKey, p, cap, out need), "");
}

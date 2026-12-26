// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 15: MediaViewerThumbs.dll, the Explorer thumbnail handler (docs/design/09
// "Windows integration"). An IThumbnailProvider over IInitializeWithStream.
//
// Out of process, never in Explorer: a handler that initialises from a
// stream is run by the shell in an isolated surrogate (dllhost.exe), and the
// class also declares its own DllSurrogate AppID (the app's registration,
// shell/shellext_install.cpp). A decoder that crashes on a malformed HEIC
// takes down that surrogate; Explorer keeps running and shows the generic
// icon (the PR 15 verify).
//
// The surrogate may be shared with other vendors' handlers, so nothing here
// changes the process: no job object, no DLL search path, no global state
// beyond the COM object count. Each request answers within kDeadline or not at
// all (shellext/thumb_request.h).
//
// Two paths, picked by the file's first bytes (shellext::classify), never by
// extension or ProgId:
//   * a still is read whole, at most kMaxSourceBytes, and decoded from memory;
//   * anything else is a clip (issue #610): the stream is kept and read
//     through a seekable reader by FFmpeg (shellext/thumb_poster.h), so a 4 GB
//     MKV costs a few reads near its head, never 4 GB of memory.
//
// #833 S6 (docs/plans/sensitive-shell-previews.md, option A): while Settings ->
// Local search -> Sensitive content is on, the app leaves salted keys in
// %LocalAppData%\MediaViewer\sensitive.keys (io/sensitive_keys.h). A file whose
// content key is there gets the app's blurred thumbnail. No keys file: nothing
// more is read. The key is the size and both 64 KiB ends, read from the stream
// here; a still already in memory is not read again.
//
// Registered on the MediaViewer.Image and MediaViewer.Video ProgIds only
// (docs/design/12 2026-09-25, issue #610), so it runs for the types the user
// made MediaViewer the default for and never replaces another handler.
#include <windows.h>
#include <objbase.h>
#include <propsys.h>
#include <shlwapi.h>
#include <thumbcache.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <vector>

#include "io/paths.h"
#include "io/sensitive_keys.h"
#include "shellext/thumb_poster.h"
#include "shellext/thumb_request.h"

namespace {

// {6A3F1B52-8C0E-4D7A-9B21-5E4C7D2F9A13}: the handler's CLSID. Also written by
// the app (shellext_install.cpp) and the wizard (mediaviewer.iss). Never change.
constexpr CLSID kClsid = {0x6a3f1b52, 0x8c0e, 0x4d7a, {0x9b, 0x21, 0x5e, 0x4c, 0x7d, 0x2f, 0x9a, 0x13}};

std::atomic<long> g_objects{0};
std::atomic<long> g_locks{0};

// A decode that passed the deadline keeps running this DLL's code on its own
// thread. DllCanUnloadNow also waits for it, but the thread still returns
// through a few of our instructions after it signs off, so once any decode has
// been abandoned the DLL stays loaded until the surrogate exits.
void pin_module() noexcept {
  static std::atomic<bool> pinned{false};
  if (pinned.exchange(true)) return;
  HMODULE self = nullptr;
  ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&pin_module), &self);
}

// Reads `out.size()` bytes or to the end of the stream, whichever comes first.
// The count read; -1 on a failed read.
long long read_fully(IStream* stream, std::uint8_t* out, std::size_t size) noexcept {
  std::size_t got = 0;
  while (got < size) {
    const ULONG want = static_cast<ULONG>(std::min<std::size_t>(size - got, 1u << 24));
    ULONG read = 0;
    const HRESULT hr = stream->Read(out + got, want, &read);
    if (FAILED(hr)) return got == 0 ? -1 : static_cast<long long>(got);
    if (read == 0) break;
    got += read;
  }
  return static_cast<long long>(got);
}

// `out.size()` bytes at `offset`; false when the stream gives fewer.
bool read_exactly_at(IStream* stream, std::uint64_t offset, std::vector<std::uint8_t>& out) noexcept {
  LARGE_INTEGER to{};
  to.QuadPart = static_cast<LONGLONG>(offset);
  if (FAILED(stream->Seek(to, STREAM_SEEK_SET, nullptr))) return false;
  return read_fully(stream, out.data(), out.size()) == static_cast<long long>(out.size());
}

// #833 S6: whether the app's keys flag this file. `whole` is a still read
// whole (its ends are taken from it); otherwise both ends are read from the
// stream, which is left at an unknown position. Any failure: not flagged.
bool flagged_by_keys(IStream* stream, std::uint64_t size, const std::vector<std::uint8_t>* whole) noexcept {
  namespace keys = mv::io::sensitive_keys;
  try {
    auto dir = mv::io::sensitive_keys_dir();
    if (!dir) return false;
    auto set = keys::key_set::load(*dir);
    if (!set || set->empty() || set->which() != keys::kind::content) return false;
    const std::size_t edge = static_cast<std::size_t>(std::min<std::uint64_t>(size, keys::kEdgeBytes));
    std::vector<std::uint8_t> head(edge);
    std::vector<std::uint8_t> tail(edge);
    if (whole && whole->size() == size) {
      std::memcpy(head.data(), whole->data(), edge);
      std::memcpy(tail.data(), whole->data() + (whole->size() - edge), edge);
    } else if (!read_exactly_at(stream, 0, head) || !read_exactly_at(stream, size - edge, tail)) {
      return false;
    }
    return set->contains(keys::content_key(set->salt_bytes(), size, head, tail));
  } catch (...) {
    return false;
  }
}

// A clip's bytes, read where FFmpeg asks (issue #610).
//
// The shell's IStream reaches the handler on its apartment thread (the class
// is ThreadingModel=Apartment, out of process in dllhost), where it is a proxy
// bound to that apartment, so it is only ever used on that thread: the decode
// thread hands its reads back (render_poster_relayed) and this thread does
// them while it waits. The stream used to be marshalled to the decode thread
// instead; its calls then came back through this apartment, which was blocked
// waiting on the decode, so every clip sat out the deadline and got no
// thumbnail.
class stream_source final : public mv::player::byte_source {
 public:
  stream_source(IStream* stream, std::uint64_t size) noexcept : stream_(stream), size_(size) {}

  mv::result<std::size_t> read_at(std::uint64_t offset, std::span<std::uint8_t> out) noexcept override {
    if (offset >= size_ || out.empty()) return std::size_t{0};
    if (offset != pos_) {
      LARGE_INTEGER to{};
      to.QuadPart = static_cast<LONGLONG>(offset);
      if (FAILED(stream_->Seek(to, STREAM_SEEK_SET, nullptr))) {
        pos_ = kUnknown;
        return mv::err(mv::status::io);
      }
      pos_ = offset;
    }
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), size_ - offset));
    const long long got = read_fully(stream_, out.data(), want);
    if (got < 0) {
      pos_ = kUnknown;
      return mv::err(mv::status::io);
    }
    pos_ += static_cast<std::uint64_t>(got);
    return static_cast<std::size_t>(got);
  }
  std::uint64_t size() const noexcept override { return size_; }

 private:
  static constexpr std::uint64_t kUnknown = ~std::uint64_t{0};
  IStream* stream_;  // borrowed: the provider's, for as long as GetThumbnail runs
  std::uint64_t size_;
  std::uint64_t pos_ = kUnknown;  // where the stream is; seek before the first read
};

class thumb_provider final : public IInitializeWithStream, public IThumbnailProvider {
 public:
  thumb_provider() noexcept { ++g_objects; }
  thumb_provider(const thumb_provider&) = delete;
  thumb_provider& operator=(const thumb_provider&) = delete;

  // IUnknown
  IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid == IID_IUnknown || riid == IID_IInitializeWithStream) {
      *out = static_cast<IInitializeWithStream*>(this);
    } else if (riid == IID_IThumbnailProvider) {
      *out = static_cast<IThumbnailProvider*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  IFACEMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(++refs_); }
  IFACEMETHODIMP_(ULONG) Release() override {
    const long n = --refs_;
    if (n == 0) delete this;
    return static_cast<ULONG>(n);
  }

  // IInitializeWithStream: the head is read here to pick the path. A still is
  // then read whole, once, with the size cap, and the stream is not kept: the
  // provider holds no handle to the user's file. A clip keeps the stream until
  // GetThumbnail hands it to the decode thread; nothing more is read up front.
  IFACEMETHODIMP Initialize(IStream* stream, DWORD) override {
    if (!stream) return E_INVALIDARG;
    if (initialized_) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    try {
      STATSTG stat{};
      if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) return E_FAIL;
      const std::uint64_t size = stat.cbSize.QuadPart;
      if (size == 0) return E_FAIL;
      const std::size_t head_size =
          static_cast<std::size_t>(std::min<std::uint64_t>(size, mv::shellext::kProbeBytes));
      std::vector<std::uint8_t> head(head_size);
      const long long head_got = read_fully(stream, head.data(), head.size());
      if (head_got <= 0) return E_FAIL;
      head.resize(static_cast<std::size_t>(head_got));

      if (mv::shellext::classify(head) == mv::shellext::source_kind::clip) {
        blur_ = flagged_by_keys(stream, size, nullptr);
        stream->AddRef();
        clip_ = stream;
        clip_size_ = size;
      } else {
        if (size > mv::shellext::kMaxSourceBytes) return E_FAIL;
        bytes_ = std::move(head);
        if (bytes_.size() < size) {
          const std::size_t have = bytes_.size();
          bytes_.resize(static_cast<std::size_t>(size));
          const long long got = read_fully(stream, bytes_.data() + have, bytes_.size() - have);
          bytes_.resize(have + static_cast<std::size_t>(got < 0 ? 0 : got));
        }
        blur_ = flagged_by_keys(stream, size, &bytes_);
      }
    } catch (const std::bad_alloc&) {
      bytes_ = {};
      return E_OUTOFMEMORY;
    }
    initialized_ = true;
    return S_OK;
  }

  // IThumbnailProvider
  IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* out, WTS_ALPHATYPE* alpha) override {
    if (!out || !alpha) return E_POINTER;
    *out = nullptr;
    *alpha = WTSAT_UNKNOWN;
    if (!initialized_ || (bytes_.empty() && !clip_)) return E_UNEXPECTED;
    // No path, name or pixels are logged, here or by the core (rule 6).
    mv::result<mv::shellext::bgra_thumb> thumb = mv::err(mv::status::internal);
    if (clip_) {
      // Read on this thread only, while it waits (stream_source); never
      // touched once the call returns, so the stream goes with this request.
      stream_source source(clip_, clip_size_);
      thumb = mv::shellext::render_poster_relayed(source, cx);
      clip_->Release();
      clip_ = nullptr;
    } else {
      thumb = mv::shellext::render_thumbnail_by(std::move(bytes_), cx);
      bytes_ = {};
    }
    // Only an abandoned decode leaves a thread of ours running; a request
    // refused at the cap (status::busy) started nothing, so it does not pin.
    if (!thumb && thumb.error() == mv::status::cancelled) pin_module();
    if (!thumb) return thumb.error() == mv::status::out_of_memory ? E_OUTOFMEMORY : E_FAIL;
    if (blur_) mv::shellext::blur_sensitive(*thumb);  // #833 S6

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = static_cast<LONG>(thumb->width);
    bi.bmiHeader.biHeight = -static_cast<LONG>(thumb->height);  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = ::CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
      if (bmp) ::DeleteObject(bmp);
      return E_OUTOFMEMORY;
    }
    std::memcpy(bits, thumb->bgra.data(), static_cast<std::size_t>(thumb->width) * thumb->height * 4u);
    *out = bmp;
    *alpha = thumb->has_alpha ? WTSAT_ARGB : WTSAT_RGB;
    return S_OK;
  }

 private:
  ~thumb_provider() {
    if (clip_) clip_->Release();  // initialised, never asked for a thumbnail
    --g_objects;
  }

  std::atomic<long> refs_{1};
  bool initialized_ = false;
  bool blur_ = false;                // #833 S6: the app's keys flag this file
  std::vector<std::uint8_t> bytes_;  // a still, read whole
  IStream* clip_ = nullptr;          // a clip: the shell's stream, until GetThumbnail
  std::uint64_t clip_size_ = 0;
};

class class_factory final : public IClassFactory {
 public:
  IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid != IID_IUnknown && riid != IID_IClassFactory) return E_NOINTERFACE;
    *out = static_cast<IClassFactory*>(this);
    return S_OK;  // static lifetime: no count
  }
  IFACEMETHODIMP_(ULONG) AddRef() override { return 2; }
  IFACEMETHODIMP_(ULONG) Release() override { return 1; }

  IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    auto* p = new (std::nothrow) thumb_provider();
    if (!p) return E_OUTOFMEMORY;
    const HRESULT hr = p->QueryInterface(riid, out);
    p->Release();
    return hr;
  }
  IFACEMETHODIMP LockServer(BOOL lock) override {
    if (lock) ++g_locks; else --g_locks;
    return S_OK;
  }
};

class_factory g_factory;

}  // namespace

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (clsid != kClsid) return CLASS_E_CLASSNOTAVAILABLE;
  return g_factory.QueryInterface(riid, out);
}

STDAPI DllCanUnloadNow() {
  return g_objects.load() == 0 && g_locks.load() == 0 && mv::shellext::decodes_in_flight() == 0
             ? S_OK
             : S_FALSE;
}

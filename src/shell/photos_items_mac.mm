// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PhotoKit behind photos_items_mac.h. Read-only: nothing here changes the
// library. Local unless resolve() is asked for the original (the one network
// request, on the user's own viewing or copy). Identifiers never reach a log.
#include "shell/photos_items_mac.h"

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <Photos/Photos.h>
#include <os/log.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

#include "image/thumb.h"
#include "io/file_port.h"

namespace mv::shell::photos {
namespace {

NSString* ns(std::string_view s) {
  return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
}

std::string utf8(NSString* s) { return s.UTF8String ? std::string(s.UTF8String) : std::string(); }

double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The user's own library: iCloud Photos and local imports, not shared albums
// (someone else's photos) and not the Hidden album (the user hid them).
PHFetchOptions* library_options() {
  PHFetchOptions* o = [[PHFetchOptions alloc] init];
  o.includeHiddenAssets = NO;
  o.includeAllBurstAssets = NO;
  o.includeAssetSourceTypes = PHAssetSourceTypeUserLibrary;
  o.sortDescriptors = @[ [NSSortDescriptor sortDescriptorWithKey:@"creationDate" ascending:YES] ];
  return o;
}

PHAsset* asset_for(std::string_view key) {
  if (!is_key(key)) return nil;
  NSString* s = ns(key.substr(kKeyPrefix.size()));
  if (!s) return nil;
  return [PHAsset fetchAssetsWithLocalIdentifiers:@[ s ] options:nil].firstObject;
}

// The original's resource, in order of preference. A Live Photo's still, a
// RAW+JPEG pair's JPEG (its RAW is the alternate), an edited clip's original.
PHAssetResource* original_resource(PHAsset* a) {
  NSArray<PHAssetResource*>* rs = [PHAssetResource assetResourcesForAsset:a];
  NSArray<NSNumber*>* order = a.mediaType == PHAssetMediaTypeVideo
      ? @[ @(PHAssetResourceTypeFullSizeVideo), @(PHAssetResourceTypeVideo) ]
      : @[ @(PHAssetResourceTypeFullSizePhoto), @(PHAssetResourceTypePhoto) ];
  for (NSNumber* t in order) {
    for (PHAssetResource* r in rs) {
      if (r.type == static_cast<PHAssetResourceType>(t.integerValue)) return r;
    }
  }
  return rs.firstObject;
}

// The file name as shot (IMG_0001.HEIC), read from the fetched asset instead
// of its resources. +[PHAssetResource assetResourcesForAsset:] is one round
// trip to photolibraryd per asset: 15 minutes over a 24 k library (#420).
// `originalFilename` is PHAsset's private key-value path; fetched with
// with_names() it costs nothing more than the walk (23,277 assets: 439-504 ms
// against 7.4-9.3 s unfetched, 2026-10-15). On those assets it equalled the
// original resource's name for every one. nil when a system lacks the key:
// the caller falls back to the resources.
NSString* kvc_original_filename(PHAsset* a) {
  @try {
    id v = [a valueForKey:@"originalFilename"];
    return [v isKindOfClass:[NSString class]] && [v length] ? (NSString*)v : nil;
  } @catch (NSException*) {
    return nil;
  }
}

// Fetches the property set that holds originalFilename with the assets, in
// one query, rather than one per asset when the name is first read. Private
// (PHFetchOptions' fetchPropertySets); without it the names are still right,
// only slower.
PHFetchOptions* with_names(PHFetchOptions* o) {
  if ([o respondsToSelector:@selector(setFetchPropertySets:)]) {
    @try {
      [o setValue:@[ @"PHAssetPropertySetOriginalMetadata" ] forKey:@"fetchPropertySets"];
    } @catch (NSException*) {
    }
  }
  return o;
}

// The original's own resource (not an edit's FullSizeRender): the fallback
// name, the same one originalFilename gives.
PHAssetResource* shot_resource(PHAsset* a) {
  NSArray<PHAssetResource*>* rs = [PHAssetResource assetResourcesForAsset:a];
  const PHAssetResourceType want =
      a.mediaType == PHAssetMediaTypeVideo ? PHAssetResourceTypeVideo : PHAssetResourceTypePhoto;
  for (PHAssetResource* r in rs) {
    if (r.type == want) return r;
  }
  return rs.firstObject;
}

// Names already looked up, by asset and version (an edit in Photos changes
// the modification date), so a second listing or a search-result list never
// asks again. Process lifetime; a name is a few dozen bytes.
struct name_cache {
  std::mutex mutex;
  std::unordered_map<std::string, std::pair<std::int64_t, std::string>> by_id;
};

name_cache& names() {
  static name_cache c;
  return c;
}

std::string base_name(PHAsset* a) {
  NSDate* d = a.modificationDate ?: a.creationDate;
  const std::int64_t stamp = d ? static_cast<std::int64_t>(d.timeIntervalSince1970 * 1000.0) : 0;
  std::string id = utf8(a.localIdentifier);
  {
    std::lock_guard lock(names().mutex);
    auto hit = names().by_id.find(id);
    if (hit != names().by_id.end() && hit->second.first == stamp) return hit->second.second;
  }
  std::string name;
  if (NSString* fast = kvc_original_filename(a)) name = utf8(fast);
  if (name.empty()) {
    PHAssetResource* r = shot_resource(a);
    if (r) name = utf8(r.originalFilename);
  }
  if (name.empty()) return std::string("Photo");  // not cached: ask again next time
  std::lock_guard lock(names().mutex);
  names().by_id.insert_or_assign(std::move(id), std::make_pair(stamp, name));
  return name;
}

item item_of(PHAsset* a) {
  item it;
  it.key = std::string(kKeyPrefix) + utf8(a.localIdentifier);
  it.name = base_name(a);
  NSDate* m = a.modificationDate ?: a.creationDate;
  it.mtime = m ? static_cast<std::int64_t>(m.timeIntervalSince1970) : 0;
  it.created = a.creationDate ? static_cast<std::int64_t>(a.creationDate.timeIntervalSince1970) : it.mtime;
  it.size = static_cast<std::uint64_t>(a.pixelWidth) * static_cast<std::uint64_t>(a.pixelHeight);
  it.video = a.mediaType == PHAssetMediaTypeVideo;
  if (CLLocation* loc = a.location) {
    const double lat = loc.coordinate.latitude, lon = loc.coordinate.longitude;
    if (lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0) {
      it.has_location = true;
      it.lat = lat;
      it.lon = lon;
    }
  }
  return it;
}

// The largest picture of `a` this Mac has, without the network. A synchronous
// request is answered in full quality or not at all, so the sizes are asked
// in turn, largest first; Optimize Mac Storage keeps a screen-sized one.
// `first_edge` 0 starts at the full size and still tries the smaller ones
// (it skipped them all, so an iCloud-only photo had no preview, 2026-10-05).
NSImage* best_local_image(PHAsset* a, CGFloat first_edge) {
  PHImageRequestOptions* o = [[PHImageRequestOptions alloc] init];
  o.synchronous = YES;
  o.networkAccessAllowed = NO;
  o.deliveryMode = PHImageRequestOptionsDeliveryModeHighQualityFormat;
  o.resizeMode = PHImageRequestOptionsResizeModeFast;
  o.version = PHImageRequestOptionsVersionCurrent;
  CGFloat edges[] = {first_edge, 2048, 1024, 512, 256, 128};
  for (CGFloat edge : edges) {
    if (first_edge > 0 && edge > first_edge) continue;
    __block NSImage* got = nil;
    const CGSize size = edge > 0 ? CGSizeMake(edge, edge) : PHImageManagerMaximumSize;
    [[PHImageManager defaultManager] requestImageForAsset:a
                                               targetSize:size
                                              contentMode:PHImageContentModeAspectFit
                                                  options:o
                                            resultHandler:^(NSImage* image, NSDictionary*) {
                                              got = image;
                                            }];
    if (got) return got;
  }
  return nil;
}

// Packed RGBA, <= max_edge on the long side, colour-matched to sRGB by
// CoreGraphics (D6: a tagged picture is never read as sRGB).
bool to_rgba(CGImageRef image, std::uint32_t max_edge, std::vector<std::uint8_t>& rgba,
             std::uint32_t& w, std::uint32_t& h) {
  const std::size_t w0 = CGImageGetWidth(image), h0 = CGImageGetHeight(image);
  if (w0 == 0 || h0 == 0) return false;
  const double scale = std::min(1.0, static_cast<double>(max_edge) / static_cast<double>(std::max(w0, h0)));
  w = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(w0 * scale + 0.5));
  h = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(h0 * scale + 0.5));
  rgba.assign(static_cast<std::size_t>(w) * h * 4, 0);
  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(rgba.data(), w, h, 8, static_cast<std::size_t>(w) * 4, srgb,
                                           static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big);
  CGColorSpaceRelease(srgb);
  if (!ctx) return false;
  CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
  CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), image);
  CGContextRelease(ctx);
  for (std::size_t i = 3, n = rgba.size(); i < n; i += 4) rgba[i] = 255;
  return true;
}

NSURL* cache_url() { return [NSURL fileURLWithPath:ns(cache_dir()) isDirectory:YES]; }

resolved stamped(std::string path, bool preview, bool downloaded) {
  resolved r;
  r.path = std::move(path);
  r.preview = preview;
  r.downloaded = downloaded;
  if (auto st = io::stat_path(r.path)) {
    r.mtime_unix = st->mtime_unix;
    r.size = st->size;
  }
  return r;
}

// One folder per asset version (an edit in Photos makes a new one).
NSURL* folder_for(PHAsset* a, std::string_view key, NSString* kind) {
  NSDate* d = a.modificationDate ?: a.creationDate;
  const long long stamp = d ? static_cast<long long>(d.timeIntervalSince1970) : 0;
  NSString* id = [ns(key.substr(kKeyPrefix.size())) stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
  NSString* name = [NSString stringWithFormat:@"%@-%lld", id, stamp];
  return [[cache_url() URLByAppendingPathComponent:kind isDirectory:YES] URLByAppendingPathComponent:name
                                                                                       isDirectory:YES];
}

// The current rendition's file when it is on this Mac (never the network).
NSURL* local_image_url(PHAsset* a) {
  PHContentEditingInputRequestOptions* o = [[PHContentEditingInputRequestOptions alloc] init];
  o.networkAccessAllowed = NO;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  __block NSURL* url = nil;
  [a requestContentEditingInputWithOptions:o
                         completionHandler:^(PHContentEditingInput* input, NSDictionary*) {
                           url = input.fullSizeImageURL;
                           dispatch_semaphore_signal(done);
                         }];
  if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) != 0) return nil;
  return url.isFileURL ? url : nil;
}

// Current first (a trimmed or filtered clip as Photos plays it); an edited
// clip's Current can be a composition with no file, so then the original.
NSURL* local_video_url(PHAsset* a) {
  for (PHVideoRequestOptionsVersion v : {PHVideoRequestOptionsVersionCurrent, PHVideoRequestOptionsVersionOriginal}) {
    PHVideoRequestOptions* o = [[PHVideoRequestOptions alloc] init];
    o.networkAccessAllowed = NO;
    o.version = v;
    o.deliveryMode = PHVideoRequestOptionsDeliveryModeHighQualityFormat;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSURL* url = nil;
    [[PHImageManager defaultManager] requestAVAssetForVideo:a
                                                    options:o
                                              resultHandler:^(AVAsset* av, AVAudioMix*, NSDictionary*) {
                                                if ([av isKindOfClass:[AVURLAsset class]]) url = ((AVURLAsset*)av).URL;
                                                dispatch_semaphore_signal(done);
                                              }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) != 0) return nil;
    if (url.isFileURL) return url;
  }
  return nil;
}

// One resource's bytes to `dst`, from this Mac or from iCloud (the network
// request), through a part file beside it: a cancel or a failure leaves
// nothing in place. The chunked request rather than writeData...: it hands
// back a request id the cancel can stop.
expected stream_resource(PHAssetResource* res, NSURL* dst, const std::atomic<bool>* cancel,
                         const fetch_progress* progress = nullptr) {
  if (!res || !dst) return err(status::invalid_arg);
  NSFileManager* fm = [NSFileManager defaultManager];
  NSURL* dir = dst.URLByDeletingLastPathComponent;
  [fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
  NSURL* part = [dir URLByAppendingPathComponent:[dst.lastPathComponent stringByAppendingString:@".part"]];
  [fm removeItemAtURL:part error:nil];
  NSFileHandle* sink = ({
    [fm createFileAtPath:part.path contents:nil attributes:nil];
    [NSFileHandle fileHandleForWritingToURL:part error:nil];
  });
  if (!sink) return err(status::io);
  PHAssetResourceRequestOptions* o = [[PHAssetResourceRequestOptions alloc] init];
  o.networkAccessAllowed = YES;
  PHAssetResourceManager* mgr = [PHAssetResourceManager defaultManager];
  __block PHAssetResourceDataRequestID request = PHInvalidAssetResourceDataRequestID;
  __block bool stopped = false;
  __block bool write_failed = false;
  // S0: a progress listener that says stop is a cancel too.
  auto halt = std::make_shared<std::atomic<bool>>(false);
  auto halted = [cancel, halt] {
    return halt->load(std::memory_order_acquire) || (cancel && cancel->load(std::memory_order_acquire));
  };
  if (cancel || (progress && *progress)) {
    const fetch_progress report = progress ? *progress : fetch_progress{};
    o.progressHandler = ^(double fraction) {
      if (report && !report(fraction)) halt->store(true, std::memory_order_release);
      if (halted() && !stopped) {
        stopped = true;
        [mgr cancelDataRequest:request];
      }
    };
  }
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  __block bool ok = false;
  request = [mgr requestDataForAssetResource:res
                                     options:o
                         dataReceivedHandler:^(NSData* data) {
                           if (write_failed) return;
                           NSError* werr = nil;
                           if (![sink writeData:data error:&werr]) write_failed = true;
                           if (halted() && !stopped) {
                             stopped = true;
                             [mgr cancelDataRequest:request];
                           }
                         }
                           completionHandler:^(NSError* error) {
                             ok = error == nil;
                             dispatch_semaphore_signal(done);
                           }];
  // No deadline: a 4K clip over a slow link takes what it takes; cancel stops it. Waited in
  // slices, so a cancel lands even while iCloud sends nothing (no handler runs then to see it);
  // PhotoKit then calls the completion, which ends the wait.
  while (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)) != 0) {
    if (halted() && !stopped) {
      stopped = true;
      [mgr cancelDataRequest:request];
    }
  }
  [sink closeFile];
  if (!ok || write_failed || halted()) {
    [fm removeItemAtURL:part error:nil];
    return err(halted() ? status::cancelled : status::io);
  }
  [fm removeItemAtURL:dst error:nil];
  if (![fm moveItemAtURL:part toURL:dst error:nil]) {
    [fm removeItemAtURL:part error:nil];
    return err(status::io);
  }
  return {};
}

// S0: the originals being fetched now, by destination. The viewer's own fetch
// (the item on screen) and a writer's (Enhance, faces, Save copy reading the
// same item) would otherwise stream into the same part file at once.
struct fetches {
  std::mutex m;
  std::condition_variable cv;
  std::set<std::string> busy;
};
fetches& in_flight() {
  static fetches f;
  return f;
}

// The original from iCloud, into `dir`, for viewing or copying out.
result<std::string> download_original(PHAsset* a, NSURL* dir, const std::atomic<bool>* cancel,
                                      const fetch_progress& progress) {
  PHAssetResource* res = original_resource(a);
  if (!res) return err(status::unsupported_format);
  NSString* file = res.originalFilename.length ? res.originalFilename : @"Original";
  NSURL* dst = [dir URLByAppendingPathComponent:file];
  const std::string where = utf8(dst.path);
  fetches& f = in_flight();
  {
    std::unique_lock lock(f.m);
    // Another fetch of it: wait for its file (polling the cancel meanwhile).
    while (f.busy.count(where) != 0) {
      if (cancel && cancel->load(std::memory_order_acquire)) return err(status::cancelled);
      f.cv.wait_for(lock, std::chrono::milliseconds(100));
    }
    if ([[NSFileManager defaultManager] fileExistsAtPath:dst.path]) return where;
    f.busy.insert(where);
  }
  const expected streamed = stream_resource(res, dst, cancel, &progress);
  {
    const std::lock_guard lock(f.m);
    f.busy.erase(where);
  }
  f.cv.notify_all();
  if (!streamed) return err(streamed.error());
  return where;
}

// The backup's view of an asset: its ORIGINAL files, by backup kind (0 the
// photo or video as shot, 1 a Live Photo's paired video, 2 a RAW+JPEG pair's
// RAW). Not the edited renditions.
PHAssetResource* backup_resource(PHAsset* a, int kind) {
  NSArray<PHAssetResource*>* rs = [PHAssetResource assetResourcesForAsset:a];
  PHAssetResourceType want;
  switch (kind) {
    case 1: want = PHAssetResourceTypePairedVideo; break;
    case 2: want = PHAssetResourceTypeAlternatePhoto; break;
    default: want = a.mediaType == PHAssetMediaTypeVideo ? PHAssetResourceTypeVideo : PHAssetResourceTypePhoto; break;
  }
  for (PHAssetResource* r in rs) {
    if (r.type == want) return r;
  }
  return nil;
}

}  // namespace

bool added() noexcept { return [[NSUserDefaults standardUserDefaults] boolForKey:@(kAddedDefault)]; }
void set_added(bool on) noexcept { [[NSUserDefaults standardUserDefaults] setBool:on forKey:@(kAddedDefault)]; }

bool readable() noexcept {
  const PHAuthorizationStatus s = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite];
  return s == PHAuthorizationStatusAuthorized || s == PHAuthorizationStatusLimited;
}

bool available() noexcept { return added() && readable(); }

result<std::vector<item>> enumerate() {
  if (!readable()) return err(status::permission_denied);
  std::vector<item> out;
  @autoreleasepool {
    const double t0 = now_s();
    PHFetchResult<PHAsset*>* all = [PHAsset fetchAssetsWithOptions:with_names(library_options())];
    out.reserve(static_cast<std::size_t>(all.count));
    std::vector<item>* sink = &out;  // a block captures C++ objects by const copy
    [all enumerateObjectsUsingBlock:^(PHAsset* a, NSUInteger, BOOL*) {
      @autoreleasepool {
        const PHAssetMediaType t = a.mediaType;
        if (t != PHAssetMediaTypeImage && t != PHAssetMediaTypeVideo) return;
        if (!a.localIdentifier.UTF8String) return;
        sink->push_back(item_of(a));
      }
    }];
    // Count and time only, never an identifier (rule 6). MV_LOG_INFO reaches
    // nothing on the Mac; this shows in Console and `log stream --predicate
    // 'subsystem == "org.mediaviewer"'`.
    static os_log_t photos_log = os_log_create("org.mediaviewer", "photos");
    os_log(photos_log, "photos: listed %{public}zu assets in %{public}.0f ms", out.size(),
           (now_s() - t0) * 1000.0);
  }
  return out;
}

result<std::vector<std::optional<item>>> describe(std::span<const std::string> keys) {
  if (!readable()) return err(status::permission_denied);
  std::vector<std::optional<item>> out(keys.size());
  @autoreleasepool {
    NSMutableArray<NSString*>* ids = [NSMutableArray arrayWithCapacity:keys.size()];
    for (const std::string& k : keys) {
      if (!is_key(k)) continue;
      if (NSString* s = ns(std::string_view(k).substr(kKeyPrefix.size()))) [ids addObject:s];
    }
    if (ids.count == 0) return out;
    std::unordered_map<std::string, item> by_key;
    std::unordered_map<std::string, item>* sink = &by_key;
    PHFetchResult<PHAsset*>* found = [PHAsset fetchAssetsWithLocalIdentifiers:ids
                                                                     options:with_names([[PHFetchOptions alloc] init])];
    [found enumerateObjectsUsingBlock:^(PHAsset* a, NSUInteger, BOOL*) {
      @autoreleasepool {
        if (a.mediaType != PHAssetMediaTypeImage && a.mediaType != PHAssetMediaTypeVideo) return;
        item it = item_of(a);
        std::string key = it.key;
        sink->emplace(std::move(key), std::move(it));
      }
    }];
    for (std::size_t i = 0; i < keys.size(); ++i) {
      auto hit = by_key.find(keys[i]);
      if (hit != by_key.end()) out[i] = hit->second;
    }
  }
  return out;
}

result<std::vector<std::uint8_t>> thumb_jpeg(std::string_view key, std::uint32_t max_edge) {
  if (!readable()) return err(status::permission_denied);
  @autoreleasepool {
    PHAsset* a = asset_for(key);
    if (!a) return err(status::not_found);
    NSImage* got = best_local_image(a, static_cast<CGFloat>(max_edge));
    if (!got) return err(status::io);
    CGImageRef cg = [got CGImageForProposedRect:nullptr context:nil hints:nil];
    if (!cg) return err(status::corrupt);
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!to_rgba(cg, max_edge, rgba, w, h)) return err(status::corrupt);
    return image::encode_thumb_rgba(rgba, w, h);
  }
}

result<resolved> resolve(std::string_view key, bool want_original, const std::atomic<bool>* cancel,
                         const fetch_progress& progress) {
  if (!readable()) return err(status::permission_denied);
  @autoreleasepool {
    PHAsset* a = asset_for(key);
    if (!a) return err(status::not_found);
    // In place, read-only, when this Mac has the current rendition.
    NSURL* local = a.mediaType == PHAssetMediaTypeVideo ? local_video_url(a) : local_image_url(a);
    if (local) return stamped(utf8(local.path), false, false);
    if (cancel && cancel->load(std::memory_order_acquire)) return err(status::cancelled);
    if (want_original) {
      auto got = download_original(a, folder_for(a, key, @"icloud"), cancel, progress);
      if (!got) return err(got.error());
      return stamped(std::move(got).value(), false, true);
    }
    // Only iCloud has it: the best picture this Mac holds, said to be a preview.
    NSURL* dir = folder_for(a, key, @"preview");
    NSFileManager* fm = [NSFileManager defaultManager];
    NSString* base = [ns(base_name(a)) stringByDeletingPathExtension];
    NSURL* dst = [[dir URLByAppendingPathComponent:[base stringByAppendingString:@" (preview)"]]
        URLByAppendingPathExtension:@"jpg"];
    if ([fm fileExistsAtPath:dst.path]) return stamped(utf8(dst.path), true, false);
    [fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSImage* got = best_local_image(a, 0);
    if (!got) return err(status::io);
    CGImageRef cg = [got CGImageForProposedRect:nullptr context:nil hints:nil];
    if (!cg) return err(status::corrupt);
    CGImageDestinationRef out = CGImageDestinationCreateWithURL((__bridge CFURLRef)dst, CFSTR("public.jpeg"), 1, nullptr);
    if (!out) return err(status::io);
    NSDictionary* props = @{(__bridge NSString*)kCGImageDestinationLossyCompressionQuality : @0.92};
    CGImageDestinationAddImage(out, cg, (__bridge CFDictionaryRef)props);
    const bool ok = CGImageDestinationFinalize(out);
    CFRelease(out);
    if (!ok) return err(status::io);
    return stamped(utf8(dst.path), true, false);
  }
}

result<std::vector<library_file>> enumerate_files(const std::atomic<bool>* cancel) {
  if (!readable()) return err(status::permission_denied);
  std::vector<library_file> out;
  @autoreleasepool {
    PHFetchOptions* o = library_options();
    // The Hidden album stays out, as on the phone (owner, 2026-12-01: both backups the same;
    // the phone's call B8). library_options() leaves it out already: said here so it stays out.
    o.includeHiddenAssets = NO;
    // Newest first, as the phone's backup (src/mobile/backup.h): recent photos are safe soonest,
    // and a run stopped part-way has covered the same end of the library on both.
    o.sortDescriptors = @[ [NSSortDescriptor sortDescriptorWithKey:@"creationDate" ascending:NO] ];
    PHFetchResult<PHAsset*>* all = [PHAsset fetchAssetsWithOptions:o];
    out.reserve(static_cast<std::size_t>(all.count));
    std::vector<library_file>* sink = &out;
    __block bool stopped = false;
    [all enumerateObjectsUsingBlock:^(PHAsset* a, NSUInteger, BOOL* stop) {
      @autoreleasepool {
        if (cancel && cancel->load(std::memory_order_acquire)) {
          stopped = true;
          *stop = YES;
          return;
        }
        const PHAssetMediaType t = a.mediaType;
        if (t != PHAssetMediaTypeImage && t != PHAssetMediaTypeVideo) return;
        if (!a.localIdentifier.UTF8String) return;
        const std::string key = std::string(kKeyPrefix) + utf8(a.localIdentifier);
        const std::int64_t created =
            a.creationDate ? static_cast<std::int64_t>(a.creationDate.timeIntervalSince1970) : 0;
        // Checked by hand, as items() does: CLLocationCoordinate2DIsValid is CoreLocation's, which
        // the app does not link (it failed the 0.1.51 release's link).
        CLLocation* loc = a.location;
        const double lat = loc ? loc.coordinate.latitude : 0, lon = loc ? loc.coordinate.longitude : 0;
        const bool located = loc && lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0 && !(lat == 0 && lon == 0);
        for (PHAssetResource* r in [PHAssetResource assetResourcesForAsset:a]) {
          int kind = -1;
          switch (r.type) {
            case PHAssetResourceTypePhoto:
            case PHAssetResourceTypeVideo: kind = 0; break;
            case PHAssetResourceTypePairedVideo: kind = 1; break;
            case PHAssetResourceTypeAlternatePhoto: kind = 2; break;
            default: break;
          }
          if (kind < 0) continue;
          library_file f;
          f.key = key;
          f.kind = kind;
          f.name = utf8(r.originalFilename);
          if (f.name.empty()) f.name = kind == 1 ? "Live Photo.MOV" : "Photo";
          f.created = created;
          if (located) {
            f.has_location = true;
            f.lat = loc.coordinate.latitude;
            f.lon = loc.coordinate.longitude;
            if (loc.verticalAccuracy >= 0) {  // negative: no altitude known
              f.has_altitude = true;
              f.altitude = loc.altitude;
            }
          }
          // PHAssetResource has no public size property; `fileSize` is the
          // key Photos itself fills (KVC, read-only). Absent or not a number:
          // 0, unknown, and Check library treats the file as not matched.
          @try {
            id size = [r valueForKey:@"fileSize"];
            if ([size isKindOfClass:[NSNumber class]]) {
              const long long n = [(NSNumber*)size longLongValue];
              if (n > 0) f.size = static_cast<std::uint64_t>(n);
            }
          } @catch (NSException*) {
          }
          sink->push_back(std::move(f));
        }
      }
    }];
    if (stopped) return err(status::cancelled);
  }
  return out;
}

namespace {

NSURL* deletions_file() {
  NSURL* base = [[NSFileManager defaultManager] URLsForDirectory:NSApplicationSupportDirectory
                                                       inDomains:NSUserDomainMask].firstObject;
  NSURL* dir = [[base URLByAppendingPathComponent:@"MediaViewer" isDirectory:YES]
      URLByAppendingPathComponent:@"Photos Backup" isDirectory:YES];
  [[NSFileManager defaultManager] createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
  return [dir URLByAppendingPathComponent:@"deletions.plist"];
}

struct deletions {
  NSData* token = nil;  // a PHPersistentChangeToken, archived
  std::vector<std::string> pending;
  std::map<std::string, std::int64_t> deliberate;  // #832 S4: key -> when it was noted (unix s)
};

// A journal entry lives this long: Clear out's deletions reach the history within it.
constexpr std::int64_t kDeliberateKeepSeconds = 60LL * 86400;

deletions load_deletions() {
  deletions d;
  NSDictionary* dict = [NSDictionary dictionaryWithContentsOfURL:deletions_file()];
  if (![dict isKindOfClass:[NSDictionary class]]) return d;
  if ([dict[@"token"] isKindOfClass:[NSData class]]) d.token = dict[@"token"];
  if ([dict[@"clearout"] isKindOfClass:[NSDictionary class]]) {
    for (id k in (NSDictionary*)dict[@"clearout"]) {
      id when = ((NSDictionary*)dict[@"clearout"])[k];
      if ([k isKindOfClass:[NSString class]] && [(NSString*)k UTF8String] && [when isKindOfClass:[NSNumber class]]) {
        d.deliberate[utf8(k)] = [(NSNumber*)when longLongValue];
      }
    }
  }
  if ([dict[@"pending"] isKindOfClass:[NSArray class]]) {
    for (id k in (NSArray*)dict[@"pending"]) {
      if ([k isKindOfClass:[NSString class]] && [(NSString*)k UTF8String]) d.pending.push_back(utf8(k));
    }
  }
  return d;
}

bool save_deletions(const deletions& d) {
  NSMutableArray* pending = [NSMutableArray array];
  for (const auto& k : d.pending) [pending addObject:ns(k)];
  NSMutableDictionary* dict = [NSMutableDictionary dictionaryWithObject:pending forKey:@"pending"];
  if (d.token) dict[@"token"] = d.token;
  if (!d.deliberate.empty()) {
    NSMutableDictionary* journal = [NSMutableDictionary dictionary];
    for (const auto& [k, when] : d.deliberate) journal[ns(k)] = @(when);
    dict[@"clearout"] = journal;
  }
  return [dict writeToURL:deletions_file() atomically:YES];
}

std::mutex g_deletions_m;

}  // namespace

std::vector<std::string> pending_deletions() {
  std::lock_guard lock(g_deletions_m);
  deletions d = load_deletions();
  @autoreleasepool {
    PHPhotoLibrary* library = [PHPhotoLibrary sharedPhotoLibrary];
    if ([PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite] == PHAuthorizationStatusAuthorized) {
      PHPersistentChangeToken* token = nil;
      if (d.token) {
        token = [NSKeyedUnarchiver unarchivedObjectOfClass:[PHPersistentChangeToken class] fromData:d.token error:nil];
      }
      NSError* error = nil;
      PHPersistentChangeFetchResult* changes = token ? [library fetchPersistentChangesSinceToken:token error:&error] : nil;
      if (changes) {
        std::set<std::string> gone(d.pending.begin(), d.pending.end());
        // The token of the last change read, not the library's current one: a deletion made
        // while these were read is in the next run's history, never skipped.
        __block PHPersistentChangeToken* read = token;
        std::set<std::string>* sink = &gone;
        [changes enumerateChangesWithBlock:^(PHPersistentChange* change, BOOL*) {
          read = change.changeToken;
          PHPersistentObjectChangeDetails* details = [change changeDetailsForObjectType:PHObjectTypeAsset error:nil];
          for (NSString* local in details.deletedLocalIdentifiers) {
            if (local.UTF8String) sink->insert(std::string(kKeyPrefix) + utf8(local));
          }
        }];
        d.pending.assign(gone.begin(), gone.end());
        d.token = [NSKeyedArchiver archivedDataWithRootObject:read requiringSecureCoding:YES error:nil];
      } else {
        // No history yet, or too old to read: from now on (nothing is taken for deleted).
        d.token = [NSKeyedArchiver archivedDataWithRootObject:library.currentChangeToken requiringSecureCoding:YES error:nil];
      }
    } else {
      // Limited access: a photo taken out of the selection would read as deleted. Start again
      // from full access, if it is given.
      d.token = nil;
    }
    save_deletions(d);
  }
  return d.pending;
}

void deletions_handled(const std::vector<std::string>& keys) {
  if (keys.empty()) return;
  std::lock_guard lock(g_deletions_m);
  deletions d = load_deletions();
  const std::set<std::string> done(keys.begin(), keys.end());
  d.pending.erase(std::remove_if(d.pending.begin(), d.pending.end(), [&](const std::string& k) { return done.count(k) > 0; }),
                  d.pending.end());
  for (const std::string& k : keys) d.deliberate.erase(k);  // the journal's entry is done with too
  @autoreleasepool {
    save_deletions(d);
  }
}

bool note_deliberate(const std::vector<std::string>& keys, bool withdraw) {
  if (keys.empty()) return true;
  std::lock_guard lock(g_deletions_m);
  deletions d = load_deletions();
  const auto now = static_cast<std::int64_t>(std::time(nullptr));
  // Expired entries go here too: a Mac with no backup never reads the journal.
  std::erase_if(d.deliberate, [&](const auto& e) { return now - e.second > kDeliberateKeepSeconds; });
  for (const std::string& k : keys) {
    if (!is_key(k)) continue;
    if (withdraw) {
      d.deliberate.erase(k);
    } else {
      d.deliberate[k] = now;
    }
  }
  @autoreleasepool {
    return save_deletions(d);
  }
}

std::vector<std::string> deliberate_deletions() {
  std::lock_guard lock(g_deletions_m);
  deletions d = load_deletions();
  const auto now = static_cast<std::int64_t>(std::time(nullptr));
  std::vector<std::string> out;
  bool pruned = false;
  for (auto it = d.deliberate.begin(); it != d.deliberate.end();) {
    if (now - it->second > kDeliberateKeepSeconds) {
      it = d.deliberate.erase(it);
      pruned = true;
    } else {
      out.push_back(it->first);
      ++it;
    }
  }
  if (pruned) {
    @autoreleasepool {
      save_deletions(d);
    }
  }
  return out;
}

result<std::string> local_original(std::string_view key, int kind) {
  if (!readable()) return err(status::permission_denied);
  if (kind != 0) return std::string();  // paired and alternate files have no path API: fetched
  @autoreleasepool {
    PHAsset* a = asset_for(key);
    if (!a) return err(status::not_found);
    if (a.mediaType == PHAssetMediaTypeVideo) {
      PHVideoRequestOptions* o = [[PHVideoRequestOptions alloc] init];
      o.networkAccessAllowed = NO;
      o.version = PHVideoRequestOptionsVersionOriginal;
      o.deliveryMode = PHVideoRequestOptionsDeliveryModeHighQualityFormat;
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      __block NSURL* url = nil;
      [[PHImageManager defaultManager] requestAVAssetForVideo:a
                                                      options:o
                                                resultHandler:^(AVAsset* av, AVAudioMix*, NSDictionary*) {
                                                  if ([av isKindOfClass:[AVURLAsset class]]) url = ((AVURLAsset*)av).URL;
                                                  dispatch_semaphore_signal(done);
                                                }];
      if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) != 0) return std::string();
      return url.isFileURL ? utf8(url.path) : std::string();
    }
    // The editing input's full-size image is the original only while the photo
    // has no edits: for an edited one Photos hands back its render (a JPEG of
    // the edit, FullSizeRender), which the backup would file under the
    // original's name. An edited photo has a full-size render (or adjustment
    // data) among its resources; then the original is streamed from its own
    // resource instead (fetch_file: a local read when this Mac has it).
    for (PHAssetResource* r in [PHAssetResource assetResourcesForAsset:a]) {
      if (r.type == PHAssetResourceTypeFullSizePhoto || r.type == PHAssetResourceTypeAdjustmentData) {
        return std::string();
      }
    }
    NSURL* url = local_image_url(a);
    return url ? utf8(url.path) : std::string();
  }
}

expected fetch_file(std::string_view key, int kind, std::string_view dest_utf8, const std::atomic<bool>* cancel) {
  if (!readable()) return err(status::permission_denied);
  @autoreleasepool {
    PHAsset* a = asset_for(key);
    if (!a) return err(status::not_found);
    PHAssetResource* res = backup_resource(a, kind);
    if (!res) return err(status::not_found);
    return stream_resource(res, [NSURL fileURLWithPath:ns(dest_utf8)], cancel);
  }
}

namespace {

// Photos.sdef: `spotlight` is event IPXS/spot; a media item is class IPmi and
// its scripting id is PHAsset.localIdentifier. Built as a descriptor, not as
// script source, so the identifier is data and nothing is compiled.
NSAppleEventDescriptor* spotlight_event(NSString* local_id) {
  NSAppleEventDescriptor* spec = [NSAppleEventDescriptor recordDescriptor];
  [spec setDescriptor:[NSAppleEventDescriptor descriptorWithTypeCode:'IPmi'] forKeyword:keyAEDesiredClass];
  [spec setDescriptor:[NSAppleEventDescriptor nullDescriptor] forKeyword:keyAEContainer];
  [spec setDescriptor:[NSAppleEventDescriptor descriptorWithEnumCode:formUniqueID] forKeyword:keyAEKeyForm];
  [spec setDescriptor:[NSAppleEventDescriptor descriptorWithString:local_id] forKeyword:keyAEKeyData];
  spec = [spec coerceToDescriptorType:typeObjectSpecifier];
  if (!spec) return nil;
  NSAppleEventDescriptor* ev = [NSAppleEventDescriptor
      appleEventWithEventClass:'IPXS'
                       eventID:'spot'
              targetDescriptor:[NSAppleEventDescriptor descriptorWithBundleIdentifier:@"com.apple.Photos"]
                      returnID:kAutoGenerateReturnID
                 transactionID:kAnyTransactionID];
  [ev setParamDescriptor:spec forKeyword:keyDirectObject];
  return ev;
}

}  // namespace

bool show_in_photos(std::string_view key) noexcept {
  if (!is_key(key)) return false;
  @autoreleasepool {
    NSString* local_id = ns(key.substr(kKeyPrefix.size()));
    NSURL* app = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@"com.apple.Photos"];
    if (!local_id || !app) return false;
    NSWorkspaceOpenConfiguration* config = [NSWorkspaceOpenConfiguration configuration];
    config.activates = YES;
    // Launch (or bring forward) first: an Apple Event to an app that is not
    // running fails. The completion runs on a private queue, never main;
    // the send waits for Photos' reply there, and the first one also waits
    // on the user's answer to the Automation prompt.
    [[NSWorkspace sharedWorkspace]
        openApplicationAtURL:app
               configuration:config
           completionHandler:^(NSRunningApplication* running, NSError* error) {
             if (!running || error) return;
             NSAppleEventDescriptor* ev = spotlight_event(local_id);
             if (!ev) return;
             // A Photos that is still launching cannot take the event yet;
             // try again for a few seconds. Any other answer is final:
             // consent refused (errAEEventNotPermitted) or an asset Photos
             // does not show leaves Photos open, unselected.
             for (int attempt = 0; attempt < 10; ++attempt) {
               NSError* send_error = nil;
               [ev sendEventWithOptions:NSAppleEventSendWaitForReply timeout:30 error:&send_error];
               if (!send_error || (send_error.code != procNotFound && send_error.code != connectionInvalid)) return;
               [NSThread sleepForTimeInterval:0.5];
             }
           }];
  }
  return true;
}

std::string cache_dir() {
  NSArray<NSString*>* caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
  NSString* base = caches.firstObject ?: [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches"];
  return utf8([[base stringByAppendingPathComponent:@"MediaViewer"] stringByAppendingPathComponent:@"Photos Library"]);
}

void clear_downloads() noexcept {
  @autoreleasepool {
    [[NSFileManager defaultManager] removeItemAtURL:[cache_url() URLByAppendingPathComponent:@"icloud" isDirectory:YES]
                                              error:nil];
  }
}

void clear_cache() noexcept {
  @autoreleasepool {
    [[NSFileManager defaultManager] removeItemAtURL:cache_url() error:nil];
  }
}

std::string fetch_notice(double fraction) {
  std::string text = std::string(kFetchNoticePrefix) + "\u2026";
  if (fraction > 0.0) {
    const int pct = static_cast<int>(std::clamp(fraction, 0.0, 1.0) * 100.0);
    text += " " + std::to_string(pct) + " %";
  }
  return text;
}

bool can_add() noexcept {
  if (readable()) return true;
  const PHAuthorizationStatus s = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelAddOnly];
  return s == PHAuthorizationStatusAuthorized || s == PHAuthorizationStatusLimited;
}

void request_add_access(std::function<void(bool granted)> done) {
  if (can_add() ||
      [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelAddOnly] != PHAuthorizationStatusNotDetermined) {
    const bool granted = can_add();
    if (done) done(granted);
    return;
  }
  auto cb = std::make_shared<std::function<void(bool)>>(std::move(done));
  [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelAddOnly
                                             handler:^(PHAuthorizationStatus) {
                                               dispatch_async(dispatch_get_main_queue(), ^{
                                                 if (*cb) (*cb)(can_add());
                                               });
                                             }];
}

result<std::string> add_photo(std::string_view file) {
  @autoreleasepool {
    NSString* path = [[NSString alloc] initWithBytes:file.data() length:file.size() encoding:NSUTF8StringEncoding];
    if (!path) return err(status::invalid_arg);
    NSURL* url = [NSURL fileURLWithPath:path];
    if (!can_add()) {
      [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
      return err(status::permission_denied);
    }
    NSError* error = nil;
    __block NSString* created = nil;
    const BOOL ok = [[PHPhotoLibrary sharedPhotoLibrary] performChangesAndWait:^{
      PHAssetChangeRequest* req = [PHAssetChangeRequest creationRequestForAssetFromImageAtFileURL:url];
      created = req.placeholderForCreatedAsset.localIdentifier;
    } error:&error];
    [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
    if (!ok || created.length == 0) return err(status::io);
    return std::string(kKeyPrefix) + utf8(created);
  }
}

}  // namespace mv::shell::photos

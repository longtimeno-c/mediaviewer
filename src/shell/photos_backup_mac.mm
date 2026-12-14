// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/photos_backup_mac.h"

#include "shell/photos_items_mac.h"

#import <Foundation/Foundation.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <Photos/Photos.h>

#include <utility>

// Photos' changes, coalesced: each one restarts a quiet timer, and the callback runs when it ends.
@interface MvPhotosBackupWatch : NSObject <PHPhotoLibraryChangeObserver>
@property(nonatomic) double quiet;
@property(nonatomic, copy) void (^changed)(void);
@property(nonatomic) NSUInteger generation;
@end

@implementation MvPhotosBackupWatch
- (void)photoLibraryDidChange:(PHChange*)change {
  (void)change;
  dispatch_async(dispatch_get_main_queue(), ^{
    const NSUInteger mine = ++self.generation;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(self.quiet * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
                     if (mine == self.generation && self.changed) self.changed();
                   });
  });
}
@end

namespace mv::shell::backup {
namespace {

class photokit_source final : public source {
 public:
  result<std::vector<asset_file>> enumerate(const std::atomic<bool>* cancel) override {
    auto files = photos::enumerate_files(cancel);
    if (!files) return err(files.error());
    std::vector<asset_file> out;
    out.reserve(files->size());
    for (auto& f : files.value()) {
      asset_file a;
      a.id = std::move(f.key);
      a.kind = static_cast<file_kind>(f.kind);
      a.filename = std::move(f.name);
      a.created_unix = f.created;
      a.size = f.size;
      a.has_location = f.has_location;
      a.lat = f.lat;
      a.lon = f.lon;
      a.has_altitude = f.has_altitude;
      a.altitude = f.altitude;
      out.push_back(std::move(a));
    }
    return out;
  }

  std::vector<std::string> deleted() override { return photos::pending_deletions(); }
  std::vector<std::string> deliberate() override { return photos::deliberate_deletions(); }
  void deleted_handled(const std::vector<std::string>& ids) override { photos::deletions_handled(ids); }

  result<std::string> local_file(const asset_file& file) override {
    return photos::local_original(file.id, static_cast<int>(file.kind));
  }

  expected fetch(const asset_file& file, const std::string& tmp_utf8, const std::atomic<bool>* cancel) override {
    return photos::fetch_file(file.id, static_cast<int>(file.kind), tmp_utf8, cancel);
  }
};

}  // namespace

std::unique_ptr<source> make_photos_source() { return std::make_unique<photokit_source>(); }

void watch_photos(double quiet_seconds, std::function<void()> changed) {
  static MvPhotosBackupWatch* watch = nil;
  if (watch) [[PHPhotoLibrary sharedPhotoLibrary] unregisterChangeObserver:watch];
  watch = [[MvPhotosBackupWatch alloc] init];
  watch.quiet = quiet_seconds;
  auto shared = std::make_shared<std::function<void()>>(std::move(changed));
  watch.changed = ^{
    if (*shared) (*shared)();
  };
  [[PHPhotoLibrary sharedPhotoLibrary] registerChangeObserver:watch];
}

bool on_mains_power() {
  CFTypeRef info = IOPSCopyPowerSourcesInfo();
  if (!info) return true;  // no power sources reported: a desktop
  const CFStringRef type = IOPSGetProvidingPowerSourceType(info);
  const bool mains = !type || CFStringCompare(type, CFSTR(kIOPMACPowerKey), 0) == kCFCompareEqualTo;
  CFRelease(info);
  return mains;
}

}  // namespace mv::shell::backup

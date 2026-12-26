// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/sensitive_group_mac.h"

#import <Foundation/Foundation.h>
#include <Security/Security.h>

namespace mv::shell {

std::string sensitive_previews_dir() {
  @autoreleasepool {
    SecTaskRef task = SecTaskCreateFromSelf(nullptr);
    if (!task) return {};
    CFTypeRef value = SecTaskCopyValueForEntitlement(task, CFSTR("com.apple.security.application-groups"), nullptr);
    CFRelease(task);
    if (!value) return {};
    NSString* group = nil;
    if (CFGetTypeID(value) == CFArrayGetTypeID()) {
      NSString* suffix = [NSString stringWithUTF8String:kPreviewsGroupSuffix];
      for (id item in (__bridge NSArray*)value) {
        if ([item isKindOfClass:[NSString class]] && [(NSString*)item hasSuffix:suffix]) {
          group = [(NSString*)item copy];
          break;
        }
      }
    }
    CFRelease(value);
    if (!group) return {};
    NSURL* url = [[NSFileManager defaultManager] containerURLForSecurityApplicationGroupIdentifier:group];
    if (!url || !url.fileURL) return {};
    // A sandboxed process gets its container made; the app (not sandboxed) makes it.
    [[NSFileManager defaultManager] createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:nil];
    const char* path = url.fileSystemRepresentation;
    return path ? std::string(path) : std::string();
  }
}

}  // namespace mv::shell

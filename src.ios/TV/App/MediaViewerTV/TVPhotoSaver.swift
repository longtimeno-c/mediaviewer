// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV saves nothing (docs/plans/apple-tv.md: no editing, no uploads): LiveServices.swift
// names the phone's PhotoLibrarySaver, so the TV has one of the same shape that refuses.
import MobileKit
import MobileLink

struct PhotoLibrarySaver: PhotoSaver {
  let originals: LinkImages

  func save(_ item: MediaItem) -> AsyncThrowingStream<TransferProgress, Error> {
    AsyncThrowingStream { $0.finish(throwing: MediaFailure.photosNotAllowed) }
  }

  func shareable(_ item: MediaItem) -> AsyncThrowingStream<DownloadEvent, Error> {
    AsyncThrowingStream { $0.finish(throwing: MediaFailure.photosNotAllowed) }
  }
}

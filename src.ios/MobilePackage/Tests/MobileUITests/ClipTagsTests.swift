// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A clip's place from its own tags (ClipScreen.swift VideoFacts): an iPhone's ISO 6709 string.
import MobileKit
@testable import MobileUI
import XCTest

final class ClipTagsTests: XCTestCase {
  func testAnIPhoneClipsPlace() {
    let p = VideoFacts.point(iso6709: "+51.7539-001.2595+115.030/")
    XCTAssertEqual(p?.latitude ?? 0, 51.7539, accuracy: 1e-9)
    XCTAssertEqual(p?.longitude ?? 0, -1.2595, accuracy: 1e-9)
    XCTAssertEqual(p?.altitude ?? 0, 115.03, accuracy: 1e-9)
  }

  func testNoAltitudeAndSouthWest() {
    let p = VideoFacts.point(iso6709: "-33.8688+151.2093/")
    XCTAssertEqual(p?.latitude ?? 0, -33.8688, accuracy: 1e-9)
    XCTAssertEqual(p?.longitude ?? 0, 151.2093, accuracy: 1e-9)
    XCTAssertNil(p?.altitude)
  }

  func testNothingUsable() {
    XCTAssertNil(VideoFacts.point(iso6709: ""))
    XCTAssertNil(VideoFacts.point(iso6709: "+00.0000+000.0000/"))
    XCTAssertNil(VideoFacts.point(iso6709: "+95.0+10.0/"))
    XCTAssertNil(VideoFacts.point(iso6709: "garbage"))
  }
}

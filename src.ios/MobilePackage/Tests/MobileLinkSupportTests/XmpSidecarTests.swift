// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The place and date the desktop writes beside a file it may not change (meta/write.cpp's
// formats), read back by the phone for Details.
import Foundation
import XCTest
@testable import MobileLinkSupport

final class XmpSidecarTests: XCTestCase {
  private let utc = TimeZone(identifier: "UTC")!

  func testTheDesktopsAttributes() throws {
    let xmp = """
    <x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
     <rdf:Description rdf:about="" xmlns:exif="http://ns.adobe.com/exif/1.0/" xmlns:xmp="http://ns.adobe.com/xap/1.0/"
      exif:GPSVersionID="2.3.0.0" exif:GPSLatitude="51,45.234000N" exif:GPSLongitude="1,15.570000W"
      exif:GPSAltitudeRef="0" exif:GPSAltitude="11503/100" exif:DateTimeOriginal="2026-11-16T22:25:01"/>
    </rdf:RDF></x:xmpmeta>
    """
    let s = try XCTUnwrap(XmpSidecar.parse(Data(xmp.utf8), timeZone: utc))
    XCTAssertEqual(s.latitude ?? 0, 51.7539, accuracy: 1e-6)
    XCTAssertEqual(s.longitude ?? 0, -1.2595, accuracy: 1e-6)
    XCTAssertEqual(s.altitude ?? 0, 115.03, accuracy: 1e-9)
    XCTAssertEqual(s.takenAt, Date(timeIntervalSince1970: 1_794_867_901))
  }

  func testElementsSecondsAndBelowSeaLevel() throws {
    let xmp = """
    <rdf:Description><exif:GPSLatitude>33,52,7.68S</exif:GPSLatitude>
    <exif:GPSLongitude>151,12,33.48E</exif:GPSLongitude><exif:GPSAltitudeRef>1</exif:GPSAltitudeRef>
    <exif:GPSAltitude>5</exif:GPSAltitude><xmp:CreateDate>2022-03-04T05:06:07Z</xmp:CreateDate></rdf:Description>
    """
    let s = try XCTUnwrap(XmpSidecar.parse(Data(xmp.utf8), timeZone: utc))
    XCTAssertEqual(s.latitude ?? 0, -(33 + 52.0 / 60 + 7.68 / 3600), accuracy: 1e-9)
    XCTAssertEqual(s.longitude ?? 0, 151 + 12.0 / 60 + 33.48 / 3600, accuracy: 1e-9)
    XCTAssertEqual(s.altitude, -5)
    XCTAssertEqual(s.takenAt, Date(timeIntervalSince1970: 1_646_370_367))
  }

  func testARatingAloneSaysNothing() {
    XCTAssertNil(XmpSidecar.parse(Data(#"<rdf:Description xmp:Rating="4"/>"#.utf8)))
  }

  func testTheSidecarsName() {
    XCTAssertEqual(XmpSidecar.path(for: "2026/IMG_1234.HEIC"), "2026/IMG_1234.xmp")
    XCTAssertEqual(XmpSidecar.path(for: "a.b/clip"), "a.b/clip.xmp")
    XCTAssertEqual(XmpSidecar.path(for: "IMG.tar.gz"), "IMG.tar.xmp")
  }
}

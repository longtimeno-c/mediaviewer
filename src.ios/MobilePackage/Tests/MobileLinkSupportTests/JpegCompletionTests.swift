// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #817 (owner, 2026-12-14): a backup copy of a JPEG without its own date or place gets the
// ones Photos shows, losslessly; anything else is left exactly as it came.
import CoreGraphics
import Foundation
import ImageIO
@testable import MobileLinkSupport
import UniformTypeIdentifiers
import XCTest

final class JpegCompletionTests: XCTestCase {
  private var dir: URL!

  override func setUpWithError() throws {
    dir = FileManager.default.temporaryDirectory.appendingPathComponent("jpeg-completion-" + UUID().uuidString)
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
  }

  override func tearDownWithError() throws {
    try? FileManager.default.removeItem(at: dir)
  }

  /// A small picture, encoded once: `properties` as the file's own tags (none for a stripped one).
  private func image(_ type: UTType = .jpeg, properties: [CFString: Any] = [:]) throws -> Data {
    let width = 64, height = 48
    var pixels = [UInt8](repeating: 0, count: width * height * 4)
    for y in 0..<height {
      for x in 0..<width {
        let i = (y * width + x) * 4
        pixels[i] = UInt8(x * 4); pixels[i + 1] = UInt8(y * 5); pixels[i + 2] = 90; pixels[i + 3] = 255
      }
    }
    let space = CGColorSpaceCreateDeviceRGB()
    let context = try XCTUnwrap(CGContext(data: &pixels, width: width, height: height, bitsPerComponent: 8,
                                          bytesPerRow: width * 4, space: space,
                                          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    let picture = try XCTUnwrap(context.makeImage())
    let out = NSMutableData()
    let destination = try XCTUnwrap(CGImageDestinationCreateWithData(out, type.identifier as CFString, 1, nil))
    CGImageDestinationAddImage(destination, picture, properties as CFDictionary)
    XCTAssertTrue(CGImageDestinationFinalize(destination))
    return out as Data
  }

  private func write(_ data: Data, _ name: String) throws -> URL {
    let url = dir.appendingPathComponent(name)
    try data.write(to: url)
    return url
  }

  private func properties(_ url: URL) throws -> [CFString: Any] {
    let source = try XCTUnwrap(CGImageSourceCreateWithURL(url as CFURL, nil))
    return try XCTUnwrap(CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any])
  }

  private let utc = TimeZone(identifier: "UTC")!
  private let taken = Date(timeIntervalSince1970: 1_577_966_400)  // 2020-01-02 12:00:00 UTC

  func testAJpegWithoutADateGetsPhotosDateAndPlaceAndTheSamePicture() throws {
    let original = try image()
    let url = try write(original, "IMG_0001.JPG")
    let place = JpegCompletion.Place(latitude: 51.7539, longitude: -1.2595, altitude: 72)
    XCTAssertEqual(JpegCompletion.complete(fileAt: url, taken: taken, place: place, timeZone: utc), .completed)

    let now = try properties(url)
    let exif = try XCTUnwrap(now[kCGImagePropertyExifDictionary] as? [CFString: Any])
    XCTAssertEqual(exif[kCGImagePropertyExifDateTimeOriginal] as? String, "2020:01:02 12:00:00")
    let gps = try XCTUnwrap(now[kCGImagePropertyGPSDictionary] as? [CFString: Any])
    XCTAssertEqual(try XCTUnwrap(gps[kCGImagePropertyGPSLatitude] as? Double), 51.7539, accuracy: 1e-4)
    XCTAssertEqual(gps[kCGImagePropertyGPSLongitudeRef] as? String, "W")
    // Lossless: the compressed picture is the original's, byte for byte.
    let written = try Data(contentsOf: url)
    XCTAssertEqual(JpegCompletion.scanData(written), JpegCompletion.scanData(original))
    // In the file's own EXIF block, which every reader (the Mac's, a NAS's indexer) reads.
    XCTAssertNotNil(written.range(of: Data("Exif\0\0".utf8)))
    XCTAssertNotNil(written.range(of: Data("2020:01:02 12:00:00".utf8)))
    // Nothing beside it: no sidecar, no leftover temporary file.
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: dir.path), ["IMG_0001.JPG"])

    // Done once: a second pass changes nothing.
    XCTAssertEqual(JpegCompletion.complete(fileAt: url, taken: taken, place: place, timeZone: utc), .unchanged)
    XCTAssertEqual(try Data(contentsOf: url), written)
  }

  func testItsOwnDateIsNeverReplaced() throws {
    let own: [CFString: Any] = [kCGImagePropertyExifDictionary: [kCGImagePropertyExifDateTimeOriginal: "2015:06:07 08:09:10"]]
    let url = try write(try image(properties: own), "camera.jpg")
    // A date it has: nothing to add without a place.
    XCTAssertEqual(JpegCompletion.complete(fileAt: url, taken: taken, place: nil, timeZone: utc), .unchanged)
    // The place it lacks is added; its date stays its own.
    let place = JpegCompletion.Place(latitude: -33.86, longitude: 151.21)
    XCTAssertEqual(JpegCompletion.complete(fileAt: url, taken: taken, place: place, timeZone: utc), .completed)
    let exif = try XCTUnwrap(try properties(url)[kCGImagePropertyExifDictionary] as? [CFString: Any])
    XCTAssertEqual(exif[kCGImagePropertyExifDateTimeOriginal] as? String, "2015:06:07 08:09:10")
  }

  func testAnythingButAPlainJpegIsLeftAsItCame() throws {
    // A PNG (a screenshot) named like a photo.
    let png = try image(.png)
    let pngURL = try write(png, "shot.JPG")
    XCTAssertEqual(JpegCompletion.complete(fileAt: pngURL, taken: taken, place: nil, timeZone: utc), .unchanged)
    XCTAssertEqual(try Data(contentsOf: pngURL), png)
    // A JPEG with an MPF index (a second picture after the first): a rewrite would drop it.
    var mpf = try image()
    let segment: [UInt8] = [0xFF, 0xE2, 0x00, 0x08, 0x4D, 0x50, 0x46, 0x00, 0x00, 0x00]
    mpf.insert(contentsOf: segment, at: 2)
    let mpfURL = try write(mpf, "portrait.jpg")
    XCTAssertFalse(JpegCompletion.isPlainJpeg(mpf))
    XCTAssertEqual(JpegCompletion.complete(fileAt: mpfURL, taken: taken, place: nil, timeZone: utc), .unchanged)
    XCTAssertEqual(try Data(contentsOf: mpfURL), mpf)
    // Nothing given: nothing done.
    let plain = try write(try image(), "plain.jpg")
    XCTAssertEqual(JpegCompletion.complete(fileAt: plain, taken: nil, place: nil), .unchanged)
  }

  func testTheDateIsTheLocalTimeWhereItIsRead() {
    let tokyo = TimeZone(identifier: "Asia/Tokyo")!
    XCTAssertEqual(JpegCompletion.exifDate(taken, timeZone: tokyo), "2020:01:02 21:00:00")
  }
}

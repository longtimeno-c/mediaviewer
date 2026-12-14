// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// File mode (docs/plans/phone-in-the-app.md §4): path ids, when a library is in file mode, the tags
// ImageIO reads from a file's head, and the tag cache by path, size and mtime.
import ImageIO
import MobileLinkSupport
import UniformTypeIdentifiers
import XCTest

final class FilePathTests: XCTestCase {
  func testAnIDRoundTrips() {
    for (root, rel) in [("a1a1a1a1a1a1a1a1", "Trip/IMG_0001.JPG"), ("r", ""), ("r", "a/b/c d é/x.heic"),
                        ("0123456789abcdef", "2024/Crème brûlée.jpg")] {
      let path = FilePath(root: root, rel: rel)
      XCTAssertTrue(path.id.hasPrefix("file:"))
      XCTAssertEqual(FilePath(id: path.id), path)
      XCTAssertTrue(FilePath.isFile(path.id))
    }
  }

  func testACatalogueIDIsNeverAFile() {
    for raw in ["1234", "", "file:", "file:abc", "file:/x", "files:a/b"] {
      XCTAssertNil(FilePath(id: raw), raw)
    }
    XCTAssertFalse(FilePath.isFile("1234"))
  }

  func testNamesParentsAndChildren() {
    let top = FilePath(root: "r", rel: "")
    let trip = top.appending("Trip")
    let file = trip.appending("a.jpg")
    XCTAssertEqual(trip.rel, "Trip")
    XCTAssertEqual(file.rel, "Trip/a.jpg")
    XCTAssertEqual(file.name, "a.jpg")
    XCTAssertEqual(file.parent, trip)
    XCTAssertEqual(trip.parent, top)
    XCTAssertNil(top.parent)
    XCTAssertEqual(top.name, "")
  }

  func testTheStampChangesWithSizeAndTime() {
    let p = FilePath(root: "r", rel: "a.jpg")
    XCTAssertEqual(p.stamp(size: 10, mtime: 5), p.stamp(size: 10, mtime: 5))
    XCTAssertNotEqual(p.stamp(size: 10, mtime: 5), p.stamp(size: 11, mtime: 5))
    XCTAssertNotEqual(p.stamp(size: 10, mtime: 5), p.stamp(size: 10, mtime: 6))
    XCTAssertNotEqual(p.stamp(size: 10, mtime: 5), FilePath(root: "r", rel: "b.jpg").stamp(size: 10, mtime: 5))
  }
}

final class FileModeRuleTests: XCTestCase {
  func testNoCatalogueOnTheNASIsFileMode() {
    XCTAssertTrue(FileModeRule.fileMode(afterCheck: FileModeRule.noCatalogue, hasCatalogue: false, wasFileMode: false))
  }

  func testACatalogueOnThePhoneAlwaysWins() {
    XCTAssertFalse(FileModeRule.fileMode(afterCheck: FileModeRule.noCatalogue, hasCatalogue: true, wasFileMode: true))
  }

  func testACheckThatCannotTellKeepsWhatWasKnown() {
    for outcome: Int32 in [3, 11, FileModeRule.copyAvailable, 19] {
      XCTAssertTrue(FileModeRule.fileMode(afterCheck: outcome, hasCatalogue: false, wasFileMode: true))
      XCTAssertFalse(FileModeRule.fileMode(afterCheck: outcome, hasCatalogue: false, wasFileMode: false))
    }
  }

  func testAnInstalledCatalogueEndsIt() {
    XCTAssertFalse(FileModeRule.fileMode(afterCheck: FileModeRule.installed, hasCatalogue: false, wasFileMode: true))
  }
}

final class FileTagsTests: XCTestCase {
  /// A real JPEG with EXIF, IPTC and XMP written by ImageIO, so the read is checked against what
  /// another writer put there.
  private func taggedJPEG(side: Int = 1200) throws -> Data {
    let context = CGContext(data: nil, width: side, height: side, bitsPerComponent: 8, bytesPerRow: 0,
                            space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    for y in stride(from: 0, to: side, by: 16) {
      context.setFillColor(red: CGFloat(y % 256) / 255, green: 0.4, blue: 0.7, alpha: 1)
      context.fill(CGRect(x: 0, y: y, width: side, height: 8))
    }
    let image = context.makeImage()!
    let data = NSMutableData()
    let destination = try XCTUnwrap(CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil))
    let metadata = CGImageMetadataCreateMutable()
    for (path, value) in [("dc:title", "Lisbon at dusk")] {
      XCTAssertTrue(CGImageMetadataSetValueWithPath(metadata, nil, path as CFString, value as CFString))
    }
    XCTAssertTrue(CGImageMetadataSetValueWithPath(metadata, nil, "dc:subject" as CFString, ["Portugal", "Trams"] as CFArray))
    let properties: [CFString: Any] = [
      kCGImagePropertyTIFFDictionary: [kCGImagePropertyTIFFMake: "Canon", kCGImagePropertyTIFFModel: "Canon EOS R5",
                                       kCGImagePropertyTIFFSoftware: "ChatGPT", kCGImagePropertyTIFFArtist: "Ana Sá"],
      kCGImagePropertyExifDictionary: [kCGImagePropertyExifLensModel: "RF24-70mm F2.8 L IS USM",
                                       kCGImagePropertyExifUserComment: "by the cathedral"],
      kCGImagePropertyIPTCDictionary: [kCGImagePropertyIPTCCaptionAbstract: "Tram 28 at the Sé"],
    ]
    CGImageDestinationAddImageAndMetadata(destination, image, metadata, properties as CFDictionary)
    XCTAssertTrue(CGImageDestinationFinalize(destination))
    return data as Data
  }

  func testTheTagsAreReadUnderTheDesktopsNames() throws {
    let values = try XCTUnwrap(FileTags.read(head: taggedJPEG()))
    XCTAssertEqual(values.make, "Canon")
    XCTAssertEqual(values.model, "Canon EOS R5")
    XCTAssertEqual(values.lens, "RF24-70mm F2.8 L IS USM")
    XCTAssertEqual(values.comment, "by the cathedral")
    let tags = Dictionary(grouping: values.tags, by: \.rawTag).mapValues { $0.map(\.value) }
    XCTAssertEqual(tags["Exif.Image.Make"], ["Canon"])
    XCTAssertEqual(tags["Exif.Image.Software"], ["ChatGPT"])
    XCTAssertEqual(tags["Exif.Image.Artist"], ["Ana Sá"])
    // ImageIO's writer keeps IPTC and XMP in step (dc:subject is also the IPTC keywords, Software
    // also xmp:CreatorTool): each is read under its own name, and the desktop's builder drops repeats.
    XCTAssertEqual(tags["Iptc.Application2.Keywords"] ?? ["Portugal", "Trams"], ["Portugal", "Trams"])
    XCTAssertEqual(tags["Iptc.Application2.Caption"], ["Tram 28 at the Sé"])
    XCTAssertEqual(tags["Xmp.dc.title"], ["Lisbon at dusk"])
    XCTAssertEqual(tags["Xmp.xmp.CreatorTool"] ?? ["ChatGPT"], ["ChatGPT"])
    XCTAssertEqual(tags["Xmp.dc.subject"], ["Portugal, Trams"])
  }

  func testTheHeadAloneIsEnough() throws {
    let whole = try taggedJPEG(side: 2400)
    let head = whole.prefix(min(whole.count, 32 * 1024))
    XCTAssertLessThan(head.count, whole.count)
    let values = try XCTUnwrap(FileTags.read(head: Data(head)))
    XCTAssertEqual(values.model, "Canon EOS R5")
    XCTAssertTrue(values.tags.contains(FileTag("Xmp.dc.title", "Lisbon at dusk")))
  }

  /// A JPEG an iPhone might have made: taken 2020-06-15 12:00:00, in Lisbon, sideways.
  private func iPhoneJPEG() throws -> Data {
    let context = CGContext(data: nil, width: 300, height: 200, bitsPerComponent: 8, bytesPerRow: 0,
                            space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    context.setFillColor(red: 0.2, green: 0.5, blue: 0.3, alpha: 1)
    context.fill(CGRect(x: 0, y: 0, width: 300, height: 200))
    let data = NSMutableData()
    let destination = try XCTUnwrap(CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil))
    let properties: [CFString: Any] = [
      kCGImagePropertyOrientation: 6,
      kCGImagePropertyTIFFDictionary: [kCGImagePropertyTIFFMake: "Apple", kCGImagePropertyTIFFModel: "iPhone 11",
                                       kCGImagePropertyTIFFSoftware: "13.5.1"],
      kCGImagePropertyExifDictionary: [kCGImagePropertyExifDateTimeOriginal: "2020:06:15 12:00:00",
                                       kCGImagePropertyExifExposureTime: 1.0 / 250, kCGImagePropertyExifFNumber: 1.8,
                                       kCGImagePropertyExifFocalLength: 4.3, kCGImagePropertyExifISOSpeedRatings: [32],
                                       kCGImagePropertyExifLensModel: "iPhone 11 back camera 4.25mm f/1.8"],
      kCGImagePropertyGPSDictionary: [kCGImagePropertyGPSLatitude: 38.7223, kCGImagePropertyGPSLatitudeRef: "N",
                                      kCGImagePropertyGPSLongitude: 9.1393, kCGImagePropertyGPSLongitudeRef: "W",
                                      kCGImagePropertyGPSAltitude: 12.5, kCGImagePropertyGPSAltitudeRef: 0],
    ]
    CGImageDestinationAddImage(destination, context.makeImage()!, properties as CFDictionary)
    XCTAssertTrue(CGImageDestinationFinalize(destination))
    return data as Data
  }

  func testAPhotosOwnFactsAreReadFromItsHead() throws {
    let utc = TimeZone(identifier: "UTC")!
    let photo = try XCTUnwrap(FileTags.photo(head: iPhoneJPEG(), timeZone: utc))
    // The wall clock it says, not the file's time.
    var calendar = Calendar(identifier: .gregorian)
    calendar.timeZone = utc
    let taken = try XCTUnwrap(photo.takenAt)
    XCTAssertEqual(calendar.dateComponents([.year, .month, .day, .hour, .minute], from: taken),
                   DateComponents(year: 2020, month: 6, day: 15, hour: 12, minute: 0))
    XCTAssertEqual(try XCTUnwrap(photo.latitude), 38.7223, accuracy: 0.0001)
    XCTAssertEqual(try XCTUnwrap(photo.longitude), -9.1393, accuracy: 0.0001)  // west is negative
    XCTAssertEqual(try XCTUnwrap(photo.altitude), 12.5, accuracy: 0.01)
    XCTAssertEqual(photo.width, 200)  // orientation 6: shown upright, taller than wide
    XCTAssertEqual(photo.height, 300)
    XCTAssertEqual(photo.camera, "Apple iPhone 11")
    XCTAssertEqual(photo.lens, "iPhone 11 back camera 4.25mm f/1.8")
    XCTAssertEqual(photo.exposureLine, "1/250 s · ƒ/1.8 · 4.3 mm · ISO 32")
    XCTAssertEqual(photo.madeWith, "13.5.1")
  }

  func testTheTagsAndTheDateComeFromOneRead() throws {
    let utc = TimeZone(identifier: "UTC")!
    let read = try XCTUnwrap(FileTags.readDated(head: iPhoneJPEG(), timeZone: utc))
    XCTAssertEqual(read.values.model, "iPhone 11")
    XCTAssertEqual(read.takenAt, FileTags.exifDate("2020:06:15 12:00:00", timeZone: utc))
    XCTAssertNil(try XCTUnwrap(FileTags.readDated(head: taggedJPEG())).takenAt, "it says no date")
    XCTAssertNil(FileTags.readDated(head: Data("not a picture at all".utf8)))
  }

  /// A TIFF with IFD0 -> the EXIF directory -> `tag` holding `stamp`, as a DNG or a camera RAW
  /// starts, followed by `padding` bytes of what ImageIO would need the rest of the file to read.
  private func rawHead(_ stamp: String, tag: UInt16 = 0x9003, little: Bool = true) -> Data {
    func u16(_ v: UInt16) -> [UInt8] { little ? [UInt8(v & 0xFF), UInt8(v >> 8)] : [UInt8(v >> 8), UInt8(v & 0xFF)] }
    func u32(_ v: UInt32) -> [UInt8] { little ? u16(UInt16(v & 0xFFFF)) + u16(UInt16(v >> 16)) : u16(UInt16(v >> 16)) + u16(UInt16(v & 0xFFFF)) }
    var out: [UInt8] = (little ? [0x49, 0x49] : [0x4D, 0x4D]) + u16(42) + u32(8)
    out += u16(1) + u16(0x8769) + u16(4) + u32(1) + u32(26) + u32(0)  // IFD0 at 8, EXIF at 26
    out += u16(1) + u16(tag) + u16(2) + u32(20) + u32(44) + u32(0)  // its text at 44
    out += Array(stamp.utf8) + [0]
    return Data(out + [UInt8](repeating: 0xEE, count: 4096))
  }

  func testARawCutOffAtTheHeadStillSaysWhenItWasTaken() throws {
    let utc = TimeZone(identifier: "UTC")!
    let taken = FileTags.exifDate("2024:04:15 18:09:44", timeZone: utc)
    for little in [true, false] {
      let head = rawHead("2024:04:15 18:09:44", little: little)
      XCTAssertEqual(FileTags.tiffTakenAt(head: head, timeZone: utc), taken)
      XCTAssertEqual(try XCTUnwrap(FileTags.readDated(head: head, timeZone: utc)).takenAt, taken, "ImageIO cannot open it")
    }
    XCTAssertEqual(FileTags.tiffTakenAt(head: rawHead("2024:04:15 18:09:44", tag: 0x9004), timeZone: utc), taken, "digitized")
    XCTAssertNil(FileTags.tiffTakenAt(head: rawHead("0000:00:00 00:00:00"), timeZone: utc), "a clock never set")
    XCTAssertNil(FileTags.tiffTakenAt(head: rawHead("2024:04:15 18:09:44", tag: 0x0132), timeZone: utc), "no capture date in it")
    XCTAssertNil(FileTags.tiffTakenAt(head: rawHead("2024:04:15 18:09:44").prefix(40), timeZone: utc), "cut before the date")
    XCTAssertNil(FileTags.tiffTakenAt(head: try iPhoneJPEG(), timeZone: utc), "not a TIFF")
    var loop = [UInt8](rawHead("2024:04:15 18:09:44"))
    loop[10] = 0xFF; loop[11] = 0xFF  // a directory that claims 65535 entries
    XCTAssertNil(FileTags.tiffTakenAt(head: Data(loop), timeZone: utc))
  }

  func testTheWallClockFormatsTheSameInAnyZone() throws {
    let zone = TimeZone(identifier: "America/New_York")!
    let date = try XCTUnwrap(FileTags.exifDate("2020:12:25 08:30:00", timeZone: zone))
    var calendar = Calendar(identifier: .gregorian)
    calendar.timeZone = zone
    XCTAssertEqual(calendar.dateComponents([.year, .month, .day, .hour, .minute], from: date),
                   DateComponents(year: 2020, month: 12, day: 25, hour: 8, minute: 30))
  }

  func testABlankOrZeroDateIsNoDate() {
    XCTAssertNil(FileTags.exifDate("0000:00:00 00:00:00"))
    XCTAssertNil(FileTags.exifDate("    :  :     :  :  "))
    XCTAssertNil(FileTags.exifDate(""))
  }

  func testNoPositionAndTheNullIslandAreNoPlace() {
    let none = FileTags.photo(properties: [:], metadata: nil)
    XCTAssertNil(none.latitude)
    XCTAssertNil(none.takenAt)
    XCTAssertNil(none.exposureLine)
    let zero = FileTags.photo(properties: [kCGImagePropertyGPSDictionary: [kCGImagePropertyGPSLatitude: 0.0,
                                                                          kCGImagePropertyGPSLongitude: 0.0]], metadata: nil)
    XCTAssertNil(zero.latitude)
  }

  func testLongExposuresReadAsSeconds() {
    var head = PhotoHead()
    head.shutter = 2
    XCTAssertEqual(head.exposureLine, "2 s")
    head.shutter = 0.5
    head.focalLength = 26
    XCTAssertEqual(head.exposureLine, "1/2 s · 26 mm")
  }

  func testNotAPictureIsNothing() {
    XCTAssertNil(FileTags.read(head: Data("not a picture at all".utf8)))
  }

  func testPaddedAndEmptyValuesAreCleaned() {
    let values = FileTags.values(properties: [kCGImagePropertyTIFFDictionary: [kCGImagePropertyTIFFMake: "SONY\0\0 ",
                                                                               kCGImagePropertyTIFFSoftware: "   "]],
                                 metadata: nil)
    XCTAssertEqual(values.make, "SONY")
    XCTAssertEqual(values.tags, [FileTag("Exif.Image.Make", "SONY")])
  }
}

final class FileFactCacheTests: XCTestCase {
  private var dir: URL!

  override func setUp() {
    dir = FileManager.default.temporaryDirectory.appendingPathComponent("facts-\(UUID().uuidString)")
  }

  override func tearDown() { try? FileManager.default.removeItem(at: dir) }

  func testAFolderSeenBeforeIsKnownAfterARestart() {
    let file = dir.appendingPathComponent("facts.json")
    let path = FilePath(root: "r", rel: "a.jpg")
    let facts = FileFacts(fields: ["Canon EOS R5", "Lisboa"], camera: "Canon EOS R5", lens: "")
    let first = FileFactCache(file: file)
    first.load()
    first.set(facts, for: path.stamp(size: 10, mtime: 5))
    first.save()
    let again = FileFactCache(file: file)
    again.load()
    XCTAssertEqual(again.facts(for: path.stamp(size: 10, mtime: 5)), facts)
    XCTAssertNil(again.facts(for: path.stamp(size: 10, mtime: 6)), "a file changed in place is read again")
  }

  func testAClipKeepsItsLengthAcrossARestart() {
    let file = dir.appendingPathComponent("facts.json")
    let stamp = FilePath(root: "r", rel: "GX010001.MP4").stamp(size: 10, mtime: 5)
    let first = FileFactCache(file: file)
    first.set(.clip(seconds: 42.5), for: stamp)
    first.save()
    let again = FileFactCache(file: file)
    again.load()
    XCTAssertEqual(again.facts(for: stamp)?.seconds, 42.5)
    XCTAssertEqual(again.facts(for: stamp)?.fields, [], "a clip gives search nothing")
  }

  func testACacheFromBeforeLengthsStillLoads() throws {
    let file = dir.appendingPathComponent("facts.json")
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    try Data(#"{"k":{"fields":["Canon EOS R5"],"camera":"Canon EOS R5","lens":""}}"#.utf8).write(to: file)
    let cache = FileFactCache(file: file)
    cache.load()
    XCTAssertEqual(cache.facts(for: "k"), FileFacts(fields: ["Canon EOS R5"], camera: "Canon EOS R5", lens: ""))
    XCTAssertNil(cache.facts(for: "k")?.seconds)
  }

  func testACacheFromBeforeDatesIsReadForThemOnce() throws {
    let file = dir.appendingPathComponent("facts.json")
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    try Data(#"{"k":{"fields":["Canon EOS R5"],"camera":"Canon EOS R5","lens":"","seconds":4}}"#.utf8).write(to: file)
    let cache = FileFactCache(file: file)
    cache.load()
    let old = try XCTUnwrap(cache.facts(for: "k"))
    XCTAssertFalse(old.dated, "never looked at for its date")
    XCTAssertNil(old.takenAt)
    XCTAssertEqual(old.fields, ["Canon EOS R5"])
    XCTAssertEqual(old.seconds, 4)
  }

  func testAClipsLengthAndDateBothStayAcrossARestart() {
    let file = dir.appendingPathComponent("facts.json")
    let taken = Date(timeIntervalSince1970: 1_763_127_942)
    let first = FileFactCache(file: file)
    // Learnt in either order, by different reads: neither loses the other.
    first.update("a") { $0?.with(seconds: 12) ?? .clip(seconds: 12) }
    first.update("a") { ($0 ?? FileFacts(fields: [], camera: "", lens: "")).with(takenAt: taken) }
    first.update("b") { ($0 ?? FileFacts(fields: [], camera: "", lens: "")).with(takenAt: nil) }
    first.update("b") { $0?.with(seconds: 3) ?? .clip(seconds: 3) }
    first.save()
    let again = FileFactCache(file: file)
    again.load()
    XCTAssertEqual(again.facts(for: "a")?.seconds, 12)
    XCTAssertEqual(again.facts(for: "a")?.takenAt, taken)
    XCTAssertEqual(again.facts(for: "a")?.dated, true)
    XCTAssertEqual(again.facts(for: "b")?.seconds, 3)
    XCTAssertNil(again.facts(for: "b")?.takenAt, "it says no date")
    XCTAssertEqual(again.facts(for: "b")?.dated, true, "and is not read again for one")
  }

  func testARefusedWriteStaysToBeWritten() {
    let file = dir.appendingPathComponent("facts.json")
    let cache = FileFactCache(file: file)
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "k")
    cache.save { _ in false }  // the library went meanwhile
    XCTAssertFalse(FileManager.default.fileExists(atPath: file.path))
    cache.save()
    XCTAssertTrue(FileManager.default.fileExists(atPath: file.path))
  }

  func testPastItsLimitItStartsAgain() {
    let cache = FileFactCache(file: dir.appendingPathComponent("facts.json"), limit: 3)
    for i in 0..<3 { cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "\(i)") }
    XCTAssertEqual(cache.count, 3)
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "new")
    XCTAssertEqual(cache.count, 1)
  }
}

final class HeadPictureTests: XCTestCase {
  func testAPreviewOfAGoodSizeIsUsed() {
    XCTAssertTrue(HeadPicture.isUsablePreview(longSide: 320, imageLongSide: 4032))
    XCTAssertTrue(HeadPicture.isUsablePreview(longSide: 512, imageLongSide: 4032))
  }

  func testATinyPreviewIsNot() {
    XCTAssertFalse(HeadPicture.isUsablePreview(longSide: 160, imageLongSide: 4032), "an EXIF thumbnail is too soft for a tile")
  }

  func testADecodeOfThePictureItselfIsNot() {
    XCTAssertFalse(HeadPicture.isUsablePreview(longSide: HeadPicture.probePixels, imageLongSide: 4032))
    XCTAssertFalse(HeadPicture.isUsablePreview(longSide: 800, imageLongSide: 800), "a small picture decoded at its own size")
    XCTAssertFalse(HeadPicture.isUsablePreview(longSide: HeadPicture.probePixels, imageLongSide: 0))
  }
}

final class RecentFoldersTests: XCTestCase {
  func testTheOldestGoesAndTheOneOnScreenStays() {
    var recent = RecentFolders(limit: 2)
    XCTAssertEqual(recent.touch("a", keep: nil), [])
    XCTAssertEqual(recent.touch("b", keep: nil), [])
    XCTAssertEqual(recent.touch("c", keep: "a"), ["b"], "a is on screen")
    XCTAssertEqual(recent.order, ["a", "c"])
    XCTAssertEqual(recent.touch("a", keep: nil), [])
    XCTAssertEqual(recent.touch("d", keep: nil), ["c"])
  }
}

final class FileFactCacheBatchTests: XCTestCase {
  func testAPassDoesNotRewriteTheWholeCacheEachTime() {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent("facts-\(UUID().uuidString)")
    defer { try? FileManager.default.removeItem(at: dir) }
    let cache = FileFactCache(file: dir.appendingPathComponent("facts.json"))
    var writes = 0
    let count: (() throws -> Void) throws -> Bool = { body in writes += 1; try body(); return true }
    let start = Date()
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "first")
    cache.saveIfDue(minChanges: 3, minInterval: 60, now: start, write: count)
    XCTAssertEqual(writes, 1, "never written yet: the first is due")
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "a")
    cache.saveIfDue(minChanges: 3, minInterval: 60, now: start.addingTimeInterval(1), write: count)
    XCTAssertEqual(writes, 1, "one change, a second later: not yet")
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "b")
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "c")
    cache.saveIfDue(minChanges: 3, minInterval: 60, now: start.addingTimeInterval(2), write: count)
    XCTAssertEqual(writes, 2, "enough changes")
    cache.set(FileFacts(fields: [], camera: "", lens: ""), for: "d")
    cache.saveIfDue(minChanges: 3, minInterval: 60, now: start.addingTimeInterval(70), write: count)
    XCTAssertEqual(writes, 3, "long enough since")
    cache.saveIfDue(minChanges: 3, minInterval: 60, now: start.addingTimeInterval(200), write: count)
    XCTAssertEqual(writes, 3, "nothing changed")
  }
}

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #817 (owner, 2026-12-14): a backup copy of a plain JPEG that has no capture date (or no
// place) in its own tags gets the ones Photos shows for it, before it is hashed and sent, as the
// Mac's backup does with its metadata writer (shell/photos_backup_complete.cpp). A saved picture,
// a scan or an edit from another app often has none, and without it a viewer dates it by the
// file. Only ever the exported copy in the backup's scratch folder: Photos is never written.
//
// Lossless: ImageIO's CGImageDestinationCopyImageSource rewrites the tags without decoding the
// picture, and the result is kept only when its compressed picture (every byte from the first
// start-of-scan to the end) is the original's, byte for byte. Never a sidecar of our own (owner,
// 2026-12-01). Not a plain JPEG (HEIC, PNG, RAW, a clip, an MPF JPEG with a second picture), a
// date or place it has already: left exactly as it came.
import Foundation
import ImageIO
import UniformTypeIdentifiers

public enum JpegCompletion {
  public struct Place: Equatable, Sendable {
    public var latitude: Double
    public var longitude: Double
    public var altitude: Double?
    public init(latitude: Double, longitude: Double, altitude: Double? = nil) {
      self.latitude = latitude
      self.longitude = longitude
      self.altitude = altitude
    }
  }

  /// What a completion did.
  public enum Outcome: Equatable, Sendable {
    case unchanged      // nothing it lacked that was given, or not a file it may change
    case completed      // its tags now have the date and/or place; the picture is the same
    case failed         // it would have been changed but was not (left as it came)
  }

  /// Adds `taken` (as the local time in `timeZone`, as a camera writes it and the Mac's backup
  /// does) and `place` to the JPEG at `url` where it has none of its own. The file is replaced
  /// whole (a new file, then a rename) or not at all.
  public static func complete(fileAt url: URL, taken: Date?, place: Place?, timeZone: TimeZone = .current) -> Outcome {
    guard taken != nil || place != nil, let data = try? Data(contentsOf: url, options: .mappedIfSafe) else {
      return .unchanged
    }
    guard isPlainJpeg(data),
          let source = CGImageSourceCreateWithData(data as CFData, nil),
          let type = CGImageSourceGetType(source) as String?, type == UTType.jpeg.identifier,
          CGImageSourceGetCount(source) == 1,
          let props = CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any] else {
      return .unchanged
    }
    let exif = props[kCGImagePropertyExifDictionary] as? [CFString: Any]
    let gps = props[kCGImagePropertyGPSDictionary] as? [CFString: Any]
    let hasDate = (exif?[kCGImagePropertyExifDateTimeOriginal] as? String).map { !$0.isEmpty } ?? false
    let hasPlace = gps?[kCGImagePropertyGPSLatitude] != nil && gps?[kCGImagePropertyGPSLongitude] != nil

    let metadata = CGImageMetadataCreateMutable()
    var adds = false
    if let taken, !hasDate {
      let text = exifDate(taken, timeZone: timeZone)
      guard set(metadata, kCGImagePropertyExifDictionary, kCGImagePropertyExifDateTimeOriginal, text as CFString),
            set(metadata, kCGImagePropertyExifDictionary, kCGImagePropertyExifDateTimeDigitized, text as CFString) else {
        return .failed
      }
      adds = true
    }
    if let place, !hasPlace, place.latitude.isFinite, place.longitude.isFinite,
       abs(place.latitude) <= 90, abs(place.longitude) <= 180 {
      var ok = set(metadata, kCGImagePropertyGPSDictionary, kCGImagePropertyGPSLatitude, abs(place.latitude) as CFNumber)
      ok = ok && set(metadata, kCGImagePropertyGPSDictionary, kCGImagePropertyGPSLatitudeRef,
                     (place.latitude < 0 ? "S" : "N") as CFString)
      ok = ok && set(metadata, kCGImagePropertyGPSDictionary, kCGImagePropertyGPSLongitude, abs(place.longitude) as CFNumber)
      ok = ok && set(metadata, kCGImagePropertyGPSDictionary, kCGImagePropertyGPSLongitudeRef,
                     (place.longitude < 0 ? "W" : "E") as CFString)
      if let altitude = place.altitude, altitude.isFinite {
        ok = ok && set(metadata, kCGImagePropertyGPSDictionary, kCGImagePropertyGPSAltitude, abs(altitude) as CFNumber)
        ok = ok && set(metadata, kCGImagePropertyGPSDictionary, kCGImagePropertyGPSAltitudeRef,
                       (altitude < 0 ? 1 : 0) as CFNumber)
      }
      guard ok else { return .failed }
      adds = true
    }
    guard adds else { return .unchanged }

    let out = NSMutableData()
    guard let destination = CGImageDestinationCreateWithData(out, UTType.jpeg.identifier as CFString, 1, nil) else {
      return .failed
    }
    let options: [CFString: Any] = [
      kCGImageDestinationMetadata: metadata,
      kCGImageDestinationMergeMetadata: true,
    ]
    guard CGImageDestinationCopyImageSource(destination, source, options as CFDictionary, nil) else { return .failed }
    let written = out as Data
    // The same picture, byte for byte, and the tags now there.
    guard let before = scanData(data), let after = scanData(written), before == after, isPlainJpeg(written),
          let check = CGImageSourceCreateWithData(written as CFData, nil),
          let now = CGImageSourceCopyPropertiesAtIndex(check, 0, nil) as? [CFString: Any] else {
      return .failed
    }
    if taken != nil, !hasDate {
      let nowExif = now[kCGImagePropertyExifDictionary] as? [CFString: Any]
      guard nowExif?[kCGImagePropertyExifDateTimeOriginal] as? String == exifDate(taken!, timeZone: timeZone) else {
        return .failed
      }
    }
    // A new file beside it, then one rename: the copy is whole either way.
    let temp = url.deletingLastPathComponent().appendingPathComponent(".completing-" + url.lastPathComponent)
    do {
      try? FileManager.default.removeItem(at: temp)
      try written.write(to: temp)
      _ = try FileManager.default.replaceItemAt(url, withItemAt: temp)
    } catch {
      try? FileManager.default.removeItem(at: temp)
      return .failed
    }
    return .completed
  }

  /// "yyyy:MM:dd HH:mm:ss", the EXIF form, in `timeZone`.
  public static func exifDate(_ date: Date, timeZone: TimeZone) -> String {
    let f = DateFormatter()
    f.locale = Locale(identifier: "en_US_POSIX")
    f.calendar = Calendar(identifier: .gregorian)
    f.timeZone = timeZone
    f.dateFormat = "yyyy:MM:dd HH:mm:ss"
    return f.string(from: date)
  }

  private static func set(_ metadata: CGMutableImageMetadata, _ dictionary: CFString, _ key: CFString, _ value: CFTypeRef) -> Bool {
    CGImageMetadataSetValueMatchingImageProperty(metadata, dictionary, key, value)
  }

  /// A JPEG with one picture: it starts with SOI, and none of its segments before the first scan
  /// is an MPF index (a second picture after the first, which a rewrite would not carry along).
  static func isPlainJpeg(_ data: Data) -> Bool {
    let b = [UInt8](data.prefix(1 << 20))  // the segments before the scan are near the start
    guard b.count >= 4, b[0] == 0xFF, b[1] == 0xD8 else { return false }
    var i = 2
    while i + 4 <= b.count {
      guard b[i] == 0xFF else { return false }
      let marker = b[i + 1]
      if marker == 0xFF { i += 1; continue }  // fill byte
      if marker == 0xDA { return true }       // start of scan: the picture follows
      if marker == 0xD9 { return false }
      let length = Int(b[i + 2]) << 8 | Int(b[i + 3])
      guard length >= 2 else { return false }
      if marker == 0xE2, i + 8 <= b.count, b[i + 4] == 0x4D, b[i + 5] == 0x50, b[i + 6] == 0x46, b[i + 7] == 0 {
        return false  // APP2 "MPF\0"
      }
      i += 2 + length
    }
    return false
  }

  /// The compressed picture: from the first start-of-scan marker to the end.
  static func scanData(_ data: Data) -> Data? {
    let b = [UInt8](data)
    guard b.count >= 4, b[0] == 0xFF, b[1] == 0xD8 else { return nil }
    var i = 2
    while i + 4 <= b.count {
      guard b[i] == 0xFF else { return nil }
      let marker = b[i + 1]
      if marker == 0xFF { i += 1; continue }
      if marker == 0xDA { return Data(b[i...]) }
      let length = Int(b[i + 2]) << 8 | Int(b[i + 3])
      guard length >= 2 else { return nil }
      i += 2 + length
    }
    return nil
  }
}

// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// File search's tags on the phone (docs/plans/phone-in-the-app.md §4, docs/design/06 "Search text"):
// ImageIO reads the file's head, and the values go to the core named as Exiv2 names them, so the
// desktop's own search_facts_of turns them into fields (mv_files_fields). Pure: no network, no core.
import Foundation
import ImageIO

public struct FileTag: Hashable, Sendable {
  /// Exiv2's key: "Exif.Image.Software", "Iptc.Application2.Keywords", "Xmp.dc.subject".
  public let rawTag: String
  /// A list (an XMP bag or sequence) as "a, b", as Exiv2 prints it.
  public let value: String

  public init(_ rawTag: String, _ value: String) {
    self.rawTag = rawTag
    self.value = value
  }
}

public struct FileTagValues: Hashable, Sendable {
  public var make = ""
  public var model = ""
  public var lens = ""
  /// EXIF UserComment.
  public var comment = ""
  public var tags: [FileTag] = []

  public init() {}

  public var isEmpty: Bool { make.isEmpty && model.isEmpty && lens.isEmpty && comment.isEmpty && tags.isEmpty }
}

/// What the details sheet shows of a photo, read from its own head as the desktop's Summary reads
/// it (meta/format.cpp summary_rows), so it is right even when a catalogue is not.
public struct PhotoHead: Hashable, Sendable {
  /// EXIF DateTimeOriginal (else DateTimeDigitized): a wall clock with no zone, made a `Date` in
  /// `timeZone` so it formats to that same wall clock, as the catalogue's dates do.
  public var takenAt: Date?
  public var latitude: Double?
  public var longitude: Double?
  /// Metres above sea level; negative below.
  public var altitude: Double?
  /// As shown: a portrait photo stored sideways (orientation 5 to 8) is taller than wide.
  public var width = 0
  public var height = 0
  public var camera = ""
  public var lens = ""
  /// Seconds.
  public var shutter: Double?
  public var aperture: Double?
  /// Millimetres.
  public var focalLength: Double?
  public var iso: Int?
  public var colourSpace = ""
  /// The software that wrote it (TIFF Software, else xmp:CreatorTool).
  public var madeWith = ""
  /// xmp:Rating, -1 (rejected) to 5.
  public var rating: Int?
  public var comment = ""

  public init() {}

  /// "1/250 s · ƒ/2.8 · 35 mm · ISO 400", the catalogue's own line; nil when the file says none.
  public var exposureLine: String? {
    var parts: [String] = []
    if let shutter, shutter > 0 {
      if shutter < 1 {
        parts.append("1/\(Int((1 / shutter).rounded())) s")
      } else {
        parts.append(String(format: shutter == shutter.rounded() ? "%.0f s" : "%.1f s", shutter))
      }
    }
    if let aperture, aperture > 0 { parts.append(String(format: "ƒ/%.1f", aperture)) }
    if let focalLength, focalLength > 0 {
      parts.append(focalLength == focalLength.rounded() ? "\(Int(focalLength)) mm" : String(format: "%.1f mm", focalLength))
    }
    if let iso, iso > 0 { parts.append("ISO \(iso)") }
    return parts.isEmpty ? nil : parts.joined(separator: " · ")
  }
}

public enum FileTags {
  /// How much of a file the phone reads for its tags and grid picture: where JPEG APPn segments,
  /// the HEIF meta box and a TIFF's first IFD live.
  public static let headBytes = 256 * 1024

  /// The tags in `head`, the first bytes of a file (or all of it). nil when ImageIO cannot read it.
  public static func read(head: Data) -> FileTagValues? {
    guard let source = CGImageSourceCreateWithData(head as CFData, [kCGImageSourceShouldCache: false] as CFDictionary),
          CGImageSourceGetCount(source) > 0 else { return nil }
    let properties = CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any] ?? [:]
    let metadata = CGImageSourceCopyMetadataAtIndex(source, 0, nil)
    return values(properties: properties, metadata: metadata)
  }

  /// The tags in `head` and when the photo was taken (as `PhotoHead.takenAt`), from one parse.
  /// nil when ImageIO cannot read it.
  public static func readDated(head: Data, timeZone: TimeZone = .current) -> (values: FileTagValues, takenAt: Date?)? {
    guard let source = CGImageSourceCreateWithData(head as CFData, [kCGImageSourceShouldCache: false] as CFDictionary),
          CGImageSourceGetCount(source) > 0 else {
      // A RAW cut off at the head: ImageIO will not open it, but its date is in the first few KB.
      return tiffTakenAt(head: head, timeZone: timeZone).map { (FileTagValues(), $0) }
    }
    let properties = CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any] ?? [:]
    let metadata = CGImageSourceCopyMetadataAtIndex(source, 0, nil)
    return (values(properties: properties, metadata: metadata),
            takenAt(properties: properties, timeZone: timeZone) ?? tiffTakenAt(head: head, timeZone: timeZone))
  }

  /// A TIFF-based file's own capture date (a DNG, and the camera RAWs built on TIFF: ARW, NEF, CR2),
  /// read from the directories at its start: EXIF DateTimeOriginal, else DateTimeDigitized. ImageIO
  /// gives no date for a RAW it has only the head of (most of a library's DNGs, measured), though
  /// the date is within the first few KB. nil when `head` is not a TIFF or holds no such date.
  public static func tiffTakenAt(head: Data, timeZone: TimeZone = .current) -> Date? {
    let bytes = [UInt8](head.prefix(headBytes))
    guard bytes.count >= 8 else { return nil }
    let little: Bool
    switch (bytes[0], bytes[1]) {
    case (0x49, 0x49): little = true
    case (0x4D, 0x4D): little = false
    default: return nil
    }
    func u16(_ at: Int) -> Int? {
      guard at >= 0, at + 2 <= bytes.count else { return nil }
      return little ? Int(bytes[at]) | Int(bytes[at + 1]) << 8 : Int(bytes[at]) << 8 | Int(bytes[at + 1])
    }
    func u32(_ at: Int) -> Int? {
      guard let a = u16(at), let b = u16(at + 2) else { return nil }
      return little ? a | b << 16 : a << 16 | b
    }
    guard u16(2) == 42, let first = u32(4) else { return nil }
    /// The value field's offset of `tag` in the directory at `at`, and its count.
    func entry(_ tag: Int, in at: Int) -> (value: Int, count: Int)? {
      guard let n = u16(at), n <= 512 else { return nil }
      for i in 0..<n {
        let e = at + 2 + i * 12
        guard let t = u16(e) else { return nil }
        if t == tag, let count = u32(e + 4) { return (e + 8, count) }
      }
      return nil
    }
    guard let pointer = entry(0x8769, in: first), let exif = u32(pointer.value) else { return nil }
    for tag in [0x9003, 0x9004] {  // DateTimeOriginal, DateTimeDigitized
      guard let e = entry(tag, in: exif), e.count >= 19, e.count <= 64, let at = u32(e.value),
            at + 19 <= bytes.count else { continue }
      if let date = exifDate(String(decoding: bytes[at..<(at + 19)], as: UTF8.self), timeZone: timeZone) { return date }
    }
    return nil
  }

  /// EXIF DateTimeOriginal, else DateTimeDigitized, as that wall clock in `timeZone`.
  static func takenAt(properties: [CFString: Any], timeZone: TimeZone) -> Date? {
    let exif = properties[kCGImagePropertyExifDictionary] as? [CFString: Any] ?? [:]
    for key in [kCGImagePropertyExifDateTimeOriginal, kCGImagePropertyExifDateTimeDigitized] {
      if let date = exifDate(text(exif[key]), timeZone: timeZone) { return date }
    }
    return nil
  }

  /// The photo's facts in `head`, the first bytes of a file (or all of it). nil when ImageIO
  /// cannot read it.
  public static func photo(head: Data, timeZone: TimeZone = .current) -> PhotoHead? {
    guard let source = CGImageSourceCreateWithData(head as CFData, [kCGImageSourceShouldCache: false] as CFDictionary),
          CGImageSourceGetCount(source) > 0 else { return nil }
    let properties = CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any] ?? [:]
    return photo(properties: properties, metadata: CGImageSourceCopyMetadataAtIndex(source, 0, nil), timeZone: timeZone)
  }

  public static func photo(properties: [CFString: Any], metadata: CGImageMetadata?, timeZone: TimeZone = .current) -> PhotoHead {
    var out = PhotoHead()
    let tiff = properties[kCGImagePropertyTIFFDictionary] as? [CFString: Any] ?? [:]
    let exif = properties[kCGImagePropertyExifDictionary] as? [CFString: Any] ?? [:]
    let gps = properties[kCGImagePropertyGPSDictionary] as? [CFString: Any] ?? [:]
    let tags = values(properties: properties, metadata: metadata)
    out.takenAt = takenAt(properties: properties, timeZone: timeZone)

    if let lat = number(gps[kCGImagePropertyGPSLatitude]), let lon = number(gps[kCGImagePropertyGPSLongitude]),
       abs(lat) <= 90, abs(lon) <= 180, !(lat == 0 && lon == 0) {
      out.latitude = text(gps[kCGImagePropertyGPSLatitudeRef]).uppercased() == "S" ? -abs(lat) : abs(lat)
      out.longitude = text(gps[kCGImagePropertyGPSLongitudeRef]).uppercased() == "W" ? -abs(lon) : abs(lon)
      if let alt = number(gps[kCGImagePropertyGPSAltitude]) {
        out.altitude = number(gps[kCGImagePropertyGPSAltitudeRef]) == 1 ? -abs(alt) : alt
      }
    }

    let w = Int(number(properties[kCGImagePropertyPixelWidth]) ?? 0)
    let h = Int(number(properties[kCGImagePropertyPixelHeight]) ?? 0)
    let orientation = Int(number(properties[kCGImagePropertyOrientation]) ?? 1)
    (out.width, out.height) = (5...8).contains(orientation) ? (h, w) : (w, h)

    out.camera = cameraLine(make: tags.make, model: tags.model)
    out.lens = tags.lens
    out.shutter = number(exif[kCGImagePropertyExifExposureTime])
    out.aperture = number(exif[kCGImagePropertyExifFNumber])
    out.focalLength = number(exif[kCGImagePropertyExifFocalLength])
    if let iso = (exif[kCGImagePropertyExifISOSpeedRatings] as? [Any])?.first.flatMap(number), iso > 0 { out.iso = Int(iso) }
    out.colourSpace = text(properties[kCGImagePropertyProfileName])
    out.madeWith = text(tiff[kCGImagePropertyTIFFSoftware])
    if out.madeWith.isEmpty, let metadata { out.madeWith = xmp(metadata, "xmp:CreatorTool") ?? "" }
    if let metadata, let rating = xmp(metadata, "xmp:Rating").flatMap({ Int($0.trimmingCharacters(in: .whitespaces)) }),
       (-1...5).contains(rating), rating != 0 {
      out.rating = rating
    }
    out.comment = tags.comment
    if out.comment.isEmpty { out.comment = text(tiff[kCGImagePropertyTIFFImageDescription]) }
    return out
  }

  /// EXIF's "2020:06:15 12:00:00" as that wall clock in `timeZone`. nil for a blank or zero date.
  public static func exifDate(_ value: String, timeZone: TimeZone = .current) -> Date? {
    let digits = value.trimmingCharacters(in: .whitespaces)
    guard digits.count >= 19 else { return nil }
    let formatter = DateFormatter()
    formatter.locale = Locale(identifier: "en_US_POSIX")
    formatter.timeZone = timeZone
    formatter.dateFormat = "yyyy:MM:dd HH:mm:ss"
    guard let date = formatter.date(from: String(digits.prefix(19))),
          Calendar(identifier: .gregorian).component(.year, from: date) > 1800 else { return nil }
    return date
  }

  /// The desktop's camera line (meta/still.cpp camera_line): the model when it already starts with the make.
  public static func cameraLine(make: String, model: String) -> String {
    if make.isEmpty || model.lowercased().hasPrefix(make.lowercased()) { return model }
    if model.isEmpty { return make }
    return make + " " + model
  }

  static func number(_ value: Any?) -> Double? {
    switch value {
    case let n as NSNumber: return n.doubleValue
    case let s as String: return Double(s.trimmingCharacters(in: .whitespaces))
    default: return nil
    }
  }

  /// The values the desktop reads, from ImageIO's properties and XMP. Exiv2's order: EXIF, IPTC, XMP.
  public static func values(properties: [CFString: Any], metadata: CGImageMetadata?) -> FileTagValues {
    var out = FileTagValues()
    let tiff = properties[kCGImagePropertyTIFFDictionary] as? [CFString: Any] ?? [:]
    let exif = properties[kCGImagePropertyExifDictionary] as? [CFString: Any] ?? [:]
    let aux = properties[kCGImagePropertyExifAuxDictionary] as? [CFString: Any] ?? [:]
    let iptc = properties[kCGImagePropertyIPTCDictionary] as? [CFString: Any] ?? [:]

    out.make = text(tiff[kCGImagePropertyTIFFMake])
    out.model = text(tiff[kCGImagePropertyTIFFModel])
    out.lens = text(exif[kCGImagePropertyExifLensModel])
    if out.lens.isEmpty { out.lens = text(aux[kCGImagePropertyExifAuxLensModel]) }
    out.comment = text(exif[kCGImagePropertyExifUserComment])

    var tags: [FileTag] = []
    func add(_ key: String, _ value: Any?) {
      let v = text(value)
      if !v.isEmpty { tags.append(FileTag(key, v)) }
    }
    add("Exif.Image.Make", tiff[kCGImagePropertyTIFFMake])
    add("Exif.Image.Software", tiff[kCGImagePropertyTIFFSoftware])
    add("Exif.Image.ImageDescription", tiff[kCGImagePropertyTIFFImageDescription])
    add("Exif.Image.Artist", tiff[kCGImagePropertyTIFFArtist])

    add("Iptc.Application2.ObjectName", iptc[kCGImagePropertyIPTCObjectName])
    add("Iptc.Application2.Headline", iptc[kCGImagePropertyIPTCHeadline])
    add("Iptc.Application2.Caption", iptc[kCGImagePropertyIPTCCaptionAbstract])
    // IPTC repeats a tag: one row each, as Exiv2 lists them. The desktop reads the first by-line.
    for keyword in list(iptc[kCGImagePropertyIPTCKeywords]) { add("Iptc.Application2.Keywords", keyword) }
    add("Iptc.Application2.Byline", list(iptc[kCGImagePropertyIPTCByline]).first)

    if let metadata {
      add("Xmp.dc.title", xmp(metadata, "dc:title"))
      add("Xmp.photoshop.Headline", xmp(metadata, "photoshop:Headline"))
      add("Xmp.dc.description", xmp(metadata, "dc:description"))
      add("Xmp.xmp.CreatorTool", xmp(metadata, "xmp:CreatorTool"))
      add("Xmp.dc.subject", xmp(metadata, "dc:subject"))
      add("Xmp.dc.creator", xmp(metadata, "dc:creator"))
    }
    out.tags = tags
    return out
  }

  /// A value as text: a string, a number, or the first of an array; trimmed, with the NULs some
  /// cameras pad with removed.
  static func text(_ value: Any?) -> String {
    let raw: String
    switch value {
    case let s as String: raw = s
    case let n as NSNumber: raw = n.stringValue
    case let a as [Any]: return a.first.map { text($0) } ?? ""
    default: return ""
    }
    return raw.replacingOccurrences(of: "\0", with: "").trimmingCharacters(in: .whitespacesAndNewlines)
  }

  static func list(_ value: Any?) -> [String] {
    switch value {
    case let a as [Any]: return a.map { text($0) }.filter { !$0.isEmpty }
    case let s as String: return [text(s)].filter { !$0.isEmpty }
    default: return []
    }
  }

  /// An XMP property as Exiv2 prints it: a simple value as is, a language alternative as its
  /// first (x-default) text, a bag or sequence as "a, b".
  static func xmp(_ metadata: CGImageMetadata, _ path: String) -> String? {
    guard let tag = CGImageMetadataCopyTagWithPath(metadata, nil, path as CFString) else { return nil }
    return flatten(tag)
  }

  private static func flatten(_ tag: CGImageMetadataTag) -> String? {
    guard let value = CGImageMetadataTagCopyValue(tag) else { return nil }
    if let s = value as? String { return s }
    guard CFGetTypeID(value) == CFArrayGetTypeID(), let array = value as? NSArray else { return nil }
    let items: [CGImageMetadataTag] = array.compactMap { element in
      let object = element as AnyObject
      guard CFGetTypeID(object) == CGImageMetadataTagGetTypeID() else { return nil }
      return (object as! CGImageMetadataTag)
    }
    let texts = items.compactMap { flatten($0) }.map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }.filter { !$0.isEmpty }
    if CGImageMetadataTagGetType(tag) == .alternateText { return texts.first }
    return texts.isEmpty ? nil : texts.joined(separator: ", ")
  }
}

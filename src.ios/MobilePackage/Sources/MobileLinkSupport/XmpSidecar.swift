// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The facts in an XMP sidecar ("IMG_1234.xmp" beside "IMG_1234.HEIC"): where the desktop writes
// what a file lacks and may not be changed in (a HEIC, a PNG, a clip). Its Photos backup puts the
// place and date taken Photos knows there (docs/design/26), and the Location row writes the same
// (meta/write.cpp). Read as text: exif:GPSLatitude / GPSLongitude in XMP's "DDD,MM.mmmmmmk" or
// "DDD,MM,SSk", exif:GPSAltitude as a rational with exif:GPSAltitudeRef, and the date taken as
// exif:DateTimeOriginal, else xmp:CreateDate, else photoshop:DateCreated. Attributes or elements.
import Foundation

public struct XmpSidecar: Equatable, Sendable {
  public var latitude: Double?
  public var longitude: Double?
  public var altitude: Double?
  public var takenAt: Date?

  /// A sidecar is small; one larger than this is not read.
  public static let maxBytes = 256 * 1024

  public init(latitude: Double? = nil, longitude: Double? = nil, altitude: Double? = nil, takenAt: Date? = nil) {
    self.latitude = latitude
    self.longitude = longitude
    self.altitude = altitude
    self.takenAt = takenAt
  }

  /// "IMG_1234.HEIC" -> "IMG_1234.xmp", beside it (the desktop's sidecar_path_for).
  public static func path(for rel: String) -> String {
    let slash = rel.lastIndex(of: "/")
    let nameStart = slash.map { rel.index(after: $0) } ?? rel.startIndex
    if let dot = rel[nameStart...].lastIndex(of: "."), dot > nameStart {
      return String(rel[..<dot]) + ".xmp"
    }
    return rel + ".xmp"
  }

  public static func parse(_ data: Data, timeZone: TimeZone = .current) -> XmpSidecar? {
    guard data.count <= maxBytes, let text = String(data: data, encoding: .utf8) else { return nil }
    var out = XmpSidecar()
    if let lat = value("exif:GPSLatitude", in: text).flatMap(coordinate),
       let lon = value("exif:GPSLongitude", in: text).flatMap(coordinate),
       abs(lat) <= 90, abs(lon) <= 180, !(lat == 0 && lon == 0) {
      out.latitude = lat
      out.longitude = lon
      if let alt = value("exif:GPSAltitude", in: text).flatMap(rational) {
        out.altitude = value("exif:GPSAltitudeRef", in: text) == "1" ? -abs(alt) : alt
      }
    }
    for key in ["exif:DateTimeOriginal", "xmp:CreateDate", "photoshop:DateCreated"] {
      if let stamp = value(key, in: text), let date = xmpDate(stamp, timeZone: timeZone) {
        out.takenAt = date
        break
      }
    }
    return out == XmpSidecar() ? nil : out
  }

  /// `key="value"`, or `<key>value</key>`.
  static func value(_ key: String, in text: String) -> String? {
    if let r = text.range(of: key + "=\"") {
      let rest = text[r.upperBound...]
      if let end = rest.firstIndex(of: "\"") { return String(rest[..<end]).trimmingCharacters(in: .whitespaces) }
    }
    if let open = text.range(of: "<" + key + ">"), let close = text.range(of: "</" + key + ">", range: open.upperBound..<text.endIndex) {
      return String(text[open.upperBound..<close.lowerBound]).trimmingCharacters(in: .whitespacesAndNewlines)
    }
    return nil
  }

  /// "51,45.234000N" or "51,45,14.04N" -> 51.7539; S and W are negative.
  static func coordinate(_ text: String) -> Double? {
    guard let hemi = text.last, "NSEWnsew".contains(hemi) else { return nil }
    let parts = text.dropLast().split(separator: ",").map { Double($0.trimmingCharacters(in: .whitespaces)) }
    guard !parts.isEmpty, parts.allSatisfy({ $0 != nil }) else { return nil }
    let n = parts.map { $0! }
    var degrees = n[0]
    if n.count > 1 { degrees += n[1] / 60 }
    if n.count > 2 { degrees += n[2] / 3600 }
    return "SWsw".contains(hemi) ? -degrees : degrees
  }

  /// "11503/100" -> 115.03; a plain number as it is.
  static func rational(_ text: String) -> Double? {
    let parts = text.split(separator: "/")
    if parts.count == 2, let a = Double(parts[0]), let b = Double(parts[1]), b != 0 { return a / b }
    return Double(text)
  }

  /// "2026-11-16T22:25:01", with or without seconds or a zone. With no zone it is the camera's
  /// clock, read in `timeZone` as an EXIF date is.
  static func xmpDate(_ text: String, timeZone: TimeZone) -> Date? {
    let iso = ISO8601DateFormatter()
    iso.formatOptions = [.withInternetDateTime]
    if let d = iso.date(from: text) { return d }
    iso.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
    if let d = iso.date(from: text) { return d }
    let f = DateFormatter()
    f.locale = Locale(identifier: "en_US_POSIX")
    f.timeZone = timeZone
    for format in ["yyyy-MM-dd'T'HH:mm:ss", "yyyy-MM-dd'T'HH:mm", "yyyy-MM-dd"] {
      f.dateFormat = format
      if let d = f.date(from: text) { return d }
    }
    return nil
  }
}

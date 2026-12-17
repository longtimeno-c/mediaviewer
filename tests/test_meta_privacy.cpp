// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604 "What this file reveals": the classifier, Remove through the writer, and
// the shareable copy (meta/privacy.h, meta/strip.h). Fixtures are built here:
// a camera JPEG with GPS, serials, owner, IPTC place and by-line, an edit
// history naming a folder and a cropped-out thumbnail; an SD PNG with its
// parameters; HEIF-, MP4- and CR3-shaped ISO-BMFF files built box by box.
#include <catch2/catch_test_macros.hpp>

#include <exiv2/exiv2.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "codec/exif.h"
#include "fixtures.h"
#include "io/file.h"
#include "meta/meta.h"
#include "meta/parse.h"
#include "meta/privacy.h"
#include "meta/strip.h"
#include "meta/write.h"

namespace {

namespace fs = std::filesystem;
using mv::meta::copy_container;
using mv::meta::privacy_finding;
using mv::meta::privacy_kind;
using bytes = std::vector<std::uint8_t>;

struct scratch {
  fs::path dir;
  explicit scratch(const std::string& name) {
    static int n = 0;
    dir = fs::temp_directory_path() /
          ("mv_privacy_" + name + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
           "_" + std::to_string(n++));
    fs::create_directories(dir);
  }
  ~scratch() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  [[nodiscard]] std::string put(const std::string& name, const bytes& b) const {
    std::ofstream f(dir / name, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    return (dir / name).string();
  }
};

bytes read_file(const std::string& p) {
  auto b = mv::io::read_all(p);
  return b ? *b : bytes{};
}

bytes image_bytes(Exiv2::Image& image) {
  Exiv2::BasicIo& io = image.io();
  io.open();
  Exiv2::DataBuf buf = io.read(io.size());
  return {buf.c_data(), buf.c_data() + buf.size()};
}

bytes flat_jpeg(std::uint32_t w, std::uint32_t h, std::uint8_t v) {
  bytes rgb(static_cast<std::size_t>(w) * h * 3, v);
  return fixtures::jpeg_rgb(w, h, rgb.data());
}

void add_gps(Exiv2::ExifData& e) {
  e["Exif.GPSInfo.GPSVersionID"] = "2 3 0 0";
  e["Exif.GPSInfo.GPSLatitudeRef"] = "N";
  e["Exif.GPSInfo.GPSLatitude"] = "38/1 47/1 5244/100";
  e["Exif.GPSInfo.GPSLongitudeRef"] = "W";
  e["Exif.GPSInfo.GPSLongitude"] = "9/1 23/1 2652/100";
}

// The camera JPEG: everything #604 lists that a JPEG can carry.
bytes revealing_jpeg(bool cropped_thumbnail) {
  const bytes base = flat_jpeg(128, 96, 128);
  auto image = Exiv2::ImageFactory::open(base.data(), base.size());
  Exiv2::ExifData e;
  e["Exif.Image.Make"] = "Canon";
  e["Exif.Image.Model"] = "Canon EOS R5";
  e["Exif.Image.Artist"] = "Alice Example";
  e["Exif.Image.Copyright"] = "(c) Alice Example";
  e["Exif.Photo.DateTimeOriginal"] = "2024:05:01 14:03:22";
  e["Exif.Photo.BodySerialNumber"] = "012345678901";
  e["Exif.Photo.LensSerialNumber"] = "0000c0ffee";
  e["Exif.Photo.CameraOwnerName"] = "Alice Example";
  e["Exif.Canon.OwnerName"] = "Alice Example";
  e["Exif.Canon.FirmwareVersion"] = "Firmware Version 1.8.2";
  add_gps(e);
  Exiv2::ExifThumb thumb(e);
  // A square, brighter thumbnail of a 4:3 picture: what an editor that
  // cropped the image and left the old thumbnail behind looks like.
  const bytes t = cropped_thumbnail ? flat_jpeg(64, 64, 220) : flat_jpeg(64, 48, 128);
  thumb.setJpegThumbnail(t.data(), t.size());
  image->setExifData(e);
  Exiv2::IptcData iptc;
  iptc["Iptc.Application2.City"] = "Sintra";
  iptc["Iptc.Application2.Byline"] = "Alice Example";
  image->setIptcData(iptc);
  Exiv2::XmpData x;
  x["Xmp.dc.title"] = "Palace";
  Exiv2::XmpTextValue seq;
  seq.setXmpArrayType(Exiv2::XmpValue::xaSeq);
  x.add(Exiv2::XmpKey("Xmp.xmpMM.History"), &seq);
  x["Xmp.xmpMM.History[1]/stEvt:action"] = "saved";
  x["Xmp.xmpMM.History[1]/stEvt:softwareAgent"] = "Adobe Photoshop 25.0 (Macintosh)";
  x["Xmp.xmpMM.History[2]/stEvt:action"] = "converted";
  x["Xmp.xmpMM.History[2]/stEvt:parameters"] = "from /Users/alice/Pictures/Trip/IMG_0001.psd";
  image->setXmpData(x);
  image->writeMetadata();
  return image_bytes(*image);
}

bool has_kind(const std::vector<privacy_finding>& f, privacy_kind k) {
  return std::any_of(f.begin(), f.end(), [&](const privacy_finding& x) { return x.kind == k; });
}
const privacy_finding* find_kind(const std::vector<privacy_finding>& f, privacy_kind k) {
  for (const auto& x : f) {
    if (x.kind == k) return &x;
  }
  return nullptr;
}

// The JPEG's scan data: everything from the first SOS on.
bytes scan_of(const bytes& jpeg) {
  for (std::size_t i = 2; i + 4 < jpeg.size();) {
    if (jpeg[i] != 0xFF) return {};
    if (jpeg[i + 1] == 0xDA) return bytes(jpeg.begin() + static_cast<std::ptrdiff_t>(i), jpeg.end());
    i += 2 + (jpeg[i + 2] << 8 | jpeg[i + 3]);
  }
  return {};
}

// ---- ISO-BMFF builders ----

void be32(bytes& b, std::uint32_t v) {
  for (int i = 3; i >= 0; --i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void be16(bytes& b, std::uint16_t v) {
  b.push_back(static_cast<std::uint8_t>(v >> 8));
  b.push_back(static_cast<std::uint8_t>(v));
}
bytes box(const char* type, const bytes& payload) {
  bytes b;
  be32(b, static_cast<std::uint32_t>(payload.size() + 8));
  b.insert(b.end(), type, type + 4);
  b.insert(b.end(), payload.begin(), payload.end());
  return b;
}
bytes box4(std::uint32_t type, const bytes& payload) {
  bytes b;
  be32(b, static_cast<std::uint32_t>(payload.size() + 8));
  be32(b, type);
  b.insert(b.end(), payload.begin(), payload.end());
  return b;
}
bytes cat(std::initializer_list<bytes> parts) {
  bytes out;
  for (const bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}
bytes text(std::string_view s) { return bytes(s.begin(), s.end()); }

// An EXIF block (TIFF) with GPS, an artist and a body serial.
bytes exif_block() {
  Exiv2::ExifData e;
  e["Exif.Image.Make"] = "Apple";
  e["Exif.Image.Artist"] = "Alice Example";
  e["Exif.Photo.BodySerialNumber"] = "F17ABCDEF";
  add_gps(e);
  Exiv2::Blob blob;
  Exiv2::ExifParser::encode(blob, Exiv2::littleEndian, e);
  return bytes(blob.begin(), blob.end());
}

bytes xmp_packet(const std::string& creator) {
  Exiv2::XmpData x;
  x["Xmp.dc.creator"] = creator;
  x["Xmp.dc.title"] = "Kept";
  std::string p;
  Exiv2::XmpParser::encode(p, x, Exiv2::XmpParser::useCompactFormat, 400);
  return text(p);
}

constexpr std::uint8_t kC2paUuid[16] = {0xD8, 0xFE, 0xC3, 0xD6, 0x1B, 0x0E, 0x48, 0x3C,
                                        0x92, 0x97, 0x58, 0x28, 0x87, 0x7E, 0xC4, 0x81};

bool erase_creator(void*, std::span<std::uint8_t> packet) {
  // The tests' stand-in for Exiv2: blank the creator's name where it is.
  const std::string_view s(reinterpret_cast<const char*>(packet.data()), packet.size());
  const std::size_t at = s.find("Alice Example");
  if (at != std::string_view::npos) std::memset(packet.data() + at, ' ', 13);
  return true;
}

}  // namespace

TEST_CASE("privacy helpers", "[meta][privacy]") {
  using mv::meta::looks_like_generation_parameters;
  using mv::meta::looks_like_path;
  CHECK(looks_like_path("/Users/alice/Pictures/a.psd"));
  CHECK(looks_like_path("from C:\\Users\\bob\\Desktop\\x.tif"));
  CHECK(looks_like_path("\\\\nas\\photos\\2024"));
  CHECK(looks_like_path("file:///home/carol/x.jpg"));
  CHECK_FALSE(looks_like_path("1/250"));
  CHECK_FALSE(looks_like_path("http://ns.adobe.com/xap/1.0/"));
  CHECK_FALSE(looks_like_path("and/or"));
  CHECK(looks_like_generation_parameters("a cat\nNegative prompt: blurry\nSteps: 20, Sampler: Euler a, Seed: 1"));
  CHECK(looks_like_generation_parameters("Steps: 30, Seed: 42"));
  CHECK_FALSE(looks_like_generation_parameters("Steps: 3 to the left"));
  CHECK(mv::meta::private_copy_name("IMG_1.jpg") == "IMG_1 (shareable).jpg");
  CHECK(mv::meta::private_copy_name("noext") == "noext (shareable)");
  CHECK(mv::meta::private_copy_name("a.tar.gz") == "a.tar (shareable).gz");

  const std::uint8_t jpeg[] = {0xFF, 0xD8, 0xFF, 0xE1};
  CHECK(mv::meta::sniff_container(jpeg) == copy_container::jpeg);
  bytes heic = cat({box("ftyp", text("heic\0\0\0\0mif1"))});
  CHECK(mv::meta::sniff_container(heic) == copy_container::heif);
  bytes cr3 = cat({box("ftyp", text("crx \0\0\0\1crx "))});
  CHECK(mv::meta::sniff_container(cr3) == copy_container::cr3);
  bytes mov = cat({box("ftyp", text("qt  \0\0\0\0qt  "))});
  CHECK(mv::meta::sniff_container(mov) == copy_container::clip);
  const std::uint8_t tiff[] = {'I', 'I', 42, 0, 8, 0, 0, 0};
  CHECK(mv::meta::sniff_container(tiff) == copy_container::tiff);
  const std::uint8_t gif[] = {'G', 'I', 'F', '8', '9', 'a'};
  CHECK(mv::meta::sniff_container(gif) == copy_container::none);
}

TEST_CASE("privacy findings from rows", "[meta][privacy]") {
  mv::meta::metadata m;
  const auto row = [&](mv::meta::origin o, const char* key, const char* value, const char* group = "") {
    mv::meta::property p;
    p.space = o;
    p.raw_tag = key;
    p.value = p.raw = value;
    p.group = group;
    m.properties.push_back(p);
  };
  using mv::meta::origin;
  row(origin::png_text, "PNG.tEXt.parameters",
      "a lighthouse at dusk\nNegative prompt: text\nSteps: 28, Sampler: DPM++ 2M, Seed: 77");
  row(origin::png_text, "PNG.tEXt.Software", "AUTOMATIC1111");
  row(origin::c2pa, "C2PA.signature.subject", "OpenAI (ChatGPT signer)");
  row(origin::xmp_raw, "Xmp.xmpMM.Ingredients[1]/stRef:filePath", "/Users/alice/Desktop/base.png");
  row(origin::container, "Format.com.apple.quicktime.location.ISO6709", "+38.7979-009.3907/");
  row(origin::exif, "Exif.Nikon3.SerialNumber", "6012345");
  m.s.gps = "38.79790\xC2\xB0 N, 9.39070\xC2\xB0 W";
  m.route = {{1, 2, {}}, {1, 3, {}}};

  const auto png = mv::meta::privacy_findings(m, copy_container::png);
  const privacy_finding* prompt = find_kind(png, privacy_kind::ai_prompt);
  REQUIRE(prompt != nullptr);
  CHECK(prompt->value.rfind("a lighthouse at dusk", 0) == 0);
  CHECK(prompt->source == "PNG text");
  CHECK(prompt->copy_drops);
  CHECK_FALSE(prompt->removable);
  const privacy_finding* signer = find_kind(png, privacy_kind::c2pa_signer);
  REQUIRE(signer != nullptr);
  CHECK(signer->value == "OpenAI (ChatGPT signer)");
  CHECK(signer->copy_drops);
  // A raw XMP row Exiv2 did not list cannot be erased through Exiv2: shown, not offered.
  const privacy_finding* path = find_kind(png, privacy_kind::file_paths);
  REQUIRE(path != nullptr);
  CHECK(path->value == "/Users/alice/Desktop/base.png");
  CHECK_FALSE(path->copy_drops);
  CHECK(find_kind(png, privacy_kind::edit_history) != nullptr);
  const privacy_finding* where = find_kind(png, privacy_kind::location);
  REQUIRE(where != nullptr);
  CHECK(where->value == m.s.gps);
  CHECK_FALSE(where->copy_drops);  // a clip's tag in a PNG: not a PNG's to drop
  const privacy_finding* route = find_kind(png, privacy_kind::route);
  REQUIRE(route != nullptr);
  CHECK(route->value == "2 positions in the clip's telemetry");
  CHECK_FALSE(route->copy_drops);
  const privacy_finding* note = find_kind(png, privacy_kind::maker_note);
  REQUIRE(note != nullptr);
  CHECK(note->source == "maker note");

  const auto clip = mv::meta::privacy_findings(m, copy_container::clip);
  CHECK(find_kind(clip, privacy_kind::location)->copy_drops);
  CHECK_FALSE(find_kind(clip, privacy_kind::ai_prompt)->copy_drops);

  // Kind order is the strip's order; the table is one finding a line.
  for (std::size_t i = 1; i < png.size(); ++i) CHECK(png[i - 1].kind < png[i].kind);
  const std::string table = mv::meta::privacy_table(png);
  CHECK(std::count(table.begin(), table.end(), '\n') == static_cast<long>(png.size()));
  CHECK(table.find("12\tContent Credentials signer\tOpenAI (ChatGPT signer)\tContent Credentials\tc\n") !=
        std::string::npos);
  CHECK(table.find("a lighthouse at dusk Negative prompt") != std::string::npos);  // newlines flattened

  // Nothing to say: nothing listed.
  CHECK(mv::meta::privacy_findings(mv::meta::metadata{}, copy_container::jpeg).empty());

  // A lens with no serial writes zeros (a real Lightroom export): not a finding.
  mv::meta::metadata zero;
  mv::meta::property lens;
  lens.space = origin::exif;
  lens.raw_tag = "Exif.Photo.LensSerialNumber";
  lens.value = lens.raw = "0000000000";
  zero.properties.push_back(lens);
  CHECK(mv::meta::privacy_findings(zero, copy_container::jpeg).empty());
}

TEST_CASE("privacy: a camera JPEG lists what it reveals", "[meta][privacy]") {
  scratch s("jpeg");
  const std::string path = s.put("IMG_0001.jpg", revealing_jpeg(true));
  auto m = mv::meta::read(path);
  REQUIRE(m);
  const auto f = mv::meta::privacy_scan(path, *m);
  for (privacy_kind k : {privacy_kind::location, privacy_kind::place_names, privacy_kind::owner,
                         privacy_kind::creator, privacy_kind::copyright, privacy_kind::camera_serial,
                         privacy_kind::lens_serial, privacy_kind::maker_note, privacy_kind::file_paths,
                         privacy_kind::edit_history, privacy_kind::thumbnail}) {
    INFO("kind " << static_cast<int>(k));
    CHECK(has_kind(f, k));
  }
  CHECK_FALSE(has_kind(f, privacy_kind::ai_prompt));
  CHECK_FALSE(has_kind(f, privacy_kind::c2pa_signer));
  CHECK(find_kind(f, privacy_kind::camera_serial)->value == "012345678901");
  CHECK(find_kind(f, privacy_kind::edit_history)->value == "2 steps, Adobe Photoshop 25.0 (Macintosh)");
  CHECK(find_kind(f, privacy_kind::file_paths)->value == "from /Users/alice/Pictures/Trip/IMG_0001.psd");
  const privacy_finding* creator = find_kind(f, privacy_kind::creator);
  CHECK(creator->source.find("EXIF") != std::string::npos);
  CHECK(creator->source.find("IPTC") != std::string::npos);
  // A plain JPEG is written in place: the writer's tags are removable; the
  // maker note and the thumbnail only by a copy.
  CHECK(find_kind(f, privacy_kind::location)->removable);
  CHECK(find_kind(f, privacy_kind::camera_serial)->removable);
  CHECK(find_kind(f, privacy_kind::edit_history)->removable);
  CHECK_FALSE(find_kind(f, privacy_kind::maker_note)->removable);
  CHECK_FALSE(find_kind(f, privacy_kind::thumbnail)->removable);
  for (const auto& x : f) {
    INFO("kind " << static_cast<int>(x.kind));
    CHECK(x.copy_drops);
  }

  // A thumbnail of the same picture is not a finding.
  const std::string same = s.put("same.jpg", revealing_jpeg(false));
  auto ms = mv::meta::read(same);
  REQUIRE(ms);
  CHECK_FALSE(mv::meta::thumbnail_finding(same, *ms).has_value());

  // A night shot's 3:2 picture with the 160x120 thumbnail cameras pad with
  // black bands: its own dark edges are not bars, and it is not a finding
  // (found on a real Sony JPEG). A dark ramp, so it is not flat.
  const auto night = [](std::uint32_t w, std::uint32_t h, std::uint32_t band) {
    bytes rgb(static_cast<std::size_t>(w) * h * 3, 0);
    for (std::uint32_t y = band; y < h - band; ++y) {
      for (std::uint32_t x = 0; x < w; ++x) {
        const auto v = static_cast<std::uint8_t>(4 + 40 * x / w + 30 * (y - band) / (h - 2 * band));
        for (int c = 0; c < 3; ++c) rgb[(static_cast<std::size_t>(y) * w + x) * 3 + c] = v;
      }
    }
    return fixtures::jpeg_rgb(w, h, rgb.data());
  };
  const bytes pic = night(240, 160, 0);
  auto image = Exiv2::ImageFactory::open(pic.data(), pic.size());
  Exiv2::ExifData e;
  e["Exif.Image.Make"] = "SONY";
  Exiv2::ExifThumb thumb(e);
  const bytes t = night(160, 120, 7);
  thumb.setJpegThumbnail(t.data(), t.size());
  image->setExifData(e);
  image->writeMetadata();
  const std::string dark = s.put("DSC00001.JPG", image_bytes(*image));
  auto md = mv::meta::read(dark);
  REQUIRE(md);
  CHECK_FALSE(mv::meta::thumbnail_finding(dark, *md).has_value());
}

TEST_CASE("privacy: Remove goes through the writer in place", "[meta][privacy]") {
  scratch s("remove");
  const std::string path = s.put("IMG_0002.jpg", revealing_jpeg(true));
  const bytes scan_before = scan_of(read_file(path));
  auto m = mv::meta::read(path);
  REQUIRE(m);
  const auto f = mv::meta::privacy_scan(path, *m);
  const auto fields = mv::meta::privacy_removal(*m, f);
  CHECK(fields.location.k == mv::meta::change<mv::meta::geo_point>::kind::clear);
  REQUIRE_FALSE(fields.tags.empty());
  auto w = mv::meta::write(path, fields);  // the writer's own post-write check runs here
  REQUIRE(w);
  CHECK(w->target == mv::meta::write_target::in_file);
  CHECK(scan_of(read_file(path)) == scan_before);
  auto after = mv::meta::read(path);
  REQUIRE(after);
  const auto left = mv::meta::privacy_findings(*after, copy_container::jpeg);
  for (const auto& x : f) {
    if (!x.removable) continue;
    INFO("kind " << static_cast<int>(x.kind));
    CHECK_FALSE(has_kind(left, x.kind));
  }
  CHECK(has_kind(left, privacy_kind::maker_note));  // Remove never reaches the maker note
  CHECK(after->s.camera == "Canon EOS R5");
}

TEST_CASE("privacy: the shareable copy of a JPEG", "[meta][privacy]") {
  scratch s("copy");
  const bytes original = revealing_jpeg(true);
  const std::string path = s.put("IMG_0003.jpg", original);
  auto m = mv::meta::read(path);
  REQUIRE(m);
  const auto f = mv::meta::privacy_scan(path, *m);
  auto c = mv::meta::save_private_copy(path, *m, f);
  REQUIRE(c);
  CHECK(fs::path(c->path).filename() == "IMG_0003 (shareable).jpg");
  CHECK(read_file(path) == original);  // the original is never written
  const bytes copy = read_file(c->path);
  CHECK(copy.size() == original.size());  // nothing moved
  CHECK(scan_of(copy) == scan_of(original));
  auto again = mv::meta::read(c->path);
  REQUIRE(again);
  CHECK(mv::meta::privacy_scan(c->path, *again).empty());
  CHECK(again->s.camera == "Canon EOS R5");
  CHECK(again->s.date_taken == "2024-05-01 14:03:22");
  bool title = false;
  for (const auto& p : again->properties) title = title || (p.raw_tag == "Xmp.dc.title" && p.value.find("Palace") != std::string::npos);
  CHECK(title);
  CHECK(c->dropped.size() == f.size());
  CHECK(mv::meta::describe_private_copy(*c).rfind("Saved IMG_0003 (shareable).jpg without the location, ", 0) == 0);

  // A second copy does not overwrite the first.
  auto c2 = mv::meta::save_private_copy(path, *m, f);
  REQUIRE(c2);
  CHECK(fs::path(c2->path).filename() == "IMG_0003 (shareable) (2).jpg");

  // Just the location: the rest stays.
  std::vector<privacy_finding> only;
  only.push_back(*find_kind(f, privacy_kind::location));
  auto c3 = mv::meta::save_private_copy(path, *m, only);
  REQUIRE(c3);
  auto m3 = mv::meta::read(c3->path);
  REQUIRE(m3);
  const auto left = mv::meta::privacy_findings(*m3, copy_container::jpeg);
  CHECK_FALSE(has_kind(left, privacy_kind::location));
  CHECK(has_kind(left, privacy_kind::camera_serial));
  CHECK(mv::meta::describe_private_copy(*c3) == "Saved IMG_0003 (shareable) (3).jpg without the location");

  // Nothing a copy can drop: refused, nothing written.
  CHECK(mv::meta::save_private_copy(path, *m, {}).error() == mv::status::invalid_arg);
}

TEST_CASE("privacy: the shareable copy of an SD PNG", "[meta][privacy]") {
  scratch s("png");
  std::vector<std::uint8_t> rgba(32 * 32 * 4, 90);
  bytes png = fixtures::png_rgba(32, 32, rgba.data());
  // Insert tEXt parameters and an eXIf with GPS before IEND.
  const auto chunk = [](const char* type, const bytes& data) {
    bytes c;
    be32(c, static_cast<std::uint32_t>(data.size()));
    c.insert(c.end(), type, type + 4);
    c.insert(c.end(), data.begin(), data.end());
    be32(c, mv::meta::strip::crc32(std::span<const std::uint8_t>(c).subspan(4)));
    return c;
  };
  bytes params = text("parameters");
  params.push_back(0);
  const bytes p2 = text("a red fox in snow\nNegative prompt: blurry\nSteps: 20, Sampler: Euler a, Seed: 1234");
  params.insert(params.end(), p2.begin(), p2.end());
  const bytes exif = exif_block();
  const std::size_t iend = png.size() - 12;
  const bytes idat_before(png.begin() + 8, png.begin() + static_cast<std::ptrdiff_t>(iend));
  png.insert(png.begin() + static_cast<std::ptrdiff_t>(iend), {});
  bytes extra = cat({chunk("tEXt", params), chunk("eXIf", exif)});
  png.insert(png.begin() + static_cast<std::ptrdiff_t>(iend), extra.begin(), extra.end());
  const std::string path = s.put("00012-1234.png", png);

  auto m = mv::meta::read(path);
  REQUIRE(m);
  const auto f = mv::meta::privacy_scan(path, *m);
  REQUIRE(has_kind(f, privacy_kind::ai_prompt));
  REQUIRE(has_kind(f, privacy_kind::location));
  REQUIRE(has_kind(f, privacy_kind::creator));
  REQUIRE(has_kind(f, privacy_kind::camera_serial));
  CHECK(find_kind(f, privacy_kind::ai_prompt)->value.rfind("a red fox in snow", 0) == 0);
  for (const auto& x : f) CHECK_FALSE(x.removable);  // a PNG is written through its sidecar

  auto c = mv::meta::save_private_copy(path, *m, f);
  REQUIRE(c);
  const bytes copy = read_file(c->path);
  CHECK(copy.size() < png.size());  // the text chunk is left out
  // The image chunks are the same bytes.
  CHECK(std::search(copy.begin(), copy.end(), idat_before.begin(), idat_before.end()) != copy.end());
  auto again = mv::meta::read(c->path);
  REQUIRE(again);
  CHECK(mv::meta::privacy_scan(c->path, *again).empty());
  CHECK(again->s.width == 32);
}

TEST_CASE("strip: EXIF blocks", "[meta][privacy][strip]") {
  bytes block = exif_block();
  REQUIRE(mv::codec::exif_has_gps(block));
  mv::meta::strip::plan p;
  p.gps = true;
  p.tags = {0x013B, 0xA431};  // Artist, BodySerialNumber
  mv::meta::strip::report r;
  const std::size_t size = block.size();
  mv::meta::strip::strip_tiff(block, p, false, r);
  CHECK(block.size() == size);
  CHECK_FALSE(r.damaged);
  CHECK(r.entries_removed == 3);
  CHECK_FALSE(mv::codec::exif_has_gps(block));
  Exiv2::ExifData e;
  Exiv2::ExifParser::decode(e, block.data(), block.size());
  CHECK(e.findKey(Exiv2::ExifKey("Exif.Image.Artist")) == e.end());
  CHECK(e.findKey(Exiv2::ExifKey("Exif.Photo.BodySerialNumber")) == e.end());
  CHECK(e["Exif.Image.Make"].toString() == "Apple");
  const std::string_view s(reinterpret_cast<const char*>(block.data()), block.size());
  CHECK(s.find("Alice Example") == std::string_view::npos);  // the bytes are gone, not just unlinked
  CHECK(s.find("F17ABCDEF") == std::string_view::npos);

  // Damaged blocks are walked safely.
  for (std::size_t n : {0u, 4u, 8u, 12u, 30u}) {
    bytes cut(exif_block().begin(), exif_block().begin() + static_cast<std::ptrdiff_t>(std::min(n, exif_block().size())));
    mv::meta::strip::report rr;
    mv::meta::strip::strip_tiff(cut, p, false, rr);
  }
}

TEST_CASE("strip: a HEIF's Exif and XMP items", "[meta][privacy][strip]") {
  const bytes exif = cat({bytes{0, 0, 0, 0}, exif_block()});
  const bytes xmp = xmp_packet("Alice Example");
  // infe v2: id, protection, type[, name, content type]
  bytes infe1 = {2, 0, 0, 0};
  be16(infe1, 1);
  be16(infe1, 0);
  infe1.insert(infe1.end(), {'E', 'x', 'i', 'f'});
  infe1.push_back(0);
  bytes infe2 = {2, 0, 0, 0};
  be16(infe2, 2);
  be16(infe2, 0);
  infe2.insert(infe2.end(), {'m', 'i', 'm', 'e'});
  infe2.push_back(0);
  const bytes ct = text("application/rdf+xml");
  infe2.insert(infe2.end(), ct.begin(), ct.end());
  infe2.push_back(0);
  bytes iinf = {0, 0, 0, 0};
  be16(iinf, 2);
  iinf = cat({iinf, box("infe", infe1), box("infe", infe2)});
  const bytes ftyp = box("ftyp", text("heic\0\0\0\0mif1heic"));
  // iloc v0: offset 4, length 4, base 0; offsets filled in once the layout is known.
  const auto make_iloc = [&](std::uint32_t exif_at, std::uint32_t xmp_at) {
    bytes l = {0, 0, 0, 0, 0x44, 0x00};
    be16(l, 2);
    be16(l, 1);
    be16(l, 0);
    be16(l, 1);
    be32(l, exif_at);
    be32(l, static_cast<std::uint32_t>(exif.size()));
    be16(l, 2);
    be16(l, 0);
    be16(l, 1);
    be32(l, xmp_at);
    be32(l, static_cast<std::uint32_t>(xmp.size()));
    return l;
  };
  const auto make_meta = [&](std::uint32_t a, std::uint32_t b) {
    return box("meta", cat({bytes{0, 0, 0, 0}, box("hdlr", bytes(24, 0)), box("iinf", iinf), box("iloc", make_iloc(a, b))}));
  };
  const std::size_t head = ftyp.size() + make_meta(0, 0).size() + 8;
  const auto exif_at = static_cast<std::uint32_t>(head);
  const auto xmp_at = static_cast<std::uint32_t>(head + exif.size());
  bytes file = cat({ftyp, make_meta(exif_at, xmp_at), box("mdat", cat({exif, xmp}))});
  const bytes c2pa = box("uuid", cat({bytes(kC2paUuid, kC2paUuid + 16), text("store: signed by OpenAI")}));
  file = cat({file, c2pa});

  mv::meta::strip::plan p;
  p.gps = true;
  p.tags = {0x013B};
  p.c2pa = true;
  p.xmp = &erase_creator;
  std::vector<mv::meta::strip::patch> patches;
  mv::meta::strip::report r;
  mv::meta::parse::memory_source src(file);
  mv::meta::strip::plan_bmff(src, p, patches, r);
  CHECK_FALSE(r.damaged);
  CHECK(r.exif_blocks == 1);
  CHECK(r.xmp_packets == 1);
  CHECK(r.c2pa_stores == 1);
  bytes out = file;
  REQUIRE(mv::meta::strip::apply_patches(out, patches));
  CHECK(out.size() == file.size());
  const std::string_view s(reinterpret_cast<const char*>(out.data()), out.size());
  CHECK(s.find("Alice Example") == std::string_view::npos);
  CHECK(s.find("signed by OpenAI") == std::string_view::npos);
  CHECK(s.find("F17ABCDEF") != std::string_view::npos);  // not asked for: kept
  const std::span<const std::uint8_t> tiff(out.data() + exif_at + 4, exif.size() - 4);
  CHECK_FALSE(mv::codec::exif_has_gps(tiff));
  // The header boxes did not move.
  CHECK(std::equal(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(head), file.begin()));
}

TEST_CASE("strip: a clip's location and author", "[meta][privacy][strip]") {
  const bytes xyz = box4(0xA978797Au, cat({bytes{0, 18, 0x15, 0xC7}, text("+38.7979-009.3907/")}));
  const bytes aut = box4(0xA9617574u, cat({bytes{0, 5, 0x15, 0xC7}, text("Alice")}));
  const bytes udta = box("udta", cat({xyz, aut}));
  bytes keys = {0, 0, 0, 0};
  be32(keys, 2);
  const auto key = [](std::string_view name) { return box("mdta", text(name)); };
  keys = cat({keys, key("com.apple.quicktime.location.ISO6709"), key("com.apple.quicktime.make")});
  const auto item = [](std::uint32_t index, std::string_view value) {
    bytes d = {0, 0, 0, 1, 0, 0, 0, 0};
    d.insert(d.end(), value.begin(), value.end());
    return box4(index, box("data", d));
  };
  const bytes ilst = box("ilst", cat({item(1, "+38.7979-009.3907+010.000/"), item(2, "Apple")}));
  const bytes meta = box("meta", cat({box("hdlr", bytes(25, 0)), box("keys", keys), ilst}));
  const bytes moov = box("moov", cat({box("mvhd", bytes(100, 0)), udta, meta}));
  const bytes file = cat({box("ftyp", text("qt  \0\0\0\0qt  ")), box("mdat", bytes(64, 7)), moov});

  mv::meta::strip::plan p;
  p.clip_location = true;
  p.clip_people = true;
  std::vector<mv::meta::strip::patch> patches;
  mv::meta::strip::report r;
  mv::meta::parse::memory_source src(file);
  mv::meta::strip::plan_bmff(src, p, patches, r);
  CHECK(r.clip_items == 3);
  bytes out = file;
  REQUIRE(mv::meta::strip::apply_patches(out, patches));
  const std::string_view s(reinterpret_cast<const char*>(out.data()), out.size());
  CHECK(s.find("+38.7979") == std::string_view::npos);
  CHECK(s.find("Alice") == std::string_view::npos);
  CHECK(s.find("Apple") != std::string_view::npos);
  CHECK(std::count(out.begin(), out.end(), 'f') >= 3);
  CHECK(s.find("free") != std::string_view::npos);
}

TEST_CASE("strip: a CR3's CMT blocks", "[meta][privacy][strip]") {
  Exiv2::ExifData gps;
  add_gps(gps);
  Exiv2::Blob g;
  Exiv2::ExifParser::encode(g, Exiv2::littleEndian, gps);
  const bytes cmt1 = exif_block();
  constexpr std::uint8_t kCanon[16] = {0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0,
                                       0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48};
  const bytes canon = box("uuid", cat({bytes(kCanon, kCanon + 16), box("CMT1", cmt1), box("CMT4", bytes(g.begin(), g.end()))}));
  const bytes file = cat({box("ftyp", text("crx \0\0\0\1crx isom")), box("moov", canon), box("mdat", bytes(32, 1))});
  mv::meta::strip::plan p;
  p.gps = true;
  p.tags = {0x013B};
  std::vector<mv::meta::strip::patch> patches;
  mv::meta::strip::report r;
  mv::meta::parse::memory_source src(file);
  mv::meta::strip::plan_bmff(src, p, patches, r);
  bytes out = file;
  REQUIRE(mv::meta::strip::apply_patches(out, patches));
  const std::string_view s(reinterpret_cast<const char*>(out.data()), out.size());
  CHECK(s.find("Alice Example") == std::string_view::npos);
  CHECK(r.exif_blocks == 2);
  CHECK(r.entries_removed >= 2);
}

TEST_CASE("strip: JPEG APP11 and damaged files", "[meta][privacy][strip]") {
  bytes jpeg = flat_jpeg(16, 16, 50);
  // An APP11 JUMBF packet after SOI.
  bytes seg = {0xFF, 0xEB, 0, 0, 'J', 'P', 0, 1, 0, 0, 0, 1, 0, 0, 0, 40, 'j', 'u', 'm', 'b'};
  const bytes body = text("c2pa manifest: signed by OpenAI");
  seg.insert(seg.end(), body.begin(), body.end());
  seg[2] = static_cast<std::uint8_t>((seg.size() - 2) >> 8);
  seg[3] = static_cast<std::uint8_t>(seg.size() - 2);
  jpeg.insert(jpeg.begin() + 2, seg.begin(), seg.end());
  const bytes scan = scan_of(jpeg);
  mv::meta::strip::plan p;
  p.c2pa = true;
  mv::meta::strip::report r;
  mv::meta::strip::strip_jpeg(jpeg, p, r);
  CHECK(r.c2pa_stores == 1);
  const std::string_view s(reinterpret_cast<const char*>(jpeg.data()), jpeg.size());
  CHECK(s.find("OpenAI") == std::string_view::npos);
  CHECK(scan_of(jpeg) == scan);

  for (std::size_t n = 0; n < 64; n += 7) {
    bytes cut(jpeg.begin(), jpeg.begin() + static_cast<std::ptrdiff_t>(n));
    mv::meta::strip::report rr;
    mv::meta::strip::strip_jpeg(cut, p, rr);
    std::vector<std::uint8_t> out;
    mv::meta::strip::report rp;
    CHECK_FALSE(mv::meta::strip::strip_png(cut, p, out, rp));
  }
}

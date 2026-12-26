// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 9 verify (docs/design/10): a JPEG with EXIF, a PNG with XMP, a HEIC and an MP4
// all populate; missing metadata renders as empty fields, never an error.
// Fixtures are built in the test — nothing here needs a corpus.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <exiv2/exiv2.hpp>
#include <sqlite3.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "fixtures.h"
#include "meta/af.h"
#include "meta/geotag.h"
#include "meta/meta.h"
#include "meta/meta_cache.h"
#include "meta/search.h"
#include "meta/tables.h"
#include "edit/edit_stack.h"
#include "shell/af_focus.h"

namespace {

namespace fs = std::filesystem;

struct temp_file {
  fs::path path;
  explicit temp_file(const std::string& name) {
    path = fs::temp_directory_path() / ("mv_meta_test_" + name);
  }
  ~temp_file() {
    std::error_code ec;
    fs::remove(path, ec);
  }
  [[nodiscard]] std::string utf8() const { return path.string(); }
  void write(const std::vector<std::uint8_t>& bytes) const {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
};

std::vector<std::uint8_t> flat_rgb(std::uint32_t w, std::uint32_t h) {
  return std::vector<std::uint8_t>(static_cast<std::size_t>(w) * h * 3, 128);
}

std::vector<std::uint8_t> bytes_of(Exiv2::Image& image) {
  Exiv2::BasicIo& io = image.io();
  io.open();
  Exiv2::DataBuf buf = io.read(io.size());
  return {buf.c_data(), buf.c_data() + buf.size()};
}

// A real JPEG carrying real EXIF, written the way a camera would.
std::vector<std::uint8_t> jpeg_with_exif() {
  auto rgb = flat_rgb(64, 48);
  auto jpeg = fixtures::jpeg_rgb(64, 48, rgb.data());
  auto image = Exiv2::ImageFactory::open(jpeg.data(), jpeg.size());
  Exiv2::ExifData exif;
  exif["Exif.Image.Make"] = "Canon";
  exif["Exif.Image.Model"] = "Canon EOS R5";
  exif["Exif.Image.Orientation"] = uint16_t{6};
  exif["Exif.Photo.DateTimeOriginal"] = "2024:05:01 14:03:22";
  exif["Exif.Photo.ExposureTime"] = Exiv2::URational(1, 250);
  exif["Exif.Photo.FNumber"] = Exiv2::URational(28, 10);
  exif["Exif.Photo.ISOSpeedRatings"] = uint16_t{400};
  exif["Exif.Photo.FocalLength"] = Exiv2::URational(85, 1);
  exif["Exif.Photo.LensModel"] = "RF85mm F1.2 L USM";
  exif["Exif.Photo.SubjectArea"] = "32 24 16 12";
  exif["Exif.GPSInfo.GPSLatitudeRef"] = "N";
  exif["Exif.GPSInfo.GPSLatitude"] = "48/1 51/1 3012/100";
  exif["Exif.GPSInfo.GPSLongitudeRef"] = "E";
  exif["Exif.GPSInfo.GPSLongitude"] = "2/1 17/1 4012/100";
  image->setExifData(exif);
  image->writeMetadata();
  return bytes_of(*image);
}

std::vector<std::uint8_t> png_with_xmp() {
  std::vector<std::uint8_t> rgba(16 * 16 * 4, 200);
  auto png = fixtures::png_rgba(16, 16, rgba.data());
  auto image = Exiv2::ImageFactory::open(png.data(), png.size());
  Exiv2::XmpData xmp;
  xmp["Xmp.dc.creator"] = "Test Author";
  xmp["Xmp.xmp.CreateDate"] = "2023-12-24T18:30:00";
  xmp["Xmp.xmp.Rating"] = "4";
  image->setXmpData(xmp);
  image->writeMetadata();
  return bytes_of(*image);
}

const mv::meta::property* find_tag(const mv::meta::metadata& m, const char* raw_tag) {
  for (const auto& p : m.properties) {
    if (p.raw_tag == raw_tag) return &p;
  }
  return nullptr;
}

// A real (tiny) MP4: ten grey MPEG-4 frames at 30 fps and one AAC packet, made
// with FFmpeg's built-in encoders and muxer — no external clip, no corpus.
bool encode_into(AVFormatContext* oc, AVCodecContext* enc, AVStream* st, AVFrame* frame) {
  if (avcodec_send_frame(enc, frame) < 0) return false;
  AVPacket* pkt = av_packet_alloc();
  bool ok = true;
  for (;;) {
    const int r = avcodec_receive_packet(enc, pkt);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
    if (r < 0) {
      ok = false;
      break;
    }
    av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
    pkt->stream_index = st->index;
    if (av_interleaved_write_frame(oc, pkt) < 0) ok = false;
  }
  av_packet_free(&pkt);
  return ok;
}

// `quicktime_date`: also written as QuickTime's com.apple.quicktime.creationdate, as an iPhone does
// beside creation_time (the same moment in UTC).
bool write_mp4(const std::string& path, const char* muxer = "mp4", const char* quicktime_date = nullptr,
               int rotate_deg = 0) {
  AVFormatContext* oc = nullptr;
  if (avformat_alloc_output_context2(&oc, nullptr, muxer, path.c_str()) < 0) return false;
  const AVCodec* vcodec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
  const AVCodec* acodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
  if (!vcodec || !acodec) return false;

  AVStream* vs = avformat_new_stream(oc, nullptr);
  AVCodecContext* venc = avcodec_alloc_context3(vcodec);
  venc->width = 320;
  venc->height = 180;
  venc->pix_fmt = AV_PIX_FMT_YUV420P;
  venc->time_base = {1, 30};
  venc->framerate = {30, 1};
  venc->gop_size = 10;
  venc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

  AVStream* as = avformat_new_stream(oc, nullptr);
  AVCodecContext* aenc = avcodec_alloc_context3(acodec);
  aenc->sample_fmt = AV_SAMPLE_FMT_FLTP;
  aenc->sample_rate = 44100;
  av_channel_layout_default(&aenc->ch_layout, 2);
  aenc->time_base = {1, 44100};
  aenc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

  bool ok = avcodec_open2(venc, vcodec, nullptr) >= 0 && avcodec_open2(aenc, acodec, nullptr) >= 0 &&
            avcodec_parameters_from_context(vs->codecpar, venc) >= 0 &&
            avcodec_parameters_from_context(as->codecpar, aenc) >= 0;
  vs->time_base = venc->time_base;
  as->time_base = aenc->time_base;
  av_dict_set(&oc->metadata, "title", "Fixture clip", 0);
  av_dict_set(&oc->metadata, "creation_time", "2024-05-01T14:03:22.000000Z", 0);
  av_dict_set(&as->metadata, "language", "eng", 0);
  if (rotate_deg != 0) {
    // A phone's portrait clip: coded landscape, turned by its display matrix.
    AVPacketSideData* sd = av_packet_side_data_new(&vs->codecpar->coded_side_data, &vs->codecpar->nb_coded_side_data,
                                                   AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(int32_t), 0);
    ok = ok && sd != nullptr;
    if (sd) av_display_rotation_set(reinterpret_cast<int32_t*>(sd->data), rotate_deg);
  }
  AVDictionary* mux = nullptr;
  if (quicktime_date) {
    av_dict_set(&oc->metadata, "com.apple.quicktime.creationdate", quicktime_date, 0);
    av_dict_set(&mux, "movflags", "use_metadata_tags", 0);  // keeps keys the muxer has no atom for
  }
  ok = ok && avio_open(&oc->pb, path.c_str(), AVIO_FLAG_WRITE) >= 0 &&
       avformat_write_header(oc, &mux) >= 0;
  av_dict_free(&mux);

  if (ok) {
    AVFrame* vf = av_frame_alloc();
    vf->format = venc->pix_fmt;
    vf->width = venc->width;
    vf->height = venc->height;
    ok = av_frame_get_buffer(vf, 0) >= 0;
    for (int i = 0; ok && i < 10; ++i) {
      av_frame_make_writable(vf);
      for (int y = 0; y < vf->height; ++y) std::memset(vf->data[0] + y * vf->linesize[0], 128, static_cast<size_t>(vf->width));
      for (int y = 0; y < vf->height / 2; ++y) {
        std::memset(vf->data[1] + y * vf->linesize[1], 128, static_cast<size_t>(vf->width / 2));
        std::memset(vf->data[2] + y * vf->linesize[2], 128, static_cast<size_t>(vf->width / 2));
      }
      vf->pts = i;
      ok = encode_into(oc, venc, vs, vf);
    }
    ok = ok && encode_into(oc, venc, vs, nullptr);
    av_frame_free(&vf);

    AVFrame* af = av_frame_alloc();
    af->format = aenc->sample_fmt;
    af->nb_samples = aenc->frame_size;
    av_channel_layout_copy(&af->ch_layout, &aenc->ch_layout);
    ok = ok && av_frame_get_buffer(af, 0) >= 0;
    for (int i = 0; ok && i < 2; ++i) {
      av_frame_make_writable(af);
      for (int c = 0; c < 2; ++c) std::memset(af->data[c], 0, static_cast<size_t>(af->nb_samples) * sizeof(float));
      af->pts = static_cast<int64_t>(i) * af->nb_samples;
      ok = encode_into(oc, aenc, as, af);
    }
    ok = ok && encode_into(oc, aenc, as, nullptr);
    av_frame_free(&af);
    ok = ok && av_write_trailer(oc) >= 0;
  }
  if (oc->pb) avio_closep(&oc->pb);
  avcodec_free_context(&venc);
  avcodec_free_context(&aenc);
  avformat_free_context(oc);
  return ok;
}

}  // namespace

TEST_CASE("a JPEG with EXIF fills the summary card", "[meta]") {
  temp_file f("exif.jpg");
  f.write(jpeg_with_exif());
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  const auto& s = m->s;
  CHECK(s.width == 64);
  CHECK(s.height == 48);
  CHECK(s.format == "JPEG");
  CHECK(s.camera == "Canon EOS R5");  // "Canon Canon EOS R5" would be the bug
  CHECK(s.lens == "RF85mm F1.2 L USM");
  CHECK(s.exposure == "1/250 s");
  CHECK(s.aperture == "f/2.8");
  CHECK(s.iso == "ISO 400");
  CHECK(s.focal_length == "85 mm");
  CHECK(s.date_taken == "2024-05-01 14:03:22");
  CHECK(s.date_taken_key == *mv::meta::parse_date_key("2024-05-01T14:03:22"));
  CHECK(s.orientation == 6);
  CHECK(s.gps == "48.85837\xC2\xB0 N, 2.29448\xC2\xB0 E");
  CHECK(s.file_size > 0);
  CHECK_FALSE(m->is_clip);
  // From PR 10 the JPEG decoder applies EXIF orientation on the display path
  // (codec/orient.h), so AF quads are rotated by it too.
  CHECK(m->display_orientation == 6);
}

// docs/design/17 "Faces the camera marked": the faces an iPhone wrote into the
// XMP, for People. Made-up boxes; Apple's face-info namespace is one Exiv2 has
// not registered.
TEST_CASE("the faces a camera marked are read as boxes in the picture as shown", "[meta][faces]") {
  auto rgb = flat_rgb(64, 48);
  auto jpeg = fixtures::jpeg_rgb(64, 48, rgb.data());
  auto image = Exiv2::ImageFactory::open(jpeg.data(), jpeg.size());
  Exiv2::ExifData exif;
  exif["Exif.Image.Orientation"] = uint16_t(6);  // shown turned 90 degrees clockwise
  image->setExifData(exif);
  image->setXmpPacket(
      R"(<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)"
      R"(<rdf:Description rdf:about="" xmlns:mwg-rs="http://www.metadataworkinggroup.com/schemas/regions/")"
      R"( xmlns:stArea="http://ns.adobe.com/xmp/sType/Area#" xmlns:apple-fi="http://ns.apple.com/faceinfo/1.0/">)"
      R"(<mwg-rs:Regions rdf:parseType="Resource"><mwg-rs:RegionList><rdf:Seq>)"
      R"(<rdf:li><rdf:Description mwg-rs:Type="Face"><mwg-rs:Area stArea:x="0.40" stArea:y="0.50" stArea:w="0.10")"
      R"( stArea:h="0.20" stArea:unit="normalized"/><mwg-rs:Extensions apple-fi:AngleInfoYaw="40")"
      R"( apple-fi:FaceID="1"/></rdf:Description></rdf:li>)"
      R"(<rdf:li><rdf:Description mwg-rs:Type="Focus"><mwg-rs:Area stArea:x="0.50" stArea:y="0.50" stArea:w="0.30")"
      R"( stArea:h="0.30" stArea:unit="normalized"/></rdf:Description></rdf:li>)"
      R"(</rdf:Seq></mwg-rs:RegionList></mwg-rs:Regions>)"
      R"(</rdf:Description></rdf:RDF></x:xmpmeta>)");
  image->writeXmpFromPacket(true);
  image->writeMetadata();
  temp_file f("marked.jpg");
  f.write(bytes_of(*image));

  const auto faces = mv::meta::read_face_regions(f.utf8());
  REQUIRE(faces.size() == 1);  // the Focus region is not a face
  // Stored (0.35, 0.40)-(0.45, 0.60), its centre written; turned clockwise:
  // x = 1 - y, y = x.
  CHECK(faces[0].x == Catch::Approx(0.40f).margin(1e-5));
  CHECK(faces[0].y == Catch::Approx(0.35f).margin(1e-5));
  CHECK(faces[0].w == Catch::Approx(0.20f).margin(1e-5));
  CHECK(faces[0].h == Catch::Approx(0.10f).margin(1e-5));
  REQUIRE(faces[0].has_yaw);
  CHECK(faces[0].yaw_deg == Catch::Approx(40.0f));

  temp_file plain("plain.jpg");
  plain.write(jpeg_with_exif());
  CHECK(mv::meta::read_face_regions(plain.utf8()).empty());
  CHECK(mv::meta::read_face_regions("/nonexistent/x.jpg").empty());
}

TEST_CASE("face regions: local names, units and the picture's edge", "[meta][faces]") {
  using rows = std::vector<std::pair<std::string, std::string>>;
  const rows in = {
      // A prefix of the packet's own spelling, fields in any order.
      {"Xmp.mwg-rs.Regions/rs:RegionList[2]/rs:Area/area:w", "0.2"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[2]/rs:Type", "Face"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[2]/rs:Area/area:x", "0.95"},  // past the right edge
      {"Xmp.mwg-rs.Regions/rs:RegionList[2]/rs:Area/area:y", "0.5"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[2]/rs:Area/area:h", "0.2"},
      // Pixels, not normalised: left out.
      {"Xmp.mwg-rs.Regions/rs:RegionList[1]/rs:Type", "Face"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[1]/rs:Area/area:x", "100"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[1]/rs:Area/area:y", "100"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[1]/rs:Area/area:w", "10"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[1]/rs:Area/area:h", "10"},
      {"Xmp.mwg-rs.Regions/rs:RegionList[1]/rs:Area/area:unit", "pixel"},
      // No area: left out.
      {"Xmp.mwg-rs.Regions/rs:RegionList[3]/rs:Type", "Face"},
      // Not under Regions.
      {"Xmp.other.Thing/rs:RegionList[1]/rs:Type", "Face"},
  };
  const auto out = mv::meta::face_regions_of(in, 1);
  REQUIRE(out.size() == 1);
  CHECK(out[0].x == Catch::Approx(0.85f));
  CHECK(out[0].y == Catch::Approx(0.4f));
  CHECK(out[0].w == Catch::Approx(0.15f));  // cut at the edge
  CHECK(out[0].h == Catch::Approx(0.2f));
  CHECK_FALSE(out[0].has_yaw);
  // Orientation 3 (upside down): the same box from the other corner.
  const auto turned = mv::meta::face_regions_of(in, 3);
  REQUIRE(turned.size() == 1);
  CHECK(turned[0].x == Catch::Approx(0.0f).margin(1e-6));
  CHECK(turned[0].y == Catch::Approx(0.4f));
  CHECK(turned[0].w == Catch::Approx(0.15f));
}

TEST_CASE("an iPhone photo's face regions cost it nothing in the summary", "[meta]") {
  // What iOS writes when the camera found a face: an MWG region whose
  // extensions are in Apple's face-info namespace, which Exiv2 has not
  // registered. Reading that row's label threw, and the whole summary (camera,
  // date, location) went with it.
  auto rgb = flat_rgb(64, 48);
  auto jpeg = fixtures::jpeg_rgb(64, 48, rgb.data());
  auto image = Exiv2::ImageFactory::open(jpeg.data(), jpeg.size());
  Exiv2::ExifData exif;
  exif["Exif.Image.Make"] = "Apple";
  exif["Exif.Image.Model"] = "iPhone 18 Pro";
  exif["Exif.Photo.DateTimeOriginal"] = "2024:06:01 12:00:00";
  exif["Exif.GPSInfo.GPSLatitudeRef"] = "N";
  exif["Exif.GPSInfo.GPSLatitude"] = "51/1 28/1 4012/100";
  exif["Exif.GPSInfo.GPSLongitudeRef"] = "W";
  exif["Exif.GPSInfo.GPSLongitude"] = "0/1 0/1 531/100";
  image->setExifData(exif);
  image->setXmpPacket(
      R"(<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)"
      R"(<rdf:Description rdf:about="" xmlns:mwg-rs="http://www.metadataworkinggroup.com/schemas/regions/")"
      R"( xmlns:stArea="http://ns.adobe.com/xmp/sType/Area#" xmlns:apple-fi="http://ns.apple.com/faceinfo/1.0/">)"
      R"(<mwg-rs:Regions rdf:parseType="Resource"><mwg-rs:RegionList><rdf:Seq><rdf:li>)"
      R"(<rdf:Description mwg-rs:Type="Face"><mwg-rs:Area stArea:x="0.40" stArea:y="0.50" stArea:w="0.10")"
      R"( stArea:h="0.10" stArea:unit="normalized"/><mwg-rs:Extensions apple-fi:AngleInfoYaw="40")"
      R"( apple-fi:FaceID="1"/></rdf:Description></rdf:li></rdf:Seq></mwg-rs:RegionList></mwg-rs:Regions>)"
      R"(</rdf:Description></rdf:RDF></x:xmpmeta>)");
  image->writeXmpFromPacket(true);
  image->writeMetadata();
  temp_file f("faces.jpg");
  f.write(bytes_of(*image));

  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  CHECK(m->s.camera == "Apple iPhone 18 Pro");
  CHECK(m->s.date_taken == "2024-06-01 12:00:00");
  REQUIRE(m->s.where);
  CHECK(m->s.where->lat == Catch::Approx(51.47781).margin(1e-4));
  CHECK(m->s.where->lon == Catch::Approx(-0.00148).margin(1e-4));
  // The row itself is still listed, with its value.
  const auto* yaw = find_tag(*m, "Xmp.mwg-rs.Regions/mwg-rs:RegionList[1]/mwg-rs:Extensions/apple-fi:AngleInfoYaw");
  REQUIRE(yaw != nullptr);
  CHECK_FALSE(yaw->label.empty());
  CHECK(yaw->raw == "40");
}

TEST_CASE("the full tree keeps every tag with its origin", "[meta]") {
  temp_file f("tree.jpg");
  f.write(jpeg_with_exif());
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  const auto* p = find_tag(*m, "Exif.Photo.ExposureTime");
  REQUIRE(p != nullptr);
  CHECK(p->space == mv::meta::origin::exif);
  CHECK(p->group == "Exif.Photo");
  CHECK(p->name == "ExposureTime");
  CHECK(p->value == "1/250 s");
  CHECK(p->raw == "1/250");
  CHECK(m->properties.size() >= 10);
}

TEST_CASE("EXIF SubjectArea becomes an AF quad in stored-pixel space", "[meta][af]") {
  temp_file f("af.jpg");
  f.write(jpeg_with_exif());
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  REQUIRE(m->af_points.size() == 1);
  const auto& p = m->af_points[0];
  CHECK(p.x == Catch::Approx(24.0 / 64).margin(1e-4));
  CHECK(p.y == Catch::Approx(18.0 / 48).margin(1e-4));
  CHECK(p.w == Catch::Approx(16.0 / 64).margin(1e-4));
  CHECK(p.h == Catch::Approx(12.0 / 48).margin(1e-4));
}

TEST_CASE("a PNG with XMP populates from XMP", "[meta]") {
  temp_file f("xmp.png");
  f.write(png_with_xmp());
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  CHECK(m->s.width == 16);
  CHECK(m->s.format == "PNG");
  CHECK(m->s.date_taken == "2023-12-24 18:30:00");
  const auto* p = find_tag(*m, "Xmp.dc.creator");
  REQUIRE(p != nullptr);
  CHECK(p->space == mv::meta::origin::xmp);
  CHECK(p->group == "Xmp.dc");
  CHECK(p->value.find("Test Author") != std::string::npos);
}

TEST_CASE("a file with no metadata is empty fields, not an error", "[meta]") {
  SECTION("a plain JPEG") {
    temp_file f("plain.jpg");
    auto rgb = flat_rgb(8, 8);
    f.write(fixtures::jpeg_rgb(8, 8, rgb.data()));
    auto m = mv::meta::read(f.utf8());
    REQUIRE(m);
    CHECK(m->s.camera.empty());
    CHECK(m->s.exposure.empty());
    CHECK(m->s.date_taken.empty());
    CHECK(m->s.date_taken_key == 0);
    CHECK(m->af_points.empty());
    CHECK(m->s.orientation == 1);
    CHECK(m->s.width == 8);
  }
  SECTION("a BMP") {
    temp_file f("plain.bmp");
    std::vector<std::uint8_t> rgba(4 * 4 * 4, 90);
    f.write(fixtures::bmp_rgba(4, 4, rgba.data()));
    auto m = mv::meta::read(f.utf8());
    REQUIRE(m);
    CHECK(m->s.camera.empty());
  }
  SECTION("a zero-length file") {
    temp_file f("empty.jpg");
    f.write({});
    auto m = mv::meta::read(f.utf8());
    REQUIRE(m);
    CHECK(m->properties.empty());
  }
  SECTION("bytes nobody recognises") {
    temp_file f("junk.bin");
    f.write(std::vector<std::uint8_t>(512, 0x5A));
    auto m = mv::meta::read(f.utf8());
    REQUIRE(m);
    CHECK(m->properties.empty());
    CHECK(m->s.width == 0);
  }
  SECTION("a truncated JPEG keeps what was readable") {
    temp_file f("cut.jpg");
    auto bytes = jpeg_with_exif();
    bytes.resize(bytes.size() / 2);
    f.write(bytes);
    auto m = mv::meta::read(f.utf8());
    REQUIRE(m);  // whatever it managed to read; never an error
  }
}

TEST_CASE("a missing file is the one real error", "[meta]") {
  auto m = mv::meta::read("/nonexistent/definitely/not/here.jpg");
  CHECK_FALSE(m);
  CHECK(m.error() == mv::status::io);
}

TEST_CASE("an MP4 populates the container card and per-stream inspector", "[meta][clip]") {
  temp_file f("clip.mp4");
  REQUIRE(write_mp4(f.utf8()));
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  CHECK(m->is_clip);
  CHECK(m->s.width == 320);
  CHECK(m->s.height == 180);
  CHECK(m->s.codec == "mpeg4");
  CHECK(m->s.date_taken == "2024-05-01 14:03:22");
  CHECK(m->s.date_taken_key == *mv::meta::parse_date_key("2024-05-01T14:03:22"));
  REQUIRE(m->streams.size() == 2);
  CHECK(m->streams[0].kind == mv::meta::stream_kind::video);
  CHECK(m->streams[1].kind == mv::meta::stream_kind::audio);
  const auto field = [](const mv::meta::stream_info& s, const char* label) -> std::string {
    for (const auto& x : s.fields) {
      if (x.label == label) return x.value;
    }
    return {};
  };
  CHECK(field(m->streams[0], "Resolution") == "320 \xC3\x97 180");
  // Ten frames average to ~33 fps over their own edges; only the shape is
  // stable, and a track this short is never labelled variable.
  const std::string fps = field(m->streams[0], "Frame rate");
  CHECK(fps.size() > 4);
  CHECK(fps.find(" fps") != std::string::npos);
  CHECK(fps.find("variable") == std::string::npos);
  CHECK(field(m->streams[1], "Sample rate") == "44100 Hz");
  CHECK(field(m->streams[1], "Channels").rfind("2", 0) == 0);
  CHECK(field(m->streams[1], "Language") == "eng");
  const auto* title = find_tag(*m, "Container.title");
  REQUIRE(title != nullptr);
  CHECK(title->value == "Fixture clip");
}

TEST_CASE("an iPhone clip is dated by its own wall clock, not by UTC", "[meta][clip]") {
  // Shot at 00:03 on 2 May in Paris. The fixture's creation_time (1 May, UTC) is not its date.
  temp_file f("phone.mov");
  REQUIRE(write_mp4(f.utf8(), "mov", "2024-05-02T00:03:22+0200"));
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  CHECK(m->s.date_taken == "2024-05-02 00:03:22");
  CHECK(m->s.date_taken_key == *mv::meta::parse_date_key("2024-05-02T00:03:22"));

  // #813: geotagging takes the zone from the tag the stamp came from, so the clip lands at the
  // moment it was shot and not two hours along the track.
  const auto facts = mv::meta::geotag::read_facts(f.utf8());
  REQUIRE(facts.wall_key);
  CHECK(facts.file_zone == 120);
  const auto when = mv::meta::gpx::to_utc(facts, -300);
  REQUIRE(when);
  CHECK(when->source == mv::meta::gpx::zone_source::file);
  CHECK(when->utc_s * 1000 == mv::meta::gpx::parse_time("2024-05-01T22:03:22Z"));
}

TEST_CASE("a clip's facts are also numbers (PR 15, Spotlight)", "[meta][clip]") {
  for (const char* muxer : {"mp4", "matroska"}) {
    temp_file f(std::string("numbers.") + (muxer[0] == 'm' && muxer[1] == 'a' ? "mkv" : "mp4"));
    REQUIRE(write_mp4(f.utf8(), muxer));
    auto m = mv::meta::read(f.utf8());
    REQUIRE(m);
    CHECK(m->s.duration_seconds > 0.1);
    CHECK(m->s.duration_seconds < 10.0);
    CHECK(m->s.audio_channels == 2);
    CHECK(m->s.audio_sample_rate == 44100);
    REQUIRE(m->s.codecs.size() == 2);
    CHECK(m->s.codecs[0].find("MPEG-4") != std::string::npos);
    CHECK(m->s.codecs[1].find("AAC") != std::string::npos);
  }
}

TEST_CASE("a HEIC populates", "[meta][heif]") {
  const fs::path here = fs::path(__FILE__).parent_path() / "data" / "heif" / "iphone_like.heic";
  if (!fs::exists(here)) SKIP("tests/data/heif/iphone_like.heic not present");
  auto m = mv::meta::read(here.string());
  REQUIRE(m);
  CHECK(m->s.format == "HEIC");
  CHECK(m->s.width > 0);
  CHECK(m->s.height > 0);
}

// The fixture HEIC laid out as an iPhone writes one, `size` bytes long: meta,
// then mdat starting with the Exif item (now carrying a camera and a date),
// then the image data. Empty when the fixture is not there.
std::vector<std::uint8_t> long_heic(std::size_t size) {
  const fs::path here = fs::path(__FILE__).parent_path() / "data" / "heif" / "iphone_like.heic";
  std::ifstream in(here, std::ios::binary);
  if (!in) return {};
  std::vector<std::uint8_t> out((std::istreambuf_iterator<char>(in)), {});
  constexpr std::size_t kExifAt = 1819;  // the fixture's Exif item, the last 36 bytes
  constexpr std::size_t kMdatAt = 1049;  // its mdat box
  REQUIRE(out.size() == kExifAt + 36);
  Exiv2::ExifData exif;
  exif["Exif.Image.Make"] = "Apple";
  exif["Exif.Image.Model"] = "iPhone 11 Pro";
  exif["Exif.Photo.DateTimeOriginal"] = "2020:03:17 12:25:07";
  Exiv2::Blob tiff;
  Exiv2::ExifParser::encode(tiff, Exiv2::bigEndian, exif);
  out.resize(kExifAt);
  const std::uint8_t lead[] = {0, 0, 0, 6, 'E', 'x', 'i', 'f', 0, 0};  // the item's offset to its TIFF header
  out.insert(out.end(), std::begin(lead), std::end(lead));
  out.insert(out.end(), tiff.begin(), tiff.end());
  const std::size_t item = out.size() - kExifAt;
  out.resize(size, 0);
  const auto put32 = [&](std::size_t at, std::size_t v) {
    for (int i = 3; i >= 0; --i, v >>= 8) out[at + i] = static_cast<std::uint8_t>(v);
  };
  // iloc (version 0, 4-byte base offsets, offsets and lengths): the Exif
  // item's base 0x71b, one extent at 0 of 36 bytes.
  const std::uint8_t was[] = {0, 0, 0x07, 0x1b, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0x24};
  const auto at = std::search(out.begin(), out.begin() + kMdatAt, std::begin(was), std::end(was));
  REQUIRE(at != out.begin() + kMdatAt);
  put32(static_cast<std::size_t>(at - out.begin()) + 10, item);
  put32(kMdatAt, out.size() - kMdatAt);
  return out;
}

TEST_CASE("a HEIC longer than the tag read's prefix is still read", "[meta][heif][search]") {
  // The tag pass reads a file's first 512 KB (date sort 256 KB), and an iPhone
  // HEIC is 1-5 MB. Exiv2 called the cut mdat corrupt, so most iPhone photos
  // had no date, camera or place, and the phone dated them by when they were
  // copied (2026-11-30).
  const auto bytes = long_heic(mv::meta::kSearchPrefixBytes + 300 * 1024);
  if (bytes.empty()) SKIP("tests/data/heif/iphone_like.heic not present");
  temp_file f("long.heic");
  f.write(bytes);
  const auto taken = mv::meta::parse_date_key("2020:03:17 12:25:07");
  REQUIRE(taken);

  auto facts = mv::meta::read_search_facts(f.utf8());
  REQUIRE(facts);
  CHECK(facts->date_taken_key == *taken);
  CHECK(facts->camera == "Apple iPhone 11 Pro");
  CHECK(mv::meta::read_date_taken(f.utf8()) == taken);
  // The pane's read, which always had the whole file, says the same.
  auto m = mv::meta::read(f.utf8());
  REQUIRE(m);
  CHECK(m->s.date_taken == "2020-03-17 12:25:07");
}

TEST_CASE("date taken alone reads the sort key", "[meta][sort]") {
  temp_file jpg("d.jpg");
  jpg.write(jpeg_with_exif());
  const auto k = mv::meta::read_date_taken(jpg.utf8());
  REQUIRE(k.has_value());
  CHECK(*k == *mv::meta::parse_date_key("2024:05:01 14:03:22"));

  temp_file mp4("d.mp4");
  REQUIRE(write_mp4(mp4.utf8()));
  CHECK(mv::meta::read_date_taken(mp4.utf8()) == mv::meta::parse_date_key("2024-05-01T14:03:22Z"));

  temp_file plain("d2.jpg");
  auto rgb = flat_rgb(8, 8);
  plain.write(fixtures::jpeg_rgb(8, 8, rgb.data()));
  CHECK_FALSE(mv::meta::read_date_taken(plain.utf8()).has_value());
  CHECK_FALSE(mv::meta::read_date_taken("/nonexistent/x.jpg").has_value());
}

// The phone's catalogue: a clip's length comes from the tag pass's own bounded
// header read, so the AI index has it before its content pass opens the clip.
TEST_CASE("the search read gives a clip its length from the header", "[meta][clip][search]") {
  temp_file mp4("len.mp4");
  REQUIRE(write_mp4(mp4.utf8()));
  auto full = mv::meta::read(mp4.utf8());
  REQUIRE(full);
  REQUIRE(full->s.duration_seconds > 0);
  auto f = mv::meta::read_search_facts(mp4.utf8());
  REQUIRE(f);
  CHECK(f->duration_ms > 0);
  CHECK(f->duration_ms == static_cast<std::int64_t>(std::llround(full->s.duration_seconds * 1000.0)));

  temp_file jpg("len.jpg");
  auto rgb = flat_rgb(8, 8);
  jpg.write(fixtures::jpeg_rgb(8, 8, rgb.data()));
  auto still = mv::meta::read_search_facts(jpg.utf8());
  REQUIRE(still);
  CHECK(still->duration_ms == 0);
}

// meta_cache.db schema 2 -> 3 -> 4 adds duration_ms, then (#832) the size,
// sound and software columns, in place: the library's rows stay (not made
// again). Since schema 4 every row from before it is read once more, still or
// clip, for its size; after that both are served from their rows.
TEST_CASE("meta_cache keeps its rows across the length column and reads only clips again", "[meta][clip][search]") {
  const fs::path dir = fs::temp_directory_path() / "mv_meta_test_cache3";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  temp_file mp4("cache3.mp4");
  REQUIRE(write_mp4(mp4.utf8()));
  temp_file jpg("cache3.jpg");
  auto rgb = flat_rgb(8, 8);
  jpg.write(fixtures::jpeg_rgb(8, 8, rgb.data()));
  {
    mv::meta::meta_cache cache;
    REQUIRE(cache.open(dir.string()));
    REQUIRE(mv::meta::cached_or_read(cache, mp4.utf8()));
    REQUIRE(mv::meta::cached_or_read(cache, jpg.utf8()));
  }
  {
    // As schema 2 left it: no duration_ms column. The still's row is marked so
    // a read of the file (not the row) would show.
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open((dir / "meta_cache.db").string().c_str(), &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
                       "ALTER TABLE files DROP COLUMN duration_ms;"
                       "ALTER TABLE files DROP COLUMN width;"
                       "ALTER TABLE files DROP COLUMN height;"
                       "ALTER TABLE files DROP COLUMN audio;"
                       "ALTER TABLE files DROP COLUMN software;"
                       "UPDATE files SET camera = 'from the row';"
                       "UPDATE meta SET value = '2' WHERE key = 'schema';",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
  }
  mv::meta::meta_cache cache;
  REQUIRE(cache.open(dir.string()));
  CHECK(cache.rows() == 2);  // migrated, not made again
  auto still = mv::meta::cached_or_read(cache, jpg.utf8());
  REQUIRE(still);
  CHECK(still->facts.camera != "from the row");  // #832: read again once, for its size
  CHECK(still->facts.width == 8);
  CHECK(still->facts.duration_ms == 0);
  {
    // Stored: a still is the row's from now on.
    auto row = cache.lookup(jpg.utf8(), still->size, still->mtime);
    REQUIRE(row);
    CHECK_FALSE(row->shape_unread);
    CHECK(row->facts.width == 8);
    CHECK(row->facts.height == 8);
    CHECK(row->facts.audio == -1);
  }
  auto clip = mv::meta::cached_or_read(cache, mp4.utf8());
  REQUIRE(clip);
  CHECK(clip->facts.camera != "from the row");  // read again
  CHECK(clip->facts.duration_ms > 0);
  // Stored: the next ask is the row's.
  auto again = cache.lookup(mp4.utf8(), clip->size, clip->mtime);
  REQUIRE(again);
  CHECK_FALSE(again->duration_unread);
  CHECK(again->facts.duration_ms == clip->facts.duration_ms);
  CHECK(again->facts.width == 320);
  CHECK(again->facts.audio == 1);
  CHECK(again->facts.software == clip->facts.software);
  cache.close();
  fs::remove_all(dir, ec);
}

// #832 (Clear-out): the tag pass's read gives the size as shown, whether a
// clip has a sound track and the software that wrote it.
TEST_CASE("the search read gives the size as shown, a clip's sound and its encoder", "[meta][clip][search][clearout]") {
  SECTION("a clip: coded size, a sound track, the muxer's encoder tag") {
    temp_file mp4("shape.mp4");
    REQUIRE(write_mp4(mp4.utf8()));
    auto f = mv::meta::read_search_facts(mp4.utf8());
    REQUIRE(f);
    CHECK(f->width == 320);
    CHECK(f->height == 180);
    CHECK(f->audio == 1);
    CHECK(f->software.rfind("Lavf", 0) == 0);  // FFmpeg's own muxer, as a downloaded clip's
  }
  SECTION("a portrait phone clip is taller than wide") {
    temp_file mp4("portrait.mp4");
    REQUIRE(write_mp4(mp4.utf8(), "mp4", nullptr, 90));
    auto f = mv::meta::read_search_facts(mp4.utf8());
    REQUIRE(f);
    CHECK(f->width == 180);
    CHECK(f->height == 320);
  }
  SECTION("a still: its size, no sound track") {
    temp_file jpg("shape.jpg");
    auto rgb = flat_rgb(12, 8);
    jpg.write(fixtures::jpeg_rgb(12, 8, rgb.data()));
    auto f = mv::meta::read_search_facts(jpg.utf8());
    REQUIRE(f);
    CHECK(f->width == 12);
    CHECK(f->height == 8);
    CHECK(f->audio == -1);
  }
}

TEST_CASE("search facts turn a still's size by its EXIF orientation", "[meta][search][clearout]") {
  mv::meta::metadata m;
  m.s.width = 4032;
  m.s.height = 3024;
  m.s.orientation = 6;  // turned a quarter: shown portrait
  auto f = mv::meta::search_facts_of(m);
  CHECK(f.width == 3024);
  CHECK(f.height == 4032);
  CHECK(f.audio == -1);
  m.s.orientation = 3;  // upside down: same shape
  f = mv::meta::search_facts_of(m);
  CHECK(f.width == 4032);
  CHECK(f.height == 3024);
  // A clip with no sound track (a screen recording without the microphone).
  mv::meta::metadata c;
  c.is_clip = true;
  c.s.width = 1920;
  c.s.height = 1080;
  c.s.quarter_turned = true;
  mv::meta::stream_info v;
  v.kind = mv::meta::stream_kind::video;
  c.streams.push_back(v);
  f = mv::meta::search_facts_of(c);
  CHECK(f.width == 1080);
  CHECK(f.height == 1920);
  CHECK(f.audio == 0);
}

TEST_CASE("date parsing", "[meta][sort]") {
  using mv::meta::parse_date_key;
  CHECK(parse_date_key("1970:01:01 00:00:00") == 0);
  CHECK(parse_date_key("1970-01-02") == 86400);
  CHECK(parse_date_key("2024-05-01T14:03:22+02:00") == parse_date_key("2024:05:01 14:03:22"));
  CHECK(parse_date_key("2000-03-01T00:00:00Z").value() - parse_date_key("2000-02-28T00:00:00Z").value() ==
        2 * 86400);  // 2000 is a leap year
  CHECK_FALSE(parse_date_key("0000:00:00 00:00:00").has_value());  // clock never set
  CHECK_FALSE(parse_date_key("").has_value());
  CHECK_FALSE(parse_date_key("not a date").has_value());
  CHECK_FALSE(parse_date_key("2024:13:01 00:00:00").has_value());
}

TEST_CASE("AF geometry: Canon AFInfo2 centre-relative areas", "[meta][af]") {
  // 6000x4000 grid; point 1 is 200x200 and 600 right / 300 up-or-down of centre.
  const std::vector<std::int64_t> w{100, 200, 100}, h{100, 200, 100}, x{0, 600, -600},
      y{0, 300, 0}, focus{0b010}, selected{0b100};
  const auto pts = mv::meta::canon_af_points(6000, 4000, w, h, x, y, focus, selected);
  REQUIRE(pts.size() == 2);  // point 0 is neither in focus nor selected
  CHECK(pts[0].in_focus);
  CHECK(pts[0].x == Catch::Approx((3000 + 600 - 100) / 6000.0).margin(1e-5));
  CHECK(pts[0].y == Catch::Approx((2000 + 300 - 100) / 4000.0).margin(1e-5));
  CHECK(pts[0].w == Catch::Approx(200 / 6000.0).margin(1e-5));
  CHECK_FALSE(pts[1].in_focus);  // selected but not in focus
}

TEST_CASE("AF geometry: a box off the frame is clipped, one wholly off is dropped", "[meta][af]") {
  const auto edge = mv::meta::centre_af_point(0, 0, 100, 100, 1000, 1000, true);
  REQUIRE(edge.size() == 1);
  CHECK(edge[0].x == 0.0f);
  CHECK(edge[0].w == Catch::Approx(0.05f).margin(1e-5));
  CHECK(mv::meta::centre_af_point(-500, 500, 100, 100, 1000, 1000, true).empty());
  CHECK(mv::meta::centre_af_point(500, 500, 0, 0, 0, 1000, true).empty());  // no grid
}

TEST_CASE("EXIF orientation maps stored corners to displayed corners", "[meta][af]") {
  struct row {
    std::uint8_t o;
    float in_x, in_y, out_x, out_y;
  };
  const row rows[] = {
      {1, 0, 0, 0, 0}, {2, 0, 0, 1, 0}, {3, 0, 0, 1, 1}, {4, 0, 0, 0, 1},
      {5, 1, 0, 0, 1}, {6, 0, 0, 1, 0}, {6, 1, 0, 1, 1}, {7, 0, 0, 1, 1},
      {8, 0, 0, 0, 1}, {8, 1, 0, 0, 0},
  };
  for (const auto& r : rows) {
    float x = r.in_x, y = r.in_y;
    mv::meta::orient_point(r.o, x, y);
    INFO("orientation " << int(r.o));
    CHECK(x == r.out_x);
    CHECK(y == r.out_y);
  }
  CHECK(mv::meta::orientation_swaps(6));
  CHECK_FALSE(mv::meta::orientation_swaps(3));
}

TEST_CASE("the summary card lists every row for the kind, gaps included", "[meta][present]") {
  mv::meta::metadata empty;  // a file with nothing to say
  const auto photo = mv::meta::summary_rows(empty);
  const auto has = [](const std::vector<mv::meta::field>& rows, const char* label) {
    for (const auto& r : rows) {
      if (r.label == label) return true;
    }
    return false;
  };
  CHECK(has(photo, "Camera"));
  CHECK(has(photo, "Exposure"));
  CHECK_FALSE(has(photo, "Duration"));
  for (const auto& r : photo) CHECK(r.value.empty());  // shown as gaps, not hidden

  mv::meta::metadata clip;
  clip.is_clip = true;
  const auto clip_rows = mv::meta::summary_rows(clip);
  CHECK(has(clip_rows, "Duration"));
  CHECK(has(clip_rows, "Video codec"));
  CHECK_FALSE(has(clip_rows, "Exposure"));
}

TEST_CASE("overlay lines are empty when there is nothing to say", "[meta][present]") {
  mv::meta::metadata m;
  CHECK(mv::meta::overlay_camera_line(m).empty());
  CHECK(mv::meta::overlay_exposure_line(m).empty());
  CHECK(mv::meta::overlay_date_line(m).empty());
  m.s.camera = "Canon EOS R5";
  m.s.exposure = "1/250 s";
  m.s.aperture = "f/2.8";
  m.s.iso = "ISO 400";
  CHECK(mv::meta::overlay_camera_line(m) == "Canon EOS R5");  // no dangling separator
  CHECK(mv::meta::overlay_exposure_line(m) == "1/250 s   f/2.8   ISO 400");
  m.s.lens = "RF85";
  CHECK(mv::meta::overlay_camera_line(m) == "Canon EOS R5  |  RF85");
  CHECK(mv::meta::format_size(0).empty());
  CHECK(mv::meta::format_size(1536) == "2 KB");
  CHECK(mv::meta::format_dimensions(6000, 4000) == "6000 \xC3\x97 4000");
  CHECK(mv::meta::format_dimensions(0, 4000).empty());
}

TEST_CASE("AF quads follow the orientation the decoder applied", "[meta][af]") {
  mv::meta::metadata m;
  m.af_points.push_back({0.1f, 0.2f, 0.2f, 0.1f, true});  // stored grid
  SECTION("identity for JPEG/TIFF (not rotated on screen)") {
    m.display_orientation = 1;
    const auto q = mv::meta::displayed_af_points(m);
    REQUIRE(q.size() == 1);
    CHECK(q[0].x == Catch::Approx(0.1f));
    CHECK(q[0].y == Catch::Approx(0.2f));
    CHECK(q[0].in_focus);
  }
  SECTION("RAW stored rotated 90 clockwise (orientation 6)") {
    m.display_orientation = 6;
    const auto q = mv::meta::displayed_af_points(m);
    REQUIRE(q.size() == 1);
    // corners (0.1,0.2) and (0.3,0.3) -> (1-y, x): (0.8,0.1) and (0.7,0.3)
    CHECK(q[0].x == Catch::Approx(0.7f));
    CHECK(q[0].y == Catch::Approx(0.1f));
    CHECK(q[0].w == Catch::Approx(0.1f));
    CHECK(q[0].h == Catch::Approx(0.2f));
  }
}

// PR 9: the pane's three tables. One line per record, tabs between fields, and a
// value can never smuggle a separator in.
TEST_CASE("the pane tables are one record per line with flattened values", "[meta][tables]") {
  mv::meta::metadata m;
  m.s.camera = "Canon EOS R5";
  m.s.width = 6000;
  m.s.height = 4000;
  mv::meta::property p;
  p.space = mv::meta::origin::xmp;
  p.group = "Xmp.dc";
  p.label = "Description";
  p.value = "line one\nline\ttwo";  // a tab and a newline inside a value
  p.raw_tag = "Xmp.dc.description";
  m.properties.push_back(p);
  mv::meta::stream_info st;
  st.index = 1;
  st.kind = mv::meta::stream_kind::audio;
  st.codec = "aac";
  st.fields.push_back({"Channels", "2"});
  m.streams.push_back(st);
  m.chapters.push_back({61000, 90000, "Second\tact"});

  const std::string props = mv::meta::properties_table(m);
  CHECK(props == "xmp\tXmp.dc\tDescription\tline one line two\tXmp.dc.description\n");

  const std::string streams = mv::meta::streams_table(m);
  CHECK(streams == "S\t1\taudio\taac\nF\tChannels\t2\nC\t61000\tSecond act\n");

  // The summary always lists every row for the kind, so a gap shows as an empty
  // value rather than a missing line; a missing camera is not an error.
  const std::string summary = mv::meta::summary_table(m);
  CHECK(summary.find("Canon EOS R5") != std::string::npos);
  std::size_t lines = 0;
  for (char c : summary) lines += c == '\n';
  CHECK(lines == mv::meta::summary_rows(m).size());

  const mv::meta::metadata empty;
  CHECK(mv::meta::properties_table(empty).empty());
  CHECK(mv::meta::streams_table(empty).empty());
  CHECK_FALSE(mv::meta::summary_table(empty).empty());  // every row, all blank
  CHECK(mv::meta::editable_properties_table(empty).empty());
}

// PR 29 (owner, 2026-09-26): the editing pane's form adds the raw value and
// what an edit may do, decided by where the file's writes land.
TEST_CASE("the editable properties table carries the raw value and the access", "[meta][tables]") {
  mv::meta::metadata m;
  mv::meta::property artist;
  artist.space = mv::meta::origin::exif;
  artist.group = "Exif.Image";
  artist.label = "Artist";
  artist.value = "Ann\tLee";
  artist.raw = "Ann\tLee";
  artist.raw_tag = "Exif.Image.Artist";
  m.properties.push_back(artist);
  mv::meta::property codec;
  codec.space = mv::meta::origin::container;
  codec.group = "Container";
  codec.label = "Codec";
  codec.value = "h264";
  codec.raw = "h264";
  codec.raw_tag = "Container.codec";
  m.properties.push_back(codec);

  m.writes_in_file = true;  // a plain JPEG: EXIF is rewritten in place
  CHECK(mv::meta::editable_properties_table(m) ==
        "exif\tExif.Image\tArtist\tAnn Lee\tExif.Image.Artist\tAnn Lee\te\n"
        "container\tContainer\tCodec\th264\tContainer.codec\th264\tr\n");
  m.writes_in_file = false;  // a RAW, a HEIC, a clip: the EXIF value goes to the sidecar
  CHECK(mv::meta::editable_properties_table(m) ==
        "exif\tExif.Image\tArtist\tAnn Lee\tExif.Image.Artist\tAnn Lee\ts\n"
        "container\tContainer\tCodec\th264\tContainer.codec\th264\tr\n");
}

// Issue #209 (Shift+Z): which AF point the zoom lands on, in the picture the
// camera frames: through the EXIF orientation the decoder applied and any user
// rotate / flip / crop on top.
namespace {
mv::shell::meta_overlay overlay_of(const std::vector<mv::meta::af_point>& q) {
  mv::shell::meta_overlay o;
  for (std::size_t i = 0; i < q.size() && i < mv::shell::meta_overlay::kMaxAf; ++i) {
    o.af[i][0] = q[i].x;
    o.af[i][1] = q[i].y;
    o.af[i][2] = q[i].w;
    o.af[i][3] = q[i].h;
    o.af[i][4] = q[i].in_focus ? 1.0f : 0.0f;
    o.af_count = static_cast<std::uint8_t>(i + 1);
  }
  return o;
}
}  // namespace

TEST_CASE("the AF focus target is the in-focus point, oriented and edited", "[meta][af]") {
  using mv::shell::af_focus_in_output;
  using mv::shell::pick_af_focus;
  SECTION("no quads: nothing to zoom to") {
    CHECK_FALSE(pick_af_focus(mv::shell::meta_overlay{}).has_value());
  }
  SECTION("an in-focus point wins over selected ones") {
    const auto o = overlay_of({{0.0f, 0.0f, 0.1f, 0.1f, false},
                               {0.6f, 0.4f, 0.1f, 0.2f, true},
                               {0.8f, 0.8f, 0.1f, 0.1f, false}});
    const auto p = pick_af_focus(o);
    REQUIRE(p);
    CHECK(p->u == Catch::Approx(0.65f));
    CHECK(p->v == Catch::Approx(0.5f));
  }
  SECTION("a cluster lands on its middle point, not between points") {
    const auto o = overlay_of({{0.10f, 0.5f, 0.02f, 0.02f, true},
                               {0.20f, 0.5f, 0.02f, 0.02f, true},
                               {0.30f, 0.5f, 0.02f, 0.02f, true},
                               {0.90f, 0.9f, 0.02f, 0.02f, false}});
    const auto p = pick_af_focus(o);
    REQUIRE(p);
    CHECK(p->u == Catch::Approx(0.21f));
    CHECK(p->v == Catch::Approx(0.51f));
  }
  SECTION("none in focus: the selected point") {
    const auto p = pick_af_focus(overlay_of({{0.4f, 0.2f, 0.2f, 0.2f, false}}));
    REQUIRE(p);
    CHECK(p->u == Catch::Approx(0.5f));
    CHECK(p->v == Catch::Approx(0.3f));
  }

  // A RAW stored landscape and shown portrait (orientation 6): the stored-grid
  // centre (0.2, 0.25) is displayed at (1 - 0.25, 0.2).
  mv::meta::metadata m;
  m.af_points.push_back({0.1f, 0.2f, 0.2f, 0.1f, true});
  m.display_orientation = 6;
  const auto shown = pick_af_focus(overlay_of(mv::meta::displayed_af_points(m)));
  REQUIRE(shown);
  CHECK(shown->u == Catch::Approx(0.75f));
  CHECK(shown->v == Catch::Approx(0.2f));

  SECTION("unedited: the displayed point as is") {
    const auto out = af_focus_in_output(*shown, mv::edit::affine{});
    REQUIRE(out);
    CHECK(out->u == Catch::Approx(0.75f));
    CHECK(out->v == Catch::Approx(0.2f));
  }
  SECTION("a user quarter turn clockwise carries it with the pixels") {
    mv::edit::geometry g;
    g.orient = mv::codec::kRotateCw;
    const auto placed = mv::edit::place(g, {4000, 6000});
    const auto out = af_focus_in_output(*shown, placed.map);
    REQUIRE(out);
    // Clockwise: source (u, v) -> output (1 - v, u).
    CHECK(out->u == Catch::Approx(0.8f));
    CHECK(out->v == Catch::Approx(0.75f));
  }
  SECTION("a crop that keeps it rescales it; one that cuts it away refuses") {
    mv::edit::geometry g;
    g.crop = {0.5f, 0.0f, 0.5f, 0.5f};
    const auto keep = af_focus_in_output(*shown, mv::edit::place(g, {4000, 6000}).map);
    REQUIRE(keep);
    CHECK(keep->u == Catch::Approx(0.5f));
    CHECK(keep->v == Catch::Approx(0.4f));
    g.crop = {0.0f, 0.5f, 0.5f, 0.5f};
    CHECK_FALSE(af_focus_in_output(*shown, mv::edit::place(g, {4000, 6000}).map).has_value());
  }
}

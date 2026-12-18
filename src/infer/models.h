// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The pack's models behind docs/design/17's IEmbedder: the CLIP image and text
// towers (search) and the face detector + face embedder (PR 24). A model is
// a folder in the pack with a model.json that names its files and fixes its
// preprocessing, so choosing a larger tower is a pack change, not a code
// change. Embeddings come back L2-normalised.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.h"
#include "infer/clip_tokenizer.h"
#include "infer/ort.h"
#include "infer/preprocess.h"

namespace mv::infer {

// model.json of a CLIP folder (tools/package/ai-models.json writes them).
struct clip_spec {
  std::string id;          // "clip-vit-l14"
  std::string name;        // "CLIP ViT-L/14"
  std::string precision;   // "fp16"
  std::uint32_t quality = 1;  // mv_ai_quality: 1 fast, 2 high
  std::uint32_t dim = 512;
  clip_norm norm;
  std::string model_json;  // absolute: this tower's model.json
  std::string image_file;  // absolute
  std::string text_file;
  std::string vocab_file;
  std::string merges_file;
  std::uint32_t context = 77;
  float dedupe = 0.97f;           // docs/design/17 step 3
  float query_margin = 0.04f;     // "nothing found" below this (PR 20 calibration)...
  float query_z = 2.5f;           // ...unless the top ten stand out by this z (2026-09-27)
  float result_z = 2.0f;          // then a row this many SDs above the mean shows too
  float result_margin = 0.015f;   // a result must beat the generic prompts by this
  float similar_min = 0.62f;      // find-similar: image-to-image cosine floor
  std::vector<std::string> generic_prompts;
  // The model contract (#482 T2, docs/plans/model-tiers.md): what a tower
  // must be for a manifest entry alone to add it. A kind this build does not
  // implement is status::unsupported_format, never a guess.
  //   tokenizer_kind  "clip-bpe" (OpenAI CLIP's BPE, lower-cased, sot/eot)
  //   score           "cosine" (CLIP, softmax-trained) or "sigmoid" (SigLIP-style:
  //                   still ranked by cosine, which the sigmoid is monotonic in;
  //                   the thresholds above are its own, from tools/ai-eval)
  //   image_output    the image tower's embedding output by name; "" = the
  //   text_output     first [n, dim] output (Xenova exports put a pooled one first)
  //   coreml_dims     the image input's symbolic dims, batch/channels/height/width,
  //                   that Core ML fixes (exporters name them differently)
  std::string tokenizer_kind = "clip-bpe";
  std::string score = "cosine";
  std::string image_output, text_output;
  std::array<std::string, 4> coreml_dims{"batch_size", "num_channels", "height", "width"};
  // #833 sensitive content: model.json "sensitive": {"head": "sensitive.bin",
  // "levels": {"low", "standard", "high"}}. The head file (absolute; "" when
  // the tower has none) scores this tower's vectors; a score at or over a
  // level's threshold blurs (tools/ai-eval/sensitive-eval.py sets them).
  std::string sensitive_file;
  std::array<float, 3> sensitive_levels{0.9986f, 0.9925f, 0.985f};  // L/14's, docs/perf/sensitive-eval.md
  // The index key: a change of model, precision or preprocessing re-queues.
  [[nodiscard]] std::string spec_key() const { return id + "/" + precision + "/pre1"; }
};

// `fetched_utf8`: where the add-on's downloader put the upstream files
// (docs/plans/model-tiers.md T3). A file named by model.json is taken from
// `folder_utf8` when it is there (sideloaded and older packs carry
// everything), else from `fetched_utf8`; the tokenizer folder likewise.
[[nodiscard]] result<clip_spec> read_clip_spec(const std::string& folder_utf8,
                                               const std::string& fetched_utf8 = {});

// docs/design/17's IEmbedder.
class embedder {
 public:
  virtual ~embedder() = default;
  [[nodiscard]] virtual std::uint32_t dim() const noexcept = 0;
  [[nodiscard]] virtual const std::string& spec_key() const noexcept = 0;
  [[nodiscard]] virtual backend on() const noexcept = 0;
  // Several images in one run; `out` gets images.size() * dim() floats.
  [[nodiscard]] virtual expected embed_images(std::span<const rgb_view> images,
                                              std::vector<float>& out) = 0;
  [[nodiscard]] virtual result<std::vector<float>> embed_text(std::string_view utf8) = 0;
  // The normalised mean of several texts' embeddings: a query's singular and
  // plural (addons/ai/query.h number_forms), so "mountain" and "mountains"
  // ask the same thing. This default embeds them one by one; the CLIP tower
  // runs them as one batch.
  [[nodiscard]] virtual result<std::vector<float>> embed_text_mean(std::span<const std::string> texts);
  // Why a provider asked for was not used (Settings' reason line), once known.
  [[nodiscard]] virtual provider_fault fault() const noexcept { return provider_fault::none; }
  // The provider's own words for that fault (session::last_error: paths
  // replaced); "" when there is none or it gave none.
  [[nodiscard]] virtual std::string fault_detail() const { return {}; }
  // Still finishing an open in the background (Core ML compiling it): the
  // destructor would wait for that, so the last reference should not go on a
  // thread that must stay responsive.
  [[nodiscard]] virtual bool settling() const noexcept { return false; }
};

// Core ML's image tower runs at this fixed batch (the engine's photo batch).
inline constexpr std::size_t kCoreMLImageBatch = 4;

class clip_model final : public embedder {
 public:
  // Opens both towers on `on` (CPU is the caller's fallback, not this one's).
  [[nodiscard]] static result<std::unique_ptr<clip_model>> open(const runtime& rt,
                                                                const clip_spec& spec,
                                                                const session_options& options,
                                                                provider_fault* fault = nullptr);
  // The text tower and tokenizer only, on CPU: a reader that answers
  // descriptions against stored vectors (the search agent, docs/design/23) and never
  // embeds a picture. embed_images is status::unsupported_format. The vector
  // is the same as open()'s, whose text tower runs on CPU too.
  [[nodiscard]] static result<std::unique_ptr<clip_model>> open_text_only(const runtime& rt,
                                                                          const clip_spec& spec,
                                                                          const session_options& options);
  [[nodiscard]] std::uint32_t dim() const noexcept override { return spec_.dim; }
  [[nodiscard]] const std::string& spec_key() const noexcept override { return key_; }
  [[nodiscard]] backend on() const noexcept override { return image_ ? image_->on() : backend::cpu; }
  [[nodiscard]] expected embed_images(std::span<const rgb_view> images, std::vector<float>& out) override;
  [[nodiscard]] result<std::vector<float>> embed_text(std::string_view utf8) override;
  [[nodiscard]] result<std::vector<float>> embed_text_mean(std::span<const std::string> texts) override;
  [[nodiscard]] const clip_spec& spec() const noexcept { return spec_; }

 private:
  clip_model() = default;
  clip_spec spec_;
  std::string key_;
  std::unique_ptr<session> image_;
  std::unique_ptr<session> text_;
  clip_tokenizer tok_;
  std::size_t image_batch_ = 0;  // a fixed image batch (Core ML); 0 = any
};

// ---- faces ---------------------------------------------------------------------

struct face_spec {
  std::string detector_file;   // YuNet (MIT), 640 x 640 input
  std::string embedder_file;   // 112 x 112 ArcFace-aligned input: SFace, or AdaFace (docs/design/17)
  std::uint32_t detector_side = 640;
  float min_confidence = 0.8f;
  float nms_iou = 0.3f;
  float min_face_fraction = 0.04f;  // faces smaller than this share of the short side are skipped
  // The embedder's input: RGB (or BGR) 0..255, then (x - mean) * scale; SFace
  // takes raw RGB, AdaFace (x - 127.5) / 127.5. Its output: `dim` floats.
  float embed_mean = 0.0f;
  float embed_scale = 1.0f;
  bool embed_bgr = false;
  std::uint32_t dim = 128;
  // Pairwise-cosine thresholds of this embedder (docs/design/17 "People model"):
  // same_person joins (SFace ~0.363 verification + slack); keep / keep_weak
  // and margin are the refinement's; ambiguous is the online "two fit about
  // as well" gap; merge_at is the idle merge's average linkage.
  float same_person = 0.40f;
  float keep = 0.30f;
  float keep_weak = 0.34f;
  float margin = 0.08f;
  float ambiguous = 0.03f;
  float merge_at = 0.42f;
  std::string name = "SFace";
  std::string spec_key = "yunet-2023mar+sface-2021dec/pre1";
};

[[nodiscard]] result<face_spec> read_face_spec(const std::string& folder_utf8, const std::string& fetched_utf8 = {});

struct face_box {
  float x = 0, y = 0, w = 0, h = 0;  // image pixels
  float score = 0;
  std::array<float, 10> landmarks{};  // image pixels
};

class face_models {
 public:
  // The detector runs on `options` (CPU). The embedder runs on `embedder`
  // when given and it agrees with CPU on a fixed crop (cosine >= 0.99, the
  // towers' Auto rule), else on `options`; on() says which.
  [[nodiscard]] static result<std::unique_ptr<face_models>> open(const runtime& rt,
                                                                 const face_spec& spec,
                                                                 const session_options& options,
                                                                 const session_options* embedder = nullptr);
  [[nodiscard]] result<std::vector<face_box>> detect(const rgb_view& img) const;
  // spec().dim floats, L2-normalised: the mean of the aligned face and its
  // mirror (flip averaging). `aligned`, if given, receives the 3 x 112 x 112
  // crop (RGB 0..255, before the embedder's normalisation). `norm`, if given,
  // receives the raw output's L2 norm (AdaFace's quality signal).
  [[nodiscard]] result<std::vector<float>> embed(const rgb_view& img, const face_box& face,
                                                 std::vector<float>* aligned = nullptr,
                                                 float* norm = nullptr) const;
  [[nodiscard]] const face_spec& spec() const noexcept { return spec_; }
  [[nodiscard]] backend on() const noexcept { return on_; }

 private:
  face_spec spec_;
  backend on_ = backend::cpu;
  std::unique_ptr<session> detector_;
  std::unique_ptr<session> embedder_;
};

// Decodes YuNet's twelve outputs (cls/obj/bbox/kps at strides 8, 16, 32)
// into boxes in detector pixels, then NMS. Exposed for tests.
[[nodiscard]] std::vector<face_box> decode_yunet(std::span<const tensor_f32> outputs,
                                                 std::uint32_t side, float min_confidence,
                                                 float nms_iou);

// ---- vectors -------------------------------------------------------------------

void l2_normalise(std::span<float> v) noexcept;
[[nodiscard]] float dot(std::span<const float> a, std::span<const float> b) noexcept;

}  // namespace mv::infer

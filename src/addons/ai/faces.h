// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// People (docs/design/17 PR 24): face vectors, their clusters, and the corrections a
// user makes, in their OWN file (faces.db, beside index.db) so one click
// deletes every face vector while the frame index stays intact.
//
//   faces(id, asset_id, path, pts_ms, x, y, w, h, score, person_id, emb,
//         pinned, quality, tta, spec) -- pinned: the user put it there;
//                                        spec: the embedder of emb
//   meta(key, value)                 -- 'rerun': a re-run is under way
//   people(id, name, created_at)
//   rejected(face_id, person_id)     -- "not this person": never rejoins it
//   rejected_at(asset_id, pts_ms, x, y, w, h, person_id)
//                                    -- a rejection whose face was forgotten
//                                       (its file changed): it rejoins the face
//                                       found again in that box
//   no_merge(a, b)                   -- a split: never merged back automatically
//   merge_log(token, ...)            -- the user's merges this session, for undo
//   scanned(asset_id, spec)          -- assets whose faces are done
//
// Boxes are fractions of the image (0..1), so a result can outline a face on
// any thumbnail without a crop ever being written to disk. Clustering is
// online: the persons a face resembles most on average (pairwise cosine, the
// units SFace's threshold is quoted in) are shortlisted, and it joins the one
// that vouches for it by `same_person`, unless a second is as close (then
// nobody, for now). A person the user confirmed (a pinned face) vouches by
// its exemplars, the refinement's (pinned faces, then the good core), so
// corrections are what new faces are matched against; anyone else, and any
// weak face, by the average. An idle pass
// merges near-duplicate unnamed clusters by the same average; and the
// refinement (face_refine.h) re-checks every face against its person's core,
// evicting outliers to unassigned and moving clear mistakes, in passes, with
// the user's own faces (split, and the cover they named or merged) pinned as
// anchors it never moves. Nothing here leaves the machine or reaches a log (rule 6), and a
// crash report never carries this file (docs/design/13; the minidump filter excludes
// the add-on's heaps).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "addons/ai/face_refine.h"
#include "core/result.h"

struct sqlite3;

namespace mv::ai {

// An embedder's pairwise-cosine thresholds (infer::face_spec; docs/design/17
// "People model"). The defaults are SFace's.
struct face_tuning {
  float same_person = 0.40f;  // join a person; also the refinement's join and core
  float keep = 0.30f;         // the refinement's stay
  float keep_weak = 0.34f;
  float margin = 0.08f;       // a move beats own and runner-up by this
  float ambiguous = 0.03f;    // online: a runner-up this close leaves the face unassigned
  float merge_at = 0.42f;     // the idle merge (average linkage)
  [[nodiscard]] refine_params refine() const noexcept {
    refine_params p;
    p.join = same_person;
    p.core = same_person;
    p.keep = keep;
    p.keep_weak = keep_weak;
    p.margin = margin;
    return p;
  }
};

struct face_in {
  float x = 0, y = 0, w = 0, h = 0;  // 0..1 of the image
  float score = 0;
  float quality = -1;                // 0..1 (face_quality); < 0 unknown
  bool tta = false;                  // the embedding averages the face and its mirror
  std::vector<float> emb;            // L2-normalised
  // YuNet's five points (right eye, left eye, nose, mouth corners; x, y),
  // 0..1 of the image: eyes open (mv_ai_api eyes_json).
  std::array<float, 10> landmarks{};
};

struct face_row {
  std::int64_t id = 0;
  std::int64_t asset = 0;
  std::string path;
  std::int64_t pts_ms = -1;
  float x = 0, y = 0, w = 0, h = 0;
  float score = 0;
  std::int64_t person = 0;
  bool pinned = false;
};

// One refinement call's input, taken under the lock and computed without it.
struct refine_snapshot {
  std::uint64_t serial = 0;  // the faces_db it came from
  std::uint64_t gen = 0;     // its touch generation when taken
  bool full = false;
  std::vector<float> emb;
  std::vector<refine_face> faces;
  std::vector<person_proto> fixed;
  std::vector<std::int64_t> named;
  std::set<std::int64_t> rebuilt;  // persons judged in full this call
};

struct refine_stats {
  std::uint32_t evicted = 0, moved = 0, admitted = 0, regrouped = 0, groups = 0;
  std::uint32_t skipped = 0;  // the user (or a scan) changed the face meanwhile
  std::vector<std::int64_t> recheck_assets;  // stills worth re-analysing (flip-averaged)
  std::vector<refine_move> applied;          // what was done, `to` the person it went to (0 nobody)
  [[nodiscard]] bool changed() const noexcept { return evicted + moved + admitted + regrouped > 0; }
};

// A face of a person, as the person's sheet reviews it (docs/design/17 "Reviewing
// a person"): how well the person vouches for it, and who else might.
struct face_review {
  face_row face;
  float quality = -1;     // < 0 unknown
  float support = -1;     // by its own person's exemplars (-1: no evidence)
  float rival = -1;       // the best other person's support (-1: nobody near)
  std::int64_t rival_person = 0;
  std::string rival_name;
  bool doubtful_pin = false;  // pinned, but agrees with none of the person's other pins
  bool check = false;         // worth a look: not pinned, and support is low or contested
};

// Where "not this person" sent faces (faces_db::reject).
struct reject_result {
  std::uint32_t unassigned = 0;
  std::map<std::int64_t, std::uint32_t> to;  // person -> faces
  std::uint32_t spread = 0;                   // frames of the same clip that went with them
  // Every face that left, the ones asked about and the frames that went with
  // them: (face, person it left, person it went to or 0, was pinned). An
  // Undo puts each back.
  struct moved {
    std::int64_t face = 0, from = 0, to = 0;
    bool pinned = false;
  };
  std::vector<moved> faces;
};

// An unassigned face worth a name, with the person it most resembles.
struct loose_face {
  face_row face;
  float quality = -1;
  std::int64_t suggest = 0;  // 0: nobody near
  float score = -1;
};

// "Might also be X": unassigned faces, and unnamed people, that resemble X.
struct person_suggestions {
  std::vector<std::pair<face_row, float>> faces;
  std::vector<std::pair<std::int64_t, float>> people;  // unnamed persons
};

// review_begin's copy: the person's faces and, for every other person, the
// average (and the exemplars of those the user confirmed, where cached).
struct review_snapshot {
  std::uint32_t dim = 0;
  refine_params rules;
  float same_person = 0.3f;
  std::int64_t person = 0;
  bool named = false;
  std::vector<face_row> rows;
  std::vector<float> quality;           // parallel to rows; < 0 unknown
  std::vector<refine_face> faces;       // those with a current vector (row = index into emb)
  std::vector<std::size_t> face_row_of; // faces[i] is rows[face_row_of[i]]
  std::vector<float> emb;
  struct other {
    std::int64_t id = 0;
    std::string name;
    std::vector<float> sum;  // unnormalised, n members
    std::uint32_t n = 0;
    person_proto proto;      // exemplars, when cached for a confirmed person
    bool confirmed = false;  // a name or a pinned face
  };
  std::vector<other> others;
  std::set<std::int64_t> frame_people;  // persons sharing a frame with this one (never its rivals)
};

struct suggest_snapshot {
  std::uint32_t dim = 0;
  refine_params rules;
  float same_person = 0.3f;
  std::int64_t person = 0;
  std::vector<refine_face> own;  // the person's good faces (row = index into own_emb)
  std::vector<float> own_emb;
  std::vector<face_row> loose;   // unassigned usable faces it may claim
  std::vector<float> loose_emb;
  struct unnamed {
    std::int64_t id = 0;
    std::vector<float> sum;
    std::uint32_t n = 0;
  };
  std::vector<unnamed> people;   // unnamed, unpinned people it may be, not kept apart from it
};

// loose_begin's copy: every unknown face clear enough to name, what keeps each
// from someone (rejections, a frame together), and every person's average and
// cached exemplars (with negatives).
struct loose_snapshot {
  std::uint32_t dim = 0;
  refine_params rules;
  float same_person = 0.3f;
  std::vector<loose_face> rows;
  std::vector<float> emb;                   // rows * dim
  std::vector<std::vector<std::int64_t>> no;  // per row: persons it may not be
  struct other {
    std::int64_t id = 0;
    std::vector<float> mean;  // sum / n
    person_proto proto;       // cached exemplars and negatives, when there are
    bool named = false;
  };
  std::vector<other> others;
  std::uint64_t generation = 0;
};

struct person_row {
  std::int64_t id = 0;
  std::string name;
  std::uint32_t faces = 0;  // photos and clips with their face (not faces: a clip has many)
  face_row cover;  // the clearest face
};

class faces_db {
 public:
  ~faces_db();
  faces_db(const faces_db&) = delete;
  faces_db& operator=(const faces_db&) = delete;

  // `spec` names the embedder whose vectors this session adds and compares;
  // rows of another spec stay (and keep showing their person) until a re-run
  // re-analyses their asset. The short form is SFace's spec and thresholds.
  [[nodiscard]] static result<std::unique_ptr<faces_db>> open(const std::string& path_utf8,
                                                              const face_tuning& tuning, std::uint32_t dim,
                                                              const std::string& spec);
  [[nodiscard]] static result<std::unique_ptr<faces_db>> open(const std::string& path_utf8,
                                                              float same_person, std::uint32_t dim);
  // A reader's view (the search agent, docs/design/23): SQLITE_OPEN_READONLY, no
  // schema or migration. Names and faces_of answer; every write fails. A
  // faces.db from before the refinement columns is status::unsupported_format
  // until the app has opened it once.
  [[nodiscard]] static result<std::unique_ptr<faces_db>> open_read_only(const std::string& path_utf8,
                                                                        float same_person, std::uint32_t dim,
                                                                        bool immutable = false);
  // Closes and deletes the file and its WAL: every face vector, box and name.
  static void destroy(const std::string& path_utf8);

  [[nodiscard]] bool scanned(std::int64_t asset, const std::string& spec);
  [[nodiscard]] std::vector<std::int64_t> scanned_assets(const std::string& spec);
  // Stores an asset's faces (a photo, or one clip frame) and clusters them.
  [[nodiscard]] expected add(std::int64_t asset, const std::string& path, std::int64_t pts_ms,
                             std::span<const face_in> faces);
  [[nodiscard]] expected mark_scanned(std::int64_t asset, const std::string& spec);
  [[nodiscard]] expected forget_asset(std::int64_t asset);
  // #407: a Live Photo still's movie changed: its moments' faces go (pts_ms
  // >= 0) and the asset is scanned again; the still's own faces, with their
  // people, pins and "not this person", stay.
  [[nodiscard]] expected forget_moments(std::int64_t asset);

  // Every person in min_faces photos or clips, or with a name. With `assets`
  // (the open folder's, docs/design/17 "People in the open folder"): only those
  // with a face in one of them, `faces` counting those photos and clips and
  // `cover` the clearest of them; the min_faces / name rule still judges the
  // whole person.
  [[nodiscard]] std::vector<person_row> people(std::uint32_t min_faces,
                                               const std::set<std::int64_t>* assets = nullptr);
  [[nodiscard]] std::vector<face_row> faces_of(std::int64_t person);
  [[nodiscard]] result<face_row> face(std::int64_t id);
  // `cover` (0: the grid's cover order) is the face the user looked at: it is
  // pinned, unless it is not this person's or is too poor to be an anchor.
  [[nodiscard]] expected rename(std::int64_t person, const std::string& name, std::int64_t cover = 0);
  // The user's merge; returns a token undo_merge takes (0: nothing to undo).
  [[nodiscard]] result<std::int64_t> merge(std::int64_t into, std::int64_t from, std::int64_t cover_into = 0,
                                           std::int64_t cover_from = 0);
  // Puts the merge back: the faces that are still in `into` return to the
  // person they came from, with its id, name, pins and corrections.
  [[nodiscard]] expected undo_merge(std::int64_t token);
  // The duplicate pass (docs/design/17 "Merge duplicates"): `from` into `into`, as
  // merge, unless a split kept them apart (no_merge) or a face of one was
  // rejected from the other. Pins nothing: the user did not say so. False
  // when the pair is left alone.
  // `undo` (may be null): a token undo_merge takes.
  [[nodiscard]] result<bool> merge_auto(std::int64_t into, std::int64_t from, std::int64_t* undo = nullptr);
  // Pairs (min, max) never merged automatically: a split kept them apart, a
  // face of one was rejected from the other, or both have a face in one
  // photo or frame. Sorted.
  [[nodiscard]] std::vector<std::pair<std::int64_t, std::int64_t>> merge_blocks();
  // "Not this person": each face leaves its person for good, with the frames
  // of the same clip in that person that are the same face (a track), and is
  // filed under another existing person it clearly matches, else nobody.
  [[nodiscard]] result<reject_result> reject(std::span<const std::int64_t> faces);
  [[nodiscard]] expected reject(std::int64_t face);
  [[nodiscard]] result<std::int64_t> split(std::span<const std::int64_t> faces);
  // "Move to": these faces are `person` (it must exist): they leave where they
  // were (rejected from it), any rejection from `person` is withdrawn, and
  // with `pin` they become the user's (anchors the refinement never moves).
  // `undo`: the faces are put back where they were before the user's last
  // action, so nothing is recorded against where they are now, and person 0
  // leaves them unassigned.
  [[nodiscard]] expected assign(std::span<const std::int64_t> faces, std::int64_t person, bool pin,
                                bool undo = false);
  // "Yes, this is X" (pin) / "Unpin": a face's place is the user's, or not.
  [[nodiscard]] expected set_pinned(std::span<const std::int64_t> faces, bool pinned);
  // Every face of a person with its review (face_review), doubtful first:
  // review_begin reads the vectors under the lock, review_finish scores them
  // with none held (a caller holding its own lock releases it in between).
  [[nodiscard]] review_snapshot review_begin(std::int64_t person);
  [[nodiscard]] static std::vector<face_review> review_finish(const review_snapshot& snap);
  [[nodiscard]] std::vector<face_review> review(std::int64_t person) { return review_finish(review_begin(person)); }
  // Unassigned usable faces, clearest first, each with its nearest person.
  [[nodiscard]] std::vector<loose_face> loose_faces(std::uint32_t offset, std::uint32_t limit);
  // The unknown-faces queue in full, in the order the user answers it best:
  // suggested for a named person first (best score first), then for anyone,
  // then clearest (docs/design/17 "Reviewing a person"). loose_begin under the
  // lock, loose_finish with none held.
  [[nodiscard]] loose_snapshot loose_begin();
  [[nodiscard]] static std::vector<loose_face> loose_finish(const loose_snapshot& snap);
  // Changes whenever a person's faces or the unknown faces change.
  [[nodiscard]] std::uint64_t generation();
  [[nodiscard]] std::uint64_t loose_count();
  // "Might also be X": the same split as review.
  [[nodiscard]] suggest_snapshot suggest_begin(std::int64_t person);
  [[nodiscard]] static person_suggestions suggest_finish(const suggest_snapshot& snap, std::uint32_t limit);
  // Named people whose name matches (case-insensitive, whole name).
  [[nodiscard]] std::vector<std::int64_t> people_named(const std::string& name);
  // Every named person, (id, name): the query language's names (query.h).
  [[nodiscard]] std::vector<std::pair<std::int64_t, std::string>> names();
  // Suggested albums: per asset, its faces (rows, a clip's frames included) and the names of the
  // named people on it.
  struct asset_faces {
    std::uint32_t faces = 0;
    std::vector<std::string> names;
  };
  [[nodiscard]] std::map<std::int64_t, asset_faces> faces_by_asset();
  // #832: every asset with a face filed under a person who has a name.
  [[nodiscard]] std::vector<std::int64_t> named_assets();
  // The person nearest a face vector, if within `same_person`: the online
  // matcher's scorer (exemplars over a shortlist), without the ambiguity rule.
  [[nodiscard]] std::int64_t nearest_person(std::span<const float> emb);
  // The idle pass: merges clusters whose faces resemble each other by
  // `merge_at` on average (pairwise cosine), unless merge_blocks keeps them
  // apart. Never two the user confirmed (a name or a pinned face), even by
  // way of a third; a cluster joins a confirmed person only when that
  // person's exemplars do not call it a stranger. Returns how many merged.
  [[nodiscard]] std::size_t consolidate(float merge_at);

  // Refinement (docs/design/17 "People refinement"), in three steps so the compute
  // holds no lock: begin (a snapshot), refine_people (pure), commit (applies
  // what still holds: a face the user or a scan changed meanwhile is skipped).
  // Incremental unless `full` or nothing is cached yet: only persons whose
  // faces changed are rebuilt, the rest answer from cached prototypes.
  [[nodiscard]] bool refine_due();
  [[nodiscard]] bool refine_full_due();
  [[nodiscard]] refine_snapshot refine_begin(bool full);
  refine_stats refine_commit(const refine_snapshot& snap, const refine_output& out);
  // Forgets that a still was scanned so the People pass re-analyses it; the
  // new faces then replace the old ones box by box (add), keeping person and pin.
  [[nodiscard]] expected rescan(std::int64_t asset, const std::string& spec);
  [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }

  // Re-run (docs/design/17 "People model"): every asset is analysed again, new boxes
  // replacing old ones in place (person and pin kept), new faces waiting
  // unassigned; then the engine settles (a full refinement and merge) and
  // calls rerun_done. Pending from open too, when rows of another embedder
  // are present. Survives a restart (meta).
  [[nodiscard]] expected rerun_all();
  [[nodiscard]] bool rerun_pending();
  // A settle is owed: a re-run's, or people filed under older clustering
  // rules (faces.db meta 'rules'), which need no asset read again.
  [[nodiscard]] bool settle_due();
  [[nodiscard]] std::uint64_t stale_count();       // faces of another embedder
  [[nodiscard]] std::uint64_t unassigned_count();  // this embedder's faces with no person
  void rerun_done();
  [[nodiscard]] const std::string& spec() const noexcept { return spec_; }
  // Sharing an index (transfer.h): `fn` writes on this file's connection with
  // its lock held; the clusters are then rebuilt from the rows and the next
  // refinement is a full one.
  [[nodiscard]] expected import_with(const std::function<expected(sqlite3*)>& fn);

  [[nodiscard]] std::uint64_t face_count();
  [[nodiscard]] std::uint32_t person_count(std::uint32_t min_faces);
  // Changes when a name or a named person's faces do: what a phone's people carry.
  // `assets`, sorted: only faces in them count.
  [[nodiscard]] std::string people_stamp(std::span<const std::int64_t> assets);

 private:
  faces_db() = default;
  bool exec(const char* sql);
  bool migrate();
  void load_locked();
  std::int64_t assign_locked(std::span<const float> emb, float quality, const std::set<std::int64_t>& rejected,
                             bool may_start = true);
  // A weak clip frame's track (refine_params::track_ms): the one person the
  // clear frames near it, that it resembles, are in; 0 none or several.
  std::int64_t track_locked(std::int64_t asset, std::int64_t pts_ms, std::span<const float> emb,
                            const std::set<std::int64_t>& no);
  void join_locked(std::int64_t person, std::span<const float> emb);
  struct match {
    std::int64_t best = 0;
    float best_score = -2.0f, second = -2.0f;
  };
  match match_locked(std::span<const float> emb, const std::set<std::int64_t>& rejected, bool exemplars);
  const person_proto* exemplars_locked(std::int64_t person);
  void recompute_locked(std::int64_t person);
  expected merge_locked(std::int64_t into, std::int64_t from);
  result<std::int64_t> merge_logged_locked(std::int64_t into, std::int64_t from, std::int64_t cover_into,
                                           std::int64_t cover_from, bool pin);
  void remap_corrections_locked(std::int64_t into, std::int64_t from);
  void drop_person_locked(std::int64_t person);
  std::set<std::pair<std::int64_t, std::int64_t>> blocks_locked();
  bool share_frame_locked(std::int64_t a, std::int64_t b);
  // Two faces of one frame this alike are one face seen twice (a mirror, a
  // screen): not two people (refine_people's rule).
  [[nodiscard]] float twice_locked() const noexcept { return same_ + 2 * rules_.margin; }
  void keep_rejections_locked(const char* where_faces, std::int64_t asset);
  void pin_cover_locked(std::int64_t person, std::int64_t cover = 0);
  void touch_locked(std::int64_t person);
  void set_rerun_locked(bool on);
  void rules_current_locked();

  struct cluster {
    std::vector<float> sum;  // unnormalised
    std::uint32_t n = 0;
  };
  std::mutex m_;
  sqlite3* db_ = nullptr;
  std::string path_;
  float same_ = 0.4f;
  float ambiguous_ = 0.03f;
  refine_params rules_;  // the refinement's, for the online exemplars
  std::uint32_t dim_ = 128;
  std::string spec_;
  bool rerun_ = false;
  bool resettle_ = false;
  std::map<std::int64_t, cluster> clusters_;
  // Online matching's exemplars per person (core_mean dropped; none for a
  // person with no pinned face), and the person's size when built: rebuilt
  // lazily once stale, i.e. erased on an identity change, or a quarter
  // larger or smaller than then.
  struct exemplar_cache {
    person_proto proto;
    std::uint32_t n = 0;
  };
  std::map<std::int64_t, exemplar_cache> exemplars_;
  // Refinement state (in memory: rebuilt by the first, full, pass after open).
  std::set<std::int64_t> dirty_;               // persons whose faces changed
  std::set<std::int64_t> loose_;               // unassigned faces not yet judged
  std::map<std::int64_t, person_proto> protos_;  // cached, for clean persons
  std::map<std::int64_t, std::uint64_t> touched_at_;  // person -> touch generation
  std::uint64_t touch_gen_ = 0;
  // consolidate: the touch generation it last ran at, or every pair next time.
  std::uint64_t consolidated_gen_ = 0;
  bool consolidate_full_ = true;
  std::set<std::int64_t> rechecked_;           // assets re-analysed this session
  bool full_due_ = true;
  std::uint32_t incremental_since_full_ = 0;
  std::uint64_t serial_ = 0;
};

}  // namespace mv::ai

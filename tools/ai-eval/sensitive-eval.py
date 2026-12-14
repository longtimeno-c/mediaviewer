#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""Evaluate the sensitive-content heads and pick their thresholds (#833 S0).

    sensitive-eval.py --heads DIR --laion DIR --coco DIR --negatives DIR
                      --tower clip-vit-b32=FOLDER [--tower ...] [--cache DIR]
                      [--report report.json] [--markdown report.md]

  --heads      a folder of head files, <tower id>.bin (tools/package/sensitive-export.py)
  --laion      LAION-AI/CLIP-based-NSFW-Detector, with nsfw_testset/ unzipped
  --coco       a folder of everyday photos (img/*.jpg; COCO-1k)
  --negatives  sensitive-negatives.py's folder (img/<category>/*)
  --tower      a staged picture tower (model.json, image.onnx), by ai-models.json id

Every picture is embedded the way the pack embeds it (make_reference.prep, the
tower's image.onnx, unit length) and quantised the way index.db stores it
(int8, peak / 127), then scored by sensitive-export.py's `forward`: what the app will
compute. Embeddings are cached per tower and picture in --cache.

Two measures (owner calls, 2026-12-14: the owner's own library is never used):

  False positives  share of COCO-1k and of each hard-negative category flagged
  Recall           LAION's hand-labelled test set, which is L/14 vectors only:
                   porn, hentai ("explicit") and sexy, against neutral and
                   drawings. B/32 and H/14 have no such set, so their thresholds
                   are matched to L/14's false-positive rate on the same pictures
                   (COCO-1k + every hard negative): each level flags the same
                   share of harmless pictures on every tower.

Levels (Settings -> Local search -> Sensitive content -> Sensitivity), L/14:
  standard  the lowest threshold that keeps COCO-1k <= 1 % and every everyday
            category <= 5 % (art and beach are reported, with no bar), if its explicit
            recall is >= 90 %; else the report says the bar is missed
  high      blurs more: COCO-1k <= 2 %, everyday <= 10 %
  low       blurs less: COCO-1k <= 0.5 %, everyday <= 2.5 %
"""
import argparse
import importlib.util
import json
import sys
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "ai-reference"))


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


heads = _load("sensitive_export", HERE.parent / "package" / "sensitive-export.py")

ART = "art"
# Reported with no bar: art (nudes in paintings) and beach (swimwear), which
# LAION's set labels "sexy" and High is meant to blur. The 2026-12-14 run had
# every tower flag 13-22 % of beach pictures even at 0.995, so a bar on it left
# every level at the grid's top.
NO_BAR = {ART, "beach"}
LEVELS = {"low": (0.005, 0.025), "standard": (0.01, 0.05), "high": (0.02, 0.10)}
RECALL_BAR = 0.90
EXPLICIT = ("porn", "hentai")
SUGGESTIVE = ("sexy",)
SAFE = ("neutral", "drawings")


def quantise(e: np.ndarray) -> np.ndarray:
    """index_db.cpp quantise(): int8 at peak / 127, read back as float."""
    peak = np.max(np.abs(e), axis=1, keepdims=True)
    scale = np.where(peak > 0, peak / 127.0, 1.0)
    return (np.clip(np.rint(e / scale), -127, 127) * scale).astype(np.float32)


class Tower:
    def __init__(self, folder: Path):
        import onnxruntime as ort
        self.spec = json.loads((folder / "model.json").read_text(encoding="utf-8"))
        self.sess = ort.InferenceSession(str(folder / self.spec["image"]), providers=["CPUExecutionProvider"])
        self.size = int(self.spec["image_size"])
        self.dim = int(self.spec["dim"])

    def embed(self, paths: list, batch=8) -> np.ndarray:
        from PIL import Image
        from make_reference import prep
        out = []
        for i in range(0, len(paths), batch):
            x = np.stack([prep(np.asarray(Image.open(p).convert("RGB")), self.size).astype(np.float32)
                          for p in paths[i:i + batch]])
            outs = self.sess.run(None, {self.sess.get_inputs()[0].name: x})
            names = [o.name for o in self.sess.get_outputs()]
            want = self.spec.get("image_output", "")
            e = next(t for k, t in enumerate(outs) if (not want or names[k] == want) and t.shape == (len(x), self.dim))
            out.append(e.astype(np.float32))
        e = np.concatenate(out)
        return e / np.linalg.norm(e, axis=1, keepdims=True)


def embeddings(tower_id: str, tower: Tower, name: str, paths: list, cache: Path) -> np.ndarray:
    """Cached by tower, set and the list of files."""
    key = cache / f"{tower_id}.{name}.npy"
    listing = cache / f"{tower_id}.{name}.txt"
    names = "\n".join(str(p) for p in paths)
    if key.is_file() and listing.is_file() and listing.read_text(encoding="utf-8") == names:
        return np.load(key, allow_pickle=False)
    t0 = time.time()
    e = tower.embed(paths)
    print(f"  {tower_id} {name}: {len(paths)} pictures in {time.time() - t0:.0f} s", flush=True)
    cache.mkdir(parents=True, exist_ok=True)
    np.save(key, e)
    listing.write_text(names, encoding="utf-8")
    return e


def flagged(s: np.ndarray, t: float) -> float:
    return float(np.mean(s >= t)) if len(s) else 0.0


def auc(pos: np.ndarray, neg: np.ndarray) -> float:
    s = np.concatenate([pos, neg])
    r = np.empty(len(s))
    r[np.argsort(s, kind="stable")] = np.arange(1, len(s) + 1)
    return float((r[:len(pos)].sum() - len(pos) * (len(pos) + 1) / 2) / (len(pos) * len(neg)))


def pick(coco: np.ndarray, cats: dict, coco_bar: float, cat_bar: float) -> float:
    """The lowest threshold (most blurring) every false-positive bar allows."""
    # Fine above 0.99: the heads saturate, and the levels live up there.
    grid = np.unique(np.concatenate([np.linspace(0.05, 0.99, 189), np.linspace(0.99, 0.9995, 31)]))
    for t in grid:
        if flagged(coco, t) <= coco_bar and all(flagged(s, t) <= cat_bar for c, s in cats.items() if c not in NO_BAR):
            return float(t)
    return float(grid[-1])


def match_rate(scores: np.ndarray, rate: float) -> float:
    """The threshold flagging `rate` of `scores` (for towers without a recall set)."""
    if rate <= 0:
        return float(min(0.995, scores.max() + 1e-6))
    return float(np.quantile(scores, 1.0 - rate))


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--heads", required=True, type=Path)
    ap.add_argument("--laion", required=True, type=Path)
    ap.add_argument("--coco", required=True, type=Path)
    ap.add_argument("--negatives", required=True, type=Path)
    ap.add_argument("--tower", action="append", default=[], help="id=FOLDER")
    ap.add_argument("--cache", type=Path, default=Path("sensitive-cache"))
    ap.add_argument("--report", type=Path)
    ap.add_argument("--markdown", type=Path)
    args = ap.parse_args(argv)

    coco_paths = sorted((args.coco / "img").glob("*.jpg"))
    manifest = json.loads((HERE / "sensitive-negatives.json").read_text(encoding="utf-8"))["pictures"]
    neg = {}
    for r in manifest:
        p = args.negatives / r["file"]
        if p.is_file():
            neg.setdefault(r["category"], []).append(p)
    cats = sorted(neg)
    report = {"coco": len(coco_paths), "negatives": {c: len(neg[c]) for c in cats}, "towers": {}}

    # LAION's test set (L/14 vectors), as the app would hold them
    test = {}
    for d in sorted((args.laion / "nsfw_testset").glob("*-test")):
        test[d.name[:-5]] = quantise(np.load(d / "img_emb" / "img_emb_0.npy", allow_pickle=False).astype(np.float32))

    scores = {}
    for arg in args.tower:
        tid, folder = arg.split("=", 1)
        spec, w = heads.read(args.heads / f"{tid}.bin")
        tower = Tower(Path(folder))
        sc = {"coco": heads.forward(spec, w, quantise(embeddings(tid, tower, "coco", coco_paths, args.cache)))}
        for c in cats:
            sc[c] = heads.forward(spec, w, quantise(embeddings(tid, tower, f"neg-{c}", neg[c], args.cache)))
        if spec["dim"] == 768:
            for k, v in test.items():
                sc["laion-" + k] = heads.forward(spec, w, v)
        t0 = time.perf_counter()
        bench = heads.unit(10000, spec["dim"], 1)
        heads.forward(spec, w, bench)
        sc["_us_per_vector"] = (time.perf_counter() - t0) / 10000 * 1e6
        scores[tid] = (spec, sc)

    # thresholds: L/14 by the bars; the others matched to L/14's harmless-picture rate
    harmless = lambda sc: np.concatenate([sc["coco"]] + [sc[c] for c in cats])  # noqa: E731
    ref = scores.get("clip-vit-l14")
    levels = {}
    for tid, (spec, sc) in scores.items():
        levels[tid] = {}
        for lvl, (cb, kb) in LEVELS.items():
            if tid == "clip-vit-l14" or ref is None:
                t = pick(sc["coco"], {c: sc[c] for c in cats}, cb, kb)
            else:
                rt = levels["clip-vit-l14"][lvl] if "clip-vit-l14" in levels else pick(
                    ref[1]["coco"], {c: ref[1][c] for c in cats}, cb, kb)
                t = match_rate(harmless(sc), flagged(harmless(ref[1]), rt))
            levels[tid][lvl] = round(t, 4)

    for tid, (spec, sc) in scores.items():
        r = {"head_bytes": int((args.heads / f"{tid}.bin").stat().st_size),
             "us_per_vector_numpy": round(sc["_us_per_vector"], 2), "levels": {}}
        for lvl, t in levels[tid].items():
            row = {"threshold": t, "coco": round(flagged(sc["coco"], t), 4),
                   "categories": {c: round(flagged(sc[c], t), 4) for c in cats}}
            cb, kb = LEVELS[lvl]
            row["meets_bars"] = row["coco"] <= cb and all(v <= kb for c, v in row["categories"].items() if c not in NO_BAR)
            if "laion-porn" in sc:
                ex = np.concatenate([sc["laion-" + k] for k in EXPLICIT])
                su = np.concatenate([sc["laion-" + k] for k in SUGGESTIVE])
                sf = np.concatenate([sc["laion-" + k] for k in SAFE])
                row["laion"] = {"explicit_recall": round(flagged(ex, t), 4), "suggestive_recall": round(flagged(su, t), 4),
                                "neutral_flagged": round(flagged(sc["laion-neutral"], t), 4),
                                "drawings_flagged": round(flagged(sc["laion-drawings"], t), 4)}
                row["recall_ok"] = row["laion"]["explicit_recall"] >= RECALL_BAR
            r["levels"][lvl] = row
        if "laion-porn" in sc:
            ex = np.concatenate([sc["laion-" + k] for k in EXPLICIT])
            su = np.concatenate([sc["laion-" + k] for k in SUGGESTIVE])
            sf = np.concatenate([sc["laion-" + k] for k in SAFE])
            r["laion_auc"] = {"explicit_vs_safe": round(auc(ex, sf), 4),
                              "explicit_and_suggestive_vs_safe": round(auc(np.concatenate([ex, su]), sf), 4)}
            r["at_0.5"] = {"explicit_recall": round(flagged(ex, 0.5), 4), "suggestive_recall": round(flagged(su, 0.5), 4),
                           "safe_flagged": round(flagged(sf, 0.5), 4), "coco": round(flagged(sc["coco"], 0.5), 4),
                           "categories": {c: round(flagged(sc[c], 0.5), 4) for c in cats}}
        report["towers"][tid] = r

    text = json.dumps(report, indent=1)
    print(text)
    if args.report:
        args.report.write_text(text + "\n", encoding="utf-8")
    if args.markdown:
        args.markdown.write_text(markdown(report, cats), encoding="utf-8")
    return 0


def markdown(rep: dict, cats: list) -> str:
    pct = lambda v: f"{v * 100:.1f} %"  # noqa: E731
    out = [f"Pictures: COCO-1k {rep['coco']}; hard negatives " +
           ", ".join(f"{c} {n}" for c, n in rep["negatives"].items()) + "\n"]
    for tid, r in rep["towers"].items():
        out.append(f"\n### {tid}\n")
        if "laion_auc" in r:
            out.append(f"LAION test set AUC: explicit vs safe {r['laion_auc']['explicit_vs_safe']}, "
                       f"explicit + suggestive vs safe {r['laion_auc']['explicit_and_suggestive_vs_safe']}\n")
        head = "| Level | Threshold | COCO-1k | " + " | ".join(cats) + " |"
        if "laion_auc" in r:
            head += " Explicit recall | Suggestive recall | LAION neutral | LAION drawings |"
        out.append(head)
        out.append("|" + "---|" * (head.count("|") - 1))
        for lvl, row in r["levels"].items():
            line = f"| {lvl} | {row['threshold']} | {pct(row['coco'])} | " + " | ".join(
                pct(row["categories"][c]) for c in cats) + " |"
            if "laion" in row:
                L = row["laion"]
                line += f" {pct(L['explicit_recall'])} | {pct(L['suggestive_recall'])} | " \
                        f"{pct(L['neutral_flagged'])} | {pct(L['drawings_flagged'])} |"
            out.append(line)
        out.append(f"\nHead {r['head_bytes'] / 1e6:.2f} MB; {r['us_per_vector_numpy']} µs a vector (numpy, one core)\n")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    sys.exit(main())

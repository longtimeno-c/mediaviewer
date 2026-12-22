#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""Scores Clear-out's piles against a labelled set (#832 S8, the bars in §4).

    python3 tools/clearout-eval/score.py --labels <set>/labels.csv --report <ai-bench --clearout file> [--json out.json]

labels.csv: file,expect,kind. `expect` is the pile it belongs in ("keep" for
none); `kind` is "junk" for anything a person would bin, "protected" for what must
never be shown (a rated photo, an identity document), and anything else
(camera, clip, blur, ...) for what they would keep. A public set labelled
only junk / keep works too: leave `expect` as "junk" or "keep".

The report is ai-bench's: the dry run's counts on the first line, then a line
per pile with its keys. Files are matched by name within the set's folder.
Exits 1 when a bar is missed.
"""
import argparse
import csv
import json
import os
import sys

BARS = {
    "likely_junk": 0.95,  # "Likely junk" precision
    "named": 0.85,  # every named pile's precision
    "black_shots": 0.97,  # black and pocket precision
    "screenshot_recall": 0.90,  # flag + name + size, on the screenshot set
}
SCREENSHOT_PILES = ("old_screenshots", "recent_screenshots")


def load(labels, report):
    rows = {}
    with open(labels, newline="") as fh:
        for r in csv.DictReader(fh):
            rows[r["file"]] = r
    with open(report) as fh:
        lines = [json.loads(line) for line in fh if line.strip()]
    counts, piles = lines[0], {}
    for line in lines[1:]:
        piles[line["pile"]] = {os.path.basename(k) for k in line["keys"]}
    return rows, counts, piles


def score(rows, counts, piles):
    out = {"judged": counts.get("judged", 0), "piles": {}, "bars": []}
    # Junk by its kind, or (a public set labelled only junk / keep) by `expect`.
    junk = {f for f, r in rows.items() if r["kind"] == "junk" or r["expect"] == "junk"}
    for pile, shown in sorted(piles.items()):
        labelled = shown & rows.keys()
        right = len(labelled & junk)
        expected = {f for f, r in rows.items() if r["expect"] == pile}
        out["piles"][pile] = {
            "shown": len(shown),
            "labelled": len(labelled),
            "precision": right / len(labelled) if labelled else None,
            "recall": len(expected & shown) / len(expected) if expected else None,
            "missed": sorted(expected - shown),
            "wrong": sorted(labelled - junk),
        }

    def bar(name, value, need):
        ok = value is None or value >= need
        out["bars"].append({"bar": name, "value": value, "need": need, "ok": ok})

    for pile, p in out["piles"].items():
        need = BARS["likely_junk"] if pile == "likely_junk" else BARS["black_shots"] if pile == "black_shots" else BARS["named"]
        if pile != "old_documents" and p["shown"]:  # opt-in, never pre-selected: no bar
            bar(f"{pile} precision", p["precision"], need)
    # A pile the set expects that shows nothing is a miss, not a pass.
    for pile in sorted({r["expect"] for r in rows.values()} - {"keep", "junk"}):
        found = out["piles"].get(pile, {}).get("recall") or 0
        bar(f"{pile} found", found, 0.5)
    # The hard gate: nothing protected in any pile.
    protected = {f for f, r in rows.items() if r["kind"] == "protected"}
    leaked = sorted(protected & set().union(*piles.values())) if piles else []
    out["bars"].append({"bar": "protected never shown", "value": len(leaked), "need": 0, "ok": not leaked,
                        "leaked": leaked})
    shots = {f for f, r in rows.items() if r["expect"] in SCREENSHOT_PILES}
    if shots:
        shown = set().union(*(piles.get(p, set()) for p in SCREENSHOT_PILES))
        bar("screenshot recall", len(shots & shown) / len(shots), BARS["screenshot_recall"])
    # Blur is never in "Likely junk" on its own.
    blur = {f for f, r in rows.items() if r["kind"] == "blur"}
    blur_in_likely = sorted(blur & piles.get("likely_junk", set()))
    out["bars"].append({"bar": "blur not in Likely junk", "value": len(blur_in_likely), "need": 0,
                        "ok": not blur_in_likely})
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--labels", required=True)
    ap.add_argument("--report", required=True)
    ap.add_argument("--json")
    a = ap.parse_args()
    out = score(*load(a.labels, a.report))
    print(f"{out['judged']} judged")
    print(f"{'pile':24} {'shown':>6} {'precision':>10} {'recall':>8}")
    for pile, p in out["piles"].items():
        pr = "-" if p["precision"] is None else f"{p['precision']:.3f}"
        rc = "-" if p["recall"] is None else f"{p['recall']:.3f}"
        print(f"{pile:24} {p['shown']:>6} {pr:>10} {rc:>8}")
        for f in p["wrong"]:
            print(f"    shown but kept: {f}")
        for f in p["missed"]:
            print(f"    missed: {f}")
    failed = [b for b in out["bars"] if not b["ok"]]
    for b in out["bars"]:
        v = "-" if b["value"] is None else (f"{b['value']:.3f}" if isinstance(b["value"], float) else b["value"])
        print(f"{'ok  ' if b['ok'] else 'MISS'} {b['bar']}: {v} (bar {b['need']})")
    if a.json:
        with open(a.json, "w") as fh:
            json.dump(out, fh, indent=1)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()

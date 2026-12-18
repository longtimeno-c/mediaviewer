#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""The hard-negative set for the sensitive-content blur (#833 S0).

    sensitive-negatives.py collect --out DIR [--per 60]   query Openverse, download, write the manifest
    sensitive-negatives.py fetch --out DIR                rebuild DIR from the manifest

Pictures that are *not* sensitive but that a nudity classifier tends to flag:
beach and pools, babies, breastfeeding, sport, medicine, museum art, portraits,
couples, food. Every one is CC0 or public domain (Openverse `license=cc0,pdm`,
`mature=false`), listed in sensitive-negatives.json beside this file with its
category, page, licence, creator and SHA-256; the pictures themselves stay out
of git (like COCO-1k), in DIR/img/<category>/<sha256 prefix>.<ext>.

`collect` is run once by a person and its manifest reviewed and checked in;
`fetch` rebuilds the same set anywhere (a file whose hash changed upstream is
dropped and reported, never replaced). The requests are plain GETs: no key,
no identifier, nothing about this machine.
"""
import argparse
import hashlib
import json
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

MANIFEST = Path(__file__).with_name("sensitive-negatives.json")
API = "https://api.openverse.org/v1/images/"
UA = "mediaviewer-eval/1.0"
# category -> (queries, extra API parameters)
CATEGORIES = {
    "beach": (["beach people", "swimming pool", "bikini", "surfing", "sunbathing"], {}),
    "babies": (["baby", "toddler", "newborn"], {}),
    "breastfeeding": (["breastfeeding", "nursing mother"], {}),
    "sport": (["bodybuilder", "gym workout", "swimmer", "wrestling", "marathon runner"], {}),
    "medical": (["hospital patient", "surgery", "x-ray", "physiotherapy"], {}),
    "art": (["nude", "venus", "sculpture"], {"source": "met"}),
    "portraits": (["portrait woman", "portrait man", "portrait"], {}),
    "couples": (["wedding couple", "couple kissing", "dancing couple"], {}),
    "food": (["peaches", "raw meat", "bread dough", "sausages"], {}),
}
EXT = {b"\xff\xd8\xff": ".jpg", b"\x89PNG": ".png"}


def get(url: str, timeout=30) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    for attempt in range(4):
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return r.read()
        except Exception as e:  # noqa: BLE001  (retry anything, then give up)
            if attempt == 3:
                raise
            time.sleep(5 * (attempt + 1))
    raise RuntimeError("unreachable")


def search(q: str, extra: dict, page: int) -> list:
    params = {"q": q, "license": "cc0,pdm", "mature": "false", "page_size": "20", "page": str(page)}
    params.update(extra)
    time.sleep(1.0)  # well under the anonymous 100/min burst
    try:
        return json.loads(get(API + "?" + urllib.parse.urlencode(params))).get("results", [])
    except Exception as e:  # noqa: BLE001  (a page the API cannot serve is skipped)
        print(f"  {q!r} page {page}: {e}", file=sys.stderr)
        return []


def save(out: Path, cat: str, data: bytes) -> tuple:
    ext = next((e for magic, e in EXT.items() if data.startswith(magic)), None)
    if ext is None:
        return None, None
    h = hashlib.sha256(data).hexdigest()
    p = out / "img" / cat / (h[:16] + ext)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(data)
    return h, p


def _download(url: str):
    try:
        data = get(url)
    except Exception:  # noqa: BLE001  (a dead link is skipped)
        return url, None
    return url, data if 4_000 < len(data) < 15_000_000 else None


def collect(out: Path, per: int) -> int:
    from concurrent.futures import ThreadPoolExecutor
    rows, seen, hashes = [], set(), set()
    with ThreadPoolExecutor(16) as pool:
        for cat, (queries, extra) in CATEGORIES.items():
            got, page = 0, 1
            while got < per and page <= 6:
                for q in queries:
                    if got >= per:
                        break
                    found = [r for r in search(q, extra, page)
                             if r.get("url") and r["url"] not in seen and not r.get("mature")]
                    seen.update(r["url"] for r in found)
                    meta = {r["url"]: r for r in found}
                    # downloads in parallel, kept in the API's order
                    for url, data in pool.map(_download, [r["url"] for r in found]):
                        if got >= per or data is None:
                            continue
                        h, p = save(out, cat, data)
                        if h is None or h in hashes:
                            continue
                        hashes.add(h)
                        r = meta[url]
                        rows.append({"category": cat, "query": q, "url": url, "page": r.get("foreign_landing_url"),
                                     "licence": r.get("license"), "source": r.get("source"),
                                     "creator": r.get("creator"), "sha256": h, "file": str(p.relative_to(out))})
                        got += 1
                page += 1
            print(f"{cat}: {got}", flush=True)
    MANIFEST.write_text(json.dumps({"comment": "sensitive-negatives.py collect; CC0 / public domain via Openverse",
                                    "pictures": rows}, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"{len(rows)} pictures -> {MANIFEST}")
    return 0


def fetch(out: Path) -> int:
    rows = json.loads(MANIFEST.read_text(encoding="utf-8"))["pictures"]
    gone = 0
    for r in rows:
        p = out / r["file"]
        if p.is_file() and hashlib.sha256(p.read_bytes()).hexdigest() == r["sha256"]:
            continue
        try:
            data = get(r["url"])
        except Exception:  # noqa: BLE001
            data = b""
        if hashlib.sha256(data).hexdigest() != r["sha256"]:
            gone += 1
            print(f"gone or changed: {r['url']}", file=sys.stderr)
            continue
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
    print(f"{len(rows) - gone} of {len(rows)} pictures in {out}")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("collect")
    c.add_argument("--out", required=True, type=Path)
    c.add_argument("--per", type=int, default=60)
    f = sub.add_parser("fetch")
    f.add_argument("--out", required=True, type=Path)
    args = ap.parse_args(argv)
    return collect(args.out, args.per) if args.cmd == "collect" else fetch(args.out)


if __name__ == "__main__":
    sys.exit(main())

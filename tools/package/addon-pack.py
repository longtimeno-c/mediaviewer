#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""Pack and sign an add-on (docs/design/18 "Add-ons: how Import is installed").

    addon-pack.py pack [--addon import|places|driftwire|phone-access|vpn|ai|ai-audio|ai-docs|ai-faces|ai-cuda] --platform win-x64|macos \
        --src build/addons/<addon> --version 1.0.0 --key <ed25519-private-key-hex-file> --out dist/
    addon-pack.py ceiling dist/mediaviewer-addon-ai*-<platform>.json
    addon-pack.py stage-places --src build/addons/places [--downloads <cache> | --blob <places.mvgeo>]

writes, for the release to publish beside the app's own assets:

    mediaviewer-addon-<addon>-<platform>.zip        the files, and nothing else
    mediaviewer-addon-<addon>-<platform>.json       the manifest (schema 1)
    mediaviewer-addon-<addon>-<platform>.json.sig   64-byte raw Ed25519, detached

Milestone H (docs/design/17 "The AI pack") adds the AI pack's pieces: `ai` (the
Core: mv_ai, ONNX Runtime, the CLIP towers, the chrome), and the model-only
or runtime-only pieces `ai-faces` and `ai-cuda` (`part_of: ai`, no native
entry, no chrome). Model files carry the licence tools/package/ai-models.py
recorded in the staged `licences.json`; a licence outside the allowed set
fails the pack (the weights-licence gate). `ceiling` refuses a family whose
supported installed combination exceeds 5 GB (docs/design/17).

The manifest lists every file with its SHA-256, size and licence, the host API
range the add-on supports, and the archive's own name, size and SHA-256. It
is signed with the update-manifest key (tools/package/update-signing.md), and
the app refuses anything else: a changed byte, a missing file, an extra file,
an unsigned or wrongly signed manifest, the wrong platform, or a host API
outside the range. The private key never touches the repository or a log.

On macOS the add-on is universal, like the app (D9 amended 2026-09-24): build
it on both architectures and join the two `build*/addons/import` trees with
tools/mac/lipo_merge.py before packing. The bundle and dylib must then be Developer ID-signed (same Team
ID as the app, for library validation) before packing; the archive is made
with `ditto -c -k` so the code signature survives, and notarization of the
archive follows the app's own procedure (RELEASING.md).
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile

# Code licences, plus two for data (2026-10-11, docs/design/27): the Places add-on's
# place database is GeoNames (CC-BY-4.0: attribution, which its LICENSES/NOTICE.txt,
# the About box and THIRD-PARTY.md carry) and Natural Earth (public domain, which
# SPDX has no identifier for, hence the LicenseRef marker). A file's licence may be
# an SPDX "A AND B" expression; every part must be allowed.
#
# #354 (2026-10-16): the AI pack's PDFium carries the permissive notices of what
# is built into it: FreeType (FTL) and libjpeg-turbo (IJG), both already in the
# base app (THIRD-PARTY.md), ICU (Unicode-3.0), libpng (libpng-2.0) and
# Anti-Grain Geometry 2.3 (a notice-only permission SPDX has no identifier for).
ALLOWED_LICENCES = {"GPL-3.0-or-later", "MIT", "Apache-2.0", "BSD-2-Clause", "BSD-3-Clause",
                    "Zlib", "ISC", "CC0-1.0", "CC-BY-4.0", "LicenseRef-PublicDomain",
                    "FTL", "IJG", "Unicode-3.0", "libpng-2.0", "LicenseRef-AGG-2.3"}
# Weights a pack only points to (`remote`, fetched on request, never in the zip),
# not code it ships: Enhance's Restyle (InstructPix2Pix) is CreativeML OpenRAIL-M,
# accepted by the owner 2026-11-03 (docs/plans/edit-adjust.md owner call 2). Its
# use restrictions are passed on with the model's credit.
REMOTE_ONLY_LICENCES = {"CreativeML-OpenRAIL-M"}
# PDFium as bblanchon/pdfium-binaries builds it (cmake/ai.cmake): PDFium itself
# (BSD-3-Clause) and its licenses/ folder's parts, shipped in LICENSES/pdfium.
PDFIUM_LICENCE = ("BSD-3-Clause AND BSD-2-Clause AND Apache-2.0 AND MIT AND Zlib AND FTL AND IJG"
                  " AND Unicode-3.0 AND libpng-2.0 AND LicenseRef-AGG-2.3")
# #354 D3: the Documents piece's notice names its text model (ai-models.json).
DOCS_NOTICE = ("Document search by meaning for MediaViewer's Local search. Model: all-MiniLM-L6-v2 (Apache-2.0; ONNX export by Xenova).\n"
               "Runs on this computer only; what your documents say never leaves it.\n")
# Family ceilings (installed size). The ai family's 5 GB one is retired
# (owner, 2026-10-18; docs/design/12): its pieces carry no upstream model, they
# fetch them (`remote`), so none is set. `ceiling` still checks any listed here.
CEILINGS = {}

# What ships, per add-on and platform. Anything else in the build folder stays
# out. `licences`: (prefix, SPDX) for files the staged licences.json does not
# name; the add-on's own code is GPL-3.0-or-later.
ADDONS = {
    "import": {
        "name": "Import",
        "host_api": {"min": 1, "max": 1},  # MV_ADDON_HOST_API range this build supports
        # docs/design/25 (2026-10-03): what the add-on contributes, so the app names
        # none of it. The chromes read these; an older manifest without them
        # gets the hosts' built-in Import rows.
        "description": ("Copy a card or folder into your library: skips what is already there by "
                        "content, verifies every copy, sorts by date. Never deletes from the card."),
        "contributes": {
            "commands": [
                {"id": "open", "name": "Import…", "windows": "Ctrl+Shift+I", "mac": "Cmd+Shift+I",
                 "modes": "viewing", "payload": "marks"},
                {"id": "import_now", "name": "Import marked now", "windows": "Ctrl+Shift+F7",
                 "mac": "Cmd+Shift+F7", "modes": "viewing", "payload": "marked_or_current"},
            ],
            "hint": {"on": "card", "text": "Card inserted — install Import?"},
        },
        "files": {
            "win-x64": {
                "native": "mv_import.dll",
                "chrome": "MediaViewer.Import.Chrome.dll",
                "include": ["mv_import.dll", "MediaViewer.Import.Chrome.dll",
                            "MediaViewer.Import.Chrome.deps.json"],
            },
            "macos": {
                "native": "libmv_import.dylib",
                "chrome": "Import.bundle",
                "include": ["libmv_import.dylib", "Import.bundle"],
            },
        },
        "licences": [],
        "notice": ("Import add-on for MediaViewer. GPL-3.0-or-later. Uses SQLite (public domain).\n"
                   "Content hashes use BLAKE3 (CC0-1.0) and signatures libsodium (ISC), both in the app.\n"),
    },
    # Places (docs/design/27, 2026-10-11): an add-on that carries its own code and its
    # own data. mv_places links src/geo; data/places.mvgeo is the place database the
    # `stage-places` step builds into the add-on's folder before packing. No chrome:
    # the hosts render its view tree. Its description and contributions (the Place
    # section, the search provider, the settings page; no bar item, no window, owner
    # 2026-10-12) live in src/addons/places/manifest.json, which the tests read too.
    "places": {
        "name": "Places",
        "host_api": {"min": 3, "max": 3},  # table v3: screens and slots
        "manifest_json": "src/addons/places/manifest.json",
        "files": {
            "win-x64": {"native": "mv_places.dll", "chrome": "", "include": ["mv_places.dll", "data"]},
            "macos": {"native": "libmv_places.dylib", "chrome": "", "include": ["libmv_places.dylib", "data"]},
        },
        "licences": [("data/places.mvgeo", "CC-BY-4.0 AND LicenseRef-PublicDomain")],
        "notice": ("Places add-on for MediaViewer. GPL-3.0-or-later.\n"
                   "Place names: GeoNames (https://www.geonames.org), CC-BY 4.0.\n"
                   "Country and region outlines: Natural Earth (https://www.naturalearthdata.com), public domain.\n"
                   "Computed on this computer from the data in this package; no coordinates are sent anywhere.\n"),
    },
    # Driftwire (docs/design/28, issues #410 / #413): send files to a MediaViewer
    # nearby over Wi-Fi or Bluetooth. Code only, no chrome: the hosts render its
    # window. Its description and contributions (one window, the "Send with
    # Driftwire…" context entry, one key-less command) live in
    # src/addons/driftwire/manifest.json, which the tests read too.
    "driftwire": {
        "name": "Driftwire",
        "host_api": {"min": 3, "max": 3},  # table v3: screens and slots
        "manifest_json": "src/addons/driftwire/manifest.json",
        "files": {
            "win-x64": {"native": "mv_driftwire.dll", "chrome": "", "include": ["mv_driftwire.dll"]},
            "macos": {"native": "libmv_driftwire.dylib", "chrome": "",
                      "include": ["libmv_driftwire.dylib"]},
        },
        "licences": [],
        "notice": ("Driftwire add-on for MediaViewer. GPL-3.0-or-later.\n"
                   "Its link is encrypted with libsodium (ISC) and files are checked with BLAKE3 (CC0-1.0):\n"
                   "linked in on macOS, the app's own copies on Windows.\n"
                   "Its TLS is BoringSSL (Apache-2.0), linked in on both.\n"
                   "Files move only to a MediaViewer the person there accepted, over the local network\n"
                   "or Bluetooth. No account, no cloud, no internet relay.\n"),
    },
    # Phone access (docs/plans/phone-access-addon.md, owner 2026-11-14): the
    # Synology path, this computer as the server and their setup, out of the base
    # app. Code only, no chrome: the hosts draw its card in Settings -> Phone
    # access from src/addons/phone/manifest.json, which the tests read too.
    "phone-access": {
        "name": "Phone access",
        "host_api": {"min": 3, "max": 3},  # table v3: screens and slots
        "manifest_json": "src/addons/phone/manifest.json",
        "files": {
            # host/: the driftwire program (and on Windows the DLLs it loads), which the
            # add-on installs for "This computer" (docs/plans/phone-access-addon.md §8).
            "win-x64": {"native": "mv_phone_access.dll", "chrome": "", "include": ["mv_phone_access.dll", "host"]},
            "macos": {"native": "libmv_phone_access.dylib", "chrome": "",
                      "include": ["libmv_phone_access.dylib", "host"]},
        },
        "licences": [],
        "notice": ("Phone access add-on for MediaViewer. GPL-3.0-or-later.\n"
                   "Its link is encrypted with libsodium (ISC) and files are checked with BLAKE3 (CC0-1.0),\n"
                   "linked in on both. Its pairing QR follows Project Nayuki's QR Code generator (MIT).\n"
                   "host/ carries the driftwire program (GPL-3.0-or-later), which links libsodium (ISC),\n"
                   "BLAKE3 (CC0-1.0), BoringSSL (Apache-2.0) and FTXUI (MIT); on Windows the Visual C++\n"
                   "runtime beside it is Microsoft's redistributable.\n"
                   "It talks only to the server you set up (a Synology, this computer, another computer you\n"
                   "run) and to phones you paired. No account, no cloud.\n"),
    },
    # The VPN (docs/plans/vpn-addon.md, owner 2026-11-19): the Tunnel, All traffic,
    # Connect to a VPN host and hosting through Phone access, on one settings page.
    # Code only, no chrome: the hosts draw its page from src/addons/vpn/manifest.json.
    # The Mac's packet tunnel provider is in the app's bundle, not here.
    "vpn": {
        "name": "VPN",
        "host_api": {"min": 3, "max": 3},  # table v3: screens and slots
        "manifest_json": "src/addons/vpn/manifest.json",
        "files": {
            "win-x64": {"native": "mv_vpn.dll", "chrome": "", "include": ["mv_vpn.dll"]},
            "macos": {"native": "libmv_vpn.dylib", "chrome": "", "include": ["libmv_vpn.dylib"]},
        },
        "licences": [],
        "notice": ("VPN add-on for MediaViewer. GPL-3.0-or-later.\n"
                   "Its link is encrypted with libsodium (ISC); its TLS is BoringSSL (Apache-2.0),\n"
                   "linked in on both.\n"
                   "Your traffic goes only through a server you run: your own computer, your NAS or\n"
                   "your relay server. No VPN company, no account.\n"),
    },
    # Enhance (#297): a restored copy of the photo, clip or audio file on screen. Code
    # and each kind's models/<kind>/model.json; the weights are never in the zip: the
    # staged remote.json pins them (Hugging Face URL, size, SHA-256, licence) and the
    # add-on fetches a kind's on the person's click. No chrome: the hosts render its
    # sheet and its settings page, from src/addons/enhance/manifest.json.
    "enhance": {
        "name": "Enhance",
        "host_api": {"min": 3, "max": 3},  # table v3: screens and slots
        "manifest_json": "src/addons/enhance/manifest.json",
        "files": {
            "win-x64": {"native": "mv_enhance.dll", "chrome": "",
                        "include": ["mv_enhance.dll", "onnxruntime.dll", "onnxruntime_providers_shared.dll"],
                        "optional": ["models"]},
            "macos": {"native": "libmv_enhance.dylib", "chrome": "",
                      "arch": "arm64",  # ONNX Runtime 1.30 ships no x86_64 macOS build
                      "include": ["libmv_enhance.dylib", "libonnxruntime.dylib"],
                      "optional": ["models"]},
        },
        # OpenCV (the merge tools) is linked into the add-on's own library.
        "licences": [("onnxruntime", "MIT"), ("libonnxruntime", "MIT")],
        "ship_notices": ["ThirdPartyNotices.txt", "LICENSE-OpenCV.txt"],
        # One weights file is at most 5 GB (#297, owner 2026-10-10); the add-on
        # refuses a bigger pin before any request, and so does packing.
        "max_remote_bytes": 5_000_000_000,
        "notice": ("Enhance add-on for MediaViewer. GPL-3.0-or-later. ONNX Runtime (MIT, Microsoft).\n"
                   "Merging photos uses OpenCV (Apache-2.0, LICENSE-OpenCV.txt).\n"
                   "Its models are not in this package: each is downloaded from Hugging Face, at the\n"
                   "pinned revision and checked against its SHA-256, only when the person asks for it.\n"
                   "Each model's licence is listed with it in the signed manifest.\n"
                   "Enhance image's models, credited: Real-HAT-GAN SRx4 sharper (HAT, Xiangyu Chen et al.,\n"
                   "XPixelGroup; ONNX by MahoCommerce; Apache-2.0); 4xRealWebPhoto v4 (DAT-2) by Philip Hofmann\n"
                   "(CC-BY-4.0, https://huggingface.co/Phips/4xRealWebPhoto_v4_dat2, unmodified);\n"
                   "SCUNet real-PSNR (Kai Zhang et al., KAIR; ONNX by deepghs; Apache-2.0);\n"
                   "NAFNet-REDS-width64 and NAFNet-GoPro-width64 (Liangyu Chen et al., MEGVII; ONNX by deepghs; MIT).\n"
                   "Files are enhanced on this computer; nothing about them is sent anywhere.\n"),
    },
    "ai": {
        "name": "AI",
        "host_api": {"min": 2, "max": 2},  # needs host table 2's pixels
        "files": {
            "win-x64": {
                "native": "mv_ai.dll",
                "chrome": "MediaViewer.Ai.Chrome.dll",
                "include": ["mv_ai.dll", "onnxruntime.dll", "onnxruntime_providers_shared.dll", "pdfium.dll",
                            "MediaViewer.Ai.Chrome.dll", "MediaViewer.Ai.Chrome.deps.json", "models"],
            },
            "macos": {
                "native": "libmv_ai.dylib",
                "chrome": "AI.bundle",
                "arch": "arm64",  # ONNX Runtime 1.30 ships no x86_64 macOS build
                "include": ["libmv_ai.dylib", "libonnxruntime.dylib", "libpdfium.dylib", "AI.bundle", "models"],
            },
        },
        "licences": [("onnxruntime", "MIT"), ("libonnxruntime", "MIT"),
                     ("pdfium.dll", PDFIUM_LICENCE), ("libpdfium.dylib", PDFIUM_LICENCE)],
        "notice": ("Local search (the AI pack) for MediaViewer. GPL-3.0-or-later.\n"
                   "ONNX Runtime (MIT, Microsoft). OpenAI CLIP ViT-B/32 and ViT-L/14 weights (MIT),\n"
                   "ONNX exports by Xenova (MIT). Uses SQLite (public domain) in the app.\n"
                   "PDFium (BSD-3-Clause, The PDFium Authors; built by bblanchon/pdfium-binaries)\n"
                   "reads the text of PDFs; its parts' notices are in LICENSES/pdfium.\n"
                   "Runs entirely on this computer; nothing is sent anywhere.\n"),
        "ship_notices": ["ThirdPartyNotices.txt"],
        # (folder beside mv_ai, folder under LICENSES/): PDFium's licenses/ (#354).
        "ship_notice_dirs": [("pdfium-licenses", "pdfium")],
    },
    "ai-audio": {
        "name": "AI Audio",
        "part_of": "ai",
        "host_api": {"min": 2, "max": 2},
        "files": {
            "win-x64": {"include": ["models"]},
            "macos": {"arch": "arm64", "include": ["models"]},
        },
        "licences": [],
        "notice": ("Audio search for MediaViewer's Local search: what clips sound like and what is said\n"
                   "in them. Models: LAION CLAP (Apache-2.0), OpenAI Whisper base and small\n"
                   "(Apache-2.0; ONNX exports by Xenova / onnx-community). Runs on this computer only.\n"),
    },
    "ai-docs": {
        "name": "AI Documents",
        "part_of": "ai",
        "host_api": {"min": 2, "max": 2},
        "files": {
            "win-x64": {"include": ["models"]},
            "macos": {"arch": "arm64", "include": ["models"]},
        },
        "licences": [],
        "notice": DOCS_NOTICE,
    },
    "ai-faces": {
        "name": "AI Faces",
        "part_of": "ai",
        "host_api": {"min": 2, "max": 2},
        "files": {
            "win-x64": {"include": ["models"]},
            "macos": {"arch": "arm64", "include": ["models"]},
        },
        "licences": [],
        "notice": ("People (face search) for MediaViewer's Local search. Models: YuNet (MIT,\n"
                   "Shiqi Yu), AdaFace IR-50 (MIT, CVLface; fp16 ONNX export). Face data never leaves\n"
                   "this computer.\n"),
    },
    # #482: the Maxxed tier's picture tower (OpenCLIP ViT-H/14, our fp16 export,
    # ~2 GB): too large to ride in the Core pack, and each file stays under
    # GitHub's 2 GiB asset limit. Only Maxxed installs it.
    "ai-large": {
        "name": "AI Large",
        "part_of": "ai",
        "host_api": {"min": 2, "max": 2},
        "files": {
            "win-x64": {"include": ["models"]},
            "macos": {"arch": "arm64", "include": ["models"]},
        },
        "licences": [],
        "notice": ("Large pictures for MediaViewer's Local search (the Maxxed tier): OpenCLIP ViT-H/14\n"
                   "trained on LAION-2B (MIT, LAION; fp16 ONNX export by MediaViewer). Runs on this computer only.\n"),
    },
    "ai-cuda": {
        "name": "AI CUDA",
        "part_of": "ai",
        "host_api": {"min": 2, "max": 2},
        "files": {
            "win-x64": {"include": ["onnxruntime.dll", "onnxruntime_providers_shared.dll",
                                    "onnxruntime_providers_cuda.dll"]},
        },
        # LICENSES/LICENSE is ONNX Runtime's own (MIT), shipped beside its notices.
        "licences": [("onnxruntime", "MIT"), ("LICENSES/LICENSE", "MIT")],
        "notice": ("NVIDIA acceleration for MediaViewer's Local search: ONNX Runtime's CUDA build\n"
                   "(MIT, Microsoft). The CUDA runtime and cuDNN are NOT included: they are\n"
                   "NVIDIA's, installed by the user (CUDA 13 and cuDNN 9, on PATH); without them\n"
                   "Local search runs on the CPU.\n"),
        "ship_notices": ["LICENSE", "ThirdPartyNotices.txt"],
    },
}

LICENCE = "GPL-3.0-or-later"
# Import's, kept for callers of the Milestone G interface.
ADDON_ID = "import"
FILES = ADDONS["import"]["files"]
NOTICE = ADDONS["import"]["notice"]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


ROOT = Path(__file__).resolve().parents[2]


def pinned_public_key_hex() -> str:
    """The key every app build trusts (UpdateKeys.ProductionPublicKeyHex; the
    native copy in src/addon/manifest.cpp is tested to agree)."""
    cs = (ROOT / "src.managed/MediaViewer.Updater/UpdateKeys.cs").read_text()
    m = re.search(r'ProductionPublicKeyHex\s*=\s*"([0-9a-f]{64})"', cs)
    if not m:
        raise ValueError("ProductionPublicKeyHex not found in UpdateKeys.cs")
    return m[1]


def public_key_hex(key) -> str:
    from cryptography.hazmat.primitives import serialization
    return key.public_key().public_bytes(serialization.Encoding.Raw,
                                         serialization.PublicFormat.Raw).hex()


def load_private_key(path: Path):
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    raw = bytes.fromhex(path.read_text().strip())
    if len(raw) == 64:  # libsodium secret key: seed || public key
        raw = raw[:32]
    if len(raw) != 32:
        raise ValueError("expected a 32-byte Ed25519 seed (or 64-byte libsodium key), hex")
    return Ed25519PrivateKey.from_private_bytes(raw)


def licence_of(rel: str, addon: dict, staged: dict) -> str:
    if rel in staged:
        return staged[rel]
    for prefix, spdx in addon.get("licences", []):
        if rel.startswith(prefix):
            return spdx
    return LICENCE


def licence_allowed(spdx: str) -> bool:
    """One allowed identifier, or an SPDX conjunction ("A AND B") of allowed ones."""
    parts = [p.strip() for p in spdx.split(" AND ")]
    return bool(parts) and all(p in ALLOWED_LICENCES for p in parts)


def addon_metadata(addon: dict) -> dict:
    """description and contributes, inline or from the add-on's manifest.json."""
    meta = {k: addon[k] for k in ("description", "contributes") if addon.get(k)}
    if addon.get("manifest_json"):
        doc = json.loads((ROOT / addon["manifest_json"]).read_text(encoding="utf-8"))
        meta.update({k: doc[k] for k in ("description", "contributes") if doc.get(k)})
    return meta


def stage_places(args) -> Path:
    """Puts the place database into the Places add-on's build folder as
    data/places.mvgeo: built now by tools/geo/build_places.py from its pinned
    downloads (cached in --downloads), or copied from --blob (CI's cached build
    of the same script revision). Nothing else goes into data/."""
    src = Path(args.src)
    data = src / "data"
    if data.exists():
        shutil.rmtree(data)
    data.mkdir(parents=True)
    out = data / "places.mvgeo"
    if args.blob:
        shutil.copy2(args.blob, out)
    else:
        cmd = [sys.executable, "-I", str(ROOT / "tools/geo/build_places.py"),
               "--downloads", str(args.downloads), "--out", str(out)]
        if args.accept_upstream:
            cmd.append("--accept-upstream")
        subprocess.run(cmd, check=True)
    head = out.read_bytes()[:6]
    if head != b"MVGEO\x1a":
        raise ValueError(f"{out} is not a place database")
    print(f"staged {out}: {out.stat().st_size} bytes")
    return out


def collect(src: Path, platform: str, stage: Path, addon_id: str = "import") -> list:
    addon = ADDONS[addon_id]
    spec = addon["files"][platform]
    stage.mkdir(parents=True, exist_ok=True)
    for name in spec["include"] + [o for o in spec.get("optional", []) if (src / o).exists()]:
        item = src / name
        if not item.exists():
            raise FileNotFoundError(f"{name} is missing from {src}")
        if item.is_dir():
            shutil.copytree(item, stage / name, symlinks=True)
        else:
            shutil.copy2(item, stage / name)
    (stage / "LICENSES").mkdir(exist_ok=True)
    (stage / "LICENSES" / "NOTICE.txt").write_text(addon["notice"])
    for notice in addon.get("ship_notices", []):
        if (src / notice).exists():
            shutil.copy2(src / notice, stage / "LICENSES" / notice)
    for folder, to in addon.get("ship_notice_dirs", []):
        if (src / folder).is_dir():
            shutil.copytree(src / folder, stage / "LICENSES" / to, dirs_exist_ok=True)
    # Model files name their licence in the staged licences.json (ai-models.py).
    staged = {}
    if (src / "licences.json").exists():
        staged = json.loads((src / "licences.json").read_text(encoding="utf-8"))
    files = []
    for p in sorted(stage.rglob("*")):
        if p.is_symlink():
            raise ValueError(f"{p.relative_to(stage)} is a symlink; the app never follows links")
        if p.is_file():
            rel = p.relative_to(stage).as_posix()
            spdx = licence_of(rel, addon, staged)
            if not licence_allowed(spdx):
                raise ValueError(f"{rel} is licensed {spdx}: not redistributable in the pack")
            files.append({"path": rel, "sha256": sha256_file(p), "size": p.stat().st_size,
                          "licence": spdx})
    return files


def make_archive(stage: Path, archive: Path, platform: str):
    if archive.exists():
        archive.unlink()
    if platform == "macos" and shutil.which("ditto"):
        subprocess.run(["ditto", "-c", "-k", str(stage), str(archive)], check=True)
        return
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
        for p in sorted(stage.rglob("*")):
            if p.is_file():
                z.write(p, p.relative_to(stage).as_posix())


def read_remote(src: Path, max_bytes: int = 0) -> list:
    """ai-models.py --upstream remote's list: files the add-on fetches on install
    (docs/plans/model-tiers.md T3). Signed into the manifest, never shipped."""
    path = src / "remote.json"
    if not path.exists():
        return []
    remote = json.loads(path.read_text(encoding="utf-8"))
    seen = set()
    for r in remote:
        if set(r) != {"url", "path", "size", "sha256", "licence"}:
            raise ValueError(f"remote entry {r.get('path')} has unexpected fields")
        if not r["url"].startswith("https://huggingface.co/") or any(c in r["url"] for c in "?#"):
            raise ValueError(f"{r['path']}: only plain Hugging Face URLs are fetched")
        if not re.fullmatch(r"[0-9a-f]{64}", r["sha256"]) or not isinstance(r["size"], int) or r["size"] <= 0:
            raise ValueError(f"{r['path']}: needs a size and a SHA-256")
        if max_bytes and r["size"] > max_bytes:
            raise ValueError(f"{r['path']}: {r['size']} bytes is over the add-on's {max_bytes}-byte cap per file")
        if not licence_allowed(r["licence"]) and r["licence"] not in REMOTE_ONLY_LICENCES:
            raise ValueError(f"{r['path']} is licensed {r['licence']}: not one the pack may point to")
        if r["path"].startswith("/") or ".." in r["path"].split("/") or "\\" in r["path"] or r["path"].lower() in seen:
            raise ValueError(f"{r['path']}: not a safe relative path, or listed twice")
        seen.add(r["path"].lower())
    return remote


def build_manifest(platform: str, version: str, files: list, archive: Path,
                   addon_id: str = "import", remote: list = None) -> bytes:
    addon = ADDONS[addon_id]
    spec = addon["files"][platform]
    manifest = {
        "schema": 1,
        "id": addon_id,
        "name": addon["name"],
        "version": version,
        "platform": platform,
        "host_api": addon["host_api"],
        "installed_size": sum(f["size"] for f in files),
        "native": spec.get("native", ""),
        "chrome": spec.get("chrome", ""),
        "archive": {"path": archive.name, "sha256": sha256_file(archive),
                    "size": archive.stat().st_size},
        "files": files,
    }
    if remote:
        manifest["remote"] = remote
        manifest["download_size"] = sum(r["size"] for r in remote)
    if addon.get("part_of"):
        manifest["part_of"] = addon["part_of"]
    manifest.update(addon_metadata(addon))
    if spec.get("arch"):
        manifest["arch"] = spec["arch"]
    return (json.dumps(manifest, indent=1, sort_keys=False) + "\n").encode()


def pack(args) -> Path:
    if not re.fullmatch(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)", args.version):
        raise ValueError("version must be x.y.z")
    key = load_private_key(Path(args.key))
    # A release signed with any other key is refused by every app; fail here.
    if args.require_pinned_key and public_key_hex(key) != pinned_public_key_hex():
        raise ValueError("the signing key is not the pinned update key (UpdateKeys.cs)")
    addon_id = getattr(args, "addon", None) or "import"
    if args.platform not in ADDONS[addon_id]["files"]:
        raise ValueError(f"{addon_id} is not built for {args.platform}")
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    base = f"mediaviewer-addon-{addon_id}-{args.platform}"
    stage = out / (base + ".stage")
    if stage.exists():
        shutil.rmtree(stage)
    files = collect(Path(args.src), args.platform, stage, addon_id)
    remote = read_remote(Path(args.src), ADDONS[addon_id].get("max_remote_bytes", 0))
    shipped = {f["path"].lower() for f in files}
    clash = [r["path"] for r in remote if r["path"].lower() in shipped]
    if clash:
        raise ValueError(f"{clash[0]} is both shipped and fetched")
    archive = out / (base + ".zip")
    make_archive(stage, archive, args.platform)
    manifest = build_manifest(args.platform, args.version, files, archive, addon_id, remote)
    (out / (base + ".json")).write_bytes(manifest)
    (out / (base + ".json.sig")).write_bytes(key.sign(manifest))
    shutil.rmtree(stage)
    fetched = f", {len(remote)} fetched on install" if remote else ""
    print(f"packed {base}: {len(files)} files, {archive.stat().st_size} bytes{fetched}")
    return out / (base + ".json")


def verify(args) -> int:
    """Signature and archive checks, the same rules the app applies first."""
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
    from cryptography.exceptions import InvalidSignature
    manifest_path = Path(args.manifest)
    data = manifest_path.read_bytes()
    sig = Path(str(manifest_path) + ".sig").read_bytes()
    pub = Ed25519PublicKey.from_public_bytes(bytes.fromhex(args.public_key))
    try:
        pub.verify(sig, data)
    except InvalidSignature:
        print("bad_signature")
        return 1
    m = json.loads(data)
    archive = manifest_path.parent / m["archive"]["path"]
    if sha256_file(archive) != m["archive"]["sha256"] or archive.stat().st_size != m["archive"]["size"]:
        print("archive_mismatch")
        return 1
    print("ok")
    return 0


def ceiling(args) -> int:
    """Every supported installed combination of a family within its ceiling:
    the parent, plus at most one vendor runtime piece, plus every model piece."""
    by_family = {}
    for path in args.manifests:
        m = json.loads(Path(path).read_bytes())
        family = m.get("part_of") or m["id"]
        by_family.setdefault(family, []).append(m)
    bad = 0
    for family, members in by_family.items():
        limit = CEILINGS.get(family)
        if not limit:
            continue
        runtimes = [m for m in members if m["id"].startswith(family + "-") and not m["native"]
                    and any(f["path"].endswith((".dll", ".dylib", ".so")) for f in m["files"])]
        others = [m for m in members if m not in runtimes]
        base = sum(m["installed_size"] for m in others)
        worst = base + max((m["installed_size"] for m in runtimes), default=0)
        print(f"{family}: largest supported combination {worst / 1e9:.3f} GB of {limit / 1e9:.1f} GB")
        if worst > limit:
            print(f"{family}: over the ceiling", file=sys.stderr)
            bad = 1
    return bad


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pack")
    p.add_argument("--addon", choices=sorted(ADDONS), default="import")
    p.add_argument("--platform", choices=["macos", "win-x64"], required=True)
    p.add_argument("--src", required=True)
    p.add_argument("--version", required=True)
    p.add_argument("--key", required=True, help="file holding the Ed25519 private key, hex")
    p.add_argument("--out", required=True)
    p.add_argument("--require-pinned-key", action="store_true",
                   help="fail unless the key is the one the app pins (release builds)")
    v = sub.add_parser("verify")
    v.add_argument("manifest")
    v.add_argument("--public-key", required=True, help="32-byte Ed25519 public key, hex")
    c = sub.add_parser("ceiling")
    c.add_argument("manifests", nargs="+")
    s = sub.add_parser("stage-places", help="put data/places.mvgeo into the Places add-on's folder")
    s.add_argument("--src", required=True, help="the add-on's build folder (build/addons/places)")
    s.add_argument("--downloads", default="build/geo-downloads",
                   help="build_places.py's download cache, outside the source tree")
    s.add_argument("--blob", help="an already built place database to copy instead")
    s.add_argument("--accept-upstream", action="store_true",
                   help="pass to build_places.py: take changed GeoNames files (prints the hash to pin)")
    args = ap.parse_args(argv)
    if args.cmd == "pack":
        pack(args)
        return 0
    if args.cmd == "stage-places":
        stage_places(args)
        return 0
    if args.cmd == "ceiling":
        return ceiling(args)
    return verify(args)


if __name__ == "__main__":
    sys.exit(main())

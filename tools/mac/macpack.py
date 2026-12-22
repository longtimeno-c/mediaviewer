#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""MediaViewer.app packaging (PR 20, docs/design/13 "macOS first install", docs/design/15).

  macpack.py assemble ...   build/MediaViewer.app, ad-hoc signed (CMake's
                            `mediaviewer_app` target runs this)
  macpack.py release ...    Developer ID sign, notarize + staple the app,
                            branded disk image with the GPL on mount,
                            notarize + staple the image, the Sparkle update
                            archive, and (given Sparkle's bin/) the signed
                            appcast
  macpack.py addon ...      sign (and notarize) an add-on folder
  macpack.py cli ...        the driftwire command line (docs/design/28
                            "Installing"): sign the bare program, notarize it
                            in a zip, and pack driftwire-<version>-macos-
                            <universal|arm64>.tar.gz for the Homebrew tap

Only macOS tools are used (otool, install_name_tool, codesign, sips,
iconutil, ditto, hdiutil, xcrun notarytool/stapler) plus dmgbuild
(tools/mac/requirements.txt) for the disk image. The pure parsing helpers at
the top have no macOS dependency; tools/mac/test_macpack.py runs them.

Licensing (CLAUDE.md): FFmpeg, libheif, libde265 and LibRaw are dynamic-link
only. They land in Contents/Frameworks as separate dylibs, never merged into
the executable.
"""
from __future__ import annotations

import argparse
import fnmatch
import gzip
import hashlib
import io
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Callable, Iterable

APP_NAME = "MediaViewer"
APPEX_NAME = "MediaViewerThumbnails"
MDIMPORTER_NAME = "MediaViewerSpotlight"
# docs/design/23: Final Cut Pro search, dormant until turned on in Settings (arm64 only).
# The agent is MediaViewer's own executable (`--search-agent`); only its
# launchd job and the extension are separate files.
FCP_APPEX_NAME = "MediaViewerSearch"
REPO_ROOT = Path(__file__).resolve().parents[2]
# Driftwire VPN (the Tunnel's slice 5): the packet tunnel provider, a system
# extension in Contents/Library/SystemExtensions, embedded only from a build
# with -DMV_DRIFTWIRE_PACKET_TUNNEL=ON. Its Network Extension entitlement must
# be granted by the extension's Developer ID profile (the team ticks it on the
# App ID): a release embeds that profile and signs with TUNNEL_ENTITLEMENTS; an
# ad hoc assemble cannot carry that restricted entitlement, so its copy is
# signed without it and macOS will not load it.
TUNNEL_SYSEXT_NAME = "DriftwireTunnel"
TUNNEL_ENTITLEMENTS = REPO_ROOT / "src" / "addons" / "vpn" / "mac_tunnel" / "DriftwireTunnel.entitlements"
SYSEXT_INSTALL = "com.apple.developer.system-extension.install"
NETWORK_EXTENSION = "com.apple.developer.networking.networkextension"
PACKET_TUNNEL = "packet-tunnel-provider-systemextension"
# Outside the App Store, macOS runs a bundle that claims a restricted
# entitlement (the two above) only with a Developer ID provisioning profile
# embedded that grants it: one for the app, one for the extension, each made
# for its own explicit App ID (docs/DEVELOPMENT.md, "The VPN's provisioning
# profiles"). A release with the extension inside refuses to sign without them.
PROVISION_NAME = "embedded.provisionprofile"
APP_ID_KEY = "com.apple.application-identifier"
TEAM_ID_KEY = "com.apple.developer.team-identifier"
APP_PROFILE_NEEDS = {SYSEXT_INSTALL: True, NETWORK_EXTENSION: [PACKET_TUNNEL]}
TUNNEL_PROFILE_NEEDS = {NETWORK_EXTENSION: [PACKET_TUNNEL]}

# ---------------------------------------------------------------------------
# Pure helpers (no macOS needed): tested by tools/mac/test_macpack.py.
# ---------------------------------------------------------------------------

_OTOOL_DEP = re.compile(r"^\s+(\S.*?) \(compatibility version")
_OTOOL_RPATH = re.compile(r"^\s+path (.+?) \(offset \d+\)")


def parse_otool_deps(output: str, own_id: str | None = None) -> list[str]:
    """Install names from `otool -L`. A dylib lists its own id first; drop it."""
    deps: list[str] = []
    for line in output.splitlines()[1:]:
        m = _OTOOL_DEP.match(line)
        if m and m.group(1) != own_id:
            deps.append(m.group(1))
    return deps


def universal_feed_problem(feed: str, archs: Iterable[str]) -> str | None:
    """A universal app must not be arch-restricted in its appcast, or the
    excluded Macs (Intel, once) never see an update. Sparkle writes
    sparkle:hardwareRequirements for a single-arch bundle."""
    if {"arm64", "x86_64"} <= set(archs) and "hardwareRequirements" in feed:
        return ("the app is universal but appcast.xml has sparkle:hardwareRequirements, "
                "which would hide the update from some Macs")
    return None


def release_notes_problem(feed: str, notes: str | None) -> str | None:
    """#620: "What's new" rides in the signed appcast as the item's plain-text
    description. A release-notes link would be a second request (and an
    unsigned page), so the feed never carries one; given notes, the feed
    must hold them."""
    if "releaseNotesLink" in feed:
        return "appcast.xml links release notes; the app must make no request beyond the feed"
    if notes:
        texts = plain_text_descriptions(feed)
        if not texts:
            return "appcast.xml has no plain-text description for What's new"
        if notes.strip() not in texts:
            return "appcast.xml's description is not the What's new it was given"
    return None


_DESCRIPTION = re.compile(r"<description\b([^>]*)>(.*?)</description>", re.DOTALL)
_CDATA = re.compile(r"<!\[CDATA\[(.*?)\]\]>", re.DOTALL)


def plain_text_descriptions(feed: str) -> list[str]:
    """The text of each plain-text <description> in the feed, as the app reads
    it: CDATA taken as is, anything else with its XML escapes undone, so notes
    such as "Fix A & B" match however generate_appcast wrote them."""
    import html
    out = []
    for attrs, body in _DESCRIPTION.findall(feed):
        if not re.search(r'format\s*=\s*["\']plain-text["\']', attrs):
            continue
        text = "".join(_CDATA.findall(body)) if "<![CDATA[" in body else html.unescape(body)
        out.append(text.strip())
    return out


def read_release_notes(path: str) -> str:
    """The run's "What's new" (tools/package/whats_new.py), held to the rule the
    Windows manifest applies, so both apps show the same bounded text."""
    sys.path.insert(0, str(REPO_ROOT / "tools" / "package"))
    import whats_new  # noqa: E402
    notes = Path(path).read_text(encoding="utf-8").replace("\r\n", "\n").rstrip("\n")
    if notes and not whats_new.valid(notes):
        raise SystemExit("macpack: What's new does not meet the rule in tools/package/whats_new.py")
    return notes


def parse_otool_rpaths(output: str) -> list[str]:
    """LC_RPATH entries from `otool -l`."""
    rpaths: list[str] = []
    lines = output.splitlines()
    for i, line in enumerate(lines):
        if line.strip() == "cmd LC_RPATH":
            for follow in lines[i + 1:i + 4]:
                m = _OTOOL_RPATH.match(follow)
                if m:
                    rpaths.append(m.group(1))
                    break
    return rpaths


def is_system_dep(name: str) -> bool:
    return name.startswith("/usr/lib/") or name.startswith("/System/")


def is_sparkle_dep(name: str) -> bool:
    return "Sparkle.framework/" in name


def resolve_dep(name: str, referrer_dir: str, executable_dir: str, rpaths: Iterable[str],
                extra_dirs: Iterable[str], exists: Callable[[str], bool] = os.path.exists) -> str | None:
    """Where on disk an install name points, the way dyld would find it.

    `referrer_dir` is the directory of the binary that carries the reference
    (its original location, before it was copied into the bundle).
    `extra_dirs` is the vcpkg lib dir, a last resort for @rpath names whose
    rpath was a build-tree path.
    """
    def expand(prefix_path: str) -> str:
        return (prefix_path.replace("@loader_path", referrer_dir)
                .replace("@executable_path", executable_dir))

    if name.startswith("@rpath/"):
        rest = name[len("@rpath/"):]
        for rp in list(rpaths) + list(extra_dirs):
            candidate = os.path.normpath(os.path.join(expand(rp), rest))
            if exists(candidate):
                return candidate
        return None
    if name.startswith("@loader_path/") or name.startswith("@executable_path/"):
        candidate = os.path.normpath(expand(name))
        return candidate if exists(candidate) else None
    if name.startswith("/"):
        return name if exists(name) else None
    return None


def bundled_name(install_name: str) -> str:
    """The file name a dependency gets in Contents/Frameworks."""
    return os.path.basename(install_name)


def check_bundle_refs(refs: dict[str, list[str]], frameworks: set[str]) -> list[str]:
    """Every reference must be the system, Sparkle, or @rpath/<a bundled dylib>."""
    problems: list[str] = []
    for binary, deps in sorted(refs.items()):
        for dep in deps:
            if is_system_dep(dep) or is_sparkle_dep(dep):
                continue
            if dep.startswith("@rpath/") and dep[len("@rpath/"):] in frameworks:
                continue
            problems.append(f"{binary}: {dep}")
    return problems


# ---------------------------------------------------------------------------
# macOS tool wrappers
# ---------------------------------------------------------------------------

def run(cmd: list[str], *, capture: bool = False, check: bool = True, stdin: str | None = None,
        timeout: float | None = None) -> str:
    print("+", " ".join(cmd), flush=True)
    try:
        proc = subprocess.run(cmd, check=False, text=True, input=stdin, timeout=timeout,
                              stdout=subprocess.PIPE if capture else None,
                              stderr=subprocess.STDOUT if capture else None)
    except subprocess.TimeoutExpired:
        raise SystemExit(f"macpack: {cmd[0]} timed out after {timeout}s; "
                         "check for an interactive keychain prompt (use --sparkle-key-file in CI)") from None
    if check and proc.returncode != 0:
        if capture and proc.stdout:
            print(proc.stdout, file=sys.stderr)
        raise SystemExit(f"macpack: command failed ({proc.returncode}): {cmd[0]}")
    return proc.stdout or ""


def staple(path: Path, *, attempts: int = 5, wait: float = 30.0,
           sleep: Callable[[float], None] = time.sleep) -> None:
    """Staple the notarization ticket, retrying: stapler fetches it from Apple's
    CloudKit, whose connection drops now and then (error 68, NSURLError -1005;
    release run 42389957973 lost it twice in a row). The ticket is already issued,
    so a retry is safe; the last failure still fails the build."""
    cmd = ["xcrun", "stapler", "staple", str(path)]
    for attempt in range(1, attempts + 1):
        if attempt == attempts:
            run(cmd)
            return
        print("+", " ".join(cmd), flush=True)
        if subprocess.run(cmd, check=False).returncode == 0:
            return
        delay = wait * attempt
        print(f"macpack: stapler failed (attempt {attempt}/{attempts}); retrying in {delay:.0f}s",
              file=sys.stderr, flush=True)
        sleep(delay)


def otool_id(path: Path) -> str | None:
    out = subprocess.run(["otool", "-D", str(path)], text=True, capture_output=True).stdout
    lines = [l for l in out.splitlines()[1:] if l.strip()]
    return lines[0].strip() if lines else None


def otool_deps(path: Path) -> list[str]:
    out = run(["otool", "-L", str(path)], capture=True)
    return parse_otool_deps(out, otool_id(path))


def otool_rpaths(path: Path) -> list[str]:
    return parse_otool_rpaths(run(["otool", "-l", str(path)], capture=True))


def is_macho(path: Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    with path.open("rb") as f:
        magic = f.read(4)
    return magic in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca")


# ---------------------------------------------------------------------------
# assemble
# ---------------------------------------------------------------------------

def make_icns(png: Path, out: Path) -> None:
    """One mark (docs/design/13 Icon): 16-512 at @1x and @2x, from the same PNG as
    the Windows .ico."""
    with tempfile.TemporaryDirectory() as tmp:
        iconset = Path(tmp) / f"{APP_NAME}.iconset"
        iconset.mkdir()
        for size in (16, 32, 128, 256, 512):
            for scale in (1, 2):
                px = size * scale
                suffix = "" if scale == 1 else "@2x"
                run(["sips", "-z", str(px), str(px), str(png), "--out",
                     str(iconset / f"icon_{size}x{size}{suffix}.png")], capture=True)
        run(["iconutil", "-c", "icns", str(iconset), "-o", str(out)])


def bundle_dylibs(app: Path, roots: list[tuple[Path, str]], dylib_dirs: list[str]) -> None:
    """Copy every non-system dylib the executables need into
    Contents/Frameworks and point every reference at @rpath/<name>.

    `roots` is (executable in the bundle, rpath to Frameworks from it).
    """
    frameworks = app / "Contents" / "Frameworks"
    frameworks.mkdir(parents=True, exist_ok=True)
    main_exe_dir = str(app / "Contents" / "MacOS")

    # (binary in bundle, its original directory for @loader_path, its rpaths)
    queue: list[tuple[Path, str, list[str]]] = []
    for exe, _ in roots:
        queue.append((exe, str(exe.parent), otool_rpaths(exe)))
    copied: dict[str, Path] = {}

    while queue:
        binary, origin_dir, rpaths = queue.pop(0)
        for dep in otool_deps(binary):
            if is_system_dep(dep) or is_sparkle_dep(dep):
                continue
            name = bundled_name(dep)
            if name not in copied:
                src = resolve_dep(dep, origin_dir, main_exe_dir, rpaths, dylib_dirs)
                if src is None:
                    raise SystemExit(f"macpack: cannot resolve {dep} (needed by {binary.name}); "
                                     "is MV_VCPKG_DYNAMIC_PREFIX right?")
                dst = frameworks / name
                real = Path(src).resolve()
                shutil.copyfile(real, dst)
                dst.chmod(0o755)
                copied[name] = dst
                run(["install_name_tool", "-id", f"@rpath/{name}", str(dst)])
                queue.append((dst, str(real.parent), otool_rpaths(dst)))
            if dep != f"@rpath/{name}":
                run(["install_name_tool", "-change", dep, f"@rpath/{name}", str(binary)])

    # rpaths: nothing may point outside the bundle (a build tree, a vcpkg dir).
    def reset_rpaths(binary: Path, wanted: str) -> None:
        for rp in otool_rpaths(binary):
            if rp != wanted:
                run(["install_name_tool", "-delete_rpath", rp, str(binary)])
        if wanted not in otool_rpaths(binary):
            run(["install_name_tool", "-add_rpath", wanted, str(binary)])

    for exe, rpath in roots:
        reset_rpaths(exe, rpath)
    for dylib in copied.values():
        reset_rpaths(dylib, "@loader_path")

    refs = {str(p.relative_to(app)): otool_deps(p) for p in [e for e, _ in roots] + list(copied.values())}
    problems = check_bundle_refs(refs, set(copied))
    if problems:
        raise SystemExit("macpack: references outside the bundle:\n  " + "\n  ".join(problems))


def copy_sparkle(framework: Path, app: Path) -> None:
    dst = app / "Contents" / "Frameworks" / "Sparkle.framework"
    run(["ditto", str(framework), str(dst)])
    # The app is not sandboxed, so Sparkle's XPC services are not needed
    # (Sparkle's documentation); removing them is fewer binaries to sign.
    xpc = dst / "Versions" / "B" / "XPCServices"
    if xpc.exists():
        shutil.rmtree(xpc)
    xpc_link = dst / "XPCServices"
    if xpc_link.is_symlink():
        xpc_link.unlink()


CRASHPAD_HANDLER = "crashpad_handler"
CLIPJOB = "MediaViewerClipJob"


def copy_crashpad_handler(src: Path, app: Path) -> Path:
    """Contents/Helpers/crashpad_handler: Apple's place for a helper tool the
    app launches (crash_reporter_mac.mm looks there first)."""
    helpers = app / "Contents" / "Helpers"
    helpers.mkdir(parents=True, exist_ok=True)
    dst = helpers / CRASHPAD_HANDLER
    shutil.copyfile(src, dst)
    dst.chmod(0o755)
    return dst


def cmd_assemble(args: argparse.Namespace) -> None:
    app = Path(args.app)
    if app.exists():
        shutil.rmtree(app)
    contents = app / "Contents"
    (contents / "MacOS").mkdir(parents=True)
    (contents / "Resources").mkdir()
    (contents / "Frameworks").mkdir()

    main_exe = contents / "MacOS" / APP_NAME
    shutil.copyfile(args.exe, main_exe)
    main_exe.chmod(0o755)
    shutil.copyfile(args.info_plist, contents / "Info.plist")
    (contents / "PkgInfo").write_text("APPL????")
    make_icns(Path(args.icon_png), contents / "Resources" / f"{APP_NAME}.icns")
    shutil.copyfile(args.font, contents / "Resources" / Path(args.font).name)
    # The licence and third-party notices ship with the binary they describe.
    shutil.copyfile(REPO_ROOT / "LICENSE", contents / "Resources" / "LICENSE.txt")
    shutil.copyfile(REPO_ROOT / "NOTICE", contents / "Resources" / "NOTICE.txt")
    shutil.copyfile(REPO_ROOT / "THIRD-PARTY.md", contents / "Resources" / "THIRD-PARTY.md")
    shutil.copyfile(REPO_ROOT / "assets" / "licenses" / "llvm-openmp.txt",
                    contents / "Resources" / "llvm-openmp.txt")

    appex = contents / "PlugIns" / f"{APPEX_NAME}.appex" / "Contents"
    (appex / "MacOS").mkdir(parents=True)
    appex_exe = appex / "MacOS" / APPEX_NAME
    shutil.copyfile(args.appex_exe, appex_exe)
    appex_exe.chmod(0o755)
    shutil.copyfile(args.appex_plist, appex / "Info.plist")

    if args.sparkle:
        copy_sparkle(Path(args.sparkle), app)

    roots = [
        (main_exe, "@executable_path/../Frameworks"),
        (appex_exe, "@executable_path/../../../../Frameworks"),
    ]
    # PR 11: Crashpad's out-of-process handler (docs/design/13), a helper tool.
    if args.crashpad_handler:
        handler = copy_crashpad_handler(Path(args.crashpad_handler), app)
        roots.append((handler, "@executable_path/../Frameworks"))
    # PR 13 / 14: encode and decode jobs run in this helper, never in the app
    # (docs/design/12 2026-09-25). It links FFmpeg, so its dylibs are bundled too.
    if args.clipjob:
        helpers = app / "Contents" / "Helpers"
        helpers.mkdir(parents=True, exist_ok=True)
        clipjob = helpers / CLIPJOB
        shutil.copyfile(args.clipjob, clipjob)
        clipjob.chmod(0o755)
        roots.append((clipjob, "@executable_path/../Frameworks"))

    # PR 15: the Spotlight importer, a loadable bundle mdworker opens. Its
    # rpath is @loader_path-relative: @executable_path would be mdworker's.
    if args.mdimporter_exe:
        importer = contents / "Library" / "Spotlight" / f"{MDIMPORTER_NAME}.mdimporter" / "Contents"
        (importer / "MacOS").mkdir(parents=True)
        importer_exe = importer / "MacOS" / MDIMPORTER_NAME
        shutil.copyfile(args.mdimporter_exe, importer_exe)
        importer_exe.chmod(0o755)
        shutil.copyfile(args.mdimporter_plist, importer / "Info.plist")
        roots.append((importer_exe, "@loader_path/../../../../../Frameworks"))

    # docs/design/23: the Final Cut Pro search agent's launchd job (the app registers
    # it only when turned on; it runs this app's executable) and the workflow
    # extension, which links the system only.
    if args.fcp_appex_exe:
        missing = [n for n in ("fcp_agent_plist", "fcp_appex_plist", "fcp_appex_entitlements")
                   if not getattr(args, n)]
        if missing:
            raise SystemExit("macpack: --fcp-appex-exe needs " + ", ".join("--" + m.replace("_", "-") for m in missing))
        agents = contents / "Library" / "LaunchAgents"
        agents.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(args.fcp_agent_plist, agents / Path(args.fcp_agent_plist).name)
        fcp = contents / "PlugIns" / f"{FCP_APPEX_NAME}.appex" / "Contents"
        (fcp / "MacOS").mkdir(parents=True)
        fcp_exe = fcp / "MacOS" / FCP_APPEX_NAME
        shutil.copyfile(args.fcp_appex_exe, fcp_exe)
        fcp_exe.chmod(0o755)
        shutil.copyfile(args.fcp_appex_plist, fcp / "Info.plist")
        roots.append((fcp_exe, "@executable_path/../../../../Frameworks"))

    # The Tunnel's slice 5: the VPN's packet tunnel provider (links the system only).
    if args.tunnel_sysext_exe:
        if not args.tunnel_sysext_plist:
            raise SystemExit("macpack: --tunnel-sysext-exe needs --tunnel-sysext-plist")
        embed_tunnel(contents, Path(args.tunnel_sysext_exe), Path(args.tunnel_sysext_plist))

    bundle_dylibs(app, roots, [args.dylib_dir])

    sign_app(app, identity="-", appex_entitlements=Path(args.appex_entitlements), hardened=False,
             fcp_appex_entitlements=Path(args.fcp_appex_entitlements) if args.fcp_appex_entitlements else None)
    print(f"macpack: {app} (ad-hoc signed; `macpack.py release` for a shippable build)")


# ---------------------------------------------------------------------------
# signing
# ---------------------------------------------------------------------------

def codesign(path: Path, identity: str, hardened: bool, entitlements: Path | None = None,
             preserve_entitlements: bool = False, identifier: str | None = None) -> None:
    cmd = ["codesign", "--force", "--sign", identity]
    if identity == "-":
        cmd.append("--timestamp=none")
    else:
        cmd.append("--timestamp")  # notarization requires a secure timestamp
    if hardened:
        cmd += ["--options", "runtime"]
    if identifier:
        # A bare program has no Info.plist to name it; without this codesign
        # takes the file name, which is no stable identity.
        cmd += ["--identifier", identifier]
    if entitlements:
        cmd += ["--entitlements", str(entitlements)]
    elif preserve_entitlements:
        cmd.append("--preserve-metadata=entitlements")
    cmd.append(str(path))
    run(cmd)


# The app's own entitlements (hardened runtime): Photos library access for
# Local search (issue #72). The file says why.
APP_ENTITLEMENTS = REPO_ROOT / "packaging" / "macos" / "MediaViewer.entitlements"
# Driftwire keeps this Mac's identity, its remembered devices and a desktop's
# paired servers in the data protection keychain, under a group of the signing
# team (#501, owner 2026-10-20): "<team>.<bundle id>.driftwire". It is added at
# signing, since the team is CI's secret (APPLE_TEAM_ID), not the repo's. The
# app group alone does not open the keychain: SecItemAdd answers -34018
# (errSecMissingEntitlement) with or without a profile, measured 2026-11-15 on
# a copy signed as v0.1.43 was. The same name as keychain-access-groups does,
# and that entitlement is restricted: only with a profile that grants it
# (Apple's Developer ID profiles grant "<team>.*"), so app_entitlements claims
# it only when one is embedded.
DRIFTWIRE_GROUP_SUFFIX = ".driftwire"
APP_GROUPS = "com.apple.security.application-groups"
KEYCHAIN_GROUPS = "keychain-access-groups"


def driftwire_group(team_id: str, bundle_id: str) -> str:
    return f"{team_id}.{bundle_id}{DRIFTWIRE_GROUP_SUFFIX}"


# #833 S6 (docs/plans/sensitive-shell-previews.md): the app and its Quick Look
# extension share "<team>.<bundle id>.previews", whose container holds
# sensitive.keys for the extension (src/shell/sensitive_group_mac.h finds it by
# this suffix). Team-prefixed, so a Developer ID build needs no profile for it.
# After Driftwire's in the app's list: secrets_mac.cpp falls back to the first.
PREVIEWS_GROUP_SUFFIX = ".previews"


def previews_group(team_id: str, bundle_id: str) -> str:
    return f"{team_id}.{bundle_id}{PREVIEWS_GROUP_SUFFIX}"


def appex_entitlements_for(app: Path, appex_entitlements: Path, team_id: str | None, into: Path) -> Path:
    """The Quick Look extension's entitlements to sign with: its file, plus the
    previews group when the team is known (written to `into`)."""
    if not team_id:
        return appex_entitlements
    with open(app / "Contents" / "Info.plist", "rb") as f:
        bundle_id = plistlib.load(f)["CFBundleIdentifier"]
    with open(appex_entitlements, "rb") as f:
        ent = plistlib.load(f)
    ent[APP_GROUPS] = [previews_group(team_id, bundle_id)]
    with open(into, "wb") as f:
        plistlib.dump(ent, f)
    return into


def keychain_group_problem(profile: dict, group: str) -> str | None:
    """Why `profile` does not let the app claim `group` as a keychain access
    group, or None. A profile's list may hold wildcards ("<team>.*"). Pure; tested."""
    name = repr(profile.get("Name", "the profile"))
    granted = (profile.get("Entitlements") or {}).get(KEYCHAIN_GROUPS)
    if isinstance(granted, list) and any(isinstance(g, str) and fnmatch.fnmatchcase(group, g) for g in granted):
        return None
    return f"{name} does not grant {KEYCHAIN_GROUPS} {group}: remake the profile for the App ID"


def tunnel_sysexts(app: Path) -> list[Path]:
    """The Driftwire VPN's system extension(s) assembled into `app`."""
    folder = app / "Contents" / "Library" / "SystemExtensions"
    return sorted(folder.glob("*.systemextension")) if folder.is_dir() else []


def embed_tunnel(contents: Path, exe: Path, plist: Path) -> Path:
    """Puts the packet tunnel provider at Contents/Library/SystemExtensions/
    <its bundle id>.systemextension (the name macOS looks it up by)."""
    with open(plist, "rb") as f:
        bundle_id = plistlib.load(f)["CFBundleIdentifier"]
    sysext = contents / "Library" / "SystemExtensions" / f"{bundle_id}.systemextension" / "Contents"
    (sysext / "MacOS").mkdir(parents=True)
    target = sysext / "MacOS" / TUNNEL_SYSEXT_NAME
    shutil.copyfile(exe, target)
    target.chmod(0o755)
    shutil.copyfile(plist, sysext / "Info.plist")
    return target


def read_profile(path: Path) -> dict:
    """A provisioning profile's plist, from inside its CMS signature."""
    # Not run(): `security` may warn on stderr, which must not reach the plist.
    proc = subprocess.run(["security", "cms", "-D", "-i", str(path)], check=False,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if proc.returncode != 0 or not proc.stdout:
        raise SystemExit(f"macpack: {path.name} is not a provisioning profile")
    try:
        return plistlib.loads(proc.stdout)
    except plistlib.InvalidFileException:
        raise SystemExit(f"macpack: {path.name} is not a provisioning profile") from None


def profile_problem(profile: dict, team_id: str, bundle_id: str, needs: dict,
                    now: datetime | None = None) -> str | None:
    """Why `profile` cannot sign `bundle_id` for `team_id` with the
    entitlements in `needs` (a value, or a list the profile's list must
    hold), or None. Pure; tested."""
    name = repr(profile.get("Name", "the profile"))
    teams = profile.get("TeamIdentifier") or []
    if team_id not in teams:
        return f"{name} belongs to team {', '.join(teams) or '(none)'}, not {team_id}"
    if not profile.get("ProvisionsAllDevices"):
        return f"{name} lists devices: make a Developer ID profile (Distribution > Developer ID)"
    now = now or datetime.now(timezone.utc).replace(tzinfo=None)  # plistlib dates are naive UTC
    expires = profile.get("ExpirationDate")
    if not isinstance(expires, datetime) or expires <= now:
        return f"{name} has expired: download a new one"
    ent = profile.get("Entitlements") or {}
    want_id = f"{team_id}.{bundle_id}"
    if ent.get(APP_ID_KEY) != want_id:
        return f"{name} is for {ent.get(APP_ID_KEY)!r}, not {want_id!r} (an explicit App ID, no wildcard)"
    for key, want in needs.items():
        have = ent.get(key)
        if isinstance(want, list):
            missing = [w for w in want if not isinstance(have, list) or w not in have]
            if missing:
                return f"{name} does not grant {key} {', '.join(missing)}: tick it on the App ID, then remake the profile"
        elif have != want:
            return f"{name} does not grant {key}: tick it on the App ID, then remake the profile"
    return None


def bundle_id_of(bundle: Path) -> str:
    with open(bundle / "Contents" / "Info.plist", "rb") as f:
        return plistlib.load(f)["CFBundleIdentifier"]


def app_of_sysext(sysext: Path) -> Path:
    """The .app holding `sysext` (<app>/Contents/Library/SystemExtensions/<x>)."""
    return sysext.parents[3]


USAGE_KEY = "NSSystemExtensionUsageDescription"


def tunnel_plist_problem(info: dict, group: str) -> str | None:
    """Why sysextd would refuse the extension's Info.plist `info` (error 9,
    validationFailed), or None: a network extension needs a usage description,
    and its Mach service must begin with an app group it holds (`group`). Pure; tested."""
    if not isinstance(info.get(USAGE_KEY), str) or not info[USAGE_KEY].strip():
        return f"the VPN extension's Info.plist has no {USAGE_KEY} (macOS refuses it, error 9)"
    mach = (info.get("NetworkExtension") or {}).get("NEMachServiceName")
    if not isinstance(mach, str) or not mach.startswith(group + "."):
        return (f"the VPN extension's NEMachServiceName {mach!r} does not begin with its app group "
                f"{group} (macOS refuses it, error 9): configure with -DMV_FCP_TEAM_ID=<team>")
    return None


def check_profiles(app: Path, team_id: str | None, app_profile: Path | None,
                   tunnel_profile: Path | None,
                   read: Callable[[Path], dict] = read_profile) -> None:
    """A Developer ID release with the VPN's extension inside needs both
    profiles, each right for its bundle; one without the extension takes
    none. Stops the release with the reason, before anything is signed."""
    sysexts = tunnel_sysexts(app)
    if not sysexts:
        if app_profile or tunnel_profile:
            raise SystemExit("macpack: provisioning profiles given, but this build has no VPN extension "
                             "(configure with -DMV_DRIFTWIRE_PACKET_TUNNEL=ON)")
        return
    if not team_id or not app_profile or not tunnel_profile:
        raise SystemExit("macpack: this build carries the VPN's system extension, which macOS loads only "
                         "with Developer ID provisioning profiles: pass --team-id, --app-profile and "
                         "--tunnel-profile (docs/DEVELOPMENT.md, \"The VPN's provisioning profiles\"), "
                         "or build without -DMV_DRIFTWIRE_PACKET_TUNNEL")
    with open(sysexts[0] / "Contents" / "Info.plist", "rb") as f:
        problem = tunnel_plist_problem(plistlib.load(f), driftwire_group(team_id, bundle_id_of(app)))
    if problem:
        raise SystemExit(f"macpack: {problem}")
    for path, bundle, needs in ((app_profile, app, APP_PROFILE_NEEDS),
                                (tunnel_profile, sysexts[0], TUNNEL_PROFILE_NEEDS)):
        if not path.is_file():
            raise SystemExit(f"macpack: {path} not found")
        profile = read(path)
        problem = profile_problem(profile, team_id, bundle_id_of(bundle), needs)
        if not problem and bundle == app:
            problem = keychain_group_problem(profile, driftwire_group(team_id, bundle_id_of(app)))
        if problem:
            raise SystemExit(f"macpack: {path.name}: {problem}")


def tunnel_entitlements(sysext: Path, team_id: str, into: Path) -> Path:
    """TUNNEL_ENTITLEMENTS plus the extension's App ID and team, as its
    profile grants them (written to `into`)."""
    with open(TUNNEL_ENTITLEMENTS, "rb") as f:
        ent = plistlib.load(f)
    ent[APP_ID_KEY] = f"{team_id}.{bundle_id_of(sysext)}"
    ent[TEAM_ID_KEY] = team_id
    # Its NEMachServiceName must begin with an app group it holds: the app's.
    ent[APP_GROUPS] = [driftwire_group(team_id, bundle_id_of(app_of_sysext(sysext)))]
    with open(into, "wb") as f:
        plistlib.dump(ent, f)
    return into


def app_entitlements(app: Path, team_id: str | None, into: Path, profiled: bool = False) -> Path:
    """The app's entitlements file to sign with: APP_ENTITLEMENTS, plus
    Driftwire's app group when the team is known (written to `into`), and
    with the VPN's system extension inside, the right to install it and the
    packet tunnel's Network Extension value. `profiled`: a profile is embedded,
    so the App ID and team it grants are claimed too, and Driftwire's group as
    a keychain group (a restricted entitlement: only with a profile)."""
    if not team_id:
        return APP_ENTITLEMENTS
    if not re.fullmatch(r"[A-Z0-9]{10}", team_id):
        raise SystemExit(f"macpack: {team_id!r} is not an Apple Team ID (ten letters and digits)")
    with open(app / "Contents" / "Info.plist", "rb") as f:
        bundle_id = plistlib.load(f)["CFBundleIdentifier"]
    with open(APP_ENTITLEMENTS, "rb") as f:
        ent = plistlib.load(f)
    ent[APP_GROUPS] = [driftwire_group(team_id, bundle_id), previews_group(team_id, bundle_id)]
    if tunnel_sysexts(app):
        ent[SYSEXT_INSTALL] = True
        ent[NETWORK_EXTENSION] = [PACKET_TUNNEL]
    if profiled:
        ent[APP_ID_KEY] = f"{team_id}.{bundle_id}"
        ent[TEAM_ID_KEY] = team_id
        # The same group, claimed as a keychain group: the data protection
        # keychain refuses an app group as an access group (-34018), and
        # secrets_mac.cpp takes keychain-access-groups first.
        ent[KEYCHAIN_GROUPS] = [driftwire_group(team_id, bundle_id)]
    with open(into, "wb") as f:
        plistlib.dump(ent, f)
    return into


def sign_app(app: Path, identity: str, appex_entitlements: Path, hardened: bool,
             fcp_appex_entitlements: Path | None = None, team_id: str | None = None,
             app_profile: Path | None = None, tunnel_profile: Path | None = None) -> None:
    """Inside out: every nested binary before the bundle that seals it. No
    --deep: it signs everything with one set of options, which is wrong for
    the sandboxed extension.

    The Final Cut Pro extension (docs/design/23) is signed with the entitlements given
    at assemble (its app group names the team); a release, which gets no path,
    keeps the ones it already carries. lipo_merge copies it untouched (arm64
    only), so the assemble signature and its entitlements survive to the
    release. The search agent is the app's own executable, signed with it.
    `team_id`: the app also gets Driftwire's app group (app_entitlements), and
    with `app_profile` the same group as its keychain access group; the app
    and the Quick Look extension both get the previews group (#833 S6).
    `app_profile` / `tunnel_profile` (checked by check_profiles first): each is
    embedded in its bundle before that bundle is signed, with its App ID."""
    frameworks = app / "Contents" / "Frameworks"
    for dylib in sorted(frameworks.glob("*.dylib")):
        codesign(dylib, identity, hardened)
    sparkle = frameworks / "Sparkle.framework"
    if sparkle.exists():
        version = sparkle / "Versions" / "B"
        codesign(version / "Autoupdate", identity, hardened)
        codesign(version / "Updater.app", identity, hardened, preserve_entitlements=True)
        codesign(sparkle, identity, hardened)
    handler = app / "Contents" / "Helpers" / CRASHPAD_HANDLER
    if handler.exists():
        codesign(handler, identity, hardened)
    clipjob = app / "Contents" / "Helpers" / CLIPJOB
    if clipjob.exists():
        codesign(clipjob, identity, hardened)
    importer = app / "Contents" / "Library" / "Spotlight" / f"{MDIMPORTER_NAME}.mdimporter"
    if importer.exists():
        codesign(importer, identity, hardened)
    fcp_appex = app / "Contents" / "PlugIns" / f"{FCP_APPEX_NAME}.appex"
    if fcp_appex.exists():
        codesign(fcp_appex, identity, hardened, entitlements=fcp_appex_entitlements,
                 preserve_entitlements=fcp_appex_entitlements is None)
    appex = app / "Contents" / "PlugIns" / f"{APPEX_NAME}.appex"
    with tempfile.TemporaryDirectory() as tmp:
        codesign(appex, identity, hardened,
                 entitlements=appex_entitlements_for(app, appex_entitlements, team_id,
                                                     Path(tmp) / "QuickLook.entitlements"))
    with tempfile.TemporaryDirectory() as tmp:
        for sysext in tunnel_sysexts(app):
            # The Network Extension entitlement only with the team that holds it.
            ent = TUNNEL_ENTITLEMENTS if team_id else None
            if tunnel_profile and team_id:
                shutil.copyfile(tunnel_profile, sysext / "Contents" / PROVISION_NAME)
                ent = tunnel_entitlements(sysext, team_id, Path(tmp) / "DriftwireTunnel.entitlements")
            codesign(sysext, identity, hardened, entitlements=ent)
        profiled = bool(app_profile and team_id)
        if profiled:
            shutil.copyfile(app_profile, app / "Contents" / PROVISION_NAME)
        codesign(app, identity, hardened,
                 entitlements=app_entitlements(app, team_id, Path(tmp) / "MediaViewer.entitlements",
                                               profiled=profiled))
    run(["codesign", "--verify", "--strict", "--deep", "--verbose=2", str(app)])


# ---------------------------------------------------------------------------
# release
# ---------------------------------------------------------------------------

def notarize(path: Path, profile: str) -> None:
    """`notarytool --wait` exits 0 for a rejected submission too; read the status."""
    out = run(["xcrun", "notarytool", "submit", str(path), "--keychain-profile", profile,
               "--wait", "--output-format", "json"], capture=True)
    status = json.loads(out).get("status")
    if status != "Accepted":
        raise SystemExit(f"macpack: notarization {status!r} for {path.name}; "
                         "`xcrun notarytool log <id>` has the reasons")


def sign_addon(addon: Path, identity: str, piece: bool = False) -> list[Path]:
    """Developer ID-sign an add-on folder (docs/design/18 "Mac chrome"): every dylib
    outside a bundle (at any depth: the AI pack keeps ONNX Runtime beside its
    own library, docs/design/17), then every bundle, inside out. The app loads them
    under library validation, so they must carry the app's Team ID. Returns
    what it signed.

    `piece`: a family piece that carries no code (the AI pack's People models,
    "ai-faces") may have nothing to sign; its manifest hashes are what protect
    it. Anything else with nothing to sign is a packing mistake."""
    signed: list[Path] = []
    dylibs = [p for p in addon.rglob("*.dylib")
              if p.is_file() and not any(part.endswith(".bundle") for part in p.relative_to(addon).parts)]
    # Deepest first, so a library is signed before anything that could seal it.
    for dylib in sorted(dylibs, key=lambda p: (-len(p.relative_to(addon).parts), str(p))):
        codesign(dylib, identity, hardened=True)
        signed.append(dylib)
    for bundle in sorted(addon.glob("*.bundle")):
        codesign(bundle, identity, hardened=True)
        signed.append(bundle)
    if not signed:
        if piece:
            print(f"macpack: {addon.name} carries no code; nothing to sign")
            return signed
        raise SystemExit(f"macpack: nothing to sign in {addon}")
    for item in signed:
        run(["codesign", "--verify", "--strict", "--verbose=2", str(item)])
    return signed


def cmd_addon(args: argparse.Namespace) -> None:
    """Sign an add-on folder and, unless skipped, notarize it. tools/package/
    addon-pack.py then packs it with ditto, which keeps the signatures."""
    addon = Path(args.dir)
    if not addon.is_dir():
        raise SystemExit(f"macpack: add-on folder {addon} not found")
    signed = sign_addon(addon, args.identity, piece=args.piece)
    if args.skip_notarize or not signed:
        return  # a code-free piece has nothing for the notary service
    with tempfile.TemporaryDirectory() as tmp:
        archive = Path(tmp) / "addon-notarize.zip"
        run(["ditto", "-c", "-k", str(addon), str(archive)])
        notarize(archive, args.notary_profile)
    print(f"macpack: add-on signed and notarized: {addon}")


# ---------------------------------------------------------------------------
# cli: the driftwire command line (docs/design/28 "Installing")
# ---------------------------------------------------------------------------

CLI_NAME = "driftwire"
# Its code-signing identity: stable across releases, so the system's records
# of it (the firewall's, for one) follow it from one version to the next.
CLI_IDENTIFIER = "io.github.longtimeno-c.driftwire"
_CLI_VERSION = re.compile(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)")


def cli_arch_label(archs: Iterable[str]) -> str:
    """What the archive's name says the program runs on: universal when it
    holds both slices, arm64 when the Intel leg of the release did not build
    (release.yml's macos-build x64 leg may fail without failing the run)."""
    have = set(archs)
    if {"arm64", "x86_64"} <= have:
        return "universal"
    if have == {"arm64"}:
        return "arm64"
    raise SystemExit(f"macpack: the command line holds {sorted(have)}; it needs arm64 (and x86_64 for universal)")


def cli_archive_top(version: str, label: str) -> str:
    return f"{CLI_NAME}-{version}-macos-{label}"


def stage_cli(binary: Path, version: str, label: str, into: Path) -> Path:
    """The archive's one folder: the program, its manual page, the GPL, NOTICE
    and the notices of what it links (packaging/linux/copyright, as the Linux
    packages and the Windows zip carry them)."""
    top = into / cli_archive_top(version, label)
    if top.exists():
        shutil.rmtree(top)
    top.mkdir(parents=True)
    shutil.copyfile(binary, top / CLI_NAME)
    (top / CLI_NAME).chmod(0o755)
    for src, name in ((REPO_ROOT / "LICENSE", "LICENSE"), (REPO_ROOT / "NOTICE", "NOTICE"),
                      (REPO_ROOT / "packaging" / "linux" / "copyright", "COPYRIGHT.txt"),
                      (REPO_ROOT / "packaging" / "linux" / "driftwire.1", "driftwire.1")):
        shutil.copyfile(src, top / name)
        (top / name).chmod(0o644)
    return top


def pack_cli_archive(top: Path, out: Path, mtime: int | None = None) -> str:
    """A gzipped tar of `top` (one folder, as Homebrew unpacks and enters it):
    entries sorted, owned by root, the program 0755 and the rest 0644, so the
    same files pack the same. The code signature is inside the Mach-O, so a
    plain tar keeps it. Returns the archive's SHA-256."""
    if mtime is None:
        mtime = int(os.environ.get("SOURCE_DATE_EPOCH") or time.time())
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.PAX_FORMAT) as tar:
        def add(path: Path, name: str) -> None:
            info = tarfile.TarInfo(name)
            info.mtime, info.uid, info.gid, info.uname, info.gname = mtime, 0, 0, "root", "wheel"
            if path.is_dir():
                info.type, info.mode = tarfile.DIRTYPE, 0o755
                tar.addfile(info)
            else:
                info.size, info.mode = path.stat().st_size, 0o755 if path.name == CLI_NAME else 0o644
                with path.open("rb") as f:
                    tar.addfile(info, f)
        add(top, top.name)
        for path in sorted(top.rglob("*")):
            if path.is_symlink() or not (path.is_file() or path.is_dir()):
                raise SystemExit(f"macpack: {path} is not a plain file")
            add(path, f"{top.name}/{path.relative_to(top).as_posix()}")
    data = gzip.compress(raw.getvalue(), compresslevel=9, mtime=0)
    out.write_bytes(data)
    return hashlib.sha256(data).hexdigest()


def cmd_cli(args: argparse.Namespace) -> None:
    """Sign the command line (Developer ID, hardened runtime, a secure
    timestamp, CLI_IDENTIFIER; ad hoc with --identity -), check it runs and
    says its version, notarize it in a zip, and pack the archive. No
    entitlements: it keeps nothing in the keychain (Remember does not show on
    macOS, #501), so it needs no access group. A bare Mach-O cannot be stapled
    (stapler takes bundles, disk images and installer packages): Gatekeeper
    looks its ticket up online the first time a quarantined copy runs, and a
    copy Homebrew installed is not quarantined."""
    binary = Path(args.binary)
    if not binary.is_file():
        raise SystemExit(f"macpack: {binary} not found; build the driftwire target first")
    if not _CLI_VERSION.fullmatch(args.version):
        raise SystemExit(f"macpack: {args.version!r} is not an x.y.z version")
    label = cli_arch_label(run(["lipo", "-archs", str(binary)], capture=True).split())
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        top = stage_cli(binary, args.version, label, Path(tmp))
        program = top / CLI_NAME
        codesign(program, args.identity, hardened=True, identifier=CLI_IDENTIFIER)
        run(["codesign", "--verify", "--strict", "--verbose=2", str(program)])
        said = run([str(program), "--version"], capture=True).strip()
        if said != f"{CLI_NAME} {args.version}":
            raise SystemExit(f"macpack: the program says {said!r}, not {CLI_NAME} {args.version}")
        if not args.skip_notarize:
            zipped = Path(tmp) / f"{top.name}.zip"
            run(["ditto", "-c", "-k", "--keepParent", str(top), str(zipped)])
            notarize(zipped, args.notary_profile)
            print("macpack: notarized (a bare program cannot be stapled; Gatekeeper finds its ticket online)")
        archive = out / f"{top.name}.tar.gz"
        digest = pack_cli_archive(top, archive)
    print(f"macpack: {archive} ({label}) sha256 {digest}")


def make_dmg(app: Path, out: Path, volume_name: str) -> None:
    settings = REPO_ROOT / "packaging" / "macos" / "dmg_settings.py"
    run([sys.executable, "-m", "dmgbuild", "-s", str(settings),
         "-D", f"app={app}",
         "-D", f"license={REPO_ROOT / 'LICENSE'}",
         "-D", f"background={REPO_ROOT / 'packaging' / 'macos' / 'dmg-background.png'}",
         volume_name, str(out)])


def cmd_release(args: argparse.Namespace) -> None:
    if args.sparkle_key_file and not Path(args.sparkle_key_file).is_file():
        raise SystemExit("macpack: Sparkle key file not found")
    team_id = getattr(args, "team_id", None)
    if args.identity != "-" and not team_id:
        raise SystemExit("macpack: a Developer ID build needs --team-id (or $APPLE_TEAM_ID): without "
                         "Driftwire's keychain group it has no keychain, and cannot remember devices (#501)")
    app = Path(args.app)
    if not app.exists():
        raise SystemExit(f"macpack: {app} not found; build the mediaviewer_app target first")
    info = app / "Contents" / "Info.plist"
    version = run(["/usr/libexec/PlistBuddy", "-c", "Print :CFBundleShortVersionString", str(info)],
                  capture=True).strip()
    has_sparkle = (app / "Contents" / "Frameworks" / "Sparkle.framework").exists()
    if not has_sparkle and not args.allow_no_updater:
        raise SystemExit("macpack: this build has no updater (configure with "
                         "MV_SPARKLE_PUBLIC_ED_KEY). docs/design/13: the first build that reaches "
                         "anyone else's machine must be able to update. --allow-no-updater "
                         "overrides for a private test build.")

    app_profile = Path(args.app_profile) if getattr(args, "app_profile", None) else None
    tunnel_profile = Path(args.tunnel_profile) if getattr(args, "tunnel_profile", None) else None
    if args.identity != "-":
        check_profiles(app, team_id, app_profile, tunnel_profile)
    elif app_profile or tunnel_profile:
        raise SystemExit("macpack: an ad hoc build cannot use provisioning profiles; sign with Developer ID")

    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    entitlements = REPO_ROOT / "packaging" / "macos" / "QuickLook.entitlements"

    # 1. Developer ID + hardened runtime, inside out.
    sign_app(app, identity=args.identity, appex_entitlements=entitlements, hardened=True, team_id=team_id,
             app_profile=app_profile, tunnel_profile=tunnel_profile)

    # 2. Notarize and staple the app itself, so a copy dragged out of the image
    #    opens offline too.
    if not args.skip_notarize:
        with tempfile.TemporaryDirectory() as tmp:
            zipped = Path(tmp) / f"{APP_NAME}.zip"
            run(["ditto", "-c", "-k", "--keepParent", str(app), str(zipped)])
            notarize(zipped, args.notary_profile)
        staple(app)
        run(["spctl", "--assess", "--type", "execute", "--verbose=2", str(app)])

    # 3. First install: the branded disk image, GPL on mount (docs/design/13).
    dmg = out / f"{APP_NAME}-{version}.dmg"
    if dmg.exists():
        dmg.unlink()
    make_dmg(app, dmg, APP_NAME)
    codesign(dmg, args.identity, hardened=False)
    if not args.skip_notarize:
        notarize(dmg, args.notary_profile)
        staple(dmg)
        run(["spctl", "--assess", "--type", "open", "--context", "context:primary-signature",
             "--verbose=2", str(dmg)])

    # 4. Every later update: Sparkle takes the stapled app as a zip, never the
    #    disk image (the licence agreement is a first-install page).
    updates = out / "updates"
    updates.mkdir(exist_ok=True)
    archive = updates / f"{APP_NAME}-{version}.zip"
    if archive.exists():
        archive.unlink()
    run(["ditto", "-c", "-k", "--sequesterRsrc", "--keepParent", str(app), str(archive)])
    # #620: generate_appcast takes <archive>.txt as plain-text release notes;
    # --embed-release-notes puts them in the item's <description>, which the
    # feed signature covers, instead of a releaseNotesLink the app would fetch.
    notes_path = getattr(args, "release_notes_file", None)
    notes = read_release_notes(notes_path) if notes_path else ""
    notes_file = archive.with_suffix(".txt")
    if notes_file.exists():
        notes_file.unlink()
    if notes:
        notes_file.write_text(notes, encoding="utf-8")

    # 5. The signed appcast. generate_appcast signs the enclosure and embeds a
    #    feed signature with the private key from a file (CI) or keychain (local);
    #    SURequireSignedFeed makes the app refuse anything else.
    if has_sparkle and args.sparkle_bin:
        cmd = [str(Path(args.sparkle_bin) / "generate_appcast"), "--verbose"]
        if args.sparkle_key_file:
            cmd += ["--ed-key-file", args.sparkle_key_file]
        if args.download_url_prefix:
            cmd += ["--download-url-prefix", args.download_url_prefix]
        if args.phased_rollout_seconds:
            cmd += ["--phased-rollout-interval", str(args.phased_rollout_seconds)]
        if notes:
            cmd.append("--embed-release-notes")
        cmd.append(str(updates))
        run(cmd, timeout=300)
        feed = (updates / "appcast.xml").read_text()
        if "sparkle-signatures" not in feed:
            raise SystemExit("macpack: appcast.xml carries no feed signature; "
                             "the app (SURequireSignedFeed) would reject it")
        archs = run(["lipo", "-archs", str(app / "Contents" / "MacOS" / APP_NAME)],
                    capture=True).split()
        problem = universal_feed_problem(feed, archs) or release_notes_problem(feed, notes)
        if problem:
            raise SystemExit(f"macpack: {problem}")
    print(f"macpack: first install {dmg}\nmacpack: update archive {archive}")


def main(argv: list[str]) -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    a = sub.add_parser("assemble", help="build MediaViewer.app from the CMake outputs")
    a.add_argument("--app", required=True)
    a.add_argument("--exe", required=True)
    a.add_argument("--appex-exe", required=True)
    a.add_argument("--info-plist", required=True)
    a.add_argument("--appex-plist", required=True)
    a.add_argument("--appex-entitlements", required=True)
    a.add_argument("--icon-png", required=True)
    a.add_argument("--font", required=True)
    a.add_argument("--dylib-dir", required=True)
    a.add_argument("--sparkle")
    a.add_argument("--crashpad-handler", help="vcpkg's tools/crashpad/crashpad_handler (PR 11)")
    a.add_argument("--clipjob", help="the MediaViewerClipJob helper (PR 13 / 14)")
    a.add_argument("--mdimporter-exe", help="the Spotlight importer's binary (PR 15)")
    a.add_argument("--mdimporter-plist", help="its Info.plist (PR 15)")
    a.add_argument("--fcp-appex-exe", help="MediaViewerSearch, the Final Cut Pro workflow extension (docs/design/23)")
    a.add_argument("--fcp-agent-plist",
                   help="the search agent's launchd job, <Mach service>.plist (runs MediaViewer --search-agent)")
    a.add_argument("--fcp-appex-plist", help="its Info.plist")
    a.add_argument("--fcp-appex-entitlements", help="its sandbox and app group")
    a.add_argument("--tunnel-sysext-exe", help="DriftwireTunnel, the VPN's packet tunnel provider (slice 5)")
    a.add_argument("--tunnel-sysext-plist", help="its Info.plist")
    a.set_defaults(func=cmd_assemble)

    r = sub.add_parser("release", help="sign, notarize, disk image, update archive, appcast")
    r.add_argument("--app", default="build/MediaViewer.app")
    r.add_argument("--identity", default=os.environ.get("MV_SIGN_IDENTITY"),
                   help='"Developer ID Application: …" (or $MV_SIGN_IDENTITY)')
    r.add_argument("--notary-profile", default=os.environ.get("MV_NOTARY_PROFILE"),
                   help="`xcrun notarytool store-credentials` profile (or $MV_NOTARY_PROFILE)")
    r.add_argument("--team-id", default=os.environ.get("APPLE_TEAM_ID") or None,
                   help="the signing team (or $APPLE_TEAM_ID): prefixes Driftwire's app group")
    r.add_argument("--app-profile", default=os.environ.get("MV_APP_PROVISION_PROFILE") or None,
                   help="the app's Developer ID provisioning profile, needed when the VPN's extension "
                        "is inside (or $MV_APP_PROVISION_PROFILE)")
    r.add_argument("--tunnel-profile", default=os.environ.get("MV_TUNNEL_PROVISION_PROFILE") or None,
                   help="the extension's (<bundle id>.DriftwireTunnel) Developer ID provisioning profile "
                        "(or $MV_TUNNEL_PROVISION_PROFILE)")
    r.add_argument("--out-dir", default="build/release")
    r.add_argument("--skip-notarize", action="store_true", help="local dry run only")
    r.add_argument("--allow-no-updater", action="store_true")
    r.add_argument("--sparkle-bin", help="Sparkle's bin/ directory (generate_appcast)")
    r.add_argument("--sparkle-key-file", help="private Sparkle key file; avoids keychain prompts in CI")
    r.add_argument("--download-url-prefix",
                   help="where the update zips are served, e.g. a GitHub release URL")
    r.add_argument("--phased-rollout-seconds", type=int, default=0,
                   help="Sparkle phased rollout interval (docs/design/13 staged rollout)")
    r.add_argument("--release-notes-file",
                   help="#620: the update's What's new (tools/package/whats_new.py), embedded in the appcast")
    r.set_defaults(func=cmd_release)

    d = sub.add_parser("addon", help="sign (and notarize) an add-on folder before addon-pack.py packs it")
    d.add_argument("--dir", required=True, help="the joined build/addons/<id> folder")
    d.add_argument("--identity", default=os.environ.get("MV_SIGN_IDENTITY"),
                   help='"Developer ID Application: …" (or $MV_SIGN_IDENTITY); the app\'s Team ID')
    d.add_argument("--notary-profile", default=os.environ.get("MV_NOTARY_PROFILE"))
    d.add_argument("--skip-notarize", action="store_true", help="local dry run only")
    d.add_argument("--piece", action="store_true",
                   help="a family piece that may carry no code (the AI pack's ai-faces models)")
    d.set_defaults(func=cmd_addon)

    c = sub.add_parser("cli", help="sign, notarize and pack the driftwire command line")
    c.add_argument("--binary", required=True, help="the (universal) driftwire program")
    c.add_argument("--version", required=True, help="the release's x.y.z; the program must say it")
    c.add_argument("--out-dir", default="build/release/cli")
    c.add_argument("--identity", default=os.environ.get("MV_SIGN_IDENTITY"),
                   help='"Developer ID Application: …" (or $MV_SIGN_IDENTITY); - signs ad hoc')
    c.add_argument("--notary-profile", default=os.environ.get("MV_NOTARY_PROFILE"))
    c.add_argument("--skip-notarize", action="store_true", help="an unsigned (ad hoc) test build")
    c.set_defaults(func=cmd_cli)

    args = parser.parse_args(argv)
    if args.command in ("release", "addon", "cli"):
        if not args.identity:
            parser.error("--identity (or MV_SIGN_IDENTITY) is required")
        if not args.skip_notarize and not args.notary_profile:
            parser.error("--notary-profile (or MV_NOTARY_PROFILE) is required")
    args.func(args)


if __name__ == "__main__":
    main(sys.argv[1:])

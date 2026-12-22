#!/bin/sh
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the `driftwire host` image (Dockerfile) from one Linux package:
#
#   packaging/linux/container/build.sh dist/driftwire_0.1.52_amd64.deb [TAG]
#
# TAG defaults to driftwire-host:<the package's version>. The image is built
# for the package's architecture and stays on this machine: nothing here
# pushes it anywhere. DOCKER names another program with the same commands
# (podman).
set -eu

die() {
  printf 'build.sh: %s\n' "$*" >&2
  exit 1
}

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
  die "usage: build.sh driftwire_<version>_<arch>.deb [TAG]"
fi
deb=$1
[ -f "$deb" ] || die "no such package: $deb"
name=$(basename "$deb")
case "$name" in
  driftwire_*_amd64.deb) platform=linux/amd64 ;;
  driftwire_*_arm64.deb) platform=linux/arm64 ;;
  *) die "$name is not a driftwire_<version>_<amd64|arm64>.deb" ;;
esac
version=${name#driftwire_}
version=${version%%_*}
tag=${2:-driftwire-host:$version}

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
context=$(mktemp -d)
trap 'rm -rf "$context"' EXIT
cp "$deb" "$context/$name"
cp "$here/Dockerfile" "$here/entrypoint.sh" "$context/"

"${DOCKER:-docker}" build --platform "$platform" -t "$tag" "$context"
printf '%s\n' "$tag"

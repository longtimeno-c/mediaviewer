#!/bin/sh
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The container's entrypoint (Dockerfile): runs `driftwire host`, and on the
# very first start shares the mounted library so an install from a NAS's app
# screen serves a folder without anyone opening a shell. It adds no behaviour
# of its own: every step is a `driftwire host` command a person could type.
#
#   (no arguments)        share once, then `driftwire host` until stopped
#   host status | ...     any other arguments go to driftwire as they are:
#                         docker run --rm <image> --version
#
# In a running container the program is called directly:
#   docker exec -it <container> driftwire host pair
set -eu

say() { printf 'driftwire-container: %s\n' "$*"; }
die() {
  printf 'driftwire-container: %s\n' "$*" >&2
  exit 1
}

if [ "$#" -gt 0 ]; then
  exec driftwire "$@"
fi

if [ "$(id -u)" = 0 ]; then
  die "driftwire host does not run as root; start the container as an unprivileged user (568:568 on TrueNAS)."
fi

state="${XDG_STATE_HOME:-/state}"
case "$state" in
  /*) ;;
  *) die "XDG_STATE_HOME must be an absolute path." ;;
esac
if [ ! -d "$state" ] || [ ! -w "$state" ]; then
  die "$state is missing or not writable by user $(id -u): mount a folder this user owns there, or every restart makes new keys and forgets every phone."
fi

library="${DRIFTWIRE_LIBRARY:-/library}"
label="${DRIFTWIRE_LABEL:-Photos}"
# serve.json is written by the first share and never removed, so a folder a
# person took back later (host unshare) is not shared again behind their back.
if [ ! -e "$state/driftwire/host/serve/serve.json" ]; then
  if [ -d "$library" ]; then
    driftwire host share "$library" --label "$label" ||
      say "could not share $library; share a folder with: driftwire host share PATH"
  else
    say "nothing is mounted at $library; share a folder with: driftwire host share PATH"
  fi
fi

exec driftwire host

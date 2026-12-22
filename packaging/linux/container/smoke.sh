#!/bin/sh
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs the `driftwire host` image the way the compose file and the HexOS
# install script run it, and checks what they promise:
#
#   packaging/linux/container/smoke.sh driftwire-host:0.1.52
#
# as user 568 with no capabilities, on the host's network, with a library and
# a state folder mounted: the host starts, shares the library once, listens on
# the service's port, stops cleanly on SIGTERM, comes back with the same
# identity and folder, and refuses to run as root. Needs Linux (host
# networking), sudo for the state folder's owner, and ports 7878 and 47614
# free. CI's driftwire-cli-linux job runs it on the image it just built.
set -eu

image=${1:?usage: smoke.sh IMAGE}
docker=${DOCKER:-docker}
name=driftwire-smoke-$$
work=$(mktemp -d)

say() { printf 'smoke: %s\n' "$*"; }
fail() {
  printf 'smoke: FAILED: %s\n' "$*" >&2
  "$docker" logs "$name" 2>&1 | sed 's/^/  log: /' >&2 || true
  exit 1
}
cleanup() {
  "$docker" rm -f "$name" >/dev/null 2>&1 || true
  sudo rm -rf "$work"
}
trap cleanup EXIT

mkdir -p "$work/library/2026" "$work/state"
printf 'not a photo\n' > "$work/library/2026/a.jpg"
chmod -R a+rX "$work"
sudo chown 568:568 "$work/state"

run() {
  "$docker" run -d --name "$name" --init --user 568:568 --network host \
    --cap-drop ALL --security-opt no-new-privileges \
    -v "$work/library:/library" -v "$work/state:/state" "$image" >/dev/null
}
status() { "$docker" exec "$name" driftwire host status 2>&1; }
# Until `host status` has a line matching $1 (30 s): the host's child takes a
# moment to listen, and status reads what it wrote.
wait_for() {
  i=0
  while [ "$i" -lt 60 ]; do
    if status | grep -Eq "$1"; then return 0; fi
    [ "$("$docker" inspect -f '{{.State.Running}}' "$name")" = true ] || fail "the container stopped"
    sleep 0.5
    i=$((i + 1))
  done
  status | sed 's/^/  status: /' >&2
  fail "host status never showed: $1"
}

say "the program runs and names its version"
"$docker" run --rm "$image" --version | grep -Eq '^driftwire [0-9]+\.[0-9]+' || fail "--version"

say "as root it refuses"
rc=0
"$docker" run --rm --user 0:0 -v "$work/library:/library" "$image" >"$work/root.txt" 2>&1 || rc=$?
[ "$rc" -ne 0 ] || fail "ran as root"
grep -q 'does not run as root' "$work/root.txt" || fail "no reason given to root: $(cat "$work/root.txt")"

say "starts as 568 with the two mounts"
run
wait_for '^service +port 7878$'
[ "$("$docker" exec "$name" id -u):$("$docker" exec "$name" id -g)" = 568:568 ] || fail "not user 568"
# docker top reads ps's output itself and needs the pid column in it.
"$docker" top "$name" -eo pid,user,args | grep -q 'driftwire host child' || fail "no host child process"
status | grep -Eq '^folder +Photos$' || fail "the library was not shared as Photos"
status | grep -Eq '^relay +port [0-9]+$' || fail "the relay is not listening"
[ "$(sudo stat -c '%u:%a' "$work/state/driftwire/host")" = 568:700 ] || fail "the host's folder is not 568's alone"
# The service's port, from outside the container: host networking is real.
bash -c 'exec 3<>/dev/tcp/127.0.0.1/7878' 2>/dev/null || fail "nothing listens on 7878"

say "stops cleanly on SIGTERM"
"$docker" stop -t 20 "$name" >/dev/null
rc=$("$docker" inspect -f '{{.State.ExitCode}}' "$name")
[ "$rc" = 0 ] || fail "exit code $rc after docker stop"
# The shared folder's id: what a paired phone knows the folder by.
root_id() { sudo grep -Eo '"id" *: *"[0-9a-f]{16}"' "$work/state/driftwire/host/serve/serve.json"; }
id_before=$(root_id)
[ -n "$id_before" ] || fail "serve.json names no folder id"
"$docker" rm "$name" >/dev/null

say "a new container on the same state keeps the folder and shares nothing twice"
run
wait_for '^service +port 7878$'
status | grep -Eq '^folder +Photos$' || fail "the folder was lost"
[ "$(status | grep -Ec '^folder ')" = 1 ] || fail "the library was shared again"
[ "$id_before" = "$(root_id)" ] || fail "the folder's id changed across the restart"
"$docker" logs "$name" 2>&1 | grep -q 'could not share' && fail "the entrypoint tried to share again"

say "ok"

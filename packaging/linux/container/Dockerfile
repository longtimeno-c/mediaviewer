# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `driftwire host` in a container (docs/design/28 "In a container"): the Linux
# package this repository already builds (cmake/driftwire-cli), installed in a
# slim Debian, started as an unprivileged user. Serving only: the service, its
# relay, the DuckDNS and router keepers. Nothing is indexed here.
#
# The build context is a folder holding this file, entrypoint.sh and ONE
# driftwire_<version>_<arch>.deb; build.sh makes it:
#
#   packaging/linux/container/build.sh dist/driftwire_0.1.52_amd64.deb driftwire-host:0.1.52
#
# Debian 12 has glibc 2.36; the package needs 2.35 (its only dependency).
# libcurl and the CA bundle are what the program opens at run time for the
# DuckDNS name and the Let's Encrypt certificate (update_net_linux.cpp); the
# package only recommends them. libsecret is left out: a container has no
# Secret Service, and the host keeps its keys in its own 0700 folder.
FROM debian:12-slim

COPY driftwire_*.deb /tmp/driftwire/
RUN apt-get update \
 && apt-get install -y --no-install-recommends /tmp/driftwire/driftwire_*.deb libcurl4 ca-certificates \
 && rm -rf /tmp/driftwire /var/lib/apt/lists/* \
 && driftwire --version

COPY --chmod=0755 entrypoint.sh /usr/local/bin/driftwire-container

# /state: the host's own folder (keys, host.json, serve.json, pairings), which
# must outlive the container. /library: the folder phones are given.
# HOME is set because the user below has no passwd entry.
ENV HOME=/state \
    XDG_STATE_HOME=/state \
    DRIFTWIRE_LIBRARY=/library \
    DRIFTWIRE_LABEL=Photos \
    DRIFTWIRE_NO_UPDATE_CHECK=1
VOLUME ["/state"]

# TrueNAS's "apps" user. `driftwire host` refuses to run as root.
USER 568:568

# The service (TCP, and UDP on the same number) and the relay. With host
# networking, which the service needs (see the compose file), these are notes.
EXPOSE 7878/tcp 7878/udp 47614/tcp

ENTRYPOINT ["/usr/local/bin/driftwire-container"]

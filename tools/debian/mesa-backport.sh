#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Rebuild Debian's Mesa source from experimental on trixie (+ trixie-backports
# for newer build tools). Run as root inside a debian:trixie arm64 container.
# Usage: mesa-backport.sh OUTDIR [VERSION]   (default: newest in experimental)
set -euo pipefail
out=$(realpath -m "${1:?output directory}")
want=${2:-}
mkdir -p "$out"
export DEBIAN_FRONTEND=noninteractive
export DEBEMAIL="TB375FC builder <builder@localhost>"
cat > /etc/apt/sources.list.d/build.sources <<'SRC'
Types: deb
URIs: http://deb.debian.org/debian
Suites: trixie-backports
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg

Types: deb-src
URIs: http://deb.debian.org/debian
Suites: experimental
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
SRC
apt-get update -q
apt-get install -y -q --no-install-recommends build-essential devscripts equivs dpkg-dev fakeroot ca-certificates
work=$(mktemp -d)
cd "$work"
apt-get source -q --download-only "mesa${want:+=$want}/experimental"
dpkg-source -x mesa_*.dsc src
cd src
ver=$(dpkg-parsechangelog -S Version)
echo "Mesa source $ver" | tee "$out/build.log"
dch --bpo --distribution trixie-backports "Rebuild for Debian 13 (TB375FC Mali-G615)." 2>/dev/null \
  || dch -v "${ver}~bpo13+1" --distribution trixie-backports --force-distribution "Rebuild for Debian 13 (TB375FC Mali-G615)."
# Resolve build dependencies, preferring trixie-backports where trixie is too old.
mk-build-deps -i -r -t 'apt-get -y -q --no-install-recommends -t trixie-backports' debian/control 2>&1 | tail -n 30 | tee -a "$out/build.log"
export DEB_BUILD_OPTIONS="nocheck parallel=$(nproc)"
dpkg-buildpackage -b -uc -us >>"$out/build.log" 2>&1 || { tail -n 80 "$out/build.log"; exit 1; }
cd ..
cp ./*.deb "$out/"
( cd "$out" && sha256sum ./*.deb > SHA256SUMS && ls -la )

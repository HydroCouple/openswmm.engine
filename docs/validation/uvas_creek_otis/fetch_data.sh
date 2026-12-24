#!/usr/bin/env bash
# Fetch the USGS OTIS example applications and source code (MOD40, Feb. 1998),
# verify them, unpack them and build the OTIS reference executable.
# Needs curl, gzip, tar, gfortran. Nothing downloaded here is committed.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
raw="$here/data_raw"
base=https://water.usgs.gov/software/OTIS/download
mkdir -p "$raw"
for f in otis.examples.tar.Z otis.source.tar.Z; do
  [ -f "$raw/$f" ] || curl -fsSL -o "$raw/$f" "$base/$f"
done
(cd "$raw" && sha256sum -c "$here/checksums.sha256")
for f in examples source; do
  mkdir -p "$raw/$f"
  gzip -dc "$raw/otis.$f.tar.Z" | tar -xf - -C "$raw/$f" --no-same-owner
done
b="$raw/build"
rm -rf "$b" && mkdir -p "$b"
cp -r "$raw/source/otis/source/share" "$raw/source/otis/source/otis" "$b/"
cd "$b/share"
cp header.LIN.f header.f
for f in *.f; do
  case "$f" in header.*.f) continue ;; esac
  gfortran -O -std=legacy -w -I../otis -c "$f"
done
ar rcs share.a ./*.o
cd ../otis
gfortran -O -std=legacy -w -o otis closef.f input.f ldainit.f main.f maininit.f mainrun.f \
  openfile.f ../share/share.a
echo "built $b/otis/otis"

#!/usr/bin/env bash
# Sign the programs and libraries inside a macOS engine archive, in place, and notarize it.
# A .tar.gz of the same name beside it is rewritten with the same signed files.
#   sign_macos_archive.sh <openswmm-engine-...-macOS-....zip>
# Reads from the environment: CODESIGN_IDENTITY, and the App Store Connect API key as
# NOTARY_KEY_BASE64 (the .p8 file in base64), NOTARY_KEY_ID and NOTARY_ISSUER_ID.
# CODESIGN_IDENTITY="-" signs ad hoc and skips Apple, to try the script without a certificate.
set -euo pipefail

if [ "$#" -ne 1 ] || [ ! -f "$1" ]; then
  echo "::error::Expected one archive, got: $*"
  exit 1
fi
archive=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
entitlements=$(cd "$(dirname "$0")/.." && pwd)/packaging/macos/openswmm.entitlements
work=$(mktemp -d "${archive%.zip}.signing.XXXXXX")
trap 'rm -rf "$work"' EXIT

timestamp=--timestamp
[ "$CODESIGN_IDENTITY" = "-" ] && timestamp=--timestamp=none

unzip -q "$archive" -d "$work/tree"
count=0
while IFS= read -r -d '' file; do
  kind=$(file -b "$file")
  extra=()
  case "$kind" in
    *Mach-O*executable*) extra=(--entitlements "$entitlements") ;;
    *Mach-O*library*|*Mach-O*bundle*) ;;
    *) continue ;;
  esac
  codesign --force --sign "$CODESIGN_IDENTITY" --options runtime "$timestamp" ${extra[@]+"${extra[@]}"} "$file"
  codesign --verify --strict "$file"
  count=$((count + 1))
done < <(find "$work/tree" -type f ! -name '*.a' ! -name '*.h' ! -name '*.hpp' -print0)
if [ "$count" -eq 0 ]; then
  echo "::error::$archive holds no programs or libraries"
  exit 1
fi
echo "Signed $count files in $(basename "$archive")"
# -y keeps the library version links as links.
(cd "$work/tree" && zip -qry "$work/signed.zip" -- *)
tarball=${archive%.zip}.tar.gz
if [ -f "$tarball" ]; then
  (cd "$work/tree" && COPYFILE_DISABLE=1 tar -czf "$work/signed.tar.gz" -- *)
fi

if [ "$CODESIGN_IDENTITY" != "-" ]; then
  printf '%s' "$NOTARY_KEY_BASE64" | base64 --decode > "$work/key.p8"
  account=(--key "$work/key.p8" --key-id "$NOTARY_KEY_ID" --issuer "$NOTARY_ISSUER_ID")
  xcrun notarytool submit "$work/signed.zip" "${account[@]}" --wait --output-format json > "$work/answer" || {
    cat "$work/answer"
    echo "::error::The submission to Apple's notary service failed"
    exit 1
  }
  # notarytool succeeds even when Apple rejects the file.
  field() { python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$work/answer" "$1"; }
  status=$(field status)
  echo "Notarization: $status"
  if [ "$status" != "Accepted" ]; then
    xcrun notarytool log "$(field id)" "${account[@]}" || true
    echo "::error::Apple did not accept $(basename "$archive"): $status"
    exit 1
  fi
  # Neither archive can be stapled: macOS asks Apple for the ticket when a file first runs.
fi
mv "$work/signed.zip" "$archive"
if [ -f "$tarball" ]; then
  mv "$work/signed.tar.gz" "$tarball"
fi

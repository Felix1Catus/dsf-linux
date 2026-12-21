#!/bin/sh
# Build the release tarball: dist/dsf-linux-<version>.tar.gz (+ DSFRemaster.asi and SHA256SUMS).
#   sh scripts/make-release.sh
#   NATIVE_DIR=/path/to/dsf-native sh scripts/make-release.sh   also packs the native engine preview
#                                                               (bin/dsf-drive, lib/, dsf-native) as native/
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VER="$(cat "$ROOT/linux/files/VERSION")"
sh "$ROOT/dsfremaster/build.sh"
OUT="$ROOT/dist"; STAGE="$OUT/dsf-linux-$VER"
rm -rf "$STAGE"; mkdir -p "$STAGE/files"
cp "$ROOT/linux/install.sh" "$ROOT/linux/uninstall.sh" "$ROOT/linux/dsf-linux" "$ROOT/linux/dxvk.conf" "$STAGE/"
cp "$ROOT/README.md" "$ROOT/THIRD_PARTY_NOTICES.md" "$STAGE/"
cp "$ROOT/linux/files/DSFRemaster.ini" "$ROOT/linux/files/VERSION" "$ROOT/dsfremaster/dist/DSFRemaster.asi" "$STAGE/files/"
chmod 0755 "$STAGE/install.sh" "$STAGE/uninstall.sh" "$STAGE/dsf-linux"
if [ -n "${NATIVE_DIR:-}" ]; then
  [ -x "$NATIVE_DIR/bin/dsf-drive" ] && [ -f "$NATIVE_DIR/lib/libSDL3.so.0" ] && [ -x "$NATIVE_DIR/dsf-native" ] \
    || { echo "NATIVE_DIR=$NATIVE_DIR is not a native engine folder" >&2; exit 1; }
  mkdir -p "$STAGE/native"
  cp -R "$NATIVE_DIR/." "$STAGE/native/"
fi
(cd "$OUT" && tar --owner=0 --group=0 -czf "dsf-linux-$VER.tar.gz" "dsf-linux-$VER")
cp "$ROOT/dsfremaster/dist/DSFRemaster.asi" "$OUT/DSFRemaster-$VER.asi"
(cd "$OUT" && sha256sum "dsf-linux-$VER.tar.gz" "DSFRemaster-$VER.asi" > SHA256SUMS && cat SHA256SUMS)

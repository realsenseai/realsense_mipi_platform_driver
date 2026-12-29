#!/bin/bash
# Stage Intel's IPU platform DKMS package (ipu-camera-sensor) at the commit d4xx is built against
# (RSDEV-17056): IPU6/IPU7, the streams-API V4L2 core, ipu-bridge, ipu-acpi and maxim-serdes.
#
#   intel/platform-stage.sh [dest]   default: /usr/src/ipu-camera-sensor-<version>
#
# Then: dkms add ipu-camera-sensor/<version>; its POST_ADD fetches the running kernel's media sources.
# intel/platform-patches/ go on top of the pinned commit, applied as apply_patches.sh applies.
set -euo pipefail

URL=https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver.git
REF=3b718f417808c610e794cad4c828e50686fa56ad
REPO="$(cd "$(dirname "$0")/.." && pwd)"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
git clone -q "$URL" "$TMP/src"
git -C "$TMP/src" checkout -q "$REF"
git -C "$TMP/src" submodule update -q --init --recursive
for p in "$REPO"/intel/platform-patches/*.patch; do
	patch -s -d "$TMP/src" -p1 -F0 --forward --no-backup-if-mismatch -i "$p" < /dev/null
done
# The RealSense media-bus codes: one header for this package and realsense-d4xx
cp "$REPO/qcom/compat-include/media/rs-formats.h" "$TMP/src/include/media/"

VERSION="$(sed -n 's/^PACKAGE_VERSION="\(.*\)"$/\1/p' "$TMP/src/dkms.conf")"
DEST="${1:-/usr/src/ipu-camera-sensor-$VERSION}"
rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
mv "$TMP/src" "$DEST"
echo "$DEST ($VERSION)"

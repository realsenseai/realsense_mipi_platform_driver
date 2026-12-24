#!/bin/bash
# Stage the realsense-d4xx DKMS source tree (RSDEV-17056).
#
#   intel/dkms-stage.sh [dest]   default: /usr/src/realsense-d4xx-<version>
#
# Then: dkms add realsense-d4xx/<version> && dkms build ... && dkms install ...
# The version is d4xx's MODULE_VERSION, so DKMS and modinfo agree.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
RS="$REPO/kernel/realsense"
VERSION="$(sed -n 's/^MODULE_VERSION("\(.*\)");$/\1/p' "$RS/d4xx_main.c")"
[ -n "$VERSION" ] || { echo "no MODULE_VERSION in d4xx_main.c" >&2; exit 1; }
DEST="${1:-/usr/src/realsense-d4xx-$VERSION}"

rm -rf "$DEST"
mkdir -p "$DEST/compat-include/media"
cp "$RS"/d4xx_main.c "$RS"/d4xx_desc.c \
   "$RS"/d4xx.h "$RS"/d4xx_desc.h "$DEST/"
cp "$REPO/intel/Kbuild" "$DEST/"
# The private media-bus codes are the same out of tree on Qualcomm and Intel.
cp "$REPO/qcom/compat-include/media/rs-formats.h" "$DEST/compat-include/media/"
sed "s/@VERSION@/$VERSION/" "$REPO/intel/dkms.conf" > "$DEST/dkms.conf"
echo "$DEST ($VERSION)"

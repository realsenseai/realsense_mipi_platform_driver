#!/bin/bash
# Lay out the RB3 Gen 2 flash folder from the verified downloads.
# Usage: nuc_prep.sh <rb3-x16 dir>  (expects <dir>/dl; writes <dir>/fw, <dir>/cdt, <dir>/flash)
set -u
R="$1"
I="${RB3_IMAGE:-ubuntu-24.04-preinstalled-desktop-arm64+dragonwing-x16-20261023}"
mkdir -p "$R/fw" "$R/cdt" "$R/flash"
echo "== firmware archive contents"
tar -tzf "$R/dl/${RB3_FW_ARCHIVE:-QLI.1.8-Ver.1.1-ubuntu-QCS6490-nhlos-bins.tar.gz}"
tar -xzf "$R/dl/${RB3_FW_ARCHIVE:-QLI.1.8-Ver.1.1-ubuntu-QCS6490-nhlos-bins.tar.gz}" -C "$R/fw" --no-same-owner
echo "== CDT archive contents"
unzip -l "$R/dl/rb3gen2-vision-kit.zip"
unzip -o -q "$R/dl/rb3gen2-vision-kit.zip" -d "$R/cdt"
echo "== unpack image"
xz -dkc "$R/dl/$I.img.xz" > "$R/flash/$I.img" || { echo "UNXZ_FAIL"; exit 1; }
cp "$R/dl/dtb.bin" "$R/dl/rawprogram0.xml" "$R/flash/"
ls -la "$R/flash" | cut -c24-
df -h --output=avail,target "$R" | tail -1
echo "PREP_DONE"

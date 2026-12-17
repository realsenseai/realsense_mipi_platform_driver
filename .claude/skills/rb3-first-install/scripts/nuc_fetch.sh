#!/bin/bash
# Download the Ubuntu 24.04 x16 desktop set for the RB3 Gen 2 and verify it.
# Usage: nuc_fetch.sh <download dir>. Progress goes to <download dir>/../fetch.log.
set -u
D="$1"
mkdir -p "$D"
cd "$D" || exit 1
# The set the driver was checked on (build x16); override all four for another build
B="${RB3_IMAGE_URL:-https://people.canonical.com/~platform/images/qualcomm-iot/ubuntu-24.04/ubuntu-24.04-x16/ubuntu-desktop-24.04}"
I="${RB3_IMAGE:-ubuntu-24.04-preinstalled-desktop-arm64+dragonwing-x16-20261023}"
FW="${RB3_FW_URL:-https://artifacts.codelinaro.org/artifactory/qli-ci/flashable-binaries/ubuntu-fw/QCM6490/QLI.1.8-Ver.1.1/QLI.1.8-Ver.1.1-ubuntu-QCS6490-nhlos-bins.tar.gz}"
CDT="${RB3_CDT_URL:-https://artifacts.codelinaro.org/artifactory/codelinaro-le/Qualcomm_Linux/QCS6490/cdt/rb3gen2-vision-kit.zip}"
rc=0
for u in "$B/SHA256SUMS" "$B/rawprogram0.xml" "$B/rawprogram0_emmc.xml" "$B/dtb.bin" \
         "$B/$I.manifest" "$B/$I-rb3gen2.yaml" "$FW" "$CDT" "$B/$I.img.xz"; do
    echo "FETCH $(date +%T) $u"
    curl -sS -L -C - --retry 5 --retry-delay 10 -O "$u" || { echo "FETCH_FAIL $u"; rc=1; }
done
echo "== SHA256SUMS check"
sha256sum -c SHA256SUMS || rc=1
echo "== firmware archive: its checksum must appear in the image's rb3gen2 recipe"
FWF=$(basename "$FW")
sha256sum "$FWF" "$(basename "$CDT")"
grep -q "$(sha256sum "$FWF" | cut -d' ' -f1)" "$I-rb3gen2.yaml" || { echo "FW_SHA_MISMATCH"; rc=1; }
echo "== uncompressed image size"
xz -l "$I.img.xz"
df -h --output=avail,target . | tail -1
echo "DONE rc=$rc $(date +%T)"

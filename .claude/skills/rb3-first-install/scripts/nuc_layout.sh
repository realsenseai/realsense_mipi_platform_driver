#!/bin/bash
# Finish the flash folder (boot firmware + UFS partition files) and dry-run qdl on it.
# Usage: nuc_layout.sh <rb3-x16 dir> <qdl binary>
set -u
R="$1"; QDL="$2"
F="$R/fw/$(basename "${RB3_FW_ARCHIVE:-QLI.1.8-Ver.1.1-ubuntu-QCS6490-nhlos-bins.tar.gz}" .tar.gz)"
find "$F" -maxdepth 1 -type f -exec cp -t "$R/flash" {} +
cp "$F"/partition_ufs/* "$R/flash/"
rm -f "$R/flash/patch0.xml"
cd "$R/flash" || exit 1
echo "== xml files"; ls rawprogram*.xml patch*.xml
echo "== files named by rawprogram*.xml that are missing"
grep -h -o 'filename="[^"]*"' rawprogram*.xml | sort -u | cut -d'"' -f2 | while read -r f; do
    [ -z "$f" ] || [ -e "$f" ] || echo "MISSING $f"
done
echo "== dry run, image set"
"$QDL" --dry-run --storage ufs prog_firehose_ddr.elf rawprogram*.xml patch*.xml 2>&1 | tail -15
echo "rc=$?"
echo "== dry run, CDT"
cd "$R/cdt" && "$QDL" --dry-run --storage ufs prog_firehose_ddr.elf rawprogram3.xml patch3.xml 2>&1 | tail -8
echo "== CDT rawprogram3.xml"; cat "$R/cdt/rawprogram3.xml"
echo "== usb"; lsusb | grep -i -E "05c6|qualcomm" || echo "no Qualcomm USB device attached"
df -h --output=avail,target "$R" | tail -1

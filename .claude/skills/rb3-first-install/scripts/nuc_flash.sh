#!/bin/bash
# Flash the Ubuntu 24.04 x16 set to the RB3 Gen 2 in download mode, then read back
# the board-identity (CDT) sector for comparison. Usage: nuc_flash.sh <rb3-x16 dir> <qdl> [--dry-run]
set -u
R="$1"; QDL="$2"; DRY="${3:-}"
cd "$R/flash" || exit 1
cat > read_cdt.xml <<'EOF'
<?xml version="1.0" ?>
<data>
  <read SECTOR_SIZE_IN_BYTES="4096" filename="cdt_readback.bin" physical_partition_number="3" num_partition_sectors="1" start_sector="32"/>
</data>
EOF
rm -f cdt_readback.bin
echo "START $(date +%T)"
lsusb | grep -i 05c6
sudo -n "$QDL" $DRY --storage ufs prog_firehose_ddr.elf rawprogram*.xml patch*.xml read_cdt.xml
rc=$?
echo "QDL_RC=$rc $(date +%T)"
if [ -e cdt_readback.bin ]; then
    sudo -n chown "$(id -u):$(id -g)" cdt_readback.bin
    echo "== CDT on the board (first 32 bytes) vs vision-kit file"
    head -c 32 cdt_readback.bin | xxd
    xxd "$R/cdt/cdt_vision_kit.bin"
    cmp -n 28 cdt_readback.bin "$R/cdt/cdt_vision_kit.bin" && echo "CDT_MATCH" || echo "CDT_DIFFERS"
fi
sleep 20
echo "== usb after reset"; lsusb | grep -i -E "05c6|qualcomm|18d1|1d6b:0104" || echo "no Qualcomm USB device"
echo "FLASH_DONE rc=$rc"

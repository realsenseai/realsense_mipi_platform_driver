#!/bin/bash
# Compile a camera SSDT and pack it as an early-initrd ACPI table upgrade (RSDEV-17056).
#
#   intel/acpi/build-ssdt.sh <table.asl> [outdir]   default outdir: .
#
# Writes <outdir>/<table>.aml and <outdir>/img_ssdt.img. To load it at boot:
#   sudo cp <outdir>/img_ssdt.img /boot
#   echo 'GRUB_EARLY_INITRD_LINUX_CUSTOM="img_ssdt.img"' | sudo tee /etc/default/grub.d/ssdt.cfg
#   sudo update-grub
set -euo pipefail

[ $# -ge 1 ] || { sed -n '4p' "$0" >&2; exit 1; }
ASL="$(realpath "$1")"
OUT="$(realpath -m "${2:-.}")"
NAME="$(basename "$ASL" .asl)"

# Intel's floor for its tables (script/acpi/gen_ssdt.sh at the pinned commit).
IASL_VERSION="$(iasl -v 2>&1 | grep -oE '[0-9]{8}' | head -n1)"
if [ -z "$IASL_VERSION" ] || [ "$IASL_VERSION" -lt 20250807 ]; then
	echo "iasl ${IASL_VERSION:-not found}: need 20250807 or newer" >&2
	exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$OUT" "$TMP/kernel/firmware/acpi"

# The tables Include() their templates by bare name, so compile from their directory.
(cd "$(dirname "$ASL")" && iasl -p "$TMP/$NAME" "$ASL")
[ -f "$TMP/$NAME.aml" ] || { echo "iasl wrote no $NAME.aml" >&2; exit 1; }

cp "$TMP/$NAME.aml" "$OUT/"
cp "$TMP/$NAME.aml" "$TMP/kernel/firmware/acpi/"
(cd "$TMP" && find kernel | cpio -H newc --create --quiet) > "$OUT/img_ssdt.img"
echo "$OUT/$NAME.aml $OUT/img_ssdt.img"

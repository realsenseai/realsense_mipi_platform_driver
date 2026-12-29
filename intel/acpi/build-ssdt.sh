#!/bin/bash
# Compile a camera table (SSDT) and pack it as an early initrd, the form the kernel takes an ACPI
# table in at boot (RSDEV-17056). realsense-acpi-apply sets the image up on the board.
#
#   intel/acpi/build-ssdt.sh <table.asl> [image]     default image: ./<table>.img
#
# IASL names the compiler, 20250807 or newer (build_all_intel.sh builds one when needed).
set -euo pipefail

[ $# -ge 1 ] || { sed -n '5p' "$0" >&2; exit 1; }
ASL="$(realpath "$1")"
NAME="$(basename "$ASL" .asl)"
IMG="$(realpath -m "${2:-$NAME.img}")"
IASL="${IASL:-iasl}"

# Intel's floor for its tables (script/acpi/gen_ssdt.sh at the pinned commit).
IASL_VERSION="$("$IASL" -v 2>&1 | grep -oE '[0-9]{8}' | head -n1)" || true
if [ -z "$IASL_VERSION" ] || [ "$IASL_VERSION" -lt 20250807 ]; then
	echo "iasl ${IASL_VERSION:-not found}: need 20250807 or newer" >&2
	exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$(dirname "$IMG")" "$TMP/kernel/firmware/acpi"

# The tables Include() their templates by bare name, so compile from their directory.
(cd "$(dirname "$ASL")" && "$IASL" -p "$TMP/kernel/firmware/acpi/$NAME" "$ASL")
[ -f "$TMP/kernel/firmware/acpi/$NAME.aml" ] || { echo "iasl wrote no $NAME.aml" >&2; exit 1; }

(cd "$TMP" && find kernel | cpio -H newc --create --quiet) > "$IMG"
echo "$IMG"

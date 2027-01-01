#!/bin/bash
# Build the DKMS packages of the RealSense driver for Intel IPU platforms (RSDEV-17057).
#
#   ./build_all_intel.sh [--clean] [--no-deb]
#
# Runs on a build machine, which downloads everything. The .debs in images/intel/ carry source and
# the compiled camera tables; the board needs only them, and DKMS builds them for its own kernel.
#   realsense-ipu    Intel's IPU package at a pinned commit, with intel/platform-patches/
#   realsense-d4xx   the camera driver, the camera tables and realsense-acpi-apply
set -euo pipefail

URL=https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver.git
REF=3b718f417808c610e794cad4c828e50686fa56ad
LINUX_URL=https://github.com/torvalds/linux.git
# The kernel series Intel's package patches: its media files ship in the package
SERIES="6.12 6.17 6.18 7.0"
MEDIA="/drivers/media/v4l2-core/ /drivers/media/mc/ /include/uapi/linux/media.h
	/drivers/media/pci/intel/Kconfig /drivers/media/pci/intel/Makefile
	/drivers/media/pci/intel/ipu-bridge.c"
# Intel's tables need iasl 20250807 or newer; Ubuntu 24.04 has an older one
IASL_MIN=20250807
ACPICA_URL=https://github.com/acpica/acpica.git
ACPICA_REF=20251212

CLEAN=0
MAKE_DEB=1
while [ $# -gt 0 ]; do
	case "$1" in
	--clean) CLEAN=1 ;;
	--no-deb) MAKE_DEB=0 ;;
	*) sed -n '4p' "$0"; [ "$1" = -h ] || [ "$1" = --help ]; exit ;;
	esac
	shift
done

REPO="$(cd "$(dirname "$0")" && pwd)"
SRC="$REPO/sources_intel"
OUT="$REPO/images/intel"
RS="$REPO/kernel/realsense"
VERSION="$(sed -n 's/^MODULE_VERSION("\(.*\)");$/\1/p' "$RS/d4xx_main.c")"
[ -n "$VERSION" ] || { echo "no MODULE_VERSION in d4xx_main.c" >&2; exit 1; }
KERNELS="^($(echo "${SERIES//./\\.}" | tr ' ' '|'))([-.+].*)?\$"

[ $CLEAN = 0 ] || rm -rf "$SRC"
rm -rf "$OUT"
mkdir -p "$SRC" "$OUT"

echo "=== Fetching sources ==="
if [ "$(cat "$SRC/ipu.ref" 2>/dev/null)" != "$REF" ]; then
	rm -rf "$SRC/ipu"
	git clone -q "$URL" "$SRC/ipu"
	git -C "$SRC/ipu" checkout -q "$REF"
	git -C "$SRC/ipu" submodule update -q --init --recursive
	echo "$REF" > "$SRC/ipu.ref"
fi
for s in $SERIES; do
	[ -f "$SRC/linux-$s/include/uapi/linux/media.h" ] && continue
	rm -rf "$SRC/linux-$s"
	git clone -q --depth 1 --filter=blob:none --sparse --branch "v$s" \
		-c advice.detachedHead=false "$LINUX_URL" "$SRC/linux-$s"
	# shellcheck disable=SC2086
	git -C "$SRC/linux-$s" sparse-checkout set --no-cone $MEDIA
done

iasl_ok() {
	local v
	v="$("$1" -v 2>/dev/null | grep -oE '[0-9]{8}' | head -n1)" || return 1
	[ "$v" -ge "$IASL_MIN" ]
}
IASL=iasl
if ! iasl_ok "$IASL"; then
	IASL="$SRC/acpica/generate/unix/bin/iasl"
	if ! iasl_ok "$IASL"; then
		rm -rf "$SRC/acpica"
		git clone -q --depth 1 --branch "$ACPICA_REF" -c advice.detachedHead=false \
			"$ACPICA_URL" "$SRC/acpica"
		make -s -C "$SRC/acpica" -j"$(nproc)" iasl > "$SRC/acpica.log" 2>&1 ||
			{ tail -20 "$SRC/acpica.log" >&2; exit 1; }
	fi
fi

echo "=== Staging $VERSION ==="
IPU="$OUT/stage/realsense-ipu/usr/src/realsense-ipu-$VERSION"
D4XX="$OUT/stage/realsense-d4xx/usr/src/realsense-d4xx-$VERSION"
mkdir -p "$IPU" "$D4XX/compat-include/media"

tar -C "$SRC/ipu" --exclude='.git*' --exclude=./doc --exclude=./config --exclude=./acpi \
	--exclude=./script/dkms-kernel-source.sh -cf - . |
	tar -C "$IPU" -xf -
for p in "$REPO"/intel/platform-patches/*.patch; do
	patch -s -d "$IPU" -p1 -F0 --forward --no-backup-if-mismatch -i "$p" < /dev/null
done
chmod 755 "$IPU"/script/*.sh
sed -i "s/@VERSION@/$VERSION/" "$IPU/dkms.conf"
for s in $SERIES; do
	mkdir "$IPU/$s.0"
	tar -C "$SRC/linux-$s" --exclude=.git -cf - drivers include | tar -C "$IPU/$s.0" -xf -
done
# Intel's patch names one path for every series: a package with all of them needs one each
for s in 6.18 7.0; do
	sed "s#drivers/media/v4l2-core#$s.0/&#g" \
		"$IPU/patches/0069-media-v4l2-async-register-subdev-sensor-api.patch" \
		> "$IPU/patches/$s/0069-media-v4l2-async-register-subdev-sensor-api.patch"
done
# The RealSense media-bus codes: one header for both packages
cp "$REPO/qcom/compat-include/media/rs-formats.h" "$IPU/include/media/"
cp "$REPO/qcom/compat-include/media/rs-formats.h" "$D4XX/compat-include/media/"

cp "$RS"/d4xx_main.c "$RS"/d4xx_desc.c "$RS"/d4xx.h "$RS"/d4xx_desc.h "$REPO/intel/Kbuild" "$D4XX/"
sed "s/@VERSION@/$VERSION/" "$REPO/intel/d4xx.dkms.conf" > "$D4XX/dkms.conf"

# --- Compile gate: as DKMS does it, for the newest installed headers of each series ---------------
gate() {
	local k="$1" dir="$OUT/gate/$1"
	mkdir -p "$dir"
	cp -a "$IPU" "$dir/ipu"
	cp -a "$D4XX" "$dir/d4xx"
	(
		cd "$dir/ipu"
		set +u
		kernelver="$k" arch="$(uname -m)" kernel_source_dir="/lib/modules/$k/build"
		# shellcheck disable=SC1091
		. ./dkms.conf
		for i in "${!PATCH[@]}"; do
			[[ $k =~ ${PATCH_MATCH[$i]} ]] || continue
			patch -s -p1 -i "patches/${PATCH[$i]}" < /dev/null
		done
		make -j"$(nproc)" KERNELRELEASE="$k" KERNEL_SRC="$kernel_source_dir"
		make -j"$(nproc)" -C "$kernel_source_dir" M="$dir/d4xx" KCFLAGS=-Werror \
			KBUILD_EXTRA_SYMBOLS="$dir/ipu/Module.symvers" modules
	) > "$OUT/gate-$k.log" 2>&1 || {
		grep -E 'error|Error|FAILED' "$OUT/gate-$k.log" | head -20 >&2
		echo "compile failed for $k: $OUT/gate-$k.log" >&2
		return 1
	}
	rm -rf "$dir"
	echo "compiles for $k"
}
echo "=== Compile check ==="
GATED=0
for s in $SERIES; do
	k="$(for b in /lib/modules/*/build/Makefile; do
		[ -f "$b" ] && basename "$(dirname "$(dirname "$b")")"
	done | grep -E "^${s//./\\.}([-.+]|\$)" | sort -V | tail -n1 || true)"
	[ -n "$k" ] || continue
	gate "$k"
	GATED=1
done
[ $GATED = 1 ] || echo "skipped: no headers of a supported kernel (${SERIES// /, }) on this machine"

echo "=== Camera tables ==="
TABLES="$OUT/stage/realsense-d4xx/usr/share/realsense/acpi"
mkdir -p "$TABLES"
for t in "$REPO"/intel/acpi/*/*_rs_d457*.asl; do
	IASL="$IASL" "$REPO/intel/acpi/build-ssdt.sh" "$t" \
		"$TABLES/$(basename "$(dirname "$t")")_$(basename "$t" .asl).img" > "$OUT/iasl.log" 2>&1 ||
		{ cat "$OUT/iasl.log" >&2; exit 1; }
done
(cd "$TABLES" && printf '  %s\n' *.img)

# --- Packages -------------------------------------------------------------------------------------
package() {
	local pkg="$1" depends="$2" conflicts="$3" what="$4" root="$OUT/stage/$1" f
	mkdir -p "$root/DEBIAN"
	{
		echo "Package: $pkg-dkms"
		echo "Version: $VERSION"
		echo "Architecture: all"
		echo "Maintainer: RealSense <support@realsenseai.com>"
		echo "Depends: $depends"
		[ -z "$conflicts" ] || echo "Conflicts: $conflicts"
		echo "Section: kernel"
		echo "Priority: optional"
		echo "Description: $what (DKMS)"
		echo " For the RealSense D457 over GMSL on Intel IPU platforms. Built on the board"
		echo " for its own kernel."
	} > "$root/DEBIAN/control"
	for f in preinst postinst prerm postrm; do
		sed -e "s/@PKG@/$pkg/g" -e "s/@VERSION@/$VERSION/g" -e "s/@KERNELS@/${KERNELS//\\/\\\\}/g" \
			"$REPO/intel/debian/$f" > "$root/DEBIAN/$f"
		chmod 755 "$root/DEBIAN/$f"
	done
	dpkg-deb --build --root-owner-group "$root" "$OUT/$pkg-dkms_${VERSION}_all.deb" > /dev/null
}
install -D -m 755 "$REPO/intel/tools/realsense-acpi-apply" \
	"$OUT/stage/realsense-d4xx/usr/sbin/realsense-acpi-apply"
if [ $MAKE_DEB = 1 ]; then
	echo "=== Packages ==="
	package realsense-ipu "dkms, build-essential, kmod, patch" \
		"intel-mipi-gmsl-dkms, ipu-camera-sensor-dkms" "Intel IPU and GMSL drivers"
	package realsense-d4xx "realsense-ipu-dkms (= $VERSION), dkms, cpio" "" \
		"RealSense D4xx camera driver"
	rm -rf "$OUT/stage"
	ls -lh "$OUT"/*.deb | awk '{print "  " $5, $9}'
fi

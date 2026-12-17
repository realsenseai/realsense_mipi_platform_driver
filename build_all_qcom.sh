#!/bin/bash
# Build the RealSense out-of-tree modules for Ubuntu and package them as DKMS
# .debs (RSDEV-15171).
#
#   ./build_all_qcom.sh [--clean] [--no-deb] [series]
#
# The host cross-build is a COMPILE GATE. The .debs carry source, and the board
# rebuilds them through DKMS against its own linux-headers-qcom, which is what
# makes the modules ABI-correct for whatever kernel Canonical ships that week.

set -e

CLEAN=0
MAKE_DEB=1

while [[ "$1" == --* ]]; do
    case "$1" in
        --clean)   CLEAN=1; shift ;;
        --no-deb)  MAKE_DEB=0; shift ;;
        -h|--help)
            echo "build_all_qcom.sh [--clean] [--no-deb] [series]"
            exit 0
            ;;
        *) echo "Unknown option: $1"; exit 1 ;;
    esac
done

export DEVDIR=$(cd "$(dirname "$0")" && pwd)
NPROC=$(nproc)

. scripts/setup-common-qcom "$1"

KERNEL_SRC="${DEVDIR}/${QCOM_KERNEL_SRC}"
MODULES_SRC="${DEVDIR}/${QCOM_MODULES_SRC}"
OUT="${DEVDIR}/images/qcom-${QCOM_INPUT_VERSION}"

[[ -d "${MODULES_SRC}/d4xx" ]] || { echo "Not staged. Run ./apply_patches_qcom.sh first"; exit 2; }

CROSS_COMPILE=$(qcom_cross_compile "${DEVDIR}")
if [[ -n "${CROSS_COMPILE}" ]]; then
    export CROSS_COMPILE
    echo "Cross compiling with ${CROSS_COMPILE}"
else
    echo "Native aarch64 build"
fi

[[ $CLEAN == 1 ]] && { echo "Cleaning ${OUT}"; rm -rf "${OUT}"; }
mkdir -p "${OUT}"

# --- kernel headers for the compile gate ------------------------------------
if [[ ! -f "${OUT}/.config" ]]; then
    echo "=== Configuring kernel tree (${QCOM_DEFCONFIG}) ==="
    make -C "${KERNEL_SRC}" O="${OUT}" "${QCOM_DEFCONFIG}"
fi
make -C "${KERNEL_SRC}" O="${OUT}" -j"${NPROC}" modules_prepare

# modules_prepare emits no Module.symvers, so a first build cannot resolve
# kernel symbols. Compile anyway and say the check was skipped.
MODPOST_WARN=""
if [[ ! -f "${OUT}/Module.symvers" ]]; then
    echo -e "\e[33mNo Module.symvers - building without symbol resolution.\e[0m"
    MODPOST_WARN="KBUILD_MODPOST_WARN=1"
fi

build_tree() {
    local name="$1"
    echo "=== Building ${name} ==="
    make -C "${OUT}" M="${MODULES_SRC}/${name}" -j"${NPROC}" ${MODPOST_WARN} modules
}

build_tree d4xx
build_tree camss
build_tree cci

# --- Device-tree overlays -----------------------------------------------------
# Compiled with symbols so they resolve against the labels of the device tree
# the image ships. They are overlays: no board DTB is built or replaced here.
# realsense-d4xx ships them: a package without them leaves the board camera-less
command -v dtc > /dev/null || { echo "dtc not found: sudo apt install device-tree-compiler"; exit 1; }
echo "=== Compiling device-tree overlays ==="
mkdir -p "${OUT}/dtbo"
for dtso in "${DEVDIR}"/qcom/dts/*.dtso; do
    dtc -@ -I dts -O dtb -o "${OUT}/dtbo/$(basename "${dtso%.dtso}").dtbo" "${dtso}" || exit 1
done

# --- DKMS packaging ----------------------------------------------------------
VERSION=$(sed -n 's/^MODULE_VERSION("\(.*\)");/\1/p' "${DEVDIR}/kernel/realsense/d4xx_main.c" | head -1)
[[ -n ${VERSION} ]] || { echo "no MODULE_VERSION in kernel/realsense/d4xx_main.c"; exit 1; }

stage_dkms() {
    local pkg="$1" src="$2"; shift 2
    local root="${OUT}/dkms/${pkg}-dkms_${VERSION}"
    local usr="${root}/usr/src/${pkg}-${VERSION}"

    rm -rf "${root}"
    mkdir -p "${usr}" "${root}/DEBIAN"

    # Source, with the symlinks resolved - the .deb must be self-contained.
    cp -rL "${src}/." "${usr}/"
    find "${usr}" -name '*.o' -o -name '*.ko' -o -name '.*.cmd' -o -name '*.mod*' \
        -o -name 'modules.order' -o -name 'Module.symvers' | xargs -r rm -f

    {
        echo "PACKAGE_NAME=\"${pkg}\""
        echo "PACKAGE_VERSION=\"${VERSION}\""
        local i=0
        for m in "$@"; do
            echo "BUILT_MODULE_NAME[$i]=\"${m}\""
            echo "DEST_MODULE_LOCATION[$i]=\"/updates/dkms\""
            i=$((i+1))
        done
        echo 'AUTOINSTALL="yes"'
        # A fork carries one kernel's driver: never let DKMS put it on another
        [[ ${pkg} == realsense-d4xx ]] || echo "BUILD_EXCLUSIVE_KERNEL=\"${QCOM_FORK_KERNELS}\""
    } > "${usr}/dkms.conf"

    local depends="dkms (>= 2.1.0.0)"
    [[ ${pkg} == realsense-d4xx ]] && depends+=", device-tree-compiler, python3"
    cat > "${root}/DEBIAN/control" <<EOF
Package: ${pkg}-dkms
Version: ${VERSION}
Architecture: all
Maintainer: RealSense <support@realsenseai.com>
Depends: ${depends}
Section: kernel
Priority: optional
Description: ${pkg} kernel module (DKMS)
 Out-of-tree RealSense module for Qualcomm QCS6490 / RB3 Gen 2, built on the
 target against linux-headers-qcom.
EOF
    cat > "${root}/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
dkms add -m ${pkg} -v ${VERSION} || true
dkms build -m ${pkg} -v ${VERSION}
dkms install -m ${pkg} -v ${VERSION} --force
EOF
    cat > "${root}/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e
dkms remove -m ${pkg} -v ${VERSION} --all || true
EOF
    chmod 755 "${root}/DEBIAN/postinst" "${root}/DEBIAN/prerm"

    # A module the initramfs already carries is loaded from there, stock,
    # before DKMS's build is reachable: put ours in with a hook.
    local hook="${DEVDIR}/qcom/modules/${pkg#realsense-}.initramfs-hook"
    if [[ -f "${hook}" ]]; then
        install -D -m 755 "${hook}" "${root}/usr/share/initramfs-tools/hooks/${pkg}"
        echo 'command -v update-initramfs > /dev/null && update-initramfs -u || true' \
            >> "${root}/DEBIAN/postinst"
        printf '%s\n' '#!/bin/sh' \
            'command -v update-initramfs > /dev/null && update-initramfs -u || true' \
            > "${root}/DEBIAN/postrm"
        chmod 755 "${root}/DEBIAN/postrm"
    fi

    # A module the image deny-lists loads neither by alias nor through
    # modules-load.d: a unit loads it by name at boot.
    local unit="${DEVDIR}/qcom/modules/${pkg#realsense-}.service"
    if [[ -f "${unit}" ]]; then
        install -D -m 644 "${unit}" "${root}/usr/lib/systemd/system/${pkg}.service"
        echo "systemctl enable ${pkg}.service || true" >> "${root}/DEBIAN/postinst"
        echo "systemctl disable ${pkg}.service || true" >> "${root}/DEBIAN/prerm"
    fi

    # The camera package carries the overlays and the tool that installs one
    if [[ ${pkg} == realsense-d4xx ]]; then
        install -D -m 755 "${DEVDIR}/qcom/tools/realsense-dtb-apply" \
            "${root}/usr/sbin/realsense-dtb-apply"
        for dtbo in "${OUT}"/dtbo/*.dtbo; do
            [[ -f "${dtbo}" ]] && install -D -m 644 "${dtbo}" \
                "${root}/usr/share/realsense/dtbo/$(basename "${dtbo}")"
        done
    fi

    if [[ $MAKE_DEB == 1 ]] && command -v dpkg-deb > /dev/null; then
        dpkg-deb --build --root-owner-group "${root}" \
            "${OUT}/dkms/${pkg}-dkms_${VERSION}_all.deb" > /dev/null
    fi
}

echo "=== Packaging DKMS sources (${VERSION}) ==="
stage_dkms realsense-d4xx  "${MODULES_SRC}/d4xx"  d4xx max9295 max9296
stage_dkms realsense-camss "${MODULES_SRC}/camss" qcom-camss
stage_dkms realsense-cci   "${MODULES_SRC}/cci"   i2c-qcom-cci

echo
echo -e "\e[32mBuild complete.\e[0m Modules:"
find "${MODULES_SRC}" -name '*.ko' -printf '  %f\n' | sort
if [[ $MAKE_DEB == 1 ]]; then
    echo "Packages:"
    find "${OUT}/dkms" -name '*.deb' -printf '  %f\n' 2>/dev/null | sort
fi
if [[ -d "${OUT}/dtbo" ]]; then
    echo "Overlays:"
    find "${OUT}/dtbo" -name '*.dtbo' -printf '  %f\n' | sort
fi
echo "Output tree: ${OUT}"

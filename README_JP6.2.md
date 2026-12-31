# RealSense™ camera driver for GMSL* interface

# D4XX MIPI on NVIDIA® Jetson AGX Orin™ JetPack 6.x
The RealSense™ MIPI platform driver enables the user to control and stream RealSense™ 3D MIPI cameras.
The system shall include:
* NVIDIA® Jetson™ platform Supported JetPack versions are:
    - [6.2.1 production release](https://developer.nvidia.com/embedded/jetpack-sdk-621)
    - [6.2 production release](https://developer.nvidia.com/embedded/jetpack-sdk-62)
    - [6.1 production release](https://developer.nvidia.com/embedded/jetpack-sdk-61)
    - [6.0 production release](https://developer.nvidia.com/embedded/jetpack-sdk-60)
* RealSense™ De-Serialize board
* Jetson AGX Orin™ Passive adapter board from [Leopard Imaging® LI-JTX1-SUB-ADPT](https://leopardimaging.com/product/accessories/adapters-carrier-boards/for-nvidia-jetson/li-jtx1-sub-adpt/)
* RS MIPI camera [D457](https://store.realsenseai.com/buy-intel-realsense-depth-camera-d457.html)

![orin_adapter](https://github.com/dmipx/realsense_mipi_platform_driver/assets/104717350/524e3eb6-6e6b-41cf-9562-9c0f920dd821)


> Note: This MIPI reference driver is based on RealSense™ de-serialize board. For other de-serialize boards, modification might be needed. 

### Links
- RealSense™ camera driver for GMSL* interface [Front Page](./README.md)
- NVIDIA® Jetson AGX Orin™ board setup - AGX Orin™ [JetPack 6.0](./README_JP6.0.md) setup guide
- NVIDIA® Jetson AGX Orin™ board setup - AGX Orin™ [JetPack 6.2](./README_JP6.2.md) setup guide
- NVIDIA® Jetson AGX Xavier™ board setup - AGX Xavier™ [JetPack 5.x.2](./README_JP5.md) setup guide
- Build Tools manual page [Build Manual page](./README_tools.md)
- Driver API manual page [Driver API page](./README_driver.md)

## NVIDIA® Jetson AGX Orin™ board setup

Please follow the [instruction](https://docs.nvidia.com/sdk-manager/install-with-sdkm-jetson/index.html) to flash JetPack to the NVIDIA® Jetson AGX Orin™ with NVIDIA® SDK Manager or other methods NVIDIA provides. Make sure the board is ready to use.



## Build environment prerequisites
```
sudo apt-get install -y build-essential bc wget flex bison curl libssl-dev xxd tar
```
## Build NVIDIA® kernel drivers, dtb and D457 driver

1. Clone [realsense_mipi_platform_driver](https://github.com/realsenseai/realsense_mipi_platform_driver.git) repo.
2. The developers can set up build environment, ARM64 compiler, kernel sources and NVIDIA's Jetson git repositories by using the setup script.
3. Apply patches for kernel drivers, nvidia-oot module and tegra devicetree.
4. Build project
5. Apply build results to target (Jetson).
6. Configure target.

Assuming building for 6.2. One can also build for 6.1, 6.0 just replace the last parameter.
```
git clone --branch dev --single-branch https://github.com/realsenseai/realsense_mipi_platform_driver.git
cd realsense_mipi_platform_driver
./setup_workspace.sh 6.2
./apply_patches.sh 6.2
./build_all.sh 6.2
```
Note: dev_dbg() log support will not be enabled by default. If needed, run the `./build_all.sh` script with `--dev-dbg` option like below.
```
./build_all.sh --dev-dbg 6.2
```



## JetPack manual build - cross compile x86-64 (CI deploy)

[NVIDIA® JetPack 6.2: Jetson Linux 36.4.3](https://developer.nvidia.com/embedded/jetson-linux-r3643)
1. Download Jetson Linux Driver Package - [JetPack 6.2 BSP sources](https://developer.nvidia.com/downloads/embedded/l4t/r36_release_v4.3/release/jetson_linux_r36.4.3_aarch64.tbz2)
2. Download Toolchain ARM64 compiler - [Bootlin Toolchain gcc 11.3](https://developer.nvidia.com/downloads/embedded/l4t/r36_release_v3.0/toolchain/aarch64--glibc--stable-2022.08-1.tar.bz2)
3. Apply patches for kernel drivers, nvidia-oot module and tegra devicetree.
4. Build cross-compile project on host (Build PC) or natively on target (Jetson).
5. Apply build results to target (Jetson).
6. Configure target.

```
# JetPack 6.2
mkdir -p l4t-gcc/6.x
cd ./l4t-gcc/6.x
wget https://developer.nvidia.com/downloads/embedded/l4t/r36_release_v3.0/toolchain/aarch64--glibc--stable-2022.08-1.tar.bz2 -O aarch64--glibc--stable-final.tar.bz2
tar xf aarch64--glibc--stable-final.tar.bz2 --strip-components 1
cd ../..
wget https://developer.nvidia.com/downloads/embedded/l4t/r36_release_v4.3/sources/public_sources.tbz2
tar xjf public_sources.tbz2
cd Linux_for_Tegra/source
tar xjf kernel_src.tbz2
tar xjf kernel_oot_modules_src.tbz2
tar xjf nvidia_kernel_display_driver_source.tbz2
cd ../..

./apply_patches_ext.sh 6.2 Linux_for_Tegra/source

cp ./nvidia-oot/Makefile Linux_for_Tegra/source
cp ./kernel/kernel-jammy-src/Makefile Linux_for_Tegra/source/kernel

# build kernel, dtb and D457 driver
./build_all.sh 6.2 ./Linux_for_Tegra/source
```
Note: dev_dbg() log support will not be enabled by default. If needed, run the `./build_all.sh` script with `--dev-dbg` option like below.
```
./build_all.sh --dev-dbg 6.2 ./Linux_for_Tegra/source
```

## Archive JetPack 6.x build results (optional)
Assuming 6.2 (or 6.1) build the kernel version is 5.15.148-tegra.
- kernel image : `images/6.2/rootfs/boot/Image`
- dtb: `images/6.2/rootfs/boot/dtb/tegra234-p3737-0000+p3701-0000-nv.dtb`
- dtb overlays: `images/6.2/rootfs/boot/tegra234-camera-d4xx-overlay*.dtbo`
- kernel modules: `images/6.2/rootfs/lib/modules/5.15.148-tegra`

## Backup JetPack 6.2 boot configuration and drivers (optional)
```
echo "Backup boot configuration"
sudo cp /boot/tegra234-p3737-0000+p3701-0000-nv.dtb /boot/tegra234-p3737-0000+p3701-0000-nv-bkp.dtb
# Note: If using a production board and not a dev kit copy the relevant dtb file below
sudo cp /boot/tegra234-p3737-0000+p3701-0005-nv.dtb /boot/tegra234-p3737-0000+p3701-0005-nv-bkp.dtb
```

## Deploy build results on Jetson target
On build host, copy build results to the right places.
Assuming user 'nvidia' on Jetson with ip: `10.0.0.116` (if building natively on Jetson use $USER@localhost):

```
# Configuration files
tar czf rootfs.tar.gz -C images/6.2/rootfs boot lib
scp rootfs.tar.gz nvidia@10.0.0.116:
```

## Install kernel drivers, extra modules and device-tree to Jetson AGX Orin

Following steps required:

1. Create "dev" directory in boot (in order to not override the default kernel)
```
sudo mkdir /boot/dev
```
2. Copy build artifacts:
If you build locally use those commands:
```
sudo cp -r ./images/6.2/rootfs/lib/modules/5.15.148-tegra /lib/modules/.
sudo cp    ./images/6.2/rootfs/boot/tegra234-camera-d4xx-overlay*.dtbo /boot/dev/.
# Copy the FDT - For Orin dev kit use: tegra234-p3737-0000+p3701-0000-nv.dtb
sudo cp    ./images/6.2/rootfs/boot/dtb/tegra234-p3737-0000+p3701-0000-nv.dtb /boot/dtb/.
# For Orin production carrier boards: tegra234-p3737-0000+p3701-0005-nv.dtb
sudo cp    ./images/6.2/rootfs/boot/dtb/tegra234-p3737-0000+p3701-0005-nv.dtb /boot/dtb/.
# For Seeed Orin nano, no need to copy FDT, we will use the one already on the device (Prerequisite: Seeed's GMSL-enabled BSP https://wiki.seeedstudio.com/recomputer_jetson_robotics_j401_getting_started/)
sudo cp    ./images/6.2/rootfs/boot/Image /boot/dev/.
```
In case of scp copy from host use this commands:
```
tar xf rootfs.tar.gz
sudo cp -r ./lib/modules/5.15.148-tegra /lib/modules/.
sudo cp    ./boot/tegra234-camera-d4xx-overlay*.dtbo /boot/dev/.
sudo cp    ./boot/dtb/tegra234-p3737-0000+p3701-0000-nv.dtb /boot/dtb/.
# For production carrier boards (p3701-0005):
sudo cp    ./boot/dtb/tegra234-p3737-0000+p3701-0005-nv.dtb /boot/dtb/.
# For Seeed Orin nano, no need to copy FDT, we will use the one already on the device
sudo cp    ./boot/Image /boot/dev/.
```
3.	Run depmod
```
sudo depmod
```
4.	Update initrd (regenerate kernel modules)

The kernel patches modify the I2C subsystem header (`i2c.h`), which changes the CRC of all exported I2C symbols. The boot initrd contains cached kernel modules that must be regenerated to match the new kernel, otherwise modules like `ucsi_ccg` will fail to load with "disagrees about version of symbol" errors.
```
sudo update-initramfs -u -k 5.15.148-tegra
sudo rm -f /boot/initrd
sudo ln -s /boot/initrd.img-5.15.148-tegra /boot/initrd
```
5. Select the correct overlay for your HW:

    Currently supported overlays are -

    | Overlay file | Description |
    |---|---|
    | `tegra234-camera-d4xx-overlay.dtbo` | max9296 deserializer board |
    | `tegra234-camera-d4xx-overlay-dual.dtbo` | max9296 deserializer board w/ two connected cameras |
    | `tegra234-camera-d4xx-overlay-fg96-8ch.dtbo` | Fangzhu FG96-8CH board, cam0 (MAX9296); JP6.2 build checked |
    | `tegra234-camera-d4xx-overlay-fg96-8ch-cams-0-1.dtbo` | Fangzhu FG96-8CH, cam0 & cam1 on links A & B of the first MAX9296 (two MAX9295 cameras); four shared stream pipes, JP6.2 build checked |
    | `tegra234-camera-d4xx-overlay-fg96-8ch-cams-0-2-4-6.dtbo` | Fangzhu FG96-8CH, one MAX9295 camera on link A of each of four MAX9296 devices; 16 stream channels |
    | `tegra234-camera-d4xx-overlay-fg96-8ch-cams-0-1-2-3-4-5-6-7.dtbo` | Fangzhu FG96-8CH, two MAX9295 cameras per MAX9296 on all four mux legs; 32 selectable stream channels sharing 16 pipes |
    | `tegra234-camera-d4xx-overlay-fg96-2ch.dtbo` | Fangzhu FG96-2CH on Orin Nano; one MAX9295 camera on MAX9296 Link A, CSI-C, 2-lane |
    | `tegra234-camera-d4xx-overlay-fg96-2ch-cams-0-1.dtbo` | Fangzhu FG96-2CH on Orin Nano; two MAX9295 cameras on MAX9296 Links A/B, CSI-C, 2-lane; four shared output pipes |
    | `tegra234-camera-d4xx-overlay-max96712-EVB.dtbo` | max96712 evaluation board |
    | `tegra234-camera-d4xx-overlay-max96712-EVB-cams-0-1.dtbo` | max96712 evaluation board w/ two connected cameras |
    | `tegra234-camera-d4xx-overlay-fg12-4ch-d5xx.dtbo` | Fangzhu fg12-4ch board with a single D5xx camera (max96717 serializer, 4-lane) connected to link A |
    | `tegra234-camera-d4xx-overlay-fg12-4ch-cams-0-1-d5xx.dtbo` | Fangzhu fg12-4ch board (Orin Nano) with two D5xx cameras on links A & B (4-lane, max96717 serializers) sharing one deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-4ch-cams-0-1-2-3-d5xx.dtbo` | Fangzhu fg12-4ch board (Orin Nano) with four D5xx cameras on links A, B, C & D (4-lane, max96717 serializers) - all four links of the deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-4ch-cams-0-1-2-3-d5xx-3d4xx.dtbo` | Fangzhu fg12-4ch board (Orin Nano) with a D5xx on cam0 (link A, 4-lane, max96717 serializer) and three D4xx/D457 on cam1, cam2 & cam3 (links B, C & D, mixed 2-lane camera / 4-lane deserializer-to-Jetson) - all four links of the deserializer |
    | `tegra234-camera-d4xx-overlay-fg24-4ch.dtbo` | Fangzhu fg24-4ch board (Orin Nano, max96724 deserializer in pixel mode) with a single D4xx/D457 camera (max9295 serializer, 2-lane camera / 4-lane deserializer-to-Jetson) connected to link A. The max96724 has four video pipes, so at most four streams run at once |
    | `tegra234-camera-d4xx-overlay-fg24-4ch-d5xx-pixel.dtbo` | Fangzhu fg24-4ch board (Orin Nano, max96724 deserializer in pixel mode) with a single D5xx/D585 camera (max96717 serializer, 4-lane end to end) connected to link A. The camera's four streams share one video pipe, leaving three pipes for D4xx streams |
    | `tegra234-camera-d4xx-overlay-fg24-4ch-cams-0-1-d5xx-d4xx.dtbo` | Fangzhu fg24-4ch board (Orin Nano, max96724 deserializer in pixel mode) with a D5xx/D585 on link A (max96717 serializer, 4-lane) and a D4xx/D457 on link B (max9295 serializer, 2-lane camera / 4-lane deserializer-to-Jetson at 2000 Mbps/lane). The D5xx takes one video pipe for all its streams, so up to three D4xx streams run beside it |
    | `tegra234-camera-d4xx-overlay-fg12-12ch.dtbo` | Fangzhu fg12-12ch board with a single D4xx/D457 camera connected to cam0 (link 0 of the first deserializer) |
    | `tegra234-camera-d4xx-overlay-fg12-12ch-d5xx.dtbo` | Fangzhu fg12-12ch board with a single D5xx camera (max96717 serializer, 4-lane) connected to cam0 |
    | `tegra234-camera-d4xx-overlay-fg12-12ch-cams-0-1.dtbo` | Fangzhu fg12-12ch board with two D4xx/D457 cameras on cam0 & cam1 (links 0 & 1) sharing one deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-12ch-cams-0-1-d5xx.dtbo` | Fangzhu fg12-12ch board with two D5xx cameras on cam0 & cam1 (links 0 & 1, 4-lane, max96717 serializers) sharing one deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-12ch-cams-0-1-d5xx-d4xx.dtbo` | Fangzhu fg12-12ch board with a D5xx on cam0 (link 0, 4-lane) and a D4xx/D457 on cam1 (link 1, mixed 2-lane camera / 4-lane deserializer-to-Jetson) sharing one deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-12ch-cams-0-4.dtbo` | Fangzhu fg12-12ch board with two D457 cameras connected to cam0 & cam4 (one camera per deserializer) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch.dtbo` | Fangzhu fg12-16ch board with a single camera connected to cam0 |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-d5xx.dtbo` | Fangzhu fg12-16ch board with a single D5xx camera (max96717 serializer, 4-lane) connected to cam0 |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1.dtbo` | Fangzhu fg12-16ch board with two cameras connected to cam0 & cam1 |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-2-3.dtbo` | Fangzhu fg12-16ch board with four cameras connected to cam0,1,2 & 3 (all links of the first deserializer) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-4.dtbo` | Fangzhu fg12-16ch board with two cameras connected to cam0 & cam4 (one camera per deserializer) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-4-8-12.dtbo` | Fangzhu fg12-16ch board with four cameras connected to cam0,4,8 & 12 (one camera per deserializer) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-d5xx.dtbo` | Fangzhu fg12-16ch board with two D5xx cameras on cam0 & cam1 (links 0 & 1, 4-lane, max96717 serializers) sharing one deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-2-3-d5xx.dtbo` | Fangzhu fg12-16ch board with four D5xx cameras on cam0, cam1, cam2 & cam3 (links 0-3, 4-lane, max96717 serializers) - all four links of the first deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-d5xx-d4xx.dtbo` | Fangzhu fg12-16ch board with a D5xx on cam0 (link 0, 4-lane) and a D4xx/D457 on cam1 (link 1, mixed 2-lane camera / 4-lane deserializer-to-Jetson) sharing one deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-2-3-d5xx-3d4xx.dtbo` | Fangzhu fg12-16ch board with a D5xx on cam0 (link 0, 4-lane, max96717 serializer) and three D4xx/D457 on cam1, cam2 & cam3 (links 1-3, mixed 2-lane camera / 4-lane deserializer-to-Jetson) - all four links of the first deserializer |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-d5xx.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-d5xx.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-cams-0-1.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-cams-0-1-d5xx.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-d5xx.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-cams-0-1-d5xx-d4xx.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-d5xx-d4xx.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-cams-0-1-2-3.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-2-3.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-cams-0-1-2-3-d5xx.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-2-3-d5xx.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-v1.2-cams-0-1-2-3-d5xx-3d4xx.dtbo` | Fangzhu fg12-16ch **v1.2** board, cameras as `tegra234-camera-d4xx-overlay-fg12-16ch-cams-0-1-2-3-d5xx-3d4xx.dtbo` (CSI clock from deserializer PHY0) |
    | `tegra234-camera-d4xx-overlay-fg12-16ch-PWR-only.dtbo` | Fangzhu fg12-16ch board ONLY POWER GPIOS (driver will not be probed) - for development use |
    | `tegra234-camera-d4xx-overlay-advantech.dtbo` | Advantech board with one camera connected to bottom right of the left port |
    | `tegra234-camera-d4xx-overlay-avermedia.dtbo` | AverMedia board with one camera connected to bottom right of the right port |
    | `tegra234-camera-d4xx-overlay-avermedia-d5xx.dtbo` | AverMedia board with one D5xx camera (max96717 serializer, 4-lane) connected to bottom right of the right port |
    | `tegra234-camera-d4xx-overlay-avermedia-cams-0-3-d5xx.dtbo` | AverMedia board with two D5xx cameras (max96717 serializer, 4-lane) connected to the bottom two links of the right port |
    | `tegra234-camera-d4xx-overlay-seeed.dtbo` | Seeed reComputer board with one camera connected to top right link |
    | `tegra234-camera-d4xx-overlay-seeed-d5xx.dtbo` | Seeed reComputer board with one D5xx camera (max96717 serializer, 4-lane) connected to top right link |
    | `tegra234-camera-d4xx-overlay-seeed-cams-0-1.dtbo` | Seeed reComputer board with two cameras connected to top two links |
    | `tegra234-camera-d4xx-overlay-seeed-cams-0-1-2.dtbo` | Seeed reComputer board with three cameras connected to slots 0,1,2 — top-right, top-left, bottom-left (slot 3 / bottom-right empty) |
    | `tegra234-camera-d4xx-overlay-seeed-cams-0-1-2-3.dtbo` | Seeed reComputer board with four cameras connected |

    > **max9296 boards:** update the driver and the overlay together. The driver sets up only the camera links the overlay's `link-mask` names, and the second camera's streams use virtual channels 4-7. With an overlay from an older release, the second camera is not detected.

6. Modify bootloader configuration:
 - open /boot/extlinux/extlinux.conf for editing using your preferred editor
 - Copy existing primary kernel and rename the copy to "dev"
 - Change the "MENU LABEL" to a meaningful label (e.g "development kernel")
 - Change the "LINUX" line to point to the newly copied /boot/**dev**/Image
 - Add the "FDT" line pointing at the correct device tree 
    - For Orin devkit: /boot/dtb/tegra234-p3737-0000+p3701-0000-nv.dtb (Copied in step 2)
    - For Orin production board: /boot/dtb/tegra234-p3737-0000+p3701-0005-nv.dtb (Copied in step 2)
    - For Seeed Orin nano: /boot/dtb/kernel_tegra234-j401-p3768-0000+p3767-0004-recomputer-robo-gmsl.dtb (Requires Seeed's GMSL-enabled BSP - see step 2)
 - add the "OVERLAYS" line pointing to the required overlay as chosen in step 5 (e.g /boot/dev/tegra234-camera-d4xx-overlay.dtbo)
 - Select the new label as the default

The result should be (e.g for Orin devkit with max9296 overlay):

```
...
DEFAULT dev

LABEL primary
    MENU LABEL primary kernel
    LINUX /boot/Image
    INITRD /boot/initrd
    APPEND ${cbootargs} root=...

LABEL dev
    MENU LABEL development kernel
    LINUX /boot/dev/Image
    INITRD /boot/initrd
    APPEND ${cbootargs} root=<Long APPEND line copied from primary...>
    FDT /boot/dtb/tegra234-p3737-0000+p3701-0000-nv.dtb
    OVERLAYS /boot/dev/tegra234-camera-d4xx-overlay.dtbo

```

7. Reboot
```
sudo reboot
```

On Jetson target (user home folder) assuming backup step was followed:

### Verify driver loaded - on Jetson:
- Driver API manual page [Driver API page](./README_driver.md)

```
nvidia@ubuntu:~$ sudo dmesg | grep tegra-capture-vi
[    9.357521] platform 13e00000.host1x:nvcsi@15a00000: Fixing up cyclic dependency with tegra-capture-vi
[    9.419926] tegra-camrtc-capture-vi tegra-capture-vi: ep of_device is not enabled endpoint.
[    9.419932] tegra-camrtc-capture-vi tegra-capture-vi: ep of_device is not enabled endpoint.
[   10.001170] tegra-camrtc-capture-vi tegra-capture-vi: subdev DS5 mux 9-001a bound
[   10.025295] tegra-camrtc-capture-vi tegra-capture-vi: subdev DS5 mux 12-001a bound
[   10.040934] tegra-camrtc-capture-vi tegra-capture-vi: subdev DS5 mux 13-001a bound
[   10.056151] tegra-camrtc-capture-vi tegra-capture-vi: subdev DS5 mux 14-001a bound
[   10.288088] tegra-camrtc-capture-vi tegra-capture-vi: subdev 13e00000.host1x:nvcsi@15a00000- bound
[   10.324025] tegra-camrtc-capture-vi tegra-capture-vi: subdev 13e00000.host1x:nvcsi@15a00000- bound
[   10.324631] tegra-camrtc-capture-vi tegra-capture-vi: subdev 13e00000.host1x:nvcsi@15a00000- bound
[   10.325056] tegra-camrtc-capture-vi tegra-capture-vi: subdev 13e00000.host1x:nvcsi@15a00000- bound

nvidia@ubuntu:~$ sudo dmesg | grep d4xx
[    9.443608] d4xx 9-001a: Probing driver for D45x
[    9.983168] d4xx 9-001a: ds5_chrdev_init() class_create
[    9.989521] d4xx 9-001a: D4XX Sensor: DEPTH, firmware build: 5.15.1.0
[   10.007813] d4xx 12-001a: Probing driver for D45x
[   10.013899] d4xx 12-001a: D4XX Sensor: RGB, firmware build: 5.15.1.0
[   10.025787] d4xx 13-001a: Probing driver for D45x
[   10.029095] d4xx 13-001a: D4XX Sensor: Y8, firmware build: 5.15.1.0
[   10.041282] d4xx 14-001a: Probing driver for D45x
[   10.044759] d4xx 14-001a: D4XX Sensor: IMU, firmware build: 5.15.1.0

```

### Known issues
- Camera not recognized
Verify I2C MUX detected. If "probe failed" reported, replace extension board adapter (LI-JTX1-SUB-ADPT).
```
nvidia@ubuntu:~$ sudo dmesg | grep pca954x
[    3.933113] pca954x 2-0072: probe failed
```

- kernel does not recognize the I2C device
```
# Make sure which Jetson Carrier board is used:
#   p3701-0000 → Dev kit carrier board
#   p3701-0005 → Production carrier board or custom carrier
# if you have the *0005* board, replace the relevant dtb file in in the instructions above

Example: 
sudo cat /proc/device-tree/compatible

Output:
nvidia,p3701-0000
```
### Notes
- Calibration format streams can be captured using the regular overlay — a separate `.calib` DTB is no longer required. Metadata is not populated while streaming in calibration format, but this no longer causes image corruption.

### External Sync

For multi-camera frame synchronization, see the [External Sync Guide](./docs/external-sync.md). The max96712 and max96724 deserializers generate the sync signal themselves; the fg12-16ch overlays take it from the Orin TSC signal generators or an external signal source instead.

---

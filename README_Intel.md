# RealSense™ camera driver for GMSL* interface

# D4XX MIPI on Intel® IPU platforms
The RealSense™ MIPI platform driver enables the user to control and stream RealSense™ 3D MIPI cameras.
On Intel® platforms it comes as two DKMS packages, built on a build machine and installed on the board: `realsense-ipu`, Intel's IPU and GMSL drivers with our changes, and `realsense-d4xx`, the camera driver.

> Note: the board keeps its own kernel. The packages build for it on the board, without downloading anything, and replace its V4L2 core, media controller and IPU modules.

> **Status:** run on one board so far, an AAEON CEXD-INTRBL (Panther Lake, IPU75XA, MAX96724) with Ubuntu 24.04, kernel 7.0 and one or two D457: depth, colour, IR and IMU stream together, each from its own video node, and any four streams of two cameras. IPU8 uses the same capture driver and is untested. **IPU6EPMTL does not work yet**: it has a separate capture driver, which lacks these changes. More than two cameras and a second deserializer have not been run yet, though the drivers have the video nodes for four cameras on each deserializer.

The system shall include:
* Intel® platform with an IPU6EPMTL, IPU75XA or IPU8 image processing unit
* GMSL deserializer board: MAX96724 (IPU75XA, IPU8) or MAX9296A (IPU6EPMTL)
* RS MIPI camera [D457](https://store.realsenseai.com/buy-intel-realsense-depth-camera-d457.html) (MAX9295 serializer)
* Ubuntu 24.04 or 26.04 with one of the kernels below

| Kernel | Ubuntu | Camera tables (SSDT) |
|---|---|---|
| Canonical 6.17 (HWE) | 24.04 | supported |
| Canonical 7.0 | 24.04 (HWE), 26.04 | supported |
| Intel BKC 6.18 | 24.04, 26.04 | needs a kernel rebuild with `CONFIG_I2C_ATR` |
| Intel BKC 6.12 | 24.04 | not supported: no `CONFIG_I2C_ATR`, so the GMSL SerDes drivers are left out |

CI builds the packages and installs them on each of these kernels (`.github/workflows/build-intel.yml`).

### Links
- RealSense™ camera driver for GMSL* interface [Front Page](./README.md)
- NVIDIA® Jetson AGX Orin™ board setup - AGX Orin™ [JetPack 6.2](./README_JP6.2.md) setup guide
- Driver API manual page [Driver API page](./README_driver.md)
- Qualcomm® RB3 Gen 2 setup guide - [RB3](./README_RB3.md)

## Intel® platform setup

Install Ubuntu with a kernel from the table above, and make sure the board boots. Ubuntu Desktop 24.04.5 comes with kernel 7.0. Ubuntu Server 24.04 comes with 6.8, which is not supported: install 7.0 on it and reboot:
```
sudo apt-get update
sudo apt-get install -y linux-generic-hwe-24.04
sudo reboot
```
In the BIOS:
* **Turn off the BIOS's own camera entries.** The camera table (below) describes the cameras, and these entries describe the same hardware a second time. On the AAEON CEXD-INTRBL, set *Camera1* and *Camera2* on the *System I/O* page to disabled. Its factory entries (*Custom HID* `INTC031M`) did no harm when left on. Entries edited for a D457 (`INTC10CD`) make the camera appear 20 s late at every boot, with `cannot communicate with D4XX` in the log, and *Optimized Defaults* (F3) does not clear them.
* Leave the IPU enabled (*IPU Device* on the AAEON board, enabled by default).
* **Leave Secure Boot off**, or turn it off. With it on, the kernel ignores camera tables. It is off by default on the AAEON board.

On the board, install DKMS, the kernel's headers and the V4L2 tools:
```
sudo apt-get update
sudo apt-get install -y build-essential dkms v4l-utils linux-headers-$(uname -r)
```
Check that the kernel has `i2c-atr`, which the GMSL SerDes drivers need. Expected: `CONFIG_I2C_ATR=m` or `=y`.
```
grep CONFIG_I2C_ATR /boot/config-$(uname -r)
```
Give your user access to the cameras, which a user logged in over SSH does not have otherwise, then log out and in again:
```
sudo usermod -aG video $USER
```

## Build environment prerequisites
On an x86-64 Ubuntu build machine:
```
sudo apt-get install -y git build-essential flex bison m4 patch kmod cpio dpkg-dev
```

## Build the driver packages
```
git clone --branch dev --single-branch https://github.com/realsenseai/realsense_mipi_platform_driver.git
cd realsense_mipi_platform_driver
./build_all_intel.sh
```
The first run downloads Intel's drivers, the few kernel source files they patch, and, if the machine's `iasl` is too old, the ACPI compiler (about 1 minute, 450 MB in `sources_intel/`); later runs reuse them. If the machine has the headers of a supported kernel, the build also compiles the drivers as a check. The modules that run are built on the board.

Build output in `images/intel/`:
```
realsense-ipu-dkms_<version>_all.deb     Intel's IPU, V4L2 core and GMSL drivers with our changes
realsense-d4xx-dkms_<version>_all.deb    d4xx, the camera tables and realsense-acpi-apply
```

## Install on the board
Copy the two `.deb` files to the board, then on the board:
```
sudo apt-get install ./realsense-ipu-dkms_<version>_all.deb ./realsense-d4xx-dkms_<version>_all.deb
```
This builds the modules for every installed kernel that has headers (about a minute each). DKMS builds them again when Ubuntu installs a newer kernel of a supported series.

If Intel's own camera drivers are installed, the installation stops and prints the command that removes them: they replace the same kernel modules.

## Select the camera table
A camera table (an ACPI SSDT) tells the kernel how the cameras are wired to the board. List the tables, choose one and reboot:
```
realsense-acpi-apply --list
sudo realsense-acpi-apply ipu7_max96724_rs_d457_cexd-intrbl_linkA
sudo reboot
```

| Table | Platform | Deserializers |
|---|---|---|
| `ipu7_max96724_rs_d457_cexd-intrbl_linkA` | AAEON CEXD-INTRBL (IPU75XA) | one MAX96724, one D457 on GMSL link A |
| `ipu7_max96724_rs_d457_cexd-intrbl_linkAB` | AAEON CEXD-INTRBL (IPU75XA) | one MAX96724, one D457 on each of the GMSL links A and B |
| `ipu7_max96724_rs_d457` | Intel's IPU75XA reference board | two MAX96724, four D457 each |
| `ipu8_max96724_rs_d457` | Intel's IPU8 reference board | two MAX96724 |
| `ipu6_max9296_rs_d457` | Intel's IPU6EPMTL reference board | two MAX9296A |

`sudo realsense-acpi-apply --status` shows the chosen table and whether the kernel runs with it. `sudo realsense-acpi-apply --remove` takes it out again.

**The table must match the board.** If it lists a camera that is not connected, no camera gets video nodes.

### A table for another board
The tables are in `intel/acpi/<ipu6|ipu7|ipu8>/`. Copy the one for your platform within its folder, keeping `_rs_d457` in the name (`max96724_rs_d457_<board>_<links>.asl`), edit it and build again: the new table is then in the package. `max96724_rs_d457_cexd-intrbl_linkA.asl` next to `max96724_rs_d457.asl` shows a complete example.

There is one `Device (DESn)` block per deserializer. Set these values in it:

| Value | Meaning | Where to find it |
|---|---|---|
| `DES_I2C_BUS` | the I2C controller the deserializer is on, e.g. `"\\_SB.PC00.I2C0"` | detect it, below |
| `DES_I2C_ADDR` | its I2C address: `0x0027` for a MAX96724, `0x0048` for a MAX9296A | detect it, below |
| `DES_TO_MIPI_PORT` | the IPU MIPI port its output is wired to, 0 to 5 | schematic, or *MIPI Port* in the BIOS |
| `DES_INTERNAL_PHY` | which of its outputs is wired, plus 4: 4 to 7 for PHY0 to PHY3 | schematic, or *Rotation* / 90 + 4 in the BIOS |
| `DES_PHY_TYPE` | 0 for C-PHY, 1 for D-PHY | schematic, or *PhyConfiguration* in the BIOS |
| `DES_LANES` | data lanes of that output, 2 or 4 | schematic, or *Ppr Value* in the BIOS |

The BIOS camera pages, where a board has them, often hold the vendor's values: note them before turning the cameras off.

Inside the block there is one `// Channel` part per GMSL link. Keep the parts of the links that have a camera and delete the others whole, from the first `#define` to the last `#undef`. `DESCH_LINK_NUM` is the link: 0 for A, 1 for B, 2 for C, 3 for D. Leave the rest of a part as it is: it is the same for every D457. If the board has one deserializer, delete the second `Device` block.

To detect the I2C bus, look for the deserializer's address on each *DesignWare* adapter of `i2cdetect -l`, then read that adapter's ACPI path. For `i2c-0`:
```
sudo modprobe i2c-dev
sudo i2cdetect -y -r 0
P=$(readlink -f /sys/bus/i2c/devices/i2c-0 | grep -oE '0000:00:[0-9a-f]+\.[0-9]')
cat /sys/bus/pci/devices/$P/firmware_node/path
```
`\_SB_.PC00.I2C0` is written `"\\_SB.PC00.I2C0"` in the table.

To try a table without building the packages again, compile it with `intel/acpi/build-ssdt.sh <table>.asl` (iasl 20250807 or newer; the build leaves one in `sources_intel/acpica/generate/unix/bin/`, given as `IASL=<path>`), copy the `.img` file to the board and give it to `realsense-acpi-apply`.

## Verify driver loaded
The table is loaded, and the streams of the D457 are on video nodes (`4 camera streams on video nodes`):
```
sudo realsense-acpi-apply --status
sudo dmesg | grep -E "d4xx|camera streams"
```
The loaded modules must be the DKMS builds; each pair must match:
```
for m in d4xx intel_ipu7_isys max_serdes videodev; do
    echo "$m loaded=$(cat /sys/module/$m/srcversion) installed=$(modinfo -F srcversion $m)"
done
```

## Stream
Each stream has its own video node, ready after boot. With the first camera on the deserializer at IPU MIPI port 0:

| Node | Stream | Formats |
|---|---|---|
| `/dev/video0` | depth | `Z16 ` |
| `/dev/video1` | colour | `YUYV` |
| `/dev/video2` | IR | `GREY`, `Y8I `, `Y12I` |
| `/dev/video3` | IMU | `GREY`, 38 bytes a record |

The IPU driver creates 8 nodes per MIPI port at boot, and port *n* starts at `/dev/video(8n)` when no other video device was there first (a USB camera, for example). The nodes without a camera do not stream.

A second camera on the same deserializer takes the next four nodes, `/dev/video4` (depth) to `/dev/video7` (IMU). The cameras follow the order of their GMSL links. Any four of the eight streams run together; starting a fifth fails with `Out of streams resources`, and the four go on.

The third and fourth camera of a deserializer get four more nodes each, which the driver adds after those of all ports: `/dev/video24` and up on an IPU with three ports. The metadata nodes come after them. The names `/dev/video-rs-*` do not depend on these numbers.

A node takes everything a stream needs, as on Jetson: list what it offers, then set the format, the size and the frame rate, and capture.
```
v4l2-ctl -d /dev/video0 --list-formats-ext
v4l2-ctl -d /dev/video0 --set-fmt-video=width=848,height=480,pixelformat='Z16 ' --set-parm=60
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=150
```
Sensors of other vendors are not affected: they are set up through the media controller (`media-ctl`, libcamera), as with Intel's own driver.

A stream can be changed while the others run. Depth and IR come from the same sensors, so when both stream they must have the same size and frame rate.

## Metadata
Depth, colour and IR each have a metadata node beside the image node, named `Intel IPU7 ISYS Meta <n>`, where *n* is the image node's number:
```
grep -H "ISYS Meta" /sys/class/video4linux/video*/name
```
The format is `D4XX` in buffers of 255 bytes, as on Jetson. A metadata buffer has the same `sequence` and timestamp as the image it belongs to. The camera sends metadata only while it sends the image, so capture both:
```
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=300 &
v4l2-ctl -d /dev/video24 --stream-mmap --stream-count=100 --stream-to=depth-md.bin
```
The IMU has no metadata node. With the IR calibration format `Y12I` the metadata buffers are empty (`bytesused` is 0).

## Controls
The camera's controls are on the video node of the stream they belong to:
```
v4l2-ctl -d /dev/video0 --list-ctrls
v4l2-ctl -d /dev/video0 --set-ctrl=manual_laser_power=150
```

## librealsense
librealsense finds the camera by the `/dev/video-rs-*` names, the same as on Jetson and the RB3, which its udev rules create. Intel support is in [PR #16361](https://github.com/realsenseai/librealsense/pull/16361), not merged yet. On the board:
```
sudo apt-get install -y git cmake build-essential libssl-dev libusb-1.0-0-dev libudev-dev pkg-config \
    libgtk-3-dev libglfw3-dev libgl1-mesa-dev libglu1-mesa-dev
git clone https://github.com/realsenseai/librealsense.git
cd librealsense
git fetch origin pull/16361/head && git checkout FETCH_HEAD
./scripts/setup_udev_rules.sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
sudo cmake --install build && sudo ldconfig
```
`setup_udev_rules.sh` asks to remove the cameras: leave a MIPI camera connected and press Enter. Then:
```
ls -l /dev/video-rs-*
rs-enumerate-devices -s
realsense-viewer
```

## Update the camera firmware
With librealsense installed and nothing streaming, give `rs-fw-update` a signed D4xx image. It takes about 200 s:
```
rs-fw-update -f <signed image>.bin
```
Keep the board powered until it ends.

## Update the driver
Install the new packages as in *Install on the board* and reboot. The camera table stays selected.

### Known issues
- Each deserializer carries at most **4 streams at a time** in pixel mode (the D457's mode), across all its cameras.
- When a stream starts or stops, or an application allocates or frees buffers, every running stream loses a few frames (the IMU up to 0.2 s), those of the other camera too: Intel's driver empties the IPU's queue before it changes the memory map.
- Stopping a stream can log `stream stop time out` and `stream close time out`: Intel's driver waits 200 ms for the queued image buffers to be filled, too short at low frame rates or with many buffers (8 at 30 fps). The stream still stops and starts again normally.
- `media-ctl` of Ubuntu 24.04 (1.26) shows `0 routes` on kernel 7.0 although the streams are routed. `v4l2-ctl -d /dev/video0 -C sensor` shows the camera and stream of a node. Streaming and librealsense do not depend on it.
- Four streams at a time per deserializer, whatever the number of cameras: a MAX96724 has four pipes. With three or four cameras, `media-ctl` cannot set the deserializer's routes, since the kernel takes at most 8 from an application; the driver sets them.
- The serializers and cameras get their I2C addresses from the alias pools in the table (`i2c-atr`), not from fixed addresses as on Jetson. See *I2C addressing* on the design page *GMSL on Intel IPU Platforms*.

## Uninstall
```
sudo realsense-acpi-apply --remove
sudo apt-get remove realsense-d4xx-dkms realsense-ipu-dkms
sudo reboot
```

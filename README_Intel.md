# RealSense™ camera driver for GMSL* interface

# D4XX MIPI on Intel® IPU platforms
The RealSense™ MIPI platform driver enables the user to control and stream RealSense™ 3D MIPI cameras.
On Intel® platforms it builds as a DKMS package (`realsense-d4xx`) on top of Intel's IPU platform package (`ipu-camera-sensor`, from the [Intel MIPI CSI Camera Reference Driver](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver)).

> **Status:** run on one board so far, an AAEON CEXD-INTRBL (Panther Lake, IPU75XA, MAX96724) with Ubuntu 24.04, kernel 7.0 and one D457: depth, colour, IR and IMU stream together, each from its own video node. IPU8 uses the same capture driver and is untested. **IPU6EPMTL does not work yet**: it has a separate capture driver, which lacks these changes. Several cameras are untested. To fall back to Intel's own D457 driver, install Intel's package from its repository, unpatched, and do not install `realsense-d4xx`.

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
| Intel BKC 6.12 | 24.04 | not supported: no `CONFIG_I2C_ATR`, so Intel's package skips the GMSL SerDes drivers |

CI builds both packages against Ubuntu 6.17 and 7.0 and Intel BKC 6.12 and 6.18 (`.github/workflows/build-intel.yml`).

> Note: The camera tables are Intel's reference tables for Intel's reference boards. For any other board, the table must be edited to match the actual wiring.

### Links
- RealSense™ camera driver for GMSL* interface [Front Page](./README.md)
- NVIDIA® Jetson AGX Orin™ board setup - AGX Orin™ [JetPack 6.2](./README_JP6.2.md) setup guide
- Driver API manual page [Driver API page](./README_driver.md)
- Intel's ACPI table guide - [kernelspace.md](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver/blob/3b718f4178/doc/acpi/kernelspace.md)

## Intel® platform setup

Install Ubuntu and the kernel from the table above, and make sure the board boots. **Turn off every camera-related BIOS setting**: the cameras are described by an SSDT table (below), and the BIOS camera method conflicts with it. Leave the IPU itself enabled. On the AAEON CEXD-INTRBL, set *Camera1* and *Camera2* to disabled and keep *IPU Device* enabled.

If Intel's older package `intel-mipi-gmsl-dkms` is installed, remove it and reboot: it replaces the same kernel modules.
```
dpkg -l | grep intel-mipi-gmsl
sudo apt-get purge intel-mipi-gmsl-dkms
sudo reboot
```

Check that the kernel has `i2c-atr`, which the GMSL SerDes drivers need:
```
grep CONFIG_I2C_ATR /boot/config-$(uname -r)
```
Expected: `CONFIG_I2C_ATR=m` or `=y`.

## Build environment prerequisites
All builds run on the target itself, against its running kernel.
```
sudo apt-get install -y build-essential dkms git kmod patch wget xz-utils cpio acpica-tools v4l-utils linux-headers-$(uname -r)
```
`acpica-tools` must provide iasl 20250807 or newer (`iasl -v`). Ubuntu 24.04 ships an older one, so build it there:
```
sudo apt-get install -y flex bison
git clone --depth 1 --branch 20251212 https://github.com/acpica/acpica.git
make -C acpica iasl
sudo install acpica/generate/unix/bin/iasl /usr/local/bin/
```

```
git clone --branch dev --single-branch https://github.com/realsenseai/realsense_mipi_platform_driver.git
cd realsense_mipi_platform_driver
```

## Build and install Intel's IPU platform package
`intel/platform-stage.sh` clones Intel's package at the commit `realsense-d4xx` is built against, into `/usr/src/ipu-camera-sensor-<version>`. It provides the IPU6/IPU7 drivers, the streams-API V4L2 core, ipu-bridge, ipu-acpi and the maxim-serdes GMSL drivers. The script applies `intel/platform-patches/` on top: Intel's own `d4xx.ko` is left out, since `realsense-d4xx` provides it, the package keeps its `Module.symvers` for the `realsense-d4xx` build, and the IPU7 capture driver and the GMSL drivers set up a camera's streams themselves, so its video nodes work as on Jetson.
```
sudo intel/platform-stage.sh
sudo dkms add ipu-camera-sensor/0.1
sudo dkms build ipu-camera-sensor/0.1
sudo dkms install ipu-camera-sensor/0.1 --force
```
`dkms add` downloads the running kernel's media sources (about 150 MB, cached in `/usr/src`) to patch the V4L2 core.

To remove it:
```
sudo dkms remove ipu-camera-sensor/0.1 --all
sudo rm -rf /usr/src/ipu-camera-sensor-0.1
```

## Build and install realsense-d4xx
Build it after the platform package: it links against the V4L2 core that package installs, and the build stops with a message if that package has not been built for the running kernel.
```
sudo intel/dkms-stage.sh
# prints: /usr/src/realsense-d4xx-<version> (<version>)
sudo dkms add realsense-d4xx/<version>
sudo dkms build realsense-d4xx/<version>
sudo dkms install realsense-d4xx/<version>
```
`<version>` is the driver's `MODULE_VERSION` (e.g. `1.0.8.18`).

To remove it:
```
sudo dkms remove realsense-d4xx/<version> --all
sudo rm -rf /usr/src/realsense-d4xx-<version>
```

## Camera table (SSDT)
Intel's D457 reference tables are in `intel/acpi/`:

| Table | Platform | Deserializers |
|---|---|---|
| `intel/acpi/ipu6/max9296_rs_d457.asl` | IPU6EPMTL | two MAX9296A |
| `intel/acpi/ipu7/max96724_rs_d457.asl` | IPU75XA | two MAX96724, four D457 each |
| `intel/acpi/ipu8/max96724_rs_d457.asl` | IPU8 | two MAX96724 |

`intel/acpi/ipu7/max96724_rs_d457_cexd-intrbl_linkA.asl` is the IPU75XA table edited for the AAEON CEXD-INTRBL with one D457 on GMSL link A of the first MAX96724. It is also an example of what changes for another board: the I2C bus, the deserializer's output PHY and the links.

1. Copy the table for your platform and edit it to match the board: I2C bus path and deserializer address, IPU MIPI port, PHY type, and the links that have a camera. The defines are documented in the table's header and in Intel's [kernelspace.md](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver/blob/3b718f4178/doc/acpi/kernelspace.md#reference-asl-source-files). Keep the copy next to the `_*.asl` templates it includes.

   To find the I2C bus, look for the deserializer (`0x27` for a MAX96724) on each *DesignWare* adapter of `i2cdetect -l`, then read that adapter's ACPI path, e.g. for `i2c-0`:
```
sudo modprobe i2c-dev
sudo i2cdetect -y -r 0
P=$(readlink -f /sys/bus/i2c/devices/i2c-0 | grep -oE '0000:00:[0-9a-f]+\.[0-9]')
cat /sys/bus/pci/devices/$P/firmware_node/path
```
   `\_SB_.PC00.I2C0` is written `"\\_SB.PC00.I2C0"` in the table. The IPU MIPI port, the PHY type and the deserializer's output PHY cannot be detected: take them from the board's schematic or its vendor.
2. Compile it into an early-initrd image:
```
intel/acpi/build-ssdt.sh intel/acpi/ipu7/max96724_rs_d457.asl ~/ssdt
```
3. Load it at boot:
```
sudo cp ~/ssdt/img_ssdt.img /boot
echo 'GRUB_EARLY_INITRD_LINUX_CUSTOM="img_ssdt.img"' | sudo tee /etc/default/grub.d/ssdt.cfg
sudo update-grub
```
4. Reboot
```
sudo reboot
```
To unload the table, remove `/etc/default/grub.d/ssdt.cfg`, run `sudo update-grub` and reboot.

## Verify the setup
The table is loaded:
```
sudo dmesg | grep "SSDT ACPI table found in initrd"
```
The drivers are loaded, the D457 probed, and its streams are on video nodes (`4 camera streams on video nodes`):
```
lsmod | grep -E "i2c_atr|max_serdes|d4xx|intel_ipu"
modinfo d4xx | grep -E "^(version|filename)"
sudo dmesg | grep -E "d4xx|camera streams"
```
`modinfo` must show the `realsense-d4xx` version and a path under `updates/dkms`.
If a camera in the table is missing on the board, no camera gets video nodes: fix the table first.

## Stream
Each stream has its own video node, ready after boot. With the first camera on the deserializer at IPU MIPI port 0:

| Node | Stream | Formats |
|---|---|---|
| `/dev/video0` | depth | `Z16 ` |
| `/dev/video1` | colour | `YUYV` |
| `/dev/video2` | IR | `GREY`, `Y8I `, `Y12I` |
| `/dev/video3` | IMU | `GREY`, 38 bytes a record |

The IPU driver creates 8 nodes per MIPI port, and port *n* starts at `/dev/video(8n)` when no other video device was there first (a USB camera, for example). The nodes without a camera do not stream.

A node takes everything a stream needs, as on Jetson: list what it offers, then set the format, the size and the frame rate, and capture.
```
v4l2-ctl -d /dev/video0 --list-formats-ext
v4l2-ctl -d /dev/video0 --set-fmt-video=width=848,height=480,pixelformat='Z16 ' --set-parm=60
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=150
```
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
The IMU and the IR calibration format `Y12I` have no metadata.

## Controls
The camera's controls are on the video node of the stream they belong to:
```
v4l2-ctl -d /dev/video0 --list-ctrls
v4l2-ctl -d /dev/video0 --set-ctrl=manual_laser_power=150
```

### Known issues
- Each deserializer carries at most **4 streams** in pixel mode (the D457's mode).
- When a stream starts or stops, a stream of the same camera that is already running can lose a few frames.
- Stopping a stream can log `stream stop time out` and `stream close time out`: Intel's driver waits 200 ms for the queued image buffers to be filled, too short at low frame rates or with many buffers (8 at 30 fps). The stream still stops and starts again normally.
- librealsense is not supported yet.
- One camera per deserializer: the streams of a second one get no video nodes.
- The serializers and cameras get their I2C addresses from the alias pools in the table (`i2c-atr`), not from fixed addresses as on Jetson. See *I2C addressing* on the design page *GMSL on Intel IPU Platforms*.

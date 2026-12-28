# RealSense™ camera driver for GMSL* interface

# D4XX MIPI on Intel® IPU platforms
The RealSense™ MIPI platform driver enables the user to control and stream RealSense™ 3D MIPI cameras.
On Intel® platforms it builds as a DKMS package (`realsense-d4xx`) on top of Intel's IPU platform package (`ipu-camera-sensor`, from the [Intel MIPI CSI Camera Reference Driver](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver)).

> **Status:** run on one board so far, an AAEON CEXD-INTRBL (Panther Lake, IPU75XA, MAX96724) with Ubuntu 24.04, kernel 7.0 and one D457: depth, colour, IR and IMU stream together. IPU6EPMTL, IPU8 and several cameras are untested. To fall back to Intel's own D457 driver, install Intel's package from its repository, unpatched, and do not install `realsense-d4xx`.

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
- Intel's D457 userspace guide (routing, streaming, librealsense) - [userspace-gmsl.md](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver/blob/3b718f4178/doc/d4xx/userspace-gmsl.md)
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
sudo apt-get install -y build-essential dkms git kmod patch wget xz-utils cpio acpica-tools linux-headers-$(uname -r)
```
`acpica-tools` must provide iasl 20250807 or newer (`iasl -v`), and `media-ctl` must be 1.30 or newer (`media-ctl --version`). Ubuntu 24.04 ships older ones, so build both there:
```
sudo apt-get install -y flex bison meson ninja-build pkg-config libudev-dev v4l-utils
git clone --depth 1 --branch 20251212 https://github.com/acpica/acpica.git
make -C acpica iasl
sudo install acpica/generate/unix/bin/iasl /usr/local/bin/

git clone --depth 1 --branch v4l-utils-1.30.1 https://github.com/gjasny/v4l-utils.git
cd v4l-utils
meson setup build -Dgconv=disabled -Dbpf=disabled -Dqv4l2=disabled -Dqvidcap=disabled
ninja -C build utils/media-ctl/media-ctl
sudo install build/utils/media-ctl/media-ctl /usr/local/bin/
cd ..
```

```
git clone --branch dev --single-branch https://github.com/realsenseai/realsense_mipi_platform_driver.git
cd realsense_mipi_platform_driver
```

## Build and install Intel's IPU platform package
`intel/platform-stage.sh` clones Intel's package at the commit `realsense-d4xx` is built against, into `/usr/src/ipu-camera-sensor-<version>`. It provides the IPU6/IPU7 drivers, the streams-API V4L2 core, ipu-bridge, ipu-acpi and the maxim-serdes GMSL drivers. The script applies `intel/platform-patches/` on top: Intel's own `d4xx.ko` is left out, since `realsense-d4xx` provides it, the package keeps its `Module.symvers` for the `realsense-d4xx` build, and `mc-setup.sh` works with Intel's packaged v4l-utils too.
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
The SerDes drivers and the D457 probed: `i2c_atr` is used by `max_serdes`, and `media-ctl -p` (v4l-utils 1.30 or newer) lists the deserializer, one serializer and one D457 subdev per connected link.
```
lsmod | grep -E "i2c_atr|max_serdes|d4xx|intel_ipu"
modinfo d4xx | grep -E "^(version|filename)"
sudo dmesg | grep d4xx
media-ctl -p
```
`modinfo` must show the `realsense-d4xx` version and a path under `updates/dkms`.
If a camera in the table is missing on the board, none of the camera subdevs are created: fix the table first.

Streams are routed at runtime with Intel's `mc-setup.sh` (in `/usr/src/ipu-camera-sensor-0.1/script/acpi/`), then captured with `v4l2-ctl`, GStreamer or librealsense. Follow Intel's [D457 userspace guide](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver/blob/3b718f4178/doc/d4xx/userspace-gmsl.md#advanced-pipeline-configuration---per-stream-configuration). For example, all four streams of the camera on link A of the first deserializer:
```
cd /usr/src/ipu-camera-sensor-0.1/script/acpi
sudo ./mc-setup.sh des=0,link=0,stream=depth,rgb,ir,imu
```
It prints the video node of each stream. Capture from one, or from several at the same time:
```
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=150
```

## Controls
The IPU video nodes carry no camera controls. They are on the camera's four sensor subdev nodes (`D4XX depth`, `rgb`, `ir`, `imu` in `media-ctl -p`), for example:
```
v4l2-ctl -d /dev/v4l-subdevN --list-ctrls
```
Intel's `upstream-rs-enum.sh` names them `/dev/video-rs-{depth,color,ir,imu}-sd-N`, which librealsense uses with [PR #15636](https://github.com/IntelRealSense/librealsense/pull/15636).

### Known issues
- Each deserializer carries at most **4 streams** in pixel mode (the D457's mode): four D457 on one MAX96724 cannot all stream depth and RGB at once.
- When a stream starts or stops, a stream of the same camera that is already running can lose a few frames.
- No frame metadata: the camera sends it, but the pipeline does not deliver it to userspace yet.
- The serializers and cameras get their I2C addresses from the alias pools in the table (`i2c-atr`), not from fixed addresses as on Jetson. See *I2C addressing* on the design page *GMSL on Intel IPU Platforms*.

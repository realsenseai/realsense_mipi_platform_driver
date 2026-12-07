# RealSense™ camera driver for GMSL* interface

# D4XX MIPI on Intel® IPU platforms
The RealSense™ MIPI platform driver enables the user to control and stream RealSense™ 3D MIPI cameras.
On Intel® platforms it builds as a DKMS package (`realsense-d4xx`) on top of Intel's IPU platform package (`ipu-camera-sensor`, from the [Intel MIPI CSI Camera Reference Driver](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver)).

> **Status:** `realsense-d4xx` builds and carries the IPU binding (ACPI `INTC10CD`, one driver instance per camera), but has **not been run on Intel hardware yet**. To fall back to Intel's own D457 driver, install Intel's package from its repository, unpatched, and do not install `realsense-d4xx`.

The system shall include:
* Intel® platform with an IPU6EPMTL, IPU75XA or IPU8 image processing unit
* GMSL deserializer board: MAX96724 (IPU75XA, IPU8) or MAX9296A (IPU6EPMTL)
* RS MIPI camera [D457](https://store.realsenseai.com/buy-intel-realsense-depth-camera-d457.html) (MAX9295 serializer)
* Ubuntu 24.04 or 26.04 with one of the kernels below

| Kernel | Ubuntu | Camera tables (SSDT) |
|---|---|---|
| Canonical 6.17 (HWE) | 24.04 | supported |
| Canonical 7.0 | 26.04 | supported |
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

Install Ubuntu and the kernel from the table above, and make sure the board boots. **Turn off every camera-related BIOS setting**: the cameras are described by an SSDT table (below), and the BIOS camera method conflicts with it.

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
`acpica-tools` must provide iasl 20250807 or newer (`iasl -v`). Ubuntu 26.04 ships it; on 24.04, build iasl from an [ACPICA release](https://github.com/acpica/acpica/releases).

```
git clone --branch dev --single-branch https://github.com/realsenseai/realsense_mipi_platform_driver.git
cd realsense_mipi_platform_driver
```

## Build and install Intel's IPU platform package
`intel/platform-stage.sh` clones Intel's package at the commit `realsense-d4xx` is built against, into `/usr/src/ipu-camera-sensor-<version>`. It provides the IPU6/IPU7 drivers, the streams-API V4L2 core, ipu-bridge, ipu-acpi and the maxim-serdes GMSL drivers. The script applies `intel/platform-patches/` on top: Intel's own `d4xx.ko` is left out, since `realsense-d4xx` provides it, and the package keeps its `Module.symvers` for the `realsense-d4xx` build.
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

1. Copy the table for your platform and edit it to match the board: I2C bus path and deserializer address, IPU MIPI port, PHY type, and the links that have a camera. The defines are documented in the table's header and in Intel's [kernelspace.md](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver/blob/3b718f4178/doc/acpi/kernelspace.md#reference-asl-source-files). Keep the copy next to the `_*.asl` templates it includes.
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

Streams are routed at runtime with Intel's `mc-setup.sh` (in `/usr/src/ipu-camera-sensor-0.1/script/acpi/`), then captured with `v4l2-ctl`, GStreamer or librealsense. Follow Intel's [D457 userspace guide](https://github.com/intel/Intel-MIPI-CSI-Camera-Reference-Driver/blob/3b718f4178/doc/d4xx/userspace-gmsl.md#advanced-pipeline-configuration---per-stream-configuration). For example:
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
- No frame metadata: the camera sends it, but the pipeline does not deliver it to userspace yet.
- The serializers and cameras get their I2C addresses from the alias pools in the table (`i2c-atr`), not from fixed addresses as on Jetson. See *I2C addressing* on the design page *GMSL on Intel IPU Platforms*.

# RealSense™ camera driver for GMSL* interface

# D4XX MIPI on Qualcomm® RB3 Gen 2 Vision Kit (QCS6490), Ubuntu 24.04
The RealSense™ MIPI platform driver enables the user to control and stream RealSense™ 3D MIPI cameras.
The system shall include:
* Qualcomm® RB3 Gen 2 Vision Kit (QCS6490) with its vision mezzanine, which carries a MAX9296A GMSL deserializer
* Ubuntu 24.04 LTS for the RB3 Gen 2: Canonical's desktop image, build `x16` (kernel `6.8.0-1090-qcom`)
* RS MIPI camera [D457](https://store.realsenseai.com/buy-intel-realsense-depth-camera-d457.html) on GMSL input 1; optionally a second GMSL camera (e.g. D401) on input 2

> Note: nothing here patches the kernel. The driver ships as three DKMS packages that the board builds against its own `linux-headers-qcom`, so the board keeps Canonical's signed kernel. How the port works is in [docs/qcom-rb3-port.md](./docs/qcom-rb3-port.md).

### Links
- RealSense™ camera driver for GMSL* interface [Front Page](./README.md)
- Qualcomm® port internals: build flow, CAMSS and CCI forks, device tree [docs/qcom-rb3-port.md](./docs/qcom-rb3-port.md)
- NVIDIA® Jetson AGX Orin™ board setup - AGX Orin™ [JetPack 6.2](./README_JP6.2.md) setup guide
- Driver API manual page [Driver API page](./README_driver.md)

## RB3 Gen 2 board setup

Flash Ubuntu 24.04 to the board's UFS with Qualcomm's QDL, from any Linux host the board's download (USB-C)
port is connected to; for first boot also connect its debug UART to that host. The host needs about 25 GB
free and internet access; QDL's prebuilt binary is x86-64.

Canonical publishes the images, with their release notes, at
`https://people.canonical.com/~platform/images/qualcomm-iot/ubuntu-24.04/` (one directory per build; the
driver was checked on `x16`). A build's `…-rb3gen2.yaml` lists every file the board needs with its checksum:
the image, `dtb.bin`, `rawprogram0.xml` and Qualcomm's boot-firmware archive. QDL is in the
`github.com/qualcomm/qdl` releases. Unpack the image, the firmware archive and its `partition_ufs/` files into
one folder with `dtb.bin` and `rawprogram0.xml`, hold `F_DL` while powering the board so it shows as USB
`05c6:9008`, then:
```
qdl --storage ufs prog_firehose_ddr.elf rawprogram*.xml patch*.xml
```

On first boot, log in on the debug UART (115200 8N1, user `ubuntu`) and prepare the board:
```
sudo apt update
sudo apt install -y openssh-server dkms v4l-utils
# Keep the kernel the driver was checked on: the image installs kernel updates unattended
sudo apt-mark hold linux-qcom linux-image-qcom linux-headers-qcom
```
`linux-headers-qcom` is already in the image; DKMS needs it.

## Build environment prerequisites

On an x86-64 Ubuntu host:
```
sudo apt install -y git build-essential bc wget flex bison curl libssl-dev xxd \
                    python3 rsync kmod cpio dpkg-dev device-tree-compiler
```

## Build the driver packages

```
git clone --branch dev --single-branch https://github.com/realsenseai/realsense_mipi_platform_driver.git
cd realsense_mipi_platform_driver
./setup_workspace_qcom.sh noble    # Ubuntu kernel source, SerDes donor, toolchain
./apply_patches_qcom.sh noble      # stage the out-of-tree module trees
./build_all_qcom.sh noble          # compile gate + DKMS .debs + overlays
```

The first `setup_workspace_qcom.sh` downloads the cross toolchain, Canonical's kernel source and NVIDIA's
SerDes sources (about 3 minutes; the workspace takes about 3 GB); later runs reuse them. Apply and build take
well under a minute. The build is a compile check: the modules that run are built on the RB3 by DKMS.

Build output in `images/qcom-noble/`:
```
dkms/realsense-d4xx-dkms_<ver>_all.deb     d4xx + max9295 + max9296, the overlays and realsense-dtb-apply
dkms/realsense-camss-dkms_<ver>_all.deb    the CAMSS fork (replaces qcom-camss)
dkms/realsense-cci-dkms_<ver>_all.deb      the CCI I2C fork (replaces i2c-qcom-cci)
dtbo/qcs6490-rb3gen2-vision-mezz-d4xx.dtbo           one camera, GMSL input 1
dtbo/qcs6490-rb3gen2-vision-mezz-d4xx-cams-0-1.dtbo  a camera on each GMSL input
```

## Install on the RB3

Copy the three `.deb` files to the board, then on the board:
```
sudo apt install ./realsense-cci-dkms_<ver>_all.deb \
                 ./realsense-camss-dkms_<ver>_all.deb \
                 ./realsense-d4xx-dkms_<ver>_all.deb
```
Each package builds its modules with DKMS (a few minutes) and installs them to `updates/dkms/`, where they
take precedence over the kernel's own `qcom-camss` and `i2c-qcom-cci`. `realsense-cci` also rebuilds the
initramfs (the stock CCI module is loaded from there) and `realsense-camss` enables
`realsense-camss.service`, which loads CAMSS at boot: the image deny-lists it.

## Select the device-tree overlay

The board's device tree comes from the firmware, not from `/boot`, so the camera overlay is merged into it
once with `realsense-dtb-apply` (installed by `realsense-d4xx`):
```
realsense-dtb-apply --list
sudo realsense-dtb-apply qcs6490-rb3gen2-vision-mezz-d4xx            # one camera on GMSL input 1
# or
sudo realsense-dtb-apply qcs6490-rb3gen2-vision-mezz-d4xx-cams-0-1   # a camera on each GMSL input
sudo reboot
```
The tool keeps Qualcomm's stock tree in `/var/lib/realsense/dtb/` and always merges onto it, so switching
overlays is the same command. `sudo realsense-dtb-apply --status` shows what booted and what the next boot
will load; `--restore` writes the stock tree back.

## Verify driver loaded

```
ubuntu@ubuntu:~$ sudo dmesg | grep -E "max929|d4xx|CSIPHY"
[   16.063160] max9296 17-0048: [MAX9296]: probing GMSL Deserializer
[   16.095683] max9295 17-0041: max9295_probe: success
[   16.097311] max9295 17-0040: max9295_probe: success
[   16.838596] max9296 17-0048: link A: serializer at 0x40
[   16.898093] max9296 17-0048: link B: serializer at 0x41
[   17.199251] d4xx 17-0013: D4XX Sensor: ANY, firmware build: 5.17.6.13
[   17.434921] d4xx 17-0013: ds5_probe: driver version: 1.0.9.3
[   17.473931] d4xx 17-0012: D4XX Sensor: ANY, firmware build: 5.17.6.14
[   17.722791] qcom-camss acb3000.camss: CSIPHY4: 3 streams on CSID0, VFE0
[   17.723012] qcom-camss acb3000.camss: CSIPHY4: 4 streams on CSID3, VFE3
```
(One camera: no link B line and one `d4xx 17-0012`.) The camera on input 1 is at `17-0012`, the one on
input 2 at `17-0013`.

The loaded modules must be the DKMS builds; each `srcversion` pair must match:
```
for m in d4xx max9295 max9296 qcom_camss i2c_qcom_cci; do
    echo "$m loaded=$(cat /sys/module/$m/srcversion) installed=$(modinfo -F srcversion $m)"
done
```

### Which video node carries which stream

Each camera has seven video nodes: depth, colour, IR, IMU and the three metadata streams. A node is named
after the CAMSS line that captures it, not after the stream. With one camera:

| Stream | CSID path | Video node (entity name) |
|---|---|---|
| Depth | `msm_csid0` RDI0 | `msm_vfe0_video0` |
| Colour | `msm_csid0` RDI1 | `msm_vfe0_video1` |
| Infrared | `msm_csid0` RDI2 | `msm_vfe0_video2` |
| IMU | `msm_csid3` RDI0 | `msm_vfe3_video0` |
| Depth metadata | `msm_csid3` RDI1 | `msm_vfe3_meta1` |
| Colour metadata | `msm_csid3` RDI2 | `msm_vfe3_meta2` |
| Infrared metadata | `msm_csid3` RDI3 | `msm_vfe3_meta3` |

A second camera gets the next pair, `msm_vfe1_*` and `msm_vfe4_*`; which camera is first follows the order
they bind in, and each CSID names its camera in its read-only `Sensor` control. Unlike Jetson, the
`/dev/videoN` numbers do not follow the camera: CAMSS registers a node for every line of every VFE, used or
not. Find a node by its entity name:
```
node() { media-ctl -d /dev/media1 -e "$1"; }
v4l2-ctl -d $(node msm_vfe0_video0) --stream-mmap --stream-count=30
```

### Viewing a stream live

The `utilities/v4l2_capture` tools grab a frame as a PNG, as on Jetson; the colour stream is `--mode yuyv`:
```
cd utilities/v4l2_capture
python3 depth_capture.py -W 848 -H 480 --png depth.png
python3 ir_capture.py --mode y8 -W 848 -H 480 --png ir.png
python3 color_capture.py --mode yuyv -W 1280 -H 720 --png color.png
```

For a live view, GStreamer's `v4l2src` works on the nodes as they are, on the board's desktop or over
`ssh -X` with `ximagesink` in place of `autovideosink`:
```
# colour
gst-launch-1.0 v4l2src device=$(node msm_vfe0_video1) ! \
    video/x-raw,format=YUY2,width=1280,height=720,framerate=15/1 ! videoconvert ! autovideosink
# infrared
gst-launch-1.0 v4l2src device=$(node msm_vfe0_video2) ! \
    video/x-raw,format=GRAY8,width=848,height=480,framerate=30/1 ! videoconvert ! autovideosink
# depth: GStreamer 1.24 has no Z16, so take the UYVY listing (same bytes) and reparse
gst-launch-1.0 v4l2src device=$(node msm_vfe0_video0) ! \
    video/x-raw,format=UYVY,width=848,height=480,framerate=30/1 ! \
    rawvideoparse use-sink-caps=false format=gray16-le width=848 height=480 framerate=30/1 ! \
    videoconvert ! autovideosink
```
Depth is in millimetres, so as 16-bit grey it shows nearly black; `format=gray16-be` swaps the bytes and shows
the scene as bands every 256 mm.

## librealsense

librealsense finds a MIPI camera through `/dev/video-rs-<stream>[-md]-<camera>` and `/dev/d4xx-dfu-<camera>`,
udev symlinks its `rs-enum.sh` creates, as on Jetson. CAMSS support in `rs-enum.sh` is
[librealsense#16266](https://github.com/realsenseai/librealsense/pull/16266): it runs when the CAMSS media
device appears, follows each enabled path from its node back to the camera (the CSID's `RDIn Stream` control
names the stream, its `Sensor` control the camera) and numbers cameras by I2C address. Build librealsense with
it (V4L2 backend, the default); `rs-enumerate-devices` lists the cameras and `realsense-viewer` streams them:
```
mipi  0  depth  Streaming  /dev/video6   /dev/video-rs-depth-0
mipi  0  depth  Metadata   /dev/video31  /dev/video-rs-depth-md-0
...
 i2c  0  d4xx   Firmware   /dev/d4xx-dfu-17-0012  /dev/d4xx-dfu-0
```

## Update the driver

Install the new packages the same way and reboot. Do not `rmmod` the camera or SerDes modules on a running
board; reboot instead. The overlay stays selected across driver updates and kernel updates.

## Uninstall

```
sudo realsense-dtb-apply --restore
sudo apt remove realsense-d4xx-dkms realsense-camss-dkms realsense-cci-dkms
sudo reboot
```

### Known issues
- `apt install` fails to find `dkms`: the image's package index is stale, run `sudo apt update` first.
- No camera after a kernel update: the packages were built for the old kernel's headers until DKMS rebuilds
  them; hold the kernel packages (see *Board setup*) or reinstall the three packages after the update.
- The camera's I2C address is `0x12` (input 1) and `0x13` (input 2), not Jetson's `0x1a`: the kit's IMX577 is
  at `0x1a` on the same bus, and the overlay disables it.
- At most four streams run at once across both cameras: the MAX9296A has four pipes, and a fifth start is
  refused.
- A firmware reflash of the board rewrites the device tree and drops the overlay: `realsense-dtb-apply
  --status` reports it; apply the overlay again.
- Camera firmware updates (DFU) run at 100 kHz on this platform: a full image takes about 200 s.

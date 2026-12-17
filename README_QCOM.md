# RealSense D4XX on Qualcomm (QCS6490 / RB3 Gen 2 Vision Kit)

Build infrastructure for the Qualcomm port (RSDEV-15171), targeting **Ubuntu
24.04 LTS**. This is the Qualcomm counterpart of `setup_workspace.sh` /
`apply_patches.sh` / `build_all.sh`, which serve NVIDIA Jetson.

**Status: all seven streams of one D457 stream together.** On the kit
(*Board setup*, camera FW 5.17.6.14) depth (Z16), colour (YUYV) and infrared
(Y8) at 848x480 30 fps go through the full `msm_csid0`/`msm_vfe0`, and the IMU
(38-byte records, ~150 fps) and the three metadata streams through the lite
`msm_csid3`/`msm_vfe3`, all set up at bind; librealsense finds and streams the
camera (see *Known gaps* for what is left).

**Nothing here patches the kernel.** Every consumer is out-of-tree, so the
board keeps Canonical's signed, updated `linux-qcom`.

## Target

| | |
|---|---|
| Distro | Ubuntu 24.04 LTS (noble), image `x16` (2026-10-23) |
| Kernel | `linux-qcom` 6.8 (`6.8.0-1090-qcom` on the x16 image) |
| Board | RB3 Gen 2 Vision Kit, QCS6490 |

24.04 is the **newest** Ubuntu Canonical publishes for this board — the 25.10
and 26.04 Qualcomm images are IQ-X only. That is fortunate rather than
limiting; see *Why 24.04 is the right target* below.

## Board setup

Canonical publishes the images, with their release notes, at
`https://people.canonical.com/~platform/images/qualcomm-iot/ubuntu-24.04/`
(one directory per build). A build's `…-rb3gen2.yaml` lists every file the
board needs with its checksum: the image, `dtb.bin`, `rawprogram0.xml` and
Qualcomm's boot-firmware archive.

Flashing is Qualcomm's QDL, from `github.com/qualcomm/qdl` releases: unpack the
image, the firmware archive and its `partition_ufs/` files into one folder with
`dtb.bin` and `rawprogram0.xml`, hold `F_DL` while powering the board so it
shows as USB `05c6:9008`, then

```bash
qdl --storage ufs prog_firehose_ddr.elf rawprogram*.xml patch*.xml
```

The console is the debug UART at 115200. The image has no SSH server
(`apt install openssh-server`), and its first login is `ubuntu`.

## Quick start

```bash
sudo apt install -y build-essential bc wget flex bison curl libssl-dev xxd \
                    python3 rsync kmod cpio dpkg-dev

./setup_workspace_qcom.sh noble    # Ubuntu kernel source + SerDes donor + toolchain
./apply_patches_qcom.sh noble      # stage the out-of-tree module trees
./build_all_qcom.sh noble          # compile gate + DKMS .debs
```

Output lands in `images/qcom-noble/dkms/`:

```
realsense-d4xx-dkms_<ver>_all.deb     d4xx + max9295 + max9296
realsense-camss-dkms_<ver>_all.deb    forked qcom-camss
realsense-cci-dkms_<ver>_all.deb      forked i2c-qcom-cci
```

Install on the board (which needs `linux-headers-qcom`, already in the stock
image):

```bash
sudo apt install dkms
sudo apt install ./realsense-cci-dkms_<ver>_all.deb \
                 ./realsense-camss-dkms_<ver>_all.deb \
                 ./realsense-d4xx-dkms_<ver>_all.deb
```

The image's package index is stale, so `apt update` first. Its
`blacklist-qcom-camera.conf` deny-lists `qcom_camss`, which stops it loading
by device-tree match and through `modules-load.d` alike; `realsense-camss`
installs and enables `realsense-camss.service`, which loads it by name at boot.
d4xx and the SerDes modules load by device-tree match. After a reboot the
camera's nodes are ready with nothing run by hand. The
image also takes kernel updates unattended: `apt-mark hold linux-qcom
linux-image-qcom linux-headers-qcom` keeps the kernel the fork was checked on.

Reset the source trees:

```bash
./apply_patches_qcom.sh reset noble   # `reset` goes BEFORE the series
```

## How the build splits

- **The host cross-build is a compile gate only.** It configures the Ubuntu
  kernel source with the plain arm64 `defconfig` and runs `modules_prepare`,
  purely to catch compile errors in CI. Ubuntu generates its real config from
  `debian.qcom/config/annotations` at package build time, so reproducing it
  here would buy nothing.
- **DKMS on the board is the deliverable.** The `.deb`s carry source; the board
  rebuilds against its own `linux-headers-qcom`. That is what makes the modules
  ABI-correct for whatever kernel Canonical ships that week.

## What gets fetched

| Tree | Source | Purpose |
|---|---|---|
| `sources_qcom_noble/kernel` | Ubuntu `linux-qcom` source package (orig + `.diff.gz`), pinned version | Compile gate, and the CAMSS fork's base |
| `sources_qcom_noble/nv-oot` | `nv-tegra/linux-nv-oot`, tag `jetson_36.4.3` | MAX9295/MAX9296 source donor |
| `qcom-gcc/` or `l4t-gcc/7.x` | ARM GNU `aarch64-none-linux-gnu` 13.3.rel1 | Cross toolchain |

The kernel comes from the **Debian source package, not git**: Canonical's
kernel git is behind an auth wall and its cgit times out, while the archive is
public and versioned. The `.diff.gz` carries Canonical's delta — which is where
the sc7280 CAMSS backport lives.

### Why a NVIDIA tree is cloned for a Qualcomm build

`max9295.c` and `max9296.c` have **no standalone copy in this repo** — they are
NVIDIA's sources plus our `nvidia-oot/6.0/0002` patch carrier and its later
fixes (such as `0018`). `apply_patches_qcom.sh` replays every `nvidia-oot/6.0`
patch that touches only the MAX9295/MAX9296 sources onto a donor checkout and
symlinks the result, so a SerDes fix reaches Jetson and Qualcomm from one
edit. Never materialise a second copy under `qcom/`.

If the NVIDIA clone is unreachable and you have a JetPack workspace:

```bash
ln -s $PWD/sources_6.2/nvidia-oot sources_qcom_noble/nv-oot
```

### Why only MAX9295 + MAX9296

The vision mezzanine carries a MAX9296A deserializer and MAX9295 serializers,
and nothing else can be fitted, so the build defines
`CONFIG_VIDEO_D4XX_SERDES_MAX9296_ONLY`. d4xx names all five SerDes drivers in
its interface tables, so without that macro `d4xx.ko` would not link unless
`max96712`, `max96717` and `max96724` were built too. The macro drops those
three tables and their device-tree branches; comparison sites use the
`ds5_{dser,ser}_is_*()` predicates, which compile to `false` for an absent
part, so no call site needs an `#ifdef`. Every other platform leaves the macro
undefined and is unaffected.

It also sidesteps the in-tree `max96712.ko` / `max96717.ko` name collisions
entirely, since we build neither.

### The one SerDes change of this platform

`qcom/noble/serdes/` holds patches applied to the donor tree after the shared
carrier, for what only this platform needs. There is one:
`0001` switches the MAX9296A's CSI-2 output on when the first pipe is set and
off when the last is released. The chip powers up with the output on and the
shared driver never touches it, which suits Tegra. Qualcomm's CSIPHY is
powered only while a stream runs, and one that powers up into an output that
is already on never locks to it. Measured on the RB3: with the output left
on, the first stream after power-up delivered frames and every later start
delivered none; switching the output on after the CSIPHY was up worked every
time, switching it on before never did.

## Why 24.04 is the right target

Canonical's 6.8 `linux-qcom` carries the full sc7280 CAMSS backport — driver
(`sc7280_resources`, `qcom,sc7280-camss`) and DTS. Mainline only got sc7280
CAMSS in **v6.18**.

More importantly, **6.8 maps virtual channels the way we need and newer kernels
do not**:

```c
/* Ubuntu 6.8 */
__csid_configure_rdi_stream(csid, enable, i);       /* i, not 0 */
    input_format = &csid->fmt[MSM_CSID_PAD_FIRST_SRC + vc];
    val |= format->data_type << RDI_CFG0_DATA_TYPE;
    val |= vc            << RDI_CFG0_VIRTUAL_CHANNEL;
```

Source pad N → RDI N → VC N, with pad N's own format supplying the data type —
exactly what our four streams need. Mainline later *decoupled* port index from
VC (correct for a general sensor, which should not have to occupy port 3 to use
VC 3) and passes a hardcoded `0`; `qcom-6.18.y` and even `qcom-7.3` still do.

So moving to a newer kernel would **re-introduce** VC work, not remove it.

That holds through `6.8.0-1090`, the x16 image's kernel, whose CAMSS source is
identical to `1084.89`, the build the fork is cut from. **`6.8.0-1093.98`
backports the decoupling**: its stock driver passes VC 0 for every RDI. The
fork replaces the stock module and sets each RDI's VC itself (patch `0002`), so
a board that upgrades keeps working; rebasing the fork onto the 1093 source is
housekeeping, not a fix.

## The CCI fork

The camera I2C bus belongs to Qualcomm's CCI block, and the stock
`i2c-qcom-cci` cannot read the camera: it runs each message of a transfer as
its own CCI queue, so a register read (address write, then read) has a STOP in
the middle. The D4xx firmware drops the address at a STOP and answers the read
with `0xff` bytes. The MAX9296A and MAX9295A keep the address and read fine,
which is how this shows up: the SerDes answers, the camera returns `0xffff`.

`qcom/noble/cci/0002` sends a write followed by a read as one queue with a
repeated START (`CCI_I2C_WRITE_DISABLE_P`, then the read, between `LOCK` and
`UNLOCK`), the sequence of Qualcomm's vendor driver. `0001` is Canonical's own
one-line change from `6.8.0-1090`, carried because the fork is cut from `1084`.
`0002` also raises the read limit from 12 bytes: the controller's read FIFO
takes 255 bytes in one command (measured: 13 to 256 bytes read back complete;
a 276-byte read without draining times out and holds the bus until a reset).
`0003` raises the write limit from 11 bytes. A WRITE command carries
11 bytes; the stock driver put each message in one, and regmap split anything
longer into separate transfers that the camera takes as unrelated writes, so
every HWMC command failed. A WRITE of length `0xf` makes the controller go on
with the next WRITE in the queue without a STOP or a new address — the
vendor driver's sequential write — and 20 of them (220 bytes) fill queue 0.
`0002` lifts the read limit to 4096 bytes. Past the FIFO's 64 words the
controller pauses the bus until the FIFO is drained, which is why the
276-byte read hung; the fork now programs the read threshold, wakes on its
interrupt and drains the FIFO while the read runs (the vendor's burst read).
Reads of up to 255 bytes run as before.
`0003` lifts the write limit to 4096 bytes, past what queue 0 holds: every
tenth chained command is marked so that it raises the queue's threshold
interrupt when it runs, and the driver then appends more commands while the
queue keeps going (the vendor's burst write), so a 1024-byte DFU block is
still one transfer.
HW-seen on `fw-rb3-1`: the D457 was updated over GMSL from 5.17.5.8 to
5.17.6.14 (signed release image, 1,573,660 bytes, written to
`/dev/d4xx-dfu-17-0012` in 1 MiB chunks) in 200 s at 100 kHz; after a reboot
it reports 5.17.6.14 and streams.

Like CAMSS the driver is `tristate` and one file, so it builds out-of-tree and
DKMS replaces the stock module. Unlike CAMSS it is in the initramfs, which
loads its own stock copy before the root filesystem is there, so the package
ships an initramfs hook that adds the DKMS build and regenerates the image.
Measured on the board: with the fork loaded at boot, the camera's firmware
version and device type read back correctly.

Two bus settings come from the overlay, not the driver: the shipped tree runs
this bus at 1 MHz for the IMX577, and leaves the CCI clock at 19.2 MHz where
the driver's timing tables assume 37.5 MHz (it warns, and the bus runs at about
half the nominal rate). The overlay sets 100 kHz and the 37.5 MHz clock.

## Why metadata needs no kernel patch here

On Jetson, embedded metadata forced kernel patching: the Tegra VI has one
channel per sensor stream, so capturing the metadata DT meant teaching the VI
*core* to create an extra channel — `channel.c`, `graph.c`, `mc_common.c`,
`vi5_fops.c` plus two core headers.

CAMSS already provides what Tegra had to be taught. Each `struct vfe_line` owns
a `struct camss_video video_out`, registered per line by `msm_video_register()`
— **every RDI is already its own `/dev/videoN`**. Metadata is therefore not a
special mechanism, just another `(VC, DT)` → RDI route: a CSID format entry
mapping an mbus code to DT `0x12`, a VFE RDI row, and the per-RDI VC selection
6.8 already does.

All of that lives inside the CAMSS module, which is why the whole port stays
out-of-tree.

**The metadata does not share a buffer with its image here.** On Jetson the VI
captures the embedded lines into a side buffer of the same channel, and our
patch splits that into a second video device. On this chip the CSID
demultiplexes by data type before any buffer exists, and one path captures
exactly one `(VC, DT)`: Qualcomm's own driver programs a second VC/DT into a
path (`csid_rdi_multi_vcdt_cfg0`) only on Titan 480/570/580, and the sc7280
CSID (`qcom,csid165_204`, the 175_200 register table) has no such register. So
the seven streams of a D4XX camera need seven paths, which is what patches
`0002` and `0003` provide: two CSIDs on the camera's CSIPHY, and a metadata
node beside each image node.

## The CAMSS fork

`CONFIG_VIDEO_QCOM_CAMSS` is `tristate`, every object is local to its own
directory, and it includes only public kernel headers — so it builds
out-of-tree unmodified. `apply_patches_qcom.sh` copies the driver out of the
kernel tree into `sources_qcom_noble/modules/camss` and applies
`qcom/<series>/camss/*.patch` on top.

DKMS installs to `/lib/modules/<ver>/updates/dkms/`, which `depmod` prefers
over `kernel/`, so our fork replaces the stock `qcom-camss.ko` **without**
touching the kernel package or blacklisting anything.

`qcom/modules/camss.Kbuild` hardcodes the object list; `apply_patches_qcom.sh`
diffs it against the kernel's own Makefile and warns on drift (it already
caught 6.8 and 6.18 differing).

### What the fork changes

Seven patches in `qcom/noble/camss/`, applied in order.

| Patch | What it does |
|---|---|
| `0001` format rows | The media-bus codes d4xx emits, in the gen2 CSID, CSIPHY and VFE RDI tables, with their fourccs: Z16, Y8I, Y12I, Y16I, GR16, flat NV12, BGGR10P, RSVL and the embedded-metadata row (DT `0x12`, fourcc `D4XX`). |
| `0002` multi-stream capture | **Per-pad CSID:** Each CSID source pad keeps its own code and size. Its RDI takes VC and DT from the sensor's frame descriptor, for the stream chosen by the CSID controls `RDI0 Stream` … `RDI3 Stream` (default: RDI N captures stream N). **Independent streams:** A video node starts and stops only its own CSID pad and its own sensor stream. The CSIPHY lanes stay up from the first stream to the last. **Controls:** A video node exposes the controls of the sensor stream it captures, as the Tegra VI does. Rebuilt when the node is opened with no other handle on it. **Link frequency:** From the CAMSS endpoint's `link-frequencies` when the sensor reports none. **Several CSIDs:** A CSIPHY may be linked to more than one CSID, so a lite CSID (four RDIs) and a full one (three) together capture a camera's seven streams. |
| `0003` metadata nodes | Each RDI line of a 17x VFE gets a second video device, `msm_vfeN_metaM`, of type `META_CAPTURE` with the `D4XX` format. The line is linked to its image node or its metadata node, never both. |
| `0004` sc7280 clocks and power | **sc7280 VFE and CSID4 clocks:** Drops `cpas_ahb` from the VFE clock lists. Ubuntu's sc7280 device tree names that clock `soc_ahb` only, so the stock driver does not probe on this board at all (`Fail to init vfe0 sub-device: -2`). Gives CSID4 the lite-1 clocks (`csi4`, `vfe1_lite_cphy_rx`, `vfe1_lite`): Ubuntu's table copies CSID3's, so CSID4's own clocks were never enabled. Mainline lists them correctly. **Full-VFE power domain:** Holds each full VFE's own power domain (`ife0`..`ife2`) on while the driver is bound. Switched off and on within milliseconds, a full VFE sometimes came back dead (domain and clocks on, registers reading 0, reset never acknowledged, `EIO` on `open()`): 46/200 back-to-back opens on VFE0 and 8/200 on VFE1 with the camera's CSIPHY in the pipeline, 0/200 with the hold. Clocks still switch per use. |
| `0005` VFE RDI line fixes | **Lite VFE line 3:** The fourth line of a lite VFE is `msm_vfeN_rdi3`, a raw path like the other three. Stock 6.8 takes line 3 of every VFE for the pixel path (`msm_vfeN_pix`, processed-image formats only), which left a lite CSID's fourth RDI with nowhere to go. **RDI n → write master n:** The 17x file gave a starting line the first free write master; the hardware wires RDI n to write master n, so lines started out of order wrote into each other's buffers or got nothing. **RDI opens on a running stream:** A started RDI stays halted until its sensor stream runs and the halted RDI has seen a frame end, then resumes. Resumed on an idle input, it opened inside the IMU's first frame (frame start, its one 38-byte line and frame end within ~2.5 µs, no metadata line first), the CSID flagged a CCIF violation and the VFE line stayed wedged until a VFE reset. Costs each stream its first frame. **Per-line VFE stop:** Stopping one line no longer resets the whole VFE (which stalled every sibling): with others streaming, its write master is disabled and the stop waits for the line's register-update acknowledgement. **No lost buffer done:** `vfe_isr()` read the top status, then read and cleared the bus status, and dispatched a buffer done only if the top status had the bus bit. A done landing between the two reads was cleared and never dispatched, so that write master got no new buffer address and its line stopped for good (the IMU, about one run in six). Also reads only the three bus status registers. |
| `0006` V4L2 on the video node | **S_FMT sets the stream's path:** `S_FMT` on a video node sets the format on the camera stream it captures (the code the stream offers for the fourcc), its CSID source pad and its VFE line, and reports what the line took, so the camera's snapped size is what the node shows. The links that carry all of a camera's streams (CSIPHY sink from a streams sensor, CSID sink with per-RDI formats) are no longer format-checked. **Frame rate on the node:** `G_PARM`/`S_PARM` and `ENUM_FRAMEINTERVALS` reach the camera stream's frame interval. **Enumeration from the camera:** `ENUM_FMT`/`ENUM_FRAMESIZES` list the camera stream's formats and discrete sizes instead of the whole VFE table and a continuous range. |
| `0007` paths at bind | When a sensor with the streams API binds, its image streams (frame-descriptor entries that are not embedded data) fill one free full CSID's RDIs first, and the images that do not fit plus its embedded data go to a lite CSID (full if no lite is free). Each RDI's stream control names its sensor stream, the CSIPHY → CSID → VFE line links are enabled, and the line feeds its image or metadata node with the path's formats set; every node takes its stream's format. A sensor without a CSI-2 frame descriptor gets one CSID with RDI N on stream N, lite first. Links stay changeable. |

**Why not the userspace streams API.** Ubuntu's 6.8 compiles it off:
`v4l2_subdev_enable_streams_api` is a `static bool` left false in
`v4l2-subdev.c`, so `VIDIOC_SUBDEV_S_ROUTING` returns `ENOIOCTLCMD` and the
core zeroes the `stream` field of the format ioctls. Turning it on means
patching `videodev`, which this port does not do. Inside the kernel the API
works, so the fork uses it there and never needs userspace to name a stream:
every format userspace sets sits on a single-stream pad, the sensor's routing
is fixed by the sensor driver, and the stream → RDI choice is a CSID control.

### What the sensor has to provide

| For | The bound subdev provides | Without it |
|---|---|---|
| Being found | `MEDIA_ENT_F_CAM_SENSOR` and one source pad | Not linked |
| VC and DT per stream | `get_frame_desc` on the source pad: one CSI-2 entry per stream with `stream`, `bus.csi2.vc`, `bus.csi2.dt` | RDI N captures VC N in the DT of its pad format |
| Independent start/stop | `V4L2_SUBDEV_FL_STREAMS`, an active state with routing, `enable_streams` / `disable_streams` | `s_stream` once, for the first stream and until the last |
| Controls per node | The subdev linked to the sink pad a stream is routed from has a control handler | The bound subdev's own handler on every node |
| Link frequency | `V4L2_CID_LINK_FREQ` | `link-frequencies` on the CAMSS endpoint |

d4xx provides every row when it is built with `CONFIG_VIDEO_D4XX_STREAMS`
(set by `qcom/modules/Kbuild`) and its node has no `cam-type` — see *d4xx on
this platform*. A node pinned to one stream, as on Jetson, keeps its
placeholder `get_frame_desc`, which the fork treats as absent; the fallback
then fits d4xx's streams when their `vc-id`s are 0..3, since the pad-format
rows carry the same wire data types.

### d4xx on this platform

One d4xx instance per camera, where Jetson has four. CAMSS binds one subdev
per CSIPHY, so the instance serves every stream and tells them apart by pad
and stream inside the kernel:

| Mux pad | Stream | Is | Source-pad stream | VC | DT |
|---|---|---|---|---|---|
| 1 (sink) | 0 | Depth | 0 | `vc-id` | the format's wire DT |
| 2 (sink) | 0 | Colour | 1 | `vc-id` + 1 | 〃 |
| 3 (sink) | 0 | Infrared | 2 | `vc-id` + 2 | 〃 |
| 4 (sink) | 0 | IMU | 3 | `vc-id` + 3 | 〃 |
| 1..3 (sink) | 1 | Metadata of that stream | 4, 5, 6 | as its image | `0x12` |

- **Formats** are set on the sink pad of the stream (`"DS5 mux …":1` for
  depth) or on the sensor subdev behind it. The source pad reports them: its
  stream 0, the depth format, is the nominal format of the multiplexed link.
- **Start and stop** come through `enable_streams` / `disable_streams`, one
  stream at a time. The metadata streams have nothing to start: the camera
  sends the embedded line with its image whenever metadata is on.
- **The frame descriptor** lists the seven streams, so the fork takes each
  RDI's VC and DT from it. The metadata RDIs select streams 4, 5 and 6:
  `v4l2-ctl -d <msm_csid3 subdev> -c rdi1_stream=4 -c rdi2_stream=5 -c rdi3_stream=6`.
- **Metadata** is on for depth, colour and infrared and off for the IMU, as
  every Jetson node sets it; there is no `mode0` to carry
  `embedded_metadata_height`.

### Device tree

`qcom/dts/qcs6490-rb3gen2-vision-mezz-d4xx.dtso` is an **initial** overlay for
one camera on GMSL input 1, on top of the vision-mezzanine device tree Ubuntu
ships. `build_all_qcom.sh` compiles it to `images/qcom-noble/dtbo/`.

**The tree Ubuntu boots is Qualcomm's `addons` variant** (`model` ends "addons
vision mezz platform"). It describes the cameras for Qualcomm's own driver
(`qcom,cci0/1`, `qcom,cam-sensorN`), which the image ships blacklisted, and
leaves the standard `camss` and both `cci` nodes `disabled`. So a stock board
has no camera I2C bus at all and `i2cdetect` cannot see the MAX9296A, whatever
is installed. The overlay turns `cci1` and `camss` on.

It was written without the mezzanine schematic. The node shapes and every
property the drivers parse are those of the Jetson MAX9296 overlay, and it
applies cleanly to the shipped tree with `fdtoverlay`. The board values, each
marked `BOARD` in the file:

| | Value in the file | Source |
|---|---|---|
| 1 | I2C bus `cci1_i2c1` | Vendor nodes: the four GMSL sensor slots are on `qcom,cci1`, `cci-master = <1>` |
| 2 | MAX9296A at `0x48` | Measured: it answers there (ID `0x94`), the MAX9295A at `0x40`, link locked |
| 3 | Power-down GPIO `tlmm 93`, high is on | Vendor nodes: the `gmsl` shared pin |
| 4 | CSIPHY 4, from MAX9296A port A | Vendor nodes: three GMSL slots on CSIPHY4, one on CSIPHY3. Measured: port A reaches CSIPHY4 |
| 5 | Two data lanes `0 1`, clock lane 7 | Measured: streams. The MAX9296A sends on as many lanes as the camera node's `gmsl-link/num-lanes` (2); with four declared here the CSIPHY saw no packet |
| 6 | 1.8 V I/O supply `vreg_l18b_1p8`, kept on | Vendor nodes: `cam_vio` of the GMSL slots |
| 7 | Bus rate 100 kHz, CCI clock 37.5 MHz | The camera's usual rate; the shipped 1 MHz is the IMX577's (*The CCI fork*) |
| 8 | CSIPHY rails `vreg_l10c_0p88`, `vreg_l6b_1p2` | The kernel's own `qcs6490-rb3gen2-vision-mezzanine.dts`; the shipped tree leaves them out |

The kit's IMX577 is on the same bus at `0x1a`, the address Jetson overlays give
the camera, so the camera is at `0x12` here; the overlay also disables the
IMX577 and its CSIPHY3 endpoint, because CAMSS registers the media device only
once every sensor in the tree has probed. The MAX9296 driver sets its GPIO's
level but never its direction, so the overlay drives the pin high from boot
with a pin hog.

Not in the file at all: power-over-coax enable (if the mezzanine switches it)
and the second GMSL input.

**Installing it.** The Ubuntu kernel has no `CONFIG_OF_OVERLAY`, so the overlay
is merged ahead of boot. The firmware reads one file, `combined-dtb.dtb`, from
the FAT partition `dtb_a`: the device trees of every supported board, end to
end, from which it picks by `qcom,board-id`. Merge the overlay into the board's
entry with `fdtoverlay`, rebuild the file with that entry replaced and write it
back. Keep the original: a tree that does not boot is recovered by flashing
`dtb.bin` again in download mode.

### Configuring the graph

Nothing has to be set up. When the camera binds, the fork enables its paths
(`0007`): its image streams on a full CSID, here `msm_csid0` → `msm_vfe0`
RDI0..2, and the IMU plus the three metadata streams on a lite one, `msm_csid3`
→ `msm_vfe3` RDI0..3 (logged as `CSIPHY4: 3 streams on CSID0, VFE0` and
`CSIPHY4: 4 streams on CSID3, VFE3`), and gives each node the camera's
current format. Everything else is plain V4L2 on the video node
(`0006`): `S_FMT` sets the stream's format on the camera, its CSID
source pad and its VFE line, `S_PARM` the camera's frame rate for that stream,
and `--list-formats-ext` lists the sizes and rates the camera offers:

```bash
M=/dev/media1          # the media device whose driver is qcom-camss
dev() { media-ctl -d $M -e "$1"; }      # entity name -> its /dev node

# Depth, colour, IR on msm_vfe0_video0..2; the IMU on msm_vfe3_video0
v4l2-ctl -d "$(dev msm_vfe0_video0)" --list-formats-ext
v4l2-ctl -d "$(dev msm_vfe0_video0)" --set-fmt-video=width=640,height=360,pixelformat='Z16 ' \
    --set-parm=30 --stream-mmap --stream-count=60

# Capture another stream on an RDI, e.g. stream 3 on RDI2. The control is on
# the msm_csid0 subdev node and is read when the RDI next starts.
v4l2-ctl -d "$(dev msm_csid0)" -c rdi2_stream=3
```

The `/dev/videoN` numbers follow probe order (depth is `/dev/video0` on
`fw-rb3-1` today), so look nodes up by entity name, or use the
`/dev/video-rs-*` links. Three things to know:

- **A fourcc is four characters**: `'Z16 '`, with the space.
- **Depth and IR must use the same resolution.** The camera sends them from one
  stereo pipeline; a mismatch gave no IR frames and stalled the other streams.
  USB refuses it at commit, GMSL does not check.
- **The shared CSIPHY and CSID sinks need no format.** Their links carry every
  stream of the camera, so they are not validated; each stream is validated on
  its own CSID source pad and VFE line. Setting a CSID sink still resets all
  its source pads, so leave it alone.

The three metadata streams come up the same way (`0007`): CSIPHY4 also feeds
the lite `msm_csid3`, whose RDI1..3 capture streams 4, 5 and 6 (`rdiN_stream`,
set at bind) into `msm_vfe3_meta1..3`, beside the IMU on RDI0. Each buffer is the camera's 68-byte embedded line
(80 with padding): a 16-byte header (length `0x44`, UVC flags, timestamps,
frame counter), then the record and a CRC32 over bytes 16..63. Depth and IR
carry record `0x80010000`, colour `0x80010001`; colour's flags byte is
`0x8c`/`0x8d` (no end-of-frame bit), depth's and IR's `0x8e`/`0x8f`. A metadata
node delivers only while its image streams, since the camera sends the line
with its image:

```bash
v4l2-ctl -d "$(dev msm_vfe3_meta1)" --stream-mmap --stream-count=60 --stream-to=depth_md.raw
```

Open a video node only after its links are set: that is when it takes its
controls.

### Viewing a stream live

To grab one frame as a PNG, the `utilities/v4l2_capture` tools work on these
nodes as on Jetson (they use the multi-planar buffer type a CAMSS node
offers); the D4xx colour stream is `--mode yuyv`:

```bash
cd utilities/v4l2_capture
python3 depth_capture.py -W 848 -H 480 --png depth.png
python3 ir_capture.py --mode y8 -W 848 -H 480 --png ir.png
python3 color_capture.py --mode yuyv -W 1280 -H 720 --png color.png
```

For a live view, GStreamer's `v4l2src` works with the nodes as they are. On
the board's desktop, or over `ssh -X` with `ximagesink` in place of
`autovideosink`:

```bash
node() { media-ctl -d /dev/media1 -e "$1"; }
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

Depth is in millimetres, so as 16-bit grey it shows nearly black;
`format=gray16-be` swaps the bytes and shows the scene as bands every 256 mm.
`capssetter` instead of `rawvideoparse` streams too, but warns on every frame.

### Which video node carries which stream

A stream reaches a node through the CSID path it is routed to, so the node is
named after the VFE line, not after the stream. With the layout above:

| Stream | Is | CSID path | Video node (entity name) |
|---|---|---|---|
| 0 | Depth | `msm_csid0` RDI0 | `msm_vfe0_video0` |
| 1 | Colour | `msm_csid0` RDI1 | `msm_vfe0_video1` |
| 2 | Infrared | `msm_csid0` RDI2 | `msm_vfe0_video2` |
| 3 | IMU | `msm_csid3` RDI0 | `msm_vfe3_video0` |
| 4 | Depth metadata | `msm_csid3` RDI1 | `msm_vfe3_meta1` |
| 5 | Colour metadata | `msm_csid3` RDI2 | `msm_vfe3_meta2` |
| 6 | Infrared metadata | `msm_csid3` RDI3 | `msm_vfe3_meta3` |

Unlike Jetson, the `/dev/videoN` numbers do not follow the camera. CAMSS
registers an image node and a metadata node for every RDI line of every VFE
(34 nodes on this SoC), VFE by VFE, whether a camera uses them or not, and
other drivers on the board register video devices too. A node is identified
by its entity name (`media-ctl -p`, or `/sys/class/video4linux/videoN/name`).
The `/dev/video-rs-depth-0`, `-depth-md-0`, … names librealsense looks for
are udev symlinks, created here as on Jetson by librealsense's `rs-enum.sh`
(next section).

### The `/dev/video-rs-*` names

librealsense finds a MIPI camera through `/dev/video-rs-<sensor>[-md]-<N>` and
`/dev/d4xx-dfu-<N>`, which its `rs-enum.sh` creates from a udev rule. The
CAMSS support for both is on the librealsense branch
`feature/RSDEV-15171_camss-rs-enum` (not yet upstream): the rule runs the script
when the CAMSS media device appears, by which time the camera's paths are set
(`0007`), and the script follows each enabled path from its node back
to the sensor. The `rdiN_stream` control of the path's CSID names the stream
(d4xx: depth, color, ir, imu 0..3, their metadata 4..6), and cameras are
numbered by I2C address, which also names the DFU node. On `fw-rb3-1`:

```
mipi  0  depth  Streaming  /dev/video0   /dev/video-rs-depth-0
mipi  0  depth  Metadata   /dev/video23  /dev/video-rs-depth-md-0
mipi  0  color  Streaming  /dev/video1   /dev/video-rs-color-0
mipi  0  color  Metadata   /dev/video24  /dev/video-rs-color-md-0
mipi  0  ir     Streaming  /dev/video2   /dev/video-rs-ir-0
mipi  0  ir     Metadata   /dev/video25  /dev/video-rs-ir-md-0
mipi  0  imu    Streaming  /dev/video18  /dev/video-rs-imu-0
 i2c  0  d4xx   Firmware   /dev/d4xx-dfu-17-0012  /dev/d4xx-dfu-0
```

The Tegra branch's format heuristics do not fit CAMSS: the depth node defaults
to `UYVY` and the IMU line is 48 bytes, not 64.

librealsense 2.60 built on the board from that branch (V4L2 backend, the
default) finds the camera and streams through those names: `rs-enumerate-devices`
lists the D457, and one pipeline with depth `Z16`, colour `RGB8` and IR `Y8` at
848x480, 30 fps, plus accel and gyro, delivers every stream, each image frame
with its frame counter and sensor timestamp. `realsense-viewer` lists it on
every launch.

### Limits of the fork

- **Seven nodes cost a camera two CSID/VFE pairs, one full and one lite**
  (`0007`): images on the full VFE's three RDIs, where its ISP path could
  later take one, the rest on the lite VFE's four. The SoC has three full and
  two lite pairs, so two cameras fit (VFE0 + VFE3, VFE1 + VFE4); a third finds
  no lite pair, and its IMU and metadata go to the last full one. This CAMSS
  has no ISP (PIX) path on sc7280: every line is an RDI.
- **Two CSIDs on one CSIPHY is taken from the vendor driver, not seen
  working.** Qualcomm's driver points two CSIDs at one sensor for dual-IFE;
  CAMSS has never done it, and this board is where it gets proven.
- **`bytesused` is the full buffer**, as on Jetson, for variable-length frames.
- **BGGR10P stride.** The D401 passthrough line is 1612 bytes for 1288 pixels;
  the node reports 1616 (CAMSS aligns lines to 16), while the RDI writes the
  bytes as they arrive.
- **No compressed carriers.** The H.264 and JPEG rows need carrier geometry
  the video node does not have.
- **Only gen2 CSIDs** (sc7280 among them) configure one RDI at a time. Other
  revisions keep the stock behaviour of configuring all linked RDIs together.
- **Metadata nodes exist only on 17x VFEs** (sc7280 among them); the other VFE
  hardware files assume one node per line.
- **Each stream loses its first frame** (`0005`): the RDI opens after the first
  frame end it sees. A metadata node started before its image stream waits
  500 ms for one, then opens anyway.

## Porting shims

`qcom/compat-include/` holds three headers:

- `nvidia/conftest.h` — NVIDIA generates this by probing the kernel; we decide
  the two macros the SerDes sources use from `LINUX_VERSION_CODE`.
- `media/camera_common.h` — the SerDes sources reference no symbol *declared*
  by NVIDIA's version; what they use is its transitive includes, so this shim
  is just that include subset. Widen it only for a symbol genuinely declared
  there.
- `media/rs-formats.h` — the RealSense private media-bus codes and the two
  fourccs 6.8 lacks (Y16I, RW16, RSVL), force-included into both module trees.
  **This replaces the kernel UAPI patch**: Z16, Y8I, Y12I, GREY and SGRBG16
  are in 6.8, and librealsense takes its fourccs from its own headers.

The only driver-source change this port needed is the `msleep_range()` guard in
`d4xx_main.c`: an NVIDIA `camera_common.h` helper, now defined whenever that
header is absent rather than only in the 5.15.136–147 window.

## Known gaps

1. **Byte order of Y8I is unchecked.** Depth, colour and Y8I ride the YUV422
   8-bit data type, and an RDI stores the payload as it arrives. Depth (Z16
   little-endian) and colour (YUYV) come out right; Y8I has not been looked at.
2. The build emits one `-Wunused-function` for `ds5_ctrl_driver_owned()`: the
   descriptor control-sync block is under `CONFIG_TEGRA_CAMERA_PLATFORM`, so
   off-Tegra its only caller vanishes. Controls re-syncing after a DFU is
   therefore Jetson-only for now.

## Layout

```
setup_workspace_qcom.sh        fetch Ubuntu kernel source + donor + toolchain
apply_patches_qcom.sh          stage the out-of-tree module trees
build_all_qcom.sh              compile gate + DKMS .debs
scripts/setup-common-qcom      series table, pinned kernel version, toolchain
qcom/modules/Kbuild            d4xx + SerDes out-of-tree wiring
qcom/modules/camss.Kbuild      CAMSS fork out-of-tree wiring
qcom/modules/cci.Kbuild        CCI fork out-of-tree wiring
qcom/modules/cci.initramfs-hook  puts the CCI fork in the initramfs
qcom/compat-include/           off-Tegra shims + RealSense private formats
qcom/noble/camss/*.patch       CAMSS fork patches, applied in order
qcom/noble/cci/*.patch         CCI fork patches, applied in order
qcom/dts/*.dtso                device-tree overlays for the RB3 vision kit
```

---
name: rb3-deploy
description: Build the RealSense GMSL driver for the Qualcomm RB3 Gen 2 (Ubuntu 24.04, QCS6490) and deploy it to a running board - setup/apply/build_all_qcom, copy and install the three DKMS packages, select the device-tree overlay with realsense-dtb-apply, reboot, and verify the modules, the cameras and streaming. Use when the user asks to build for the RB3/Qualcomm/QCOM, deploy or install the driver on an RB3 (e.g. fw-rb3-1, fw-rb3-2), update the driver there, or switch its camera overlay.
---

# Build and deploy the driver on an RB3 Gen 2

**Abstract:** the host build makes three DKMS `.deb` packages; the board compiles the modules itself against
its `linux-headers-qcom`. Deploying is: install the packages, pick the overlay once, reboot, verify.
`scripts/rb3_deploy.sh` does the whole board half in one command and ends with `scripts/rb3_verify.sh`.
A new-from-box board needs the `rb3-first-install` skill first.

Run every command below **from the repository root** (the worktree's root when working in one): the paths
are relative to it.

## Board prerequisites

- Ubuntu 24.04 image `x16` (kernel `6.8.0-1090-qcom`), `dkms` and `linux-headers-qcom` installed, the kernel
  packages on `apt-mark hold`, SSH key login and **passwordless sudo** for the deploying user (the scripts
  use `sudo -n`). `rb3-first-install` leaves a board in that state; `rb3_deploy.sh` checks it first and
  installs `v4l-utils`, which a fresh image lacks.
- Lab boards (`ssh administrator@<board>`, reboots allowed with `sudo -n systemctl reboot`):

  | Board | GMSL input 1 | GMSL input 2 | Overlay |
  |---|---|---|---|
  | `fw-rb3-1` | D457, FW 5.17.6.14 | D401, FW 5.17.6.13 | `qcs6490-rb3gen2-vision-mezz-d4xx-cams-0-1` |
  | `fw-rb3-2` | D457, FW 5.17.3.15 | unknown: ask the user | `qcs6490-rb3gen2-vision-mezz-d4xx` |

## 1. Build (host)

Host packages (x86-64 Ubuntu), once:
```bash
sudo apt install -y build-essential bc wget flex bison curl libssl-dev xxd \
                    python3 rsync kmod cpio dpkg-dev device-tree-compiler
```
Then:
```bash
./setup_workspace_qcom.sh noble       # once per workspace: downloads the Ubuntu kernel source and a toolchain
./apply_patches_qcom.sh noble         # resets and re-stages every time: idempotent
./build_all_qcom.sh noble
```
- `setup_workspace_qcom.sh` is a no-op once `sources_qcom_noble/` exists; on a clean workspace it needs
  internet access (its time is not measured here). With the workspace set up, apply and build take well
  under a minute.
- Outputs: the three packages in `images/qcom-noble/dkms/`, and the overlays in `images/qcom-noble/dtbo/`.
  The deploy needs only the packages: `realsense-d4xx` carries the overlays and `realsense-dtb-apply`. The
  `dtbo/` copies are for reading or for `fdtoverlay` checks on the host.
- `dkms/` keeps every older build beside the new one (1.0.8.x … 1.0.9.x). The deploy script takes the newest
  of each package by version; check the `packages:` line it prints is the build you meant.
- The host build is a **compile gate only** (arm64 `defconfig`), and the modules that ship are compiled on
  the board. So its `modpost` warnings (`Module.symvers is missing`, `"regulator_enable" … undefined!`
  and similar) are expected. The compiler warnings expected in the build are `hw_ops`/`vfe` unused in CAMSS
  and `ds5_ctrl_driver_owned` unused. Any other compiler warning or error is real.
- After changing a CAMSS or CCI patch, check every stage compiles (CLAUDE.md, *Qualcomm build*), not only the
  last.

**Before deploying a driver change to a rig, have the diff since the build the rig runs reviewed for
crashes**: start an agent of type `linux-code-reviewer` on that diff (an oops on the board costs a power
cycle). The board's build is `ssh <board> dkms status -m realsense-d4xx` (or `/sys/module/d4xx/version`);
development builds share a version, so ask the user which commit the board runs when they do. An agent
that cannot start agents itself says so to its caller and goes on.

## 2. Deploy (one command, about 3 minutes)

```bash
.claude/skills/rb3-deploy/scripts/rb3_deploy.sh administrator@<board> images/qcom-noble/dkms [overlay]
```
It blocks until the end and prints one `==` line per step:
1. **preflight:** key login and `sudo -n`, the headers of the running kernel, and `v4l-utils` (installed if
   missing);
2. **copy** the newest three packages to `~/rb3-deploy/` on the board;
3. **install** with `apt-get install --reinstall` (a development build keeps its version, so a plain install
   would skip it). DKMS compiles the three modules on the board, about 1 to 2 minutes. Then it checks DKMS
   installed all three;
4. **overlay**, only if named: `realsense-dtb-apply` merges it into the boot firmware's device tree on the
   `dtb_a` flash partition. It keeps the stock tree in `/var/lib/realsense/dtb/`, and `--restore` puts that
   back. It takes effect at the next boot;
5. **reboot**, waiting for SSH (up to ~7 min; usually back in about 1);
6. **verify** (below), then prints the total time. Its exit code is the verify's.

Overlays (`realsense-dtb-apply --list` on the board):

| Overlay | Cameras it describes |
|---|---|
| `qcs6490-rb3gen2-vision-mezz-d4xx` | one, GMSL input 1 (`17-0012`) |
| `qcs6490-rb3gen2-vision-mezz-d4xx-cams-0-1` | one on each input (`17-0012`, `17-0013`) |

- **Choosing the overlay:** the one-camera overlay never looks at input 2. Which inputs have cameras is
  physical cabling: ask the user. The two-camera overlay with input 2 empty is not tested. A new board
  starts with the one-camera overlay.
- **When to name one:** `ssh <board> sudo realsense-dtb-apply --status` shows the selected overlay
  (`next boot:`). Name one only when that is not the overlay you want (a new board shows none); otherwise
  leave it out, since the selection stays across driver and kernel updates.
- **A hand-merged tree is refused** until the stock `combined-dtb.dtb` is given once:
  `sudo realsense-dtb-apply <overlay> --original <file>`.

## 3. Verify

`rb3_verify.sh` runs on the board. To re-run it alone: `ssh <board> 'bash -s' < .claude/skills/rb3-deploy/scripts/rb3_verify.sh`.
It checks:
- every module's loaded `srcversion` equals the installed DKMS one (`d4xx`, `max9295`, `max9296`,
  `qcom_camss`, `i2c_qcom_cci`). A mismatch means the stock module loaded (for CCI: the initramfs copy).
  The SerDes modules print no version, which is normal;
- which overlay booted and what the next boot will load;
- the cameras on I2C bus 17 with their FW, and no probe, I2C or IOMMU error in the log. The driver does not
  log the model: its line says `D4XX Sensor: ANY` (the node serves every stream). `rs-enumerate-devices -s`
  names the models when librealsense is installed (the verify prints it then); otherwise ask the user;
- **30 depth frames per camera.** It uses librealsense's `/dev/video-rs-depth-N` when its `rs-enum.sh` made
  them; otherwise it uses the CAMSS depth node, `msm_vfeN_video0`, found by entity name.

It ends with one of:
- `VERIFY_OK` (exit 0): every camera streamed;
- `VERIFY_INCOMPLETE` (exit 2): nothing could be streamed, though nothing failed;
- `VERIFY_FAIL` (exit 1).

A healthy one-camera board (`fw-rb3-2`):
```
d4xx cameras: 17-0012
  [   19.247885] d4xx 17-0012: D4XX Sensor: ANY, firmware build: 5.17.3.15
  [   19.263975] qcom-camss acb3000.camss: CSIPHY4: 3 streams on CSID0, VFE0
  [   19.264217] qcom-camss acb3000.camss: CSIPHY4: 4 streams on CSID3, VFE3
camera 17-0012: FW 5.17.3.15
ok: depth on msm_vfe0_video0 (/dev/video0) 30/30
VERIFY_OK
```
- **CAMSS lines:** each camera gets two. `3 streams` on a full CSID/VFE (0..2) carries depth, colour and IR.
  `4 streams` on a lite one (3..4) carries the IMU and the three metadata streams. With two cameras the
  first gets VFE0 + VFE3 and the second VFE1 + VFE4, in the order they bind, which is not fixed. The
  two-camera board also prints `serializer at 0x40` / `0x41` for links A and B.
- **Camera FW:** any 5.17.x streams. `format descriptors not provided by camera, using built-in tables` in
  the log is normal for FW without the format descriptor. Updating camera FW is not part of a deploy.

Deeper checks after a CAMSS or SerDes change: both cameras streaming together with metadata, a stream
restarted beside a running one, and a soak (`soak-watch` skill).

## Rules on the board

- **Never `rmmod`** d4xx, the SerDes modules or CAMSS on a running board: reboot.
- **Never read or write CSID/VFE registers from userspace** (`/dev/mem`) unless a stream on that block is
  running: an access to an unclocked block resets the board.
- **Camera registers from userspace:** one write-then-read `i2ctransfer`, the 16-bit address low byte first
  (the reverse of the SerDes parts) and exactly the register's 2 bytes, as d4xx reads them:
  `sudo i2ctransfer -f -y 17 w2@0x12 0x10 0x03 r2` reads `DS5_DEVICE_TYPE`. A longer read can hang the
  camera. `i2cdetect -r -y 17` is harmless: it skips the addresses a driver owns (shown `UU`).
- A stream that stalls after a restart, or an IOMMU fault, is a CAMSS bug, not a deploy problem: keep the
  log (`sudo dmesg`) and see CLAUDE.md's CAMSS notes.

## Failure modes

| Symptom | Cause | Action |
|---|---|---|
| `no SSH key login or passwordless sudo` | Board not set up | `rb3-first-install` step 6 |
| `no headers for its running kernel` | Kernel upgraded past the held headers, or headers never installed | `sudo apt install linux-headers-qcom dkms`; keep the kernel packages held |
| `install failed` | DKMS build error, or `apt` lacking packages | `~/rb3-deploy/install.log`, `/var/lib/dkms/<pkg>/<ver>/build/make.log`; `sudo apt update` on a fresh image |
| `srcversion` mismatch on `i2c_qcom_cci` | Stock module from the initramfs | `sudo update-initramfs -u` and reboot (the package's hook does this on install) |
| No camera, `ser device not found` | GMSL link not up: cable, camera power, or no camera on that input | Check the cables; reboot |
| No camera bus at all (`17-*` missing) | Stock device tree booted | `sudo realsense-dtb-apply --status`, apply the overlay, reboot |
| Fewer cameras than cabled | One-camera overlay on a two-camera board | Deploy with `…-cams-0-1` |
| `VERIFY_INCOMPLETE` | No depth node found (CAMSS placed no camera) | Read the CAMSS lines in the log |
| Board not back after the reboot | Device tree or boot problem | Its UART (115200, `rb3-first-install`); if the tree is bad, `sudo realsense-dtb-apply --restore` from a shell, else re-flash `dtb.bin` with `rb3-first-install` |

## Related
- `rb3-first-install` - flash a new board and get it to this skill's prerequisites.
- `soak-watch` - long stability runs on the board.
- `README_RB3.md` (the same steps for users) and `docs/qcom-rb3-port.md` (how the port works).

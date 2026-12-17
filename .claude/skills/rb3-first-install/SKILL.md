---
name: rb3-first-install
description: Bring up a new-from-box Qualcomm RB3 Gen 2 Vision Kit (QCS6490) for the RealSense GMSL driver - download and verify Canonical's Ubuntu 24.04 image, flash it with QDL from any Linux host the board is cabled to, check the board identity (CDT), do the first-boot setup over the debug UART, then hand over to rb3-deploy. Use when the user has a new or wiped RB3, asks to flash / reflash / re-image an RB3, or set up an RB3 from scratch.
---

# First installation of an RB3 Gen 2 (from the box to a camera)

**Abstract:** the RB3 is flashed over USB from a Linux host, not from the board: any x86-64 Linux machine we
can log in to and cable the board to. Download and
verify Canonical's Ubuntu 24.04 `x16` set, assemble one flash folder, flash it with Qualcomm's QDL while the
board is in download mode, confirm the board-identity (CDT) sector, then log in on the debug UART and make
the board reachable over SSH. The driver install that follows is the `rb3-deploy` skill.

Done this way for `fw-rb3-1` on 2026-12-15 (from `rs-nuc01`, which has nothing special): 30 partitions, 9.6 GiB, 1 min 52 s, CDT matched,
the board booted Ubuntu.

## Before starting

- **The flashing host:** any Linux machine we can log in to (SSH, sudo for QDL) and cable the board to: the
  board's download (USB-C) port, and for first boot its debug UART (a USB serial adapter, 115200 8N1,
  `/dev/ttyACM0` or `/dev/ttyUSB0`). It needs ~25 GB free, internet access for the downloads, `curl xz unzip
  sha256sum`, and `python3-serial` for the UART helper. The prebuilt QDL is x86-64 for Ubuntu 22.04 or newer;
  on another host build QDL from its source (`github.com/qualcomm/qdl`). Check the space first:
  `df -h ~` and `nproc` on the host.
- **Ask the user which host the board is cabled to** (it is a physical connection). If the host is on a lab
  page (FW-Lab / SW-Lab Sharing), claim it there first, by hand or with a `lab-machine` skill if your setup
  has one (it is not in this repo), and connect only once the claim is yours. Keep every file in
  `~/work/<user>` on it, and release it at the end.
- **Network:** plug the board into a lab-network port. The bench switch's MikroTik port hands out a
  `192.168.88.x` address the lab cannot reach.
- Which image: the driver was checked on build `x16` (2026-10-23, kernel `6.8.0-1090-qcom`). The scripts
  default to it; a newer build needs `RB3_IMAGE_URL`, `RB3_IMAGE`, `RB3_FW_URL`, `RB3_FW_ARCHIVE` (and the
  driver re-checked on its kernel).

## Steps

The scripts are in this skill's `scripts/` folder. Copy them to a work folder on the host, `$W/scripts/`
(`W=~/work/<user>` on a lab machine, any folder with the space elsewhere).

1. **Download and verify** on the flashing host (~3 GB at about 3 MB/s, ~15 min; run detached and watch
   `fetch.log`). Nothing is pre-staged anywhere: the script fetches every file from its public source,
   which any host with internet access reaches:

   | File | Source (override) |
   |---|---|
   | Ubuntu image, `dtb.bin`, `rawprogram0.xml`, `SHA256SUMS`, `…-rb3gen2.yaml` | Canonical, `people.canonical.com/~platform/images/qualcomm-iot/ubuntu-24.04/ubuntu-24.04-x16/ubuntu-desktop-24.04/` (`RB3_IMAGE_URL`, `RB3_IMAGE`) |
   | Boot firmware archive (`…QCS6490-nhlos-bins.tar.gz`) | Qualcomm on codelinaro, `artifacts.codelinaro.org/…/ubuntu-fw/QCM6490/QLI.1.8-Ver.1.1/` (`RB3_FW_URL`) |
   | Vision-kit CDT (`rb3gen2-vision-kit.zip`) | Qualcomm on codelinaro, `artifacts.codelinaro.org/…/QCS6490/cdt/` (`RB3_CDT_URL`) |

   The full URLs are at the top of `scripts/nuc_fetch.sh`.

   ```bash
   nohup bash $W/scripts/nuc_fetch.sh $W/rb3-x16/dl > $W/rb3-x16/fetch.log 2>&1 &
   ```
   It must end `DONE rc=0`: every file matches Canonical's `SHA256SUMS`, and the firmware archive's checksum
   appears in the image's `…-rb3gen2.yaml` recipe. Qualcomm's own download links return NoSuchKey/403; use
   the Canonical and codelinaro URLs the script has.
2. **QDL**: the prebuilt binary from the `qualcomm/qdl` GitHub releases (v2.9.1 was used):
   ```bash
   mkdir -p $W/tools/qdl-v2.9.1 && cd $W/tools/qdl-v2.9.1
   curl -sSLO https://github.com/qualcomm/qdl/releases/download/v2.9.1/qdl-binary-ubuntu-22-x64-v2.9.1.zip
   unzip -o qdl-binary-ubuntu-22-x64-v2.9.1.zip && chmod +x qdl-binary-ubuntu-22-x64/qdl
   QDL=$W/tools/qdl-v2.9.1/qdl-binary-ubuntu-22-x64/qdl
   ```
3. **Assemble the flash folder** and dry-run QDL on it:
   ```bash
   bash $W/scripts/nuc_prep.sh $W/rb3-x16            # unpack firmware, CDT, image -> rb3-x16/flash
   bash $W/scripts/nuc_layout.sh $W/rb3-x16 $QDL     # boot firmware + partition_ufs files, dry run
   ```
   `nuc_layout.sh` must report no `MISSING` file and both dry runs must succeed.
4. **Download mode:** power the board off, hold `F_DL`, power it on, release. The host must show
   `05c6:9008` in `lsusb` (`sudo $QDL list` names it). If QDL cannot open it, stop `ModemManager`.
5. **Flash** (dry run first, then for real, detached, ~2 min):
   ```bash
   bash $W/scripts/nuc_flash.sh $W/rb3-x16 $QDL --dry-run
   nohup bash $W/scripts/nuc_flash.sh $W/rb3-x16 $QDL > $W/rb3-x16/flash.log 2>&1 &
   ```
   Check `flash.log` for `flashed 30 partitions`, `QDL_RC=0`, `CDT_MATCH` and `FLASH_DONE rc=0`; the board
   leaves download mode and boots. The flash reads the CDT sector back after writing: `CDT_MATCH` means the
   board identity is the vision kit's. (A dry run reads zeros there and says `CDT_DIFFERS`; that is expected.)
   On a real `CDT_DIFFERS`, flash the kit's CDT, then flash the image again:
   ```bash
   cd $W/rb3-x16/cdt && sudo $QDL --storage ufs prog_firehose_ddr.elf rawprogram3.xml patch3.xml
   ```
6. **First boot over the UART.** `scripts/uart.py <dev> <listen-seconds> [line]...` listens, sends each line
   and prints the replies:
   ```bash
   sudo python3 $W/scripts/uart.py /dev/ttyACM0 4 ''          # expect "ubuntu login:"
   ```
   The UART is whichever `/dev/ttyACM*`/`ttyUSB*` appeared when it was plugged in (`ls -l /dev/serial/by-id/`);
   leave other devices' ports alone. For the interactive login, pyserial's terminal needs nothing installed
   (exit with `Ctrl+]`):
   ```bash
   ssh -t <user>@<host> sudo python3 -m serial.tools.miniterm /dev/ttyACM0 115200
   ```
   Typing passwords on the UART is the user's job: give them the `miniterm` line above and the commands
   below, and wait for them. On the board, as `ubuntu` (the first login forces a new password):
   ```bash
   # the lab account (adduser asks for its password; the other questions can stay empty)
   sudo adduser administrator
   sudo usermod -aG sudo,video,plugdev administrator
   echo "administrator ALL=(ALL) NOPASSWD:ALL" | sudo tee /etc/sudoers.d/90-administrator
   # name it (every fresh image is "ubuntu"), get SSH and DKMS, keep the kernel DKMS builds against
   sudo hostnamectl set-hostname <name>                                 # e.g. fw-rb3-2
   sudo apt update
   sudo apt install -y openssh-server dkms v4l-utils
   sudo apt-mark hold linux-qcom linux-image-qcom linux-headers-qcom   # unattended kernel updates off
   ip -br a                                                             # the address, until DNS knows the name
   ```
   Then from the lab, as the user: `ssh-copy-id administrator@<name>` (it asks the new password once), so
   scripts log in by key. Everything after this runs over SSH as `administrator`.
7. **Check** from the lab: `ssh -o BatchMode=yes administrator@<name>` works, `sudo -n true` succeeds, `uname -r` is the image's kernel (`6.8.0-1090-qcom`
   for x16), `dpkg -l linux-headers-qcom dkms` shows both installed.
8. **Install the driver** with the `rb3-deploy` skill. The stock tree has no camera bus at all until an overlay
   is applied, so no camera appears before that.
9. **Clean up the host:** delete what the flash left there (about 9 GB: `$W/rb3-x16`, `$W/tools/qdl-v2.9.1`,
   `$W/scripts`) unless the user wants another board flashed from it soon. Nothing is kept on any host
   between boards: the next flash downloads again (step 1). Then release the host on its lab page if it was
   claimed.

## Failure modes

| Symptom | Cause | Action |
|---|---|---|
| No `05c6:9008` | `F_DL` not held at power-on, or a charge-only cable | Power-cycle holding `F_DL`; use the cable that enumerates |
| No USB event at all on the host (`dmesg` silent), UART silent | The host port, not the board: a direct port on `vtglnx194` stayed silent, the same cable through a hub enumerated at once | Try another host port or a USB hub |
| UART shows garbage | Port not at 115200 | `stty -F <dev> 115200 raw -echo` before reading, or use `uart.py` / `miniterm` |
| `FW_SHA_MISMATCH` | Firmware archive not the one the image's recipe names | Do not flash; use the archive the `…-rb3gen2.yaml` lists |
| QDL `MISSING` / partition errors | Flash folder incomplete | Rerun `nuc_prep.sh` and `nuc_layout.sh`. `nuc_layout.sh` deletes the firmware archive's `patch0.xml`; the flash that worked ran without it |
| Boots, no network | Bench MikroTik port | Move the cable to a lab port |
| A tree that does not boot after `realsense-dtb-apply` | Merged device tree | Re-flash `dtb.bin` in download mode, or the whole set |

## Related
- `rb3-deploy` - build the driver and install it on a running RB3.
- `README_RB3.md` (flashing and install, for users) and `docs/qcom-rb3-port.md` (how the port works).

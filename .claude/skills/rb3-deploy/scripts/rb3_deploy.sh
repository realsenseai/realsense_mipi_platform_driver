#!/bin/bash
# rb3_deploy.sh <user@board> <dkms .deb dir> [overlay]: install the three RealSense DKMS
# packages on an RB3, optionally apply a device-tree overlay, reboot, and verify.
# Needs SSH key login and passwordless sudo on the board.
set -u
# All in one function, read before it runs: editing this file mid-run cannot break the run
main() {
B=${1:?usage: rb3_deploy.sh <user@board> <deb dir> [overlay]}
D=${2:?usage: rb3_deploy.sh <user@board> <deb dir> [overlay]}
OV=${3:-}
HERE=$(cd "$(dirname "$0")" && pwd)
SSH="ssh -o BatchMode=yes -o ConnectTimeout=10"
T0=$(date +%s)

echo "== preflight"
$SSH "$B" 'sudo -n true' || { echo "no SSH key login or passwordless sudo on $B (rb3-first-install step 6)"; return 1; }
$SSH "$B" 'dpkg -s linux-headers-$(uname -r) >/dev/null 2>&1' || {
    echo "$B has no headers for its running kernel: sudo apt install linux-headers-qcom dkms"; return 1; }
# v4l2-ctl and media-ctl are not on a fresh image
$SSH "$B" 'command -v v4l2-ctl >/dev/null ||
    sudo -n apt-get install -y v4l-utils >/dev/null' || { echo "could not install v4l-utils (sudo apt update?)"; return 1; }

# The newest of each package: a build folder keeps the older versions
debs=""
for p in realsense-cci realsense-camss realsense-d4xx; do
    f=$(ls "$D"/${p}-dkms_*_all.deb 2>/dev/null | sort -V | tail -1)
    [ -n "$f" ] || { echo "no ${p}-dkms .deb in $D"; return 1; }
    debs="$debs $f"
done
echo "packages:$(for f in $debs; do printf ' %s' "$(basename "$f")"; done)"

echo "== copy"
$SSH "$B" 'rm -rf ~/rb3-deploy && mkdir -p ~/rb3-deploy' || return 1
scp -q -o BatchMode=yes $debs "$B":rb3-deploy/ || return 1

echo "== install (DKMS builds on the board: a few minutes)"
$SSH "$B" 'cd ~/rb3-deploy && sudo -n apt-get install -y --reinstall --allow-downgrades ./realsense-*.deb > install.log 2>&1; rc=$?;
    tail -3 install.log; dkms status | grep realsense; exit $rc' || { echo "install failed: see ~/rb3-deploy/install.log on the board"; return 1; }
for p in realsense-d4xx realsense-camss realsense-cci; do
    $SSH "$B" "dkms status -m $p | grep -q installed" || { echo "DKMS did not install $p: /var/lib/dkms/$p/*/build/make.log"; return 1; }
done

if [ -n "$OV" ]; then
    echo "== overlay $OV"
    $SSH "$B" "sudo -n realsense-dtb-apply $OV" || {
        echo "overlay not applied; a hand-merged tree needs --original <stock combined-dtb.dtb>"; return 1; }
fi

echo "== reboot"
$SSH "$B" 'sudo -n systemctl reboot' 2>/dev/null
sleep 30
for i in $(seq 1 40); do
    $SSH "$B" true 2>/dev/null && break
    sleep 10
done
$SSH "$B" true || { echo "board not back after the reboot: check its UART"; return 1; }
sleep 20    # modules and CAMSS bind after SSH comes up

echo "== verify"
$SSH "$B" 'bash -s' < "$HERE/rb3_verify.sh"
rc=$?
echo "deploy took $(( ($(date +%s) - T0) / 60 )) min $(( ($(date +%s) - T0) % 60 )) s"
return $rc
}
main "$@"

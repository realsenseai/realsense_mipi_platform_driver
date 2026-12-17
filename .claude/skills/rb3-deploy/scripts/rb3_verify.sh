#!/bin/bash
# rb3_verify.sh: run on the RB3 after a boot. Prints one line per check and ends VERIFY_OK
# (every camera streamed), VERIFY_INCOMPLETE (no stream could be tested) or VERIFY_FAIL.
# Needs passwordless sudo and v4l-utils (rb3_deploy.sh installs it).
fail=0
bad() { echo "FAIL: $*"; fail=1; }

echo "kernel $(uname -r)"
for m in d4xx max9295 max9296 qcom_camss i2c_qcom_cci; do
    l=$(cat /sys/module/$m/srcversion 2>/dev/null); i=$(modinfo -F srcversion $m 2>/dev/null)
    if [ -z "$l" ]; then bad "$m not loaded"
    elif [ "$l" != "$i" ]; then bad "$m loaded $l is not the installed $i (stock module loaded?)"
    else echo "ok: $m $(cat /sys/module/$m/version 2>/dev/null) ($l)"; fi
done

echo "overlay: $(tr -d '\0' < /proc/device-tree/realsense,overlay 2>/dev/null || echo none)"
sudo -n realsense-dtb-apply --status 2>&1 | sed 's/^/  /'

cams=$(ls -d /sys/bus/i2c/drivers/d4xx/17-00* 2>/dev/null | xargs -rn1 basename | tr '\n' ' ')
echo "d4xx cameras: ${cams:-none}"
[ -n "$cams" ] || bad "no camera probed"
sudo -n dmesg | grep -aE "serializer at 0x|D4XX Sensor|ds5_probe: driver version|CSIPHY[0-9]: " | sed 's/^/  /'
# The driver does not log the model; librealsense names it when installed
for c in $cams; do
    echo "camera $c: FW $(sudo -n dmesg | grep -a "d4xx $c: D4XX Sensor" | tail -1 | sed 's/.*firmware build: //')"
done
command -v rs-enumerate-devices >/dev/null && timeout 30 rs-enumerate-devices -s 2>/dev/null | sed 's/^/  /'
errs=$(sudo -n dmesg | grep -aciE "probe failed|ser device not found|i2c write failed|context fault|Call trace")
[ "$errs" = 0 ] && echo "ok: no probe/I2C/IOMMU errors in the log" || bad "$errs probe/I2C/IOMMU error lines in the log"

# Depth of each camera: by librealsense's /dev/video-rs-depth-N names if rs-enum.sh made them,
# else node 0 of each full VFE (VFE0..2) CAMSS placed a camera on, found by entity name
streamed=0
frames() { timeout 15 v4l2-ctl -d "$1" --stream-mmap --stream-count=30 2>&1 | tr -cd '<' | wc -c; }
if ls /dev/video-rs-depth-* > /dev/null 2>&1; then
    for d in /dev/video-rs-depth-[0-9]; do
        n=$(frames $d); streamed=$((streamed + 1))
        [ "$n" = 30 ] && echo "ok: $(basename $d) 30/30" || bad "$(basename $d) $n/30"
    done
else
    M=$(for m in /dev/media*; do media-ctl -d $m -p 2>/dev/null | grep -q "^driver *qcom-camss" && echo $m; done)
    for v in $(sudo -n dmesg | grep -ao "streams on CSID[0-9], VFE[012]$" | grep -o "[012]$" | sort -u); do
        d=$(media-ctl -d "$M" -e msm_vfe${v}_video0 2>/dev/null)
        n=$(frames "$d"); streamed=$((streamed + 1))
        [ "$n" = 30 ] && echo "ok: depth on msm_vfe${v}_video0 ($d) 30/30" || bad "depth on msm_vfe${v}_video0 $n/30"
    done
fi
ncam=$(echo $cams | wc -w)
[ $streamed -ge $ncam ] || bad "streamed $streamed of $ncam cameras"

if [ $fail = 0 ] && [ $streamed = 0 ]; then echo VERIFY_INCOMPLETE; exit 2; fi
[ $fail = 0 ] && { echo VERIFY_OK; exit 0; }
echo VERIFY_FAIL; exit 1

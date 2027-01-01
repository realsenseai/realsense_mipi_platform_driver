#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the patched Tegra channel callbacks with lock-order assertions."""

from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[2]
default = root / "sources_6.2.1/nvidia-oot/drivers/media/platform/tegra/camera/vi/channel.c"
channel = Path(sys.argv[1] if len(sys.argv) > 1 else default).read_text()


def callback(signature):
    pos = channel.index(signature)
    return channel[pos:channel.index("\n}", pos) + 2] + "\n"


source = r"""
#include <assert.h>
#include <errno.h>
#include <linux/videodev2.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#define ERESTARTSYS 512
#define TEGRA_CAMERA_CID_VI_BYPASS_MODE 1
#define TEGRA_CAMERA_CID_VI_HEIGHT_ALIGN 2
#define TEGRA_CAMERA_CID_VI_SIZE_ALIGN 3
#define TEGRA_CAMERA_CID_VI_PREFERRED_STRIDE 4
#define atomic_set(a,b) ((void)0)
#define dev_err(dev, msg) ((void)(dev))
typedef unsigned u32;
struct file { bool last; };
struct video_device { char name; };
struct vb2_queue { bool busy; };
struct v4l2_ctrl { int id; void *handler; };
struct tegra_channel;
struct ops {
    void (*vi_stop_streaming)(struct vb2_queue *);
    void (*vi_power_off)(struct tegra_channel *);
};
struct tegra_mc_vi { struct ops *fops; int dev; };
struct tegra_channel {
    int queue_lock, video_lock;
    struct vb2_queue queue;
    struct tegra_mc_vi *vi;
};
static struct tegra_channel c;
static struct video_device video;
static int queue_init_ts, stops;
#define container_of(h, type, field) (h)
#define video_devdata(fp) (&video)
#define video_drvdata(fp) (&c)
#define vb2_get_drv_priv(q) (&c)
#define vb2_is_busy(q) ((q)->busy)
#define v4l2_fh_is_singular_file(fp) ((fp)->last)
#define trace_tegra_channel_close(name) ((void)(name))
#define tegra_channel_verify_focuser(vdev) true
#define tegra_channel_set_power(chan, on) (assert(c.queue_lock && c.video_lock), 0)
static void mutex_lock(int *p) {
    assert(!*p);
    if (p == &c.queue_lock) assert(!c.video_lock);
    *p = 1;
}
static int mutex_lock_interruptible(int *p) { mutex_lock(p); return 0; }
static int mutex_trylock(int *p) { if (*p) return 0; *p = 1; return 1; }
static void mutex_unlock(int *p) { assert(*p); *p = 0; }
static void tegra_channel_refresh_ctrls(struct tegra_channel *chan) {
    assert(!chan->queue_lock);
}
static long video_ioctl2(struct file *fp, unsigned cmd, unsigned long layout) {
    assert(c.queue_lock == layout && !c.video_lock);
    return -EIO;
}
static int tegra_channel_apply_ctrl(struct tegra_channel *chan, struct v4l2_ctrl *ctrl) {
    assert(chan->queue_lock == (ctrl->id <= 4));
    return -EIO;
}
static int tegra_channel_start_streaming_locked(struct vb2_queue *q, u32 n) {
    assert(c.queue_lock && c.video_lock);
    return -EREMOTEIO;
}
static void stop(struct vb2_queue *q) { assert(c.queue_lock && c.video_lock); stops++; }
static void off(struct tegra_channel *chan) { assert(c.queue_lock && c.video_lock); }
"""
source += callback("static long tegra_channel_ioctl(")
source += callback("int tegra_channel_s_ctrl(")
source += callback("static int tegra_channel_start_streaming(")
source += callback("static void tegra_channel_stop_streaming(")
source += r"""
static int _vb2_fop_release(struct file *fp, void *lock) {
    assert(c.queue_lock && !c.video_lock);
    tegra_channel_stop_streaming(&c.queue);
    return 0;
}
"""
source += callback("static int tegra_channel_close(struct file *fp)\n{")
source += r"""
int main(void) {
    struct ops ops = {stop, off};
    struct tegra_mc_vi vi = {.fops = &ops};
    struct file f = {0};
    c.vi = &vi;
    unsigned layout[] = {VIDIOC_S_FMT, VIDIOC_G_FMT, VIDIOC_TRY_FMT, VIDIOC_ENUM_FMT,
        VIDIOC_ENUM_FRAMESIZES, VIDIOC_ENUM_FRAMEINTERVALS, VIDIOC_S_PARM,
        VIDIOC_S_DV_TIMINGS, _IOWR('V', _IOC_NR(VIDIOC_S_FMT), int)};
    for (unsigned i = 0; i < sizeof(layout)/sizeof(layout[0]); i++)
        assert(tegra_channel_ioctl(&f, layout[i], 1) == -EIO && !c.queue_lock);
    assert(tegra_channel_ioctl(&f, VIDIOC_G_EXT_CTRLS, 0) == -EIO);
    assert(tegra_channel_ioctl(&f, VIDIOC_DQBUF, 0) == -EIO);
    for (int i = 1; i <= 5; i++) {
        struct v4l2_ctrl ctrl = {i, &c};
        mutex_lock(&c.video_lock);
        assert(tegra_channel_s_ctrl(&ctrl) == -EIO && !c.queue_lock);
        if (i <= 4) {
            c.queue.busy = true;
            assert(tegra_channel_s_ctrl(&ctrl) == -EBUSY && !c.queue_lock);
            c.queue.busy = false;
            c.queue_lock = 1;
            assert(tegra_channel_s_ctrl(&ctrl) == -EBUSY && c.queue_lock);
            c.queue_lock = 0;
        }
        mutex_unlock(&c.video_lock);
    }
    mutex_lock(&c.queue_lock);
    assert(tegra_channel_start_streaming(&c.queue, 4) == -EREMOTEIO && !c.video_lock);
    mutex_unlock(&c.queue_lock);
    assert(tegra_channel_close(&f) == 0 && !c.queue_lock && !c.video_lock);
    f.last = true;
    assert(tegra_channel_close(&f) == 0 && !c.queue_lock && !c.video_lock && stops == 2);
    puts("PASS: formats, controls, busy queue, failed start and implicit stop on close");
}
"""
with tempfile.TemporaryDirectory() as td:
    binary = Path(td) / "test"
    subprocess.run(
        ["gcc", "-std=gnu99", "-Wall", "-Werror", "-x", "c", "-", "-o", binary],
        input=source, text=True, check=True,
    )
    subprocess.run([binary], check=True)

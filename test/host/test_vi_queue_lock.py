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
#define MAX_SUBDEVICES 1
#define dev_err(dev, ...) ((void)(dev))
typedef unsigned u32;
struct file { bool singular, owner; void *private_data; };
struct video_device { char name; };
struct vb2_queue { bool busy; };
struct v4l2_ctrl { int id; void *handler; };
struct tegra_channel;
struct ops {
    void (*vi_stop_streaming)(struct vb2_queue *);
    void (*vi_power_off)(struct tegra_channel *);
};
struct tegra_mc_vi { struct ops *fops; int dev; struct tegra_csi_device *csi; };
struct tegra_channel {
    int queue_lock, video_lock;
    int num_subdevs, is_streaming;
    bool fmts_dirty;
    void *subdev_on_csi;
    struct v4l2_pix_format format;
    const struct tegra_video_format *fmtinfo;
    void *subdev[MAX_SUBDEVICES], *fh;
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
#define v4l2_fh_is_singular_file(fp) ((fp)->singular)
#define trace_tegra_channel_open(name) ((void)(name))
#define trace_tegra_channel_close(name) ((void)(name))
#define tegra_channel_verify_focuser(vdev) true
static int open_error, power_error, released, powered, video_locks;
static int v4l2_fh_open(struct file *fp) {
    assert(c.queue_lock && !c.video_lock);
    return open_error;
}
static void v4l2_fh_release(struct file *fp) {
    assert(c.queue_lock && c.video_lock);
    released++;
}
static int tegra_channel_set_power(struct tegra_channel *chan, bool on) {
    assert(c.queue_lock && c.video_lock);
    powered += on ? 1 : -1;
    return on ? power_error : 0;
}
static void mutex_lock(int *p) {
    assert(!*p);
    if (p == &c.queue_lock) assert(!c.video_lock);
    if (p == &c.video_lock) video_locks++;
    *p = 1;
}
static int mutex_trylock(int *p) { if (*p) return 0; *p = 1; return 1; }
static void mutex_unlock(int *p) { assert(*p); *p = 0; }
static void tegra_channel_refresh_ctrls(struct tegra_channel *chan) {
    assert(!chan->queue_lock);
}
static long video_ioctl2(struct file *fp, unsigned cmd, unsigned long arg) {
    assert(!c.queue_lock && !c.video_lock);
    return -EIO;
}
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define atomic_read(x) (*(x))
static void tegra_channel_fmts_bitmap_init(struct tegra_channel *chan) {
    assert(chan->video_lock && chan->queue_lock && !chan->fmts_dirty);
    chan->format.width = 640;
}
static int __tegra_channel_try_format(struct tegra_channel *chan, struct v4l2_pix_format *fmt) {
    assert(chan->video_lock);
    return 0;
}
static int __tegra_channel_set_format(struct tegra_channel *chan, struct v4l2_pix_format *fmt) {
    assert(chan->video_lock && chan->queue_lock && !chan->queue.busy);
    return -EIO;
}
static int __tegra_channel_set_parm(struct tegra_channel *chan, struct v4l2_streamparm *a) {
    assert(chan->video_lock && chan->queue_lock && !chan->queue.busy);
    return 0;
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
source += callback("static bool tegra_channel_try_lock_layout(")
source += callback("static void tegra_channel_refresh_fmts_locked(")
source += callback("static int\ntegra_channel_set_format(struct file")
source += callback("static int tegra_channel_set_parm(struct file")
source += callback("int tegra_channel_s_ctrl(")
source += callback("static int tegra_channel_start_streaming(")
source += callback("static void tegra_channel_stop_streaming(")
source += r"""
static int _vb2_fop_release(struct file *fp, void *lock) {
    assert(c.queue_lock && !c.video_lock);
    if (fp->owner) tegra_channel_stop_streaming(&c.queue);
    return 0;
}
"""
# The BSP assigns an unused csi local in the open callback.
source += '#pragma GCC diagnostic push\n#pragma GCC diagnostic ignored "-Wunused-but-set-variable"\n'
source += callback("static int tegra_channel_open(struct file *fp)\n{")
source += '#pragma GCC diagnostic pop\n'
source += callback("static int tegra_channel_close(struct file *fp)\n{")
source += r"""
int main(void) {
    struct ops ops = {stop, off};
    struct tegra_mc_vi vi = {.fops = &ops};
    struct file f = {0};
    c.vi = &vi;
    open_error = -ENOMEM;
    assert(tegra_channel_open(&f) == -ENOMEM && !c.queue_lock && !c.video_lock);
    open_error = 0;
    f.singular = true;
    assert(tegra_channel_open(&f) == -ENODEV && released == 1 && !stops);
    c.num_subdevs = 1;
    c.subdev[0] = &video;
    power_error = -EIO;
    assert(tegra_channel_open(&f) == -EIO && released == 2 && !powered);
    power_error = 0;
    assert(tegra_channel_open(&f) == 0 && powered == 1);
    f.singular = false;
    int before = video_locks;
    assert(tegra_channel_open(&f) == 0 && powered == 1 && !c.queue_lock && !c.video_lock);
    assert(video_locks == before);
    unsigned formats[] = {VIDIOC_S_FMT, VIDIOC_G_FMT, VIDIOC_TRY_FMT, VIDIOC_ENUM_FMT,
        VIDIOC_ENUM_FRAMESIZES, VIDIOC_ENUM_FRAMEINTERVALS, VIDIOC_S_PARM,
        VIDIOC_S_DV_TIMINGS, _IOWR('V', _IOC_NR(VIDIOC_S_FMT), int)};
    for (unsigned i = 0; i < sizeof(formats)/sizeof(formats[0]); i++)
        assert(tegra_channel_ioctl(&f, formats[i], 0) == -EIO && !c.queue_lock);
    assert(tegra_channel_ioctl(&f, VIDIOC_G_EXT_CTRLS, 0) == -EIO);
    assert(tegra_channel_ioctl(&f, VIDIOC_DQBUF, 0) == -EIO);
    struct v4l2_format fmt = {0};
    struct v4l2_streamparm parm = {0};
    mutex_lock(&c.video_lock);
    c.subdev_on_csi = &video;
    c.format.width = 848;
    c.fmts_dirty = true;
    for (int held = 0; held <= 1; held++) {
        c.queue.busy = !held;
        c.queue_lock = held;
        assert(tegra_channel_set_format(&f, NULL, &fmt) == -EBUSY);
        assert(tegra_channel_set_parm(&f, NULL, &parm) == -EBUSY);
        assert(c.fmts_dirty && c.queue_lock == held);
    }
    c.queue_lock = 0;
    assert(tegra_channel_set_format(&f, NULL, &fmt) == -EIO && !c.queue_lock);
    assert(!c.fmts_dirty && c.format.width == 848);
    assert(tegra_channel_set_parm(&f, NULL, &parm) == 0 && !c.queue_lock);
    mutex_unlock(&c.video_lock);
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
    before = video_locks;
    assert(tegra_channel_close(&f) == 0 && !stops && video_locks == before);
    assert(tegra_channel_open(&f) == 0);
    f.owner = true;
    assert(tegra_channel_close(&f) == 0 && stops == 1 && powered == 1);
    f.singular = true;
    assert(tegra_channel_close(&f) == 0 && !c.queue_lock && !c.video_lock && stops == 2 && !powered);
    puts("PASS: opens, formats, controls, busy queue, failed start and implicit stop on close");
}
"""
with tempfile.TemporaryDirectory() as td:
    binary = Path(td) / "test"
    subprocess.run(
        ["gcc", "-std=gnu99", "-Wall", "-Werror", "-x", "c", "-", "-o", binary],
        input=source, text=True, check=True,
    )
    subprocess.run([binary], check=True)

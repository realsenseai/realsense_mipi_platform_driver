#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the driver's lazy D585F reconnect with a fake serializer and HKR."""

from pathlib import Path
import subprocess
import tempfile

driver = Path(__file__).resolve().parents[2] / "kernel/realsense/d4xx_main.c"
source = driver.read_text()


def function(name):
    start = source.rindex(f"static int {name}(struct ds5 *state")
    return source[start:source.index("\n}", start) + 2] + "\n"


stubs = r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>

#define CONFIG_VIDEO_D4XX_SERDES 1
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define DS5_DEVICE_TYPE_D58X 9
#define DS5_DEVICE_TYPE_UNKNOWN 0
#define DS5_DEVICE_TYPE 0x0310
#define DS5_HW_RESET_READY_REG 0x400e
#define DS5_HW_RESET_READY_EXPECTED_VAL 0
typedef unsigned short u16;

struct ser_interface {
    int (*check_control)(void *);
    int (*init_settings)(void *);
    int (*setup_control)(void *);
};
struct dser_control { int users; };
struct ds5_dev {
    struct ds5 *ds5_primary;
    struct dser_control *dser_control;
    bool serdes_setup_complete, d585f_reconnect;
    u16 cached_device_type;
    int hwmc_lock;
};
struct ds5 {
    struct ds5_dev *ds5_dev;
    const struct ser_interface *ser_ops;
    void *ser_dev;
};
static int ds5_io_sem, serdes_lock__;
static struct ds5_dev dev;
static int access_error, translation, init_error, setup_error, finish_error;
static int inits, setups, finishes;
static u16 ready, type;
static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
#define ds5_dfu_write_lock mutex_lock
#define ds5_dfu_write_unlock mutex_unlock
#define ds5_dfu_read_lock mutex_lock
#define ds5_dfu_read_unlock mutex_unlock

static int check(void *ser) {
    assert(ser == dev.ds5_primary && dev.hwmc_lock && serdes_lock__ && ds5_io_sem);
    return translation;
}
static int init(void *ser) {
    assert(check(ser) == -ENOLINK);
    inits++;
    return init_error;
}
static int setup(void *ser) {
    assert(check(ser) == -ENOLINK && inits > setups);
    setups++;
    if (!setup_error)
        translation = 0;
    return setup_error;
}
static int ds5_check_i2c_access(struct ds5 *s, bool internal) {
    assert(s->ds5_dev == &dev && !internal && ds5_io_sem);
    return access_error;
}
static int ds5_read_poll(struct ds5 *s, u16 reg, u16 *value) {
    assert(s->ds5_dev == &dev && dev.hwmc_lock && !serdes_lock__ && !ds5_io_sem);
    assert(!translation && (reg == DS5_HW_RESET_READY_REG || reg == DS5_DEVICE_TYPE));
    *value = reg == DS5_DEVICE_TYPE ? type : ready;
    return 0;
}
static int ds5_finish_reset(struct ds5 *s, u16 t, bool proto, bool dfu) {
    assert(s->ds5_dev == &dev && dev.hwmc_lock && !proto && !dfu);
    assert(t == DS5_DEVICE_TYPE_D58X && dev.cached_device_type == t);
    finishes++;
    return finish_error;
}
"""

tests = r"""
static void expect_pending(struct ds5 *s, int error) {
    assert(ds5_prepare_access(s) == error);
    assert(dev.d585f_reconnect && dev.cached_device_type == DS5_DEVICE_TYPE_UNKNOWN);
    assert(!dev.hwmc_lock && !serdes_lock__ && !ds5_io_sem);
}
int main(void) {
    const struct ser_interface ops = {check, init, setup};
    struct dser_control dser = {1};
    struct ds5 primary = {&dev, &ops, &primary};
    struct ds5 peer = {.ds5_dev = &dev};
    dev.ds5_primary = &primary;
    dev.dser_control = &dser;

    assert(ds5_prepare_access(&peer) == 0);
    dev.d585f_reconnect = true;
    access_error = -EBUSY;
    expect_pending(&peer, -EBUSY);
    access_error = 0;
    expect_pending(&peer, -ENODEV);
    dev.serdes_setup_complete = true;
    dser.users = 2;
    expect_pending(&peer, -EBUSY);
    dser.users = 1;
    translation = -EREMOTEIO;
    expect_pending(&peer, -EREMOTEIO);
    assert(!inits && !setups && !finishes);

    translation = -ENOLINK;
    init_error = -EIO;
    expect_pending(&peer, -EIO);
    assert(!setups);
    init_error = 0;
    setup_error = -ENXIO;
    expect_pending(&peer, -ENXIO);
    setup_error = 0;
    ready = 0xad;
    expect_pending(&peer, -EAGAIN);
    assert(inits == 3 && setups == 2 && !finishes);

    ready = 0;
    expect_pending(&primary, -ENODEV);
    type = DS5_DEVICE_TYPE_D58X;
    finish_error = -EIO;
    expect_pending(&primary, -EIO);
    finish_error = 0;
    assert(ds5_prepare_access(&peer) == 0);
    assert(!dev.d585f_reconnect && dev.cached_device_type == type);
    assert(ds5_prepare_access(&primary) == 0);
    assert(inits == 3 && setups == 2 && finishes == 2);
    puts("PASS: D585F admission, link absence, partial recovery and shared role state");
}
"""

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "reconnect.c"
    exe = path.with_suffix("")
    path.write_text(stubs + function("ds5_d585f_control") +
                    function("ds5_d585f_reconnect") + function("ds5_prepare_access") + tests)
    subprocess.run(["gcc", "-std=gnu99", "-Wall", "-Wextra", "-Werror", str(path),
                    "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

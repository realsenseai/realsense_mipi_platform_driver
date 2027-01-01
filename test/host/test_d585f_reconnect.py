#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the driver's lazy D585F reconnect with a fake serializer and HKR."""

from pathlib import Path
import subprocess
import tempfile

driver = Path(__file__).resolve().parents[2] / "kernel/realsense/d4xx_main.c"
source = driver.read_text()


def function(name, kind="int", args="struct ds5 *state"):
    start = source.rindex(f"static {kind} {name}({args}")
    return source[start:source.index("\n}", start) + 2] + "\n"


stubs = r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>

#define CONFIG_VIDEO_D4XX_SERDES 1
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define D585F_PID 0x0c06
#define DS5_I2C_RETRY_COUNT 5
#define DS5_I2C_RETRY_DELAY_US 5000
#define dev_warn_ratelimited(...) ((void)0)
#define dev_notice(...) do { (void)func; (void)reg; (void)start; } while (0)
#define dev_info(...) ((void)0)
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
    bool serdes_setup_complete, d585f_reconnect, d585f_check;
    u16 cached_device_type, d585_product_id;
    int hwmc_lock;
};
struct ds5 {
    struct ds5_dev *ds5_dev;
    const struct ser_interface *ser_ops;
    void *ser_dev;
    const int *dser_ops;
    bool d58x_pixel_mode;
    int gmsl_link;
    struct { int ser_reg; } g_ctx;
};
static int ds5_io_sem, serdes_lock__;
static struct ds5_dev dev;
static int access_error, translation, init_error, setup_error, finish_error;
static int checks, inits, setups, finishes, generations, invalidations;
static int read_errors, sleeps;
static inline void usleep_range(int low, int high) {
    assert(dev.hwmc_lock && !serdes_lock__ && !ds5_io_sem);
    assert(low == DS5_I2C_RETRY_DELAY_US && high == low + 500);
    sleeps++;
}
static const int max96712_interface;
#define ds5_get_reset_gen(s) (&generations)
#define atomic_inc(p) (++*(p))
static void ds5_reset_streaming_flags(struct ds5_dev *d) {
    assert(d == &dev && dev.hwmc_lock && !serdes_lock__ && !ds5_io_sem);
    assert(dev.d585f_reconnect && dev.cached_device_type == DS5_DEVICE_TYPE_UNKNOWN);
    invalidations++;
}
static u16 ready, type;
static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
#define ds5_dfu_write_lock mutex_lock
#define ds5_dfu_write_unlock mutex_unlock
#define ds5_dfu_read_lock mutex_lock
#define ds5_dfu_read_unlock mutex_unlock

static int check(void *ser) {
    assert(ser == dev.ds5_primary && dev.hwmc_lock && serdes_lock__ && ds5_io_sem);
    checks++;
    if (read_errors) {
        read_errors--;
        return -ETIMEDOUT;
    }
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
static const struct ser_interface max96717_interface = {check, init, setup};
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
    assert(ds5_prepare_access(s, false) == error);
    assert(dev.d585f_reconnect && dev.cached_device_type == DS5_DEVICE_TYPE_UNKNOWN);
    assert(!dev.hwmc_lock && !serdes_lock__ && !ds5_io_sem);
}
int main(void) {
    struct dser_control dser = {1};
    struct ds5 primary = {&dev, &max96717_interface, &primary, &max96712_interface,
                          true, 0, {0x40}};
    struct ds5 peer = {.ds5_dev = &dev};
    dev.d585_product_id = D585F_PID;
    dev.ds5_primary = &primary;
    dev.dser_control = &dser;

    assert(ds5_prepare_access(&peer, false) == 0);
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
    assert(!inits && !setups && !finishes && !sleeps);

    translation = -ENOLINK;
    init_error = -ETIMEDOUT;
    expect_pending(&peer, -ETIMEDOUT);
    assert(inits == 1 && !setups && !sleeps);
    init_error = 0;
    setup_error = -ENXIO;
    expect_pending(&peer, -ENXIO);
    assert(setups == 1 && !sleeps);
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
    assert(ds5_prepare_access(&peer, false) == 0);
    assert(!dev.d585f_reconnect && dev.cached_device_type == type);
    assert(ds5_prepare_access(&primary, false) == 0);
    assert(inits == 3 && setups == 2 && finishes == 2);
    assert(!generations && !invalidations);

    checks = 0;
    ds5_i2c_window_note(&peer, "read", 0, 2, 0, 0);
    ds5_i2c_window_note(&peer, "read", 0, 5, -EIO, 0);
    assert(!dev.d585f_check && ds5_prepare_access(&peer, false) == 0 && !checks);
    dev.d585_product_id = 0xc07;
    ds5_i2c_window_note(&peer, "read", 0, 5, -ENXIO, 0);
    assert(!dev.d585f_check && ds5_prepare_access(&peer, true) == 0 && !checks);
    dev.d585_product_id = D585F_PID;
    dser.users = 2;
    assert(ds5_prepare_access(&peer, true) == 0 && !checks);
    dser.users = 1;
    primary.gmsl_link = 1;
    assert(ds5_prepare_access(&peer, true) == 0 && !checks);
    primary.gmsl_link = 0;
    ds5_i2c_window_note(&peer, "read", 0, 5, -ENXIO, 0);
    assert(dev.d585f_check && ds5_prepare_access(&primary, false) == 0);
    assert(!dev.d585f_check && checks == 1 && !generations && inits == 3);

    /* orin08: HWMC write exhausted its retries before the link returned. */
    ds5_i2c_window_note(&peer, "raw_write", 0x4900, 5, -EREMOTEIO, 0);
    access_error = -EBUSY;
    assert(ds5_prepare_access(&peer, false) == -EBUSY && checks == 1);
    access_error = 0;
    /* A failed translation read must not trigger a serializer rewrite. */
    checks = 0;
    read_errors = 2;
    assert(ds5_prepare_access(&primary, false) == 0);
    assert(checks == 3 && sleeps == 2 && !dev.d585f_check && !generations);
    assert(inits == 3 && setups == 2 && finishes == 2);
    checks = sleeps = 0;
    translation = -EIO;
    assert(ds5_prepare_access(&peer, true) == -EIO);
    assert(checks == 1 && !sleeps && dev.d585f_check);
    checks = 0;
    read_errors = 1;
    translation = -EREMOTEIO;
    assert(ds5_prepare_access(&primary, false) == -EREMOTEIO);
    assert(checks == 3 && sleeps == 2);
    assert(dev.d585f_check && !dev.d585f_reconnect && !generations && inits == 3);
    /* A real mismatch on the next read still enters recovery immediately. */
    sleeps = 0;
    read_errors = 1;
    translation = -ENOLINK;
    ready = 1;
    expect_pending(&peer, -EAGAIN);
    assert(sleeps == 1);
    assert(generations == 1 && invalidations == 1 && !translation && inits == 4);
    ready = 0;
    assert(ds5_prepare_access(&primary, false) == 0);
    assert(!dev.d585f_reconnect && finishes == 3 && inits == 4 && generations == 1);

    /* First GVD or STREAMON without any preceding I2C traffic. */
    translation = -ENOLINK;
    assert(ds5_prepare_access(&peer, true) == 0);
    assert(!translation && finishes == 4 && generations == 2 && invalidations == 2);
    assert(ds5_prepare_access(&primary, true) == 0 && inits == 5 && finishes == 4);
    puts("PASS: USB return, bounded mapping reads, terminal NACK, silent restart, topology and shared recovery");
}
"""

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "reconnect.c"
    exe = path.with_suffix("")
    attempts = next(line for line in source.splitlines()
                    if line.startswith("#define DS5_D585F_CHECK_ATTEMPTS"))
    path.write_text(stubs + attempts + "\n" + function("ds5_nack", "bool", "int ret") +
                    function("ds5_i2c_window_note", "void") +
                    function("ds5_d585f_supported", "bool") + function("ds5_d585f_control") +
                    function("ds5_d585f_reconnect") + function("ds5_prepare_access") + tests)
    subprocess.run(["gcc", "-std=gnu99", "-Wall", "-Wextra", "-Werror", str(path),
                    "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

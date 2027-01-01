#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise MAX96717 setup and registration-scoped D4xx failures with fake I2C."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
driver = (root / "kernel/realsense/d4xx_main.c").read_text()
ser = (root / "nvidia-oot/max96717.c").read_text()


def between(source, start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


source = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#define CONFIG_OF 1
#define CONFIG_VIDEO_D4XX_SERDES 1
#define MAX_DS5_NUM 16
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define EXPORT_SYMBOL(x)
#define __init
#define mutex_lock(p) ((void)0)
#define mutex_unlock(p) ((void)0)
#define msleep(v) ((void)0)
#define usleep_range(a, b) ((void)0)
typedef uint32_t u32, phandle;
typedef uint16_t u16;
typedef uint8_t u8;
struct node { phandle phandle; };
struct device { struct node *of_node; };
struct ds5 { struct device *ser_dev, *dser_dev; u32 gmsl_link; };
struct task_struct { int id; };
static struct task_struct tasks[2], *current = &tasks[0];
static bool is_717 = true, is_712 = true;
#define ds5_ser_is_max96717(s) is_717
#define ds5_dser_is_max96712(s) is_712
static int ds5_i2c_driver;
static int i2c_add_driver(int *driver);

#define dev_err(...) ((void)0)
#define BIT(i) (1u << (i))
#define GMSL_SERDES_CSI_LINK_A 0
struct gmsl_link_ctx { int serdes_csi_link, sdev_reg, sdev_def; bool serdev_found; };
struct max96717 {
    bool pixel_mode, rx_rearm_pending;
    u16 active_vc_mask;
    struct { struct gmsl_link_ctx *g_ctx; } g_client;
};
static struct max96717 chip;
#define dev_get_drvdata(dev) (&chip)
static unsigned writes, fail_at, reset_at;
static u16 last_addr;
static u8 last_val;
static int max96717_write_reg(struct device *dev, u16 addr, u8 val)
{
    last_addr = addr;
    last_val = val;
    writes++;
    if (addr == 0x330 && (val & 8)) reset_at = writes;
    if (writes == fail_at) return -EREMOTEIO;
    return writes > fail_at ? -ETIMEDOUT : 0;
}
"""
source += between(ser, "#define MAX96717_REG1_ADDR", "struct max96717_client_ctx")
source += "#define regmap_update_bits(m, a, b, v) max96717_write_reg(dev, a, v)\n"
source += between(ser, "int max96717_setup_control(", "EXPORT_SYMBOL(max96717_setup_control)")
source += between(ser, "struct reg_pair {", "EXPORT_SYMBOL(max96717_init_settings)")
source += between(driver, "static struct task_struct *ds5_registering", "static int ds5_setup_and_link(")
source += between(driver, "static int __init ds5_module_init(", "static void __exit ds5_module_exit(")
source += r"""
static struct node sn = {1}, dn = {2};
static struct device serializer = {&sn}, deserializer = {&dn};
static struct ds5 cam = {&serializer, &deserializer, 0};

static int i2c_add_driver(int *driver)
{
    assert(ds5_probe_link_error(&cam, -EAGAIN) == 0);
    assert(ds5_probe_link_error(&cam, 0) == 0);
    ds5_probe_link_error(&cam, -EREMOTEIO);
    for (int peer = 0; peer < 3; peer++)
        assert(ds5_probe_link_error(&cam, 0) == -EREMOTEIO);
    ds5_probe_link_error(&cam, -ETIMEDOUT);
    assert(ds5_probe_link_error(&cam, 0) == -EREMOTEIO);
    cam.gmsl_link = 1;
    assert(ds5_probe_link_error(&cam, 0) == 0);
    ds5_probe_link_error(&cam, -ETIMEDOUT);
    assert(ds5_probe_link_error(&cam, 0) == -ETIMEDOUT);
    cam.gmsl_link = 0;
    sn.phandle++;
    assert(ds5_probe_link_error(&cam, 0) == 0);
    sn.phandle--;
    dn.phandle++;
    assert(ds5_probe_link_error(&cam, 0) == 0);
    dn.phandle--;
    is_717 = false;
    assert(ds5_probe_link_error(&cam, 0) == 0);
    is_717 = true;
    is_712 = false;
    assert(ds5_probe_link_error(&cam, 0) == 0);
    is_712 = true;
    current = &tasks[1];
    assert(ds5_probe_link_error(&cam, 0) == 0);
    current = &tasks[0];
    return 0;
}

int main(void)
{
    assert(ds5_module_init() == 0);
    assert(ds5_probe_link_error(&cam, 0) == 0);
    for (int mode = 0; mode < 2; mode++) {
        chip.pixel_mode = mode;
        struct gmsl_link_ctx ctx = {.sdev_reg = 0x1a, .sdev_def = 0x10};
        chip.g_client.g_ctx = &ctx;
        unsigned count = mode ? 2 : 5;
        for (fail_at = 1; fail_at <= count; fail_at++) {
            writes = 0;
            assert(max96717_setup_control(&serializer) == -EREMOTEIO);
            assert(writes == fail_at && !ctx.serdev_found);
        }
        writes = 0;
        assert(max96717_setup_control(&serializer) == 0 && ctx.serdev_found);
        assert(writes == count && last_addr == 0x45 && last_val == 0x20);
        fail_at = UINT32_MAX;
        writes = 0;
        assert(max96717_init_settings(&serializer) == 0);
        assert(last_addr == MAX96717_REG2_ADDR && last_val == 0x43);
        unsigned total = writes;
        assert(reset_at && reset_at < total);
        for (fail_at = 1; fail_at <= total; fail_at++) {
            writes = 0;
            assert(max96717_init_settings(&serializer) == -EREMOTEIO);
            if (fail_at == reset_at) {
                assert(writes == fail_at + 1 && last_addr == MAX96717_MIPI_RX0_ADDR);
                assert(last_val == (mode ? MAX96717_MIPI_RX0_NORMAL : 0));
            } else {
                assert(writes == fail_at);
            }
        }
    }
    puts("PASS: first setup error, RX release, peer identity, rebind and registration scope");
}
"""
with tempfile.TemporaryDirectory() as td:
    binary = Path(td) / "test"
    subprocess.run(
        ["gcc", "-std=gnu99", "-Wall", "-Werror", "-x", "c", "-", "-o", binary],
        input=source, text=True, check=True,
    )
    subprocess.run([binary], check=True)

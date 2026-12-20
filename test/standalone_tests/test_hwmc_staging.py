#!/usr/bin/env python3
"""Exercise the production HWMC send and retry logic with a lossy mailbox."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2] / "kernel/realsense/d4xx_main.c").read_text()
read_start = source.index("int ds5_raw_read(struct ds5 *state")
read_end = source.index("\n}", read_start) + 2
start = source.index("#define DS5_HWMC_DATA_MISSED")
end = source.index("/* DFU has no HWMC response", start)
prefix = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef uint16_t u16;
struct ds5 { bool counted; };
struct hwm_cmd { int value; };
#define DS5_HWMC_STATUS 0x4904
#define DS5_I2C_RETRY_COUNT 5
#define ds5_dfu_read_lock(...) ((void)0)
#define ds5_dfu_read_unlock(...) ((void)0)
#define ds5_check_i2c_access(s,r) ((s)->counted ? 0 : -EINVAL)
#define dev_err_ratelimited(...) ((void)0)
#define usleep_range(...) ((void)0)
#define DS5_HWMC_STATUS_WIP 2
#define DS5_HWMC_ERR_NOT_RUN (-70)
#define DS5_HWMC_MAX_TRIES 10
#define dev_dbg(...) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
#define ds5_desc_has_hwmc_count(s) ((s)->counted)
#define ds5_is_d58x(s) false

static int writes, triggers, staged, applied, runs, lost, fail_read;
static bool drop_exec, mismatch;
static u16 counter = 1;
static int fail_before;
static int read_status(u16 reg, u16 *words, size_t len)
{
    assert(reg == DS5_HWMC_STATUS && len == 2 * sizeof(u16));
    int *failures = writes ? &fail_read : &fail_before;
    if (*failures) { --*failures; return -EREMOTEIO; }
    words[0] = staged ? DS5_HWMC_STATUS_WIP : 0;
    words[1] = counter;
    return 0;
}
#define regmap_raw_read(map,r,v,n) read_status(r,v,n)
static void stage(const struct hwm_cmd *cmd, u16 len)
{
    assert(len == sizeof(*cmd));
    ++writes;
    if (lost) { --lost; return; }
    staged = cmd->value;
    counter = counter == 0xfffe ? 1 : counter + 1;
}
static void trigger(void)
{
    ++triggers;
    if (drop_exec) return;
    assert(staged);
    ++runs;
    applied = staged;
    staged = 0;
}
#define ds5_raw_write_with_check(s,r,c,n) stage(c,n)
#define ds5_write_with_check(s,r,v) trigger()
static int ds5_hwmc_wait(struct ds5 *s, int *error, u16 *seq)
{
    assert(s->counted == !!seq);
    if (drop_exec) return -ETIMEDOUT;
    if (seq) *seq = counter + mismatch;
    *error = 0;
    return 0;
}
"""
checks = r"""
int main(void)
{
    struct ds5 camera = {true};
    struct hwm_cmd a = {10}, b = {9};
    int error;
    drop_exec = true;
    assert(ds5_hwmc_run(&camera, sizeof(a), &a, &error) == -ETIMEDOUT);
    assert(!runs && staged == 10);
    drop_exec = false;
    lost = 1;
    assert(!ds5_hwmc_run(&camera, sizeof(b), &b, &error) && !error);
    assert(runs == 1 && applied == 9 && triggers == 2 && writes == 3);
    lost = DS5_HWMC_MAX_TRIES;
    assert(!ds5_hwmc_run(&camera, sizeof(b), &b, &error));
    assert(error == DS5_HWMC_ERR_NOT_RUN && !lost && triggers == 2);
    writes = 0;
    fail_before = DS5_I2C_RETRY_COUNT;
    assert(ds5_hwmc_run(&camera, sizeof(b), &b, &error) == -EREMOTEIO);
    assert(!writes && !fail_before);
    fail_read = DS5_I2C_RETRY_COUNT;
    assert(ds5_hwmc_run(&camera, sizeof(b), &b, &error) == -EREMOTEIO);
    assert(triggers == 2 && writes == 1 && !fail_read);
    writes = 0;
    fail_before = fail_read = 1;
    counter = 0xfffe;
    assert(!ds5_hwmc_run(&camera, sizeof(b), &b, &error) && counter == 1);
    assert(!fail_before && !fail_read && writes == 1 && triggers == 3);
    mismatch = true;
    assert(ds5_hwmc_run(&camera, sizeof(a), &a, &error) == -EBADMSG);
    assert(runs == 3);
    camera.counted = false;
    assert(!ds5_hwmc_run(&camera, sizeof(a), &a, &error) && runs == 4);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as directory:
    binary = Path(directory) / "staging"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-xc",
                    "-", "-o", binary],
                   input=prefix + source[read_start:read_end] + "\n" + source[start:end] + checks,
                   text=True, check=True)
    subprocess.run([binary], check=True)

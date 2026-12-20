#!/usr/bin/env python3
"""Exercise the production HWMC send and retry logic with a lossy mailbox."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2] / "kernel/realsense/d4xx_main.c").read_text()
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
static int ds5_hwmc_read_status(struct ds5 *s, u16 *status, u16 *seq)
{
    assert(s->counted);
    if (fail_read && writes) return -EREMOTEIO;
    *status = staged ? DS5_HWMC_STATUS_WIP : 0;
    *seq = counter;
    return 0;
}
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
    fail_read = 1;
    assert(ds5_hwmc_run(&camera, sizeof(b), &b, &error) == -EREMOTEIO);
    assert(triggers == 2);
    fail_read = 0;
    counter = 0xfffe;
    assert(!ds5_hwmc_run(&camera, sizeof(b), &b, &error) && counter == 1);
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
                    "-", "-o", binary], input=prefix + source[start:end] + checks,
                   text=True, check=True)
    subprocess.run([binary], check=True)

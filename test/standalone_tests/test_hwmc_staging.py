#!/usr/bin/env python3
"""Exercise the production HWMC send and retry logic with a lossy mailbox."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2] / "kernel/realsense/d4xx_main.c").read_text()
read_start = source.index("int ds5_raw_read(struct ds5 *state")
read_end = source.index("\n}", read_start) + 2
start = source.index("#define DS5_HWMC_INTEGRITY ")
end = source.index("/* DFU has no HWMC response", start)
xfer_start = source.index("static int ds5_hwmc_xfer_locked(")
xfer_end = source.index("\n}", xfer_start) + 2
prefix = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef uint16_t u16;
struct ds5_dev { uint32_t hwmc_completed_gen; };
struct ds5 { bool counted, integrity; struct ds5_dev *ds5_dev; };
#define DS5_HWMC_BUFFER_SIZE 1024
#define ds5_get_hwmc(...) (-EINVAL)
struct hwm_cmd { int value, opcode; };
static const struct hwm_cmd cmd_switch_to_dfu = {0, 0x1e};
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

/* Use the same CRC convention as firmware and the kernel. */
#include <zlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32, __le32;
typedef uint16_t __le16;
#define le16_to_cpu(n) (n)
#define le32_to_cpu(n) (n)
#define cpu_to_le32(n) (n)
#define crc32_le(init,p,n) (~(u32)crc32(0, (p), (n)))
#define DS5_HWMC_DATA 0x4900
#define DS5_HWMC_EXEC 0x490c
#define DS5_HWMC_STATUS_OK 0
#define DS5_HWMC_STATUS_ERR 1
#define DS5_HWMC_MAX_TIME 2000
#define ds5_desc_has_hwmc_integrity(s) ((s)->integrity)
static unsigned long jiffies;
#define msecs_to_jiffies(x) (x)
#define time_before(a,b) ((a)<(b))
#define msleep_range(x) (jiffies += (x))
static int ds5_raw_write(struct ds5 *, u16, const void *, size_t);
static int mailbox_read(u16, void *, size_t);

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
#define regmap_raw_read(map,r,v,n) mailbox_read(r,v,n)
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
static struct ds5_hwmc_snapshot snap = {.magic = DS5_HWMC_INTEGRITY_MAGIC};
static int damage_request, damage_reply, lost_exec, executions, integrity_writes;
static int prefixes, snapshots;
static u32 response = 0x2b;
static int ds5_raw_write(struct ds5 *s, u16 reg, const void *buf, size_t len)
{
    assert(s->integrity);
    if (reg == DS5_HWMC_INTEGRITY) {
        ++integrity_writes;
        if (lost) { --lost; return 0; }
        snap.generation++;
        snap.phase = DS5_HWMC_STAGED;
        snap.request_crc = ds5_hwmc_crc(buf, len) ^ damage_request;
    } else {
        const u32 *exec = buf;
        assert(reg == DS5_HWMC_EXEC && len == 16 && exec[0] == snap.magic);
        assert(exec[1] == snap.generation && exec[2] == snap.request_crc);
        assert(exec[3] == ds5_hwmc_crc(exec, 12));
        if (lost_exec) { --lost_exec; return 0; }
        assert(snap.phase == DS5_HWMC_STAGED);
        ++executions;
        snap.phase = DS5_HWMC_COMPLETE;
        snap.len = sizeof(response);
        snap.response_crc = ds5_hwmc_crc(&response, sizeof(response));
    }
    return 0;
}
static int mailbox_read(u16 reg, void *buf, size_t len)
{
    if (reg == DS5_HWMC_STATUS) return read_status(reg, buf, len);
    if (reg == DS5_HWMC_DATA) {
        assert(len == sizeof(response));
        memcpy(buf, &response, len);
        if (damage_reply) { --damage_reply; ((u8 *)buf)[0] ^= 1; }
    } else {
        assert(reg == DS5_HWMC_INTEGRITY && (len == 2 || len == sizeof(snap)));
        if (len == 2) ++prefixes;
        else ++snapshots;
        snap.crc = ds5_hwmc_crc(&snap, offsetof(struct ds5_hwmc_snapshot, crc));
        memcpy(buf, &snap, len);
    }
    return 0;
}
int main(void)
{
    struct ds5_dev dev = {0};
    struct ds5 camera = {true, false, &dev};
    struct hwm_cmd a = {10, 0x2b}, b = {9, 0x2b};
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
    struct hwm_cmd reset = {0, 0x20};
    camera.counted = true;
    lost = 2;
    staged = 10;
    assert(ds5_hwmc_transition(&camera, sizeof(reset), &reset) == -EIO);
    assert(ds5_hwmc_transition(&camera, sizeof(reset), &cmd_switch_to_dfu) == -EIO);
    assert(runs == 4 && staged == 10);

    camera.integrity = true;
    u32 data;
    u16 len;
#define transfer(cam, cmd) ds5_hwmc_xfer_locked(cam, sizeof(cmd), &(cmd), (u8 *)&data, \
                                                sizeof(data), &len, true, false)
    damage_request = 1;
    assert(transfer(&camera, a) == -EBADMSG);
    assert(!executions && !dev.hwmc_completed_gen);
    damage_request = 0;
    lost_exec = 1;
    damage_reply = 1;
    assert(!transfer(&camera, b));
    assert(data == response && len == 4 && executions == 1 && integrity_writes == 2);

    /* Another subdevice reuses the completion, but still probes the prefix. */
    struct ds5 sibling = camera;
    prefixes = snapshots = 0;
    assert(!transfer(&sibling, a));
    assert(prefixes == 1 && snapshots == 2 && executions == 2);
    lost = 1;
    assert(!transfer(&camera, a));
    assert(!lost && snapshots == 5 && executions == 3);

    damage_reply = 2;
    assert(transfer(&camera, b) == -EBADMSG);
    assert(!len && executions == 4 && !dev.hwmc_completed_gen);
    snapshots = 0;
    assert(!transfer(&camera, b));
    assert(snapshots == 3 && dev.hwmc_completed_gen == snap.generation);
    snap.magic = 0;
    assert(transfer(&camera, b) == -EPROTO);
    assert(snapshots == 3 && executions == 5 && !dev.hwmc_completed_gen);
    snap.magic = DS5_HWMC_INTEGRITY_MAGIC;

    /* A failed EXEC leaves an identical STAGED request. Losing the next
     * DATA must not be mistaken for acceptance of the new request. */
    lost_exec = 2;
    assert(transfer(&camera, a) == -EIO);
    lost = DS5_HWMC_MAX_TRIES;
    assert(transfer(&camera, a) == -EIO);
    assert(!lost && executions == 5 && !dev.hwmc_completed_gen);
    assert(!transfer(&camera, a));
    snapshots = 0;
    lost = DS5_HWMC_MAX_TRIES;
    assert(ds5_hwmc_transition(&camera, sizeof(reset), &reset) == -EIO);
    assert(snapshots == 1 + DS5_HWMC_MAX_TRIES && !dev.hwmc_completed_gen);
    assert(executions == 6);
    assert(!ds5_hwmc_transition(&camera, sizeof(reset), &cmd_switch_to_dfu));
    assert(executions == 7 && !dev.hwmc_completed_gen);

    /* Generation zero is valid on wrap, but cannot seed the fast path. */
    snap.generation = UINT32_MAX;
    assert(!transfer(&camera, a) && !dev.hwmc_completed_gen);
    snapshots = 0;
    assert(!transfer(&camera, a) && snapshots == 3);
    snap.status = DS5_HWMC_STATUS_ERR;
    assert(!transfer(&camera, a) && !dev.hwmc_completed_gen);
    snap.phase = DS5_HWMC_RUNNING;
    assert(transfer(&camera, b) == -EBUSY && executions == 10);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as directory:
    binary = Path(directory) / "staging"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-xc",
                    "-", "-o", binary, "-lz"],
                   input=prefix + source[read_start:read_end] + "\n" + source[start:end]
                         + source[xfer_start:xfer_end] + checks,
                   text=True, check=True)
    subprocess.run([binary], check=True)

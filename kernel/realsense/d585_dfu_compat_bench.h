/* Driver-owned file adapter for the shared transport. Default-off.
 * Explicit flush submits once; release and process exit never start Flash.
 * Firmware owns the updater worker, so host cancellation cannot free its image.
 */
#include <linux/vmalloc.h>
static bool d585_dfu_compat_bench;
module_param(d585_dfu_compat_bench, bool, 0444);
MODULE_PARM_DESC(d585_dfu_compat_bench,
    "Opt-in buffered DFU file adapter for the shared transport; no SDK change");
#define D585_COMPAT_HEADER 412U
#define D585_COMPAT_MAX 25524288U
struct d585_compat {
    struct ds5 *state;
    u8 prefix[D585_COMPAT_HEADER], *image;
    size_t prefix_size, total, used;
    u64 boot;
    unsigned long started, deadline, last_write;
    bool failed, submitted, size_from_close;
    int result;
};
/* Caller holds state->lock for staging and the complete explicit flush. */
static int d585_compat_run(struct d585_compat *a)
{
    struct ds5 *state = a->state;
    struct d585_v2_begin begin = { .version = 2, .size = a->total };
    u64 start = ktime_get_ns(), receive_start = 0, receive_end = 0;
    unsigned long hash_deadline = jiffies + msecs_to_jiffies(30000);
    size_t pos;
    int ret;
    if (!a->size_from_close && (crc32_le(~0U, a->image + D585_COMPAT_HEADER,
          a->total - D585_COMPAT_HEADER) ^ ~0U) != get_unaligned_le32(a->image)) {
        ret = -EBADMSG; goto done;
    }
    ret = d585_v2_md5(a->image, a->total, begin.md5);
    if (ret) goto done;
    if (time_after_eq(jiffies, hash_deadline)) { ret = -ETIMEDOUT; goto done; }
    mutex_lock(&state->ds5_dev->v2_lock);
    ret = d585_v2_begin_kernel(state, &begin, a->boot);
    mutex_unlock(&state->ds5_dev->v2_lock);
    if (ret) goto done;
    dev_notice(&state->client->dev, "D585_COMPAT BEGIN bytes=%zu pid=%d\n", a->total, task_pid_nr(current));
    receive_start = ktime_get_ns();
    for (pos = 0; pos < a->total; pos += D585_V2_PAYLOAD) {
        struct d585_dfu_v2 *v = state->dfu_v2;
        size_t n = min_t(size_t, a->total - pos, D585_V2_PAYLOAD);
        if (time_after_eq(jiffies, a->deadline)) { ret = -ETIMEDOUT; goto done; }
        memcpy(v->staging, a->image + pos, n); v->fill = n; v->consumed += n;
        ret = d585_v2_send_block(state);
        if (ret) goto done;
    }
    receive_end = ktime_get_ns();
    ret = d585_v2_finish(state);
done:
    a->result = ret;
    dev_notice(&state->client->dev,
        "D585_COMPAT result=%d bytes=%zu receive_ms=%llu total_ms=%llu reset=0\n",
        ret, a->total, receive_end ? div_u64(receive_end - receive_start, 1000000) : 0,
        div_u64(ktime_get_ns() - start, 1000000));
    return ret;
}
static int d585_compat_open(struct ds5 *state, struct file *file)
{
    struct d585_compat *a;
    u8 cap[64];
    int ret;
    if (!d585_dfu_compat_bench || !d585_v2_eligible(state) || !(file->f_mode & FMODE_WRITE))
        return 0;
    if (!mutex_trylock(&state->lock)) return -EBUSY;
    if (state->dfu_dev.device_open_count) { ret = -EBUSY; goto out; }
    mutex_lock(&state->ds5_dev->v2_lock);
    ret = d585_v2_cap_probe(state, cap);
    mutex_unlock(&state->ds5_dev->v2_lock);
    /* Explicit opt-in requires a valid CAP; a read fault never selects basic. */
    if (ret) goto out;
    if (state->ds5_dev->v2_quarantine_boot) {
        mutex_lock(&state->ds5_dev->v2_lock);
        ret = d585_v2_resolve_owner(state, get_unaligned_le64(cap + 8));
        mutex_unlock(&state->ds5_dev->v2_lock);
        if (ret) goto out;
    }
    if (get_unaligned_le16(cap+16) != state->ds5_dev->d585_product_id ||
        (get_unaligned_le16(cap+18) & 0x0f) != 0x0f) { ret = -EPROTO; goto out; }
    a = kzalloc(sizeof(*a), GFP_KERNEL);
    if (!a) { ret = -ENOMEM; goto out; }
    a->boot = get_unaligned_le64(cap + 8); a->state = state;
    state->ds5_dev->dfu_mode = 2;
    state->dfu_compat = a; state->dfu_dev.device_open_count = 1;
    state->dfu_dev.dfu_state_flag = DS5_DFU_OPEN;
    WRITE_ONCE(state->dfu_dev.manifest_complete, false);
    file->private_data = state; ret = 1;
out:
    mutex_unlock(&state->lock); return ret;
}
/* Caller holds state->lock. */
static ssize_t d585_compat_write(struct d585_compat *a, const char __user *p, size_t len)
{
    size_t original = len, n;
    u32 payload;
    if (!len) return 0;
    if (a->failed || a->submitted) return -EIO;
    if (!a->started) {
        mutex_lock(&a->state->ds5_dev->hwmc_lock);
        mutex_lock(&a->state->ds5_dev->v2_lock);
        if (a->state->ds5_dev->v2_owner ||
            a->state->ds5_dev->dfu_stream_starting ||
            READ_ONCE(a->state->ds5_dev->depth_streaming) || READ_ONCE(a->state->ds5_dev->rgb_streaming) ||
            READ_ONCE(a->state->ds5_dev->ir_streaming) || READ_ONCE(a->state->ds5_dev->imu_streaming)) {
            mutex_unlock(&a->state->ds5_dev->v2_lock);
            mutex_unlock(&a->state->ds5_dev->hwmc_lock); return -EBUSY;
        }
        a->state->ds5_dev->v2_owner = a->state;
        a->state->ds5_dev->v2_hwmc = false;
        mutex_unlock(&a->state->ds5_dev->v2_lock);
        mutex_unlock(&a->state->ds5_dev->hwmc_lock);
        a->started = jiffies;
    }
    if (a->last_write && time_after_eq(jiffies, a->last_write + msecs_to_jiffies(60000))) {
        a->failed = true; return -ETIMEDOUT;
    }
    a->last_write = jiffies;
    if (time_after_eq(jiffies, a->started + msecs_to_jiffies(a->total ?
            max_t(unsigned long, 300, 120 + DIV_ROUND_UP(a->total,8192))*1000 : 5000))) {
        a->failed = true; return -ETIMEDOUT;
    }
    if (!a->image) {
        n = min_t(size_t, len, D585_COMPAT_HEADER - a->prefix_size);
        if (copy_from_user(a->prefix + a->prefix_size, p, n)) { a->failed = true; return -EFAULT; }
        a->prefix_size += n; p += n; len -= n;
        if (a->prefix_size < D585_COMPAT_HEADER) return original;
        payload = get_unaligned_le32(a->prefix + 406);
        if (get_unaligned_le32(a->prefix + 398) != 0x050c0764 ||
            payload > D585_COMPAT_MAX - D585_COMPAT_HEADER ||
            (!payload && get_unaligned_le32(a->prefix))) { a->failed = true; return -EINVAL; }
        /* The supported raw builder leaves size/CRC zero. Explicit flush is
         * its end marker; firmware still validates the raw image before Flash. */
        a->size_from_close = !payload;
        a->total = payload ? D585_COMPAT_HEADER + (size_t)payload : D585_COMPAT_MAX;
        a->image = kvmalloc(a->total, GFP_KERNEL);
        if (!a->image) { a->failed = true; return -ENOMEM; }
        memcpy(a->image, a->prefix, D585_COMPAT_HEADER); a->used = D585_COMPAT_HEADER;
    }
    if (len > a->total - a->used) { a->failed = true; return -EINVAL; }
    if (copy_from_user(a->image + a->used, p, len)) { a->failed = true; return -EFAULT; }
    a->used += len; return original;
}
static int d585_compat_flush(struct ds5 *state)
{
    struct d585_compat *a;
    int ret;
    if (mutex_lock_interruptible(&state->lock)) return -ERESTARTSYS;
    a = state->dfu_compat;
    if (a->submitted) { ret = a->result; goto out; }
    if ((current->flags & PF_EXITING) || fatal_signal_pending(current)) {
        a->failed = true; ret = -ECANCELED; goto out;
    }
    if (a->size_from_close && a->used > D585_COMPAT_HEADER) a->total = a->used;
    if (a->failed || !a->image || a->used != a->total) {
        a->failed = true; ret = -EINVAL; goto out;
    }
    a->submitted = true;
    a->deadline = jiffies + msecs_to_jiffies((369UL + max_t(unsigned long,
        300, 120 + DIV_ROUND_UP(a->total,8192))) * 1000);
    ret = d585_compat_run(a);
out:
    mutex_unlock(&state->lock); return ret;
}
static void d585_compat_release(struct ds5 *state)
{
    struct d585_compat *a;
    mutex_lock(&state->lock);
    mutex_lock(&state->ds5_dev->hwmc_lock);
    a = state->dfu_compat;
    if (state->dfu_v2 && !state->dfu_v2->kind) d585_v2_close(state);
    mutex_lock(&state->ds5_dev->v2_lock);
    if (state->ds5_dev->v2_owner == state && !state->ds5_dev->v2_quarantine_boot) {
        state->ds5_dev->v2_owner = NULL; state->ds5_dev->v2_hwmc = false;
    }
    mutex_unlock(&state->ds5_dev->v2_lock);
    state->dfu_compat = NULL;
    state->dfu_dev.device_open_count = 0;
    if (state->dfu_dev.dfu_state_flag != DS5_DFU_RECOVERY)
        state->dfu_dev.dfu_state_flag = DS5_DFU_IDLE;
    mutex_unlock(&state->ds5_dev->hwmc_lock);
    mutex_unlock(&state->lock);
    kvfree(a->image); kfree(a);
}

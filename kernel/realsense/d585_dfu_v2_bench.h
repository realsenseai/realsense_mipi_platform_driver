/* Default-off shared HWMC/DFU transport. Included after legacy DFU helpers. */
#include <linux/crc32.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <crypto/hash.h>
#include <linux/uaccess.h>
#include <asm/unaligned.h>
#define D585_V2_CAP 0x5100
#define D585_V2_CTRL 0x5140
#define D585_V2_DATA 0x5200
#define D585_V2_NEGOTIATE 0x5180
#define D585_V2_ACK 0x5600
#define D585_V2_RESPONSE 0x5700
#define D585_V2_PAYLOAD 992
#define D585_V2_CAPS _IOR('G', 0x70, __u8[64])
struct d585_v2_begin {
    __u16 version, flags;
    __u32 size;
    __u8 md5[16];
    __u16 expected_bkc[4];
};
#define D585_V2_BEGIN _IOW('G', 0x71, struct d585_v2_begin)
#define D585_V2_FINISH _IO('G', 0x72)
#define D585_V2_STATUS _IOR('G', 0x73, __u8[64])
#define D585_V2_ABORT _IO('G', 0x74)
static unsigned int d585_dfu_diag_version = 0x0202;
module_param(d585_dfu_diag_version, uint, 0444);
static bool d585_dfu_v2_bench;
static unsigned int d585_compat_fault, d585_compat_fault_seq;
module_param(d585_compat_fault, uint, 0600);
module_param(d585_compat_fault_seq, uint, 0600);
module_param_named(d585_dfu_v2_bench, d585_dfu_v2_bench, bool, 0444);
MODULE_PARM_DESC(d585_dfu_v2_bench, "Opt-in shared HWMC/DFU reliable transport; requires matching FW");
#ifdef CONFIG_VIDEO_D4XX_SERDES
static char *d585_dfu_v2_serializer;
module_param(d585_dfu_v2_serializer, charp, 0444);
MODULE_PARM_DESC(d585_dfu_v2_serializer,
    "Limit d585_dfu_v2_bench to one serializer I2C device name (e.g. 9-0041)");
#endif
struct d585_dfu_v2 {
    u8 cap[64], control[64], staging[D585_V2_PAYLOAD], frame[1024];
    u64 session, boot, negotiation_nonce;
    u32 total, consumed, accepted, sequence, fill;
    unsigned long receive_deadline, finish_deadline, stage_deadline;
    u16 finish_phase, kind;
    unsigned int finish_attempts;
    bool failed, finish_submitted, fault_fired;
    u8 last_ack[64];
};
static bool d585_v2_eligible(struct ds5 *state)
{
    if (!d585_dfu_v2_bench || !ds5_is_d58x(state) ||
        state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY)
        return false;
#ifdef CONFIG_VIDEO_D4XX_SERDES
    /* All roles on a camera share its serializer, even across VC remaps. */
    if (d585_dfu_v2_serializer)
        return !strcmp(d585_dfu_v2_serializer, dev_name(state->ser_dev));
#endif
    return true;
}
static u32 d585_v2_crc(u8 *frame, size_t length, unsigned int off)
{
    u32 saved = get_unaligned_le32(frame + off);
    u32 crc;
    put_unaligned_le32(0, frame + off);
    crc = crc32_le(~0U, frame, length) ^ ~0U;
    put_unaligned_le32(saved, frame + off);
    return crc;
}
/* Caller holds shared-camera v2_lock over the complete regmap transaction. */
static int d585_v2_read(struct ds5 *state, u16 reg, u8 *out, u32 magic)
{
    int ret;
    ret = regmap_raw_read(state->regmap, reg, out, 64);
    if (ret) return ret;
    if (get_unaligned_le32(out) != magic || get_unaligned_le16(out + 4) != 2 ||
        get_unaligned_le16(out + 6) != 64 ||
        get_unaligned_le32(out + 60) != d585_v2_crc(out, 64, 60))
        return -EBADMSG;
    return 0;
}
static int d585_v2_read_cap(struct ds5 *state, u8 *out, bool hwmc)
{
    u8 *saved = state->hwmc_cap;
    u8 word[2], header[20];
    const u32 magic = 0x32434447;
    int ret;

    /* Keep both safe short probes even when the last command succeeded. */
    ret = regmap_raw_read(state->regmap, D585_V2_CAP, word, 2);
    if (ret) return ret;
    if (get_unaligned_le16(word) != (u16)magic) return -EOPNOTSUPP;
    ret = regmap_raw_read(state->regmap, D585_V2_CAP + 2, word, 2);
    if (ret) return ret;
    if (get_unaligned_le16(word) != (u16)(magic >> 16)) return -EOPNOTSUPP;

    /* CAP is immutable within a boot. Reuse a CRC-checked copy only on
     * an exact match through the boot nonce, product ID and flags.
     * BEGIN still checks the nonce and PID on the device. */
    if (hwmc && get_unaligned_le64(saved + 8)) {
        ret = regmap_raw_read(state->regmap, D585_V2_CAP, header, sizeof(header));
        if (ret) return ret;
        if (!memcmp(header, saved, sizeof(header))) {
            memcpy(out, saved, 64);
            return 0;
        }
    }
    return d585_v2_read(state, D585_V2_CAP, out, magic);
}
static int d585_v2_cap_probe(struct ds5 *state, u8 cap[64], bool hwmc)
{
    unsigned long deadline = jiffies + msecs_to_jiffies(2000);
    unsigned int attempt;
    int ret = -ETIMEDOUT;
    for (attempt = 0; attempt < 4 && time_before(jiffies, deadline); attempt++) {
        ret = d585_v2_read_cap(state, cap, hwmc);
        if (!ret || ret == -EOPNOTSUPP) return ret;
        if (signal_pending(current)) return -ERESTARTSYS;
        if (attempt < 3 && msleep_interruptible(20)) return -ERESTARTSYS;
    }
    return ret;
}
static int d585_v2_ack(struct ds5 *state, u8 *out, bool match)
{
    struct d585_dfu_v2 *v = state->dfu_v2;
    int ret = d585_v2_read(state, D585_V2_ACK, out, 0x32414447);
    if (!ret && v) memcpy(v->last_ack, out, 64);
    if (ret || !match) return ret;
    if (!v || get_unaligned_le64(out + 8) != v->boot) return -ESTALE;
    if (get_unaligned_le64(out + 16) != v->session ||
        get_unaligned_le32(out + 32) != v->total) return -ENOMSG;
    if (get_unaligned_le16(out + 36) > 7 ||
        !!(get_unaligned_le16(out + 58) & 0x40) != !!v->kind) return -EPROTO;
    /* I2C itself can return -EREMOTEIO. A terminal ACK is a protocol outcome. */
    if (get_unaligned_le16(out + 38)) return -EPROTO;
    return 0;
}
static void d585_v2_control(struct d585_dfu_v2 *v, u16 command)
{
    put_unaligned_le16(command, v->control + 6);
    put_unaligned_le16(command - 1, v->control + 16);
    put_unaligned_le32(0, v->control + 60);
    put_unaligned_le32(d585_v2_crc(v->control, 64, 60), v->control + 60);
}
static int d585_v2_send_block(struct ds5 *state)
{
    struct d585_dfu_v2 *v = state->dfu_v2;
    u8 ack[64];
    unsigned long deadline = jiffies + msecs_to_jiffies(5000);
    unsigned int attempt;
    u32 crc, count = v->fill;
    bool commit = v->kind && (get_unaligned_le16(v->cap + 18) & 0x100) &&
        v->accepted + count == v->total;
    bool inline_request = commit && !v->sequence &&
        (get_unaligned_le16(v->cap + 18) & 0x200) && count <= sizeof(v->frame) - 64;
    u16 reg = inline_request ? D585_V2_CTRL : D585_V2_DATA;
    u32 header = inline_request ? 64 : 32;
    int ret = -EIO;

    if (inline_request) {
        /* BEGIN flag 1 commits the complete HWMC in one CRC-covered write.
         * Keep the original control header intact for cancellation. */
        memcpy(v->frame, v->control, header);
        put_unaligned_le16(1, v->frame + 18);
    } else {
        memset(v->frame, 0, 32);
        put_unaligned_le32(0x32464447, v->frame);
        put_unaligned_le16(2, v->frame + 4); put_unaligned_le16(32, v->frame + 6);
        put_unaligned_le64(v->session, v->frame + 8);
        put_unaligned_le32(v->sequence, v->frame + 16);
        put_unaligned_le32(v->accepted, v->frame + 20);
        put_unaligned_le16(count, v->frame + 24);
        if (commit) put_unaligned_le16(1, v->frame + 26);
    }
    memcpy(v->frame + header, v->staging, count);
    crc = d585_v2_crc(v->frame, count + header, header - 4);
    put_unaligned_le32(crc, v->frame + header - 4);
    for (attempt = 0; attempt < 4 && time_before(jiffies, deadline); attempt++) {
        if (signal_pending(current)) return -ERESTARTSYS;
        if (time_after_eq(jiffies, v->receive_deadline)) return -ETIMEDOUT;
        if (mutex_lock_interruptible(&state->ds5_dev->v2_lock)) return -ERESTARTSYS;
        /* HWMC BEGIN allocates synchronously; the first DATA ACK proves both
         * BEGIN and DATA. Replayed BEGIN retains already accepted data. */
        if (v->kind && !v->sequence) {
            state->ds5_dev->v2_owner = state;
            state->ds5_dev->v2_hwmc = true;
            if (!inline_request)
                (void)regmap_raw_write(state->regmap, D585_V2_CTRL, v->control, 64);
        }
        /* A write errno is ambiguous: query ACK before deciding to replay. */
        {
            unsigned int fault = 0;
            if (!v->fault_fired && d585_compat_fault && v->sequence == d585_compat_fault_seq) {
                fault = d585_compat_fault; v->fault_fired = true;
                dev_notice(&state->client->dev, "D585_COMPAT fault=%u sequence=%u\n", fault, v->sequence);
            }
            if (fault != 1)
                (void)regmap_raw_write(state->regmap, reg, v->frame, count + header);
            /* A full ACK read takes about 2.4 ms on GMSL. Give the HWMC
             * worker one turn before sampling its result on the first send. */
            if (commit && !attempt)
                usleep_range(1750, 1800);
            /* fault2 hides write success; ACK remains authoritative. */
            ret = fault == 4 ? -EIO : d585_v2_ack(state, ack, true);
            if (fault == 3 && !ret) ret = -EBADMSG;
        }
        mutex_unlock(&state->ds5_dev->v2_lock);
        if (!ret) {
            u32 next = get_unaligned_le32(ack + 24), bytes = get_unaligned_le32(ack + 28);
            u16 phase = get_unaligned_le16(ack + 36);
            if (phase != 2 && !(commit && (phase == 4 || phase == 5))) return -EIO;
            if (next == v->sequence + 1 && bytes == v->accepted + count &&
                get_unaligned_le32(ack + 44) == crc) {
                v->sequence++; v->accepted += count; v->fill = 0; return 0;
            }
            if (next != v->sequence || bytes != v->accepted) return -EIO;
        } else if (ret == -ENODEV || ret == -ESTALE ||
                   (ret == -ENOMSG && (!v->kind || v->sequence)) ||
                   ret == -EPROTO) return ret;
        if (attempt < 3) {
            static const unsigned int delay[] = {20, 50, 100};
            if (msleep_interruptible(delay[attempt])) return -ERESTARTSYS;
        }
    }
    return ret ? ret : -ETIMEDOUT;
}
static __maybe_unused ssize_t d585_v2_write(struct ds5 *state, const char __user *buffer, size_t length)
{
    struct d585_dfu_v2 *v = state->dfu_v2;
    size_t done = 0;
    int ret;
    if (v->failed || v->finish_submitted) return -EIO;
    if (length > v->total - v->consumed) return -EINVAL;
    while (done < length) {
        size_t n = min_t(size_t, length - done, D585_V2_PAYLOAD - v->fill);
        if (copy_from_user(v->staging + v->fill, buffer + done, n)) { ret = -EFAULT; goto failed; }
        v->fill += n; v->consumed += n; done += n;
        if (v->fill == D585_V2_PAYLOAD || v->consumed == v->total) {
            ret = d585_v2_send_block(state);
            if (ret) goto failed;
        }
    }
    return done;
failed:
    v->failed = true;
    return ret;
}
/* Caller holds shared-camera v2_lock. Negotiation is a separate pure
 * exchange: four attempts total (write + read), never a BEGIN or allocation.
 * A CRC-valid nonce/PID/boot-bound NO_ACTIVE_SESSION response is mandatory
 * for basic fallback. A timeout is RECOVERY_REQUIRED, not absence of V2. */
static int d585_v2_negotiate(struct ds5 *state, u16 mode, u64 boot, u16 pid, u64 *nonce)
{
    u8 request[64] = {0}, response[64];
    unsigned long deadline = jiffies + msecs_to_jiffies(2000);
    unsigned int attempt;
    u64 id;
    int ret = -ETIMEDOUT;
    do { id = get_random_u64(); } while (!id);
    put_unaligned_le32(0x324e4447, request);
    put_unaligned_le16(2, request + 4); put_unaligned_le16(1, request + 6);
    put_unaligned_le64(id, request + 8); put_unaligned_le64(boot, request + 16);
    put_unaligned_le16(mode, request + 24);
    put_unaligned_le16(pid, request + 26);
    put_unaligned_le32(d585_v2_crc(request, 64, 60), request + 60);
    for (attempt = 0; attempt < 4 && time_before(jiffies, deadline); attempt++) {
        (void)regmap_raw_write(state->regmap, D585_V2_NEGOTIATE, request, 64);
        ret = regmap_raw_read(state->regmap, D585_V2_NEGOTIATE, response, 64);
        if (!ret && get_unaligned_le32(response) == 0x324e4447 &&
            get_unaligned_le16(response + 4) == 2 && get_unaligned_le16(response + 6) == 1 &&
            get_unaligned_le64(response + 8) == id && get_unaligned_le64(response + 16) &&
            (!boot || get_unaligned_le64(response + 16) == boot) &&
            get_unaligned_le16(response + 26) == pid &&
            get_unaligned_le32(response + 60) == d585_v2_crc(response, 64, 60)) {
            if (get_unaligned_le16(response + 30)) return -EBUSY;
            if (get_unaligned_le16(response + 24) != mode ||
                get_unaligned_le16(response + 28) != 1) return -EPROTO;
            state->ds5_dev->dfu_mode = mode;
            *nonce = id;
            return 0;
        }
        if (signal_pending(current)) return -ERESTARTSYS;
        if (attempt < 3 && msleep_interruptible(20)) return -ERESTARTSYS;
    }
    return ret < 0 ? ret : -ETIMEDOUT;
}

/* Caller holds v2_lock and supplies a validated CAP. Owner release uses
 * correlated terminal state or a fresh nonce-bound no-active-session proof. */
static int d585_v2_resolve_owner(struct ds5 *state, const u8 cap[64])
{
    struct ds5_dev *camera = state->ds5_dev;
    u64 boot = get_unaligned_le64(cap + 8);
    u8 ack[64];
    u16 phase, flags;
    int ret;
    if (!camera->v2_owner || !camera->v2_quarantine_boot) return 0;
    ret = d585_v2_read(state, D585_V2_ACK, ack, 0x32414447);
    if (ret || get_unaligned_le64(ack + 8) != boot) return ret ? ret : -ESTALE;
    phase = get_unaligned_le16(ack + 36); flags = get_unaligned_le16(ack + 58);
    if (boot != camera->v2_quarantine_boot && phase == 0 &&
        !get_unaligned_le64(ack + 16) && !(flags & 0xf)) {
        camera->v2_owner = NULL; camera->v2_hwmc = false; camera->v2_quarantine_boot = 0;
        camera->v2_quarantine_session = 0; camera->v2_quarantine_total = 0;
        return 0;
    }
    if (phase == 0 && !get_unaligned_le64(ack + 16) && !(flags & 0xf)) {
        camera->v2_owner = NULL; camera->v2_hwmc = false; camera->v2_quarantine_boot = 0;
        camera->v2_quarantine_session = 0; camera->v2_quarantine_total = 0;
        return 0; /* positive same-boot proof that BEGIN was not accepted */
    }
    if (get_unaligned_le64(ack + 16) != camera->v2_quarantine_session ||
        get_unaligned_le32(ack + 32) != camera->v2_quarantine_total) {
        u64 nonce;
        /* Lost BEGIN can leave the prior session's ACK. A nonce challenge
         * proves inactivity without trusting an uncorrelated snapshot. */
        if (boot != camera->v2_quarantine_boot ||
            !(get_unaligned_le16(cap + 18) & 0x40)) return -EBUSY;
        ret = d585_v2_negotiate(state, 2, boot, get_unaligned_le16(cap + 16), &nonce);
        if (ret) return ret;
        camera->v2_owner = NULL; camera->v2_hwmc = false;
        camera->v2_quarantine_boot = camera->v2_quarantine_session = 0;
        camera->v2_quarantine_total = 0; return 0;
    }
    if (phase == 5 && (flags & 0x40) && !(flags & (4 | 8)) &&
        !get_unaligned_le16(ack + 38)) {
        camera->v2_owner = NULL; camera->v2_hwmc = false;
        camera->v2_quarantine_boot = camera->v2_quarantine_session = 0;
        camera->v2_quarantine_total = 0; return 0;
    }
    if (phase == 5 && !(flags & (4 | 8)) && !get_unaligned_le16(ack + 38) &&
        !(s32)get_unaligned_le32(ack + 52)) {
        WRITE_ONCE(camera->v2_owner->dfu_dev.manifest_complete, true);
        return -EALREADY; /* FLASHED_WAIT_RESET; existing reset caller may activate. */
    }
    if ((phase == 6 || phase == 7 || phase == 0) && !(flags & (2 | 4 | 8))) {
        camera->v2_owner = NULL; camera->v2_hwmc = false; camera->v2_quarantine_boot = 0;
        camera->v2_quarantine_session = 0; camera->v2_quarantine_total = 0;
        return 0;
    }
    return -EBUSY; /* bounded RECOVERY_REQUIRED; read-only status stays available. */
}

/* Caller holds v2_lock. HWMC publishes BEGIN with its first DATA; DFU
 * completes mode selection and waits for READY before returning. */
static int d585_v2_begin_kernel(struct ds5 *state, const struct d585_v2_begin *metadata, u64 expected_boot)
{
    struct d585_v2_begin begin = *metadata;
    struct d585_dfu_v2 *v;
    u8 ack[64];
    unsigned long deadline = jiffies + msecs_to_jiffies(5000);
    int ret;
    if (state->dfu_v2) return -EBUSY;
    if (begin.version != 2 || begin.flags > 1 || !begin.size ||
        begin.size > (begin.flags ? 1024 : 25524288)) return -EINVAL;
    /* The direct DFU ioctl bypasses file staging's first-write reservation. */
    if (!begin.flags && (state->ds5_dev->dfu_stream_starting ||
        READ_ONCE(state->ds5_dev->depth_streaming) || READ_ONCE(state->ds5_dev->rgb_streaming) ||
        READ_ONCE(state->ds5_dev->ir_streaming) || READ_ONCE(state->ds5_dev->imu_streaming))) return -EBUSY;
    v = kzalloc(sizeof(*v), GFP_KERNEL);
    if (!v) return -ENOMEM;
    ret = d585_v2_cap_probe(state, v->cap, begin.flags);
    if (ret) goto free_context;
    if ((READ_ONCE(state->ds5_dev->d585_product_id) &&
         get_unaligned_le16(v->cap + 16) != READ_ONCE(state->ds5_dev->d585_product_id)) ||
        (get_unaligned_le16(v->cap + 18) & 0xf) != 0xf ||
        get_unaligned_le16(v->cap + 24) != 1024 || get_unaligned_le16(v->cap + 26) != 32 ||
        begin.size > get_unaligned_le32(v->cap + 20)) { ret = -EINVAL; goto free_context; }
    v->boot = get_unaligned_le64(v->cap + 8);
    if (!v->boot) { ret = -EINVAL; goto free_context; }
    if (expected_boot && expected_boot != v->boot) { ret = -ESTALE; goto free_context; }
    if (begin.flags && (get_unaligned_le16(v->cap + 44) < 2 ||
        !(get_unaligned_le16(v->cap + 18) & 0x80) ||
        get_unaligned_le32(v->cap + 48) != 1024 || get_unaligned_le32(v->cap + 52) != 1024)) {
        ret = -EOPNOTSUPP; goto free_context;
    }
    if (begin.flags) memcpy(state->hwmc_cap, v->cap, 64);
    /* Resolve any former session before choosing terms for the next one. */
    if (state->ds5_dev->v2_quarantine_boot) {
        ret = d585_v2_resolve_owner(state, v->cap);
        if (ret) goto free_context;
    }
    if (state->ds5_dev->v2_owner && state->ds5_dev->v2_owner != state) {
        ret = -EBUSY; goto free_context;
    }
    /* HWMC uses the advertised shared mode directly. Its boot-bound BEGIN
     * performs admission; pure negotiation is needed for DFU mode selection. */
    if (!begin.flags && (get_unaligned_le16(v->cap + 18) & 0x40)) {
        ret = d585_v2_negotiate(state, 2, v->boot, get_unaligned_le16(v->cap + 16), &v->negotiation_nonce);
        if (ret) goto free_context;
    }
    do { v->session = get_random_u64(); } while (!v->session);
    v->total = begin.size; v->kind = begin.flags;
    v->receive_deadline = jiffies + msecs_to_jiffies(max_t(u64, 300,
        120 + DIV_ROUND_UP_ULL(v->total, 8192)) * 1000);
    put_unaligned_le32(0x32464447, v->control); put_unaligned_le16(2, v->control + 4);
    put_unaligned_le64(v->session, v->control + 8); put_unaligned_le32(v->total, v->control + 20);
    memcpy(v->control + 24, begin.md5, 16);
    put_unaligned_le16(get_unaligned_le16(v->cap + 16), v->control + 40);
    put_unaligned_le16(v->kind, v->control + 42);
    put_unaligned_le64(v->boot, v->control + 44);
    put_unaligned_le64(v->negotiation_nonce, v->control + 52); d585_v2_control(v, 1);
    state->dfu_v2 = v;
    if (v->kind) return 0; /* Publish BEGIN with the first DATA request. */
    state->ds5_dev->v2_owner = state; state->ds5_dev->v2_hwmc = false;
    {
    unsigned int attempt = 0, polls = 0;
    bool preparing = false;
    deadline = jiffies + msecs_to_jiffies(5000);
    while (polls++ < 250 && time_before(jiffies, deadline)) {
        if (!preparing && attempt < 4) {
            (void)regmap_raw_write(state->regmap, D585_V2_CTRL, v->control, 64);
            attempt++;
        }
        ret = d585_v2_ack(state, ack, true);
        preparing = !ret && get_unaligned_le16(ack + 36) == 1;
        if (!ret && get_unaligned_le16(ack + 36) == 2) {
            if (get_unaligned_le32(ack + 24) || get_unaligned_le32(ack + 28) ||
                get_unaligned_le32(ack + 40) || get_unaligned_le16(ack + 56)) {
                ret = -EPROTO; break;
            }
            if (!v->kind) state->dfu_dev.dfu_state_flag = DS5_DFU_IN_PROGRESS;
            return 0;
        }
        if (signal_pending(current)) { ret = -ERESTARTSYS; break; }
        if (ret == -ENODEV || ret == -ESTALE || ret == -EPROTO) break;
        /* READY wait only; DATA ready-path has no sleep. */
        if (msleep_interruptible(20)) { ret = -ERESTARTSYS; break; }
    }
    }
    if (!ret) ret = -ETIMEDOUT;
    v->failed = true; /* uncertain BEGIN retained until explicit cancellation/close */
    return ret;
free_context:
    kfree(v); return ret;
}
static int d585_v2_begin_session(struct ds5 *state, unsigned long arg)
{
    struct d585_v2_begin begin;
    if (copy_from_user(&begin, (void __user *)arg, sizeof(begin))) return -EFAULT;
    if (begin.flags) return -EINVAL;
    return d585_v2_begin_kernel(state, &begin, 0);
}
static int d585_v2_finish(struct ds5 *state)
{
    struct d585_dfu_v2 *v = state->dfu_v2;
    u8 ack[64];
    int ret;
    if (!v) return -EINVAL;
    if (!v->finish_submitted) {
        if (v->failed || v->consumed != v->total || v->accepted != v->total || v->fill) return -EINVAL;
        d585_v2_control(v, 2); v->finish_submitted = true;
        v->finish_deadline = jiffies + msecs_to_jiffies(v->kind ? DS5_HWMC_MAX_TIME : 330000);
        v->stage_deadline = jiffies + msecs_to_jiffies(5000);
        v->finish_phase = 2; v->finish_attempts = 0;
        /* DATA commit uses the same retained terminal outcome as FINISH. */
        if (v->kind && (get_unaligned_le16(v->cap + 18) & 0x100)) {
            if (get_unaligned_le16(v->last_ack + 36) == 5) return 0;
            v->finish_phase = get_unaligned_le16(v->last_ack + 36);
            v->finish_attempts = 1;
        }
    }
    for (;;) {
        if (signal_pending(current)) return -ERESTARTSYS;
        if (mutex_lock_interruptible(&state->ds5_dev->v2_lock)) return -ERESTARTSYS;
        /* The preceding DATA ACK already proved the complete HWMC request.
         * Submit FINISH before polling; retries retain the same session. */
        if (v->kind && !v->finish_attempts) {
            (void)regmap_raw_write(state->regmap, D585_V2_CTRL, v->control, 64);
            v->finish_attempts++;
        }
        ret = d585_v2_ack(state, ack, true);
        if (!ret && get_unaligned_le16(ack + 36) == 2 && v->finish_attempts < 4) {
            (void)regmap_raw_write(state->regmap, D585_V2_CTRL, v->control, 64);
            v->finish_attempts++;
            ret = d585_v2_ack(state, ack, true);
        }
        if (!ret) {
            u16 phase = get_unaligned_le16(ack + 36);
            if ((phase == 3 || phase == 4) && phase != v->finish_phase) {
                if (phase < v->finish_phase) ret = -EPROTO;
                else {
                    v->finish_phase = phase;
                    v->stage_deadline = jiffies + msecs_to_jiffies(phase == 3 ? 30000 : 300000);
                }
            }
        }
        mutex_unlock(&state->ds5_dev->v2_lock);
        if (ret == -ENODEV || ret == -ESTALE || ret == -ENOMSG ||
            ret == -EPROTO) return ret;
        if (!ret && get_unaligned_le16(ack + 36) == 5) {
            if (v->kind) return 0;
            if ((s32)get_unaligned_le32(ack + 52)) return -EIO;
            state->dfu_dev.dfu_state_flag = DS5_DFU_DONE;
            WRITE_ONCE(state->dfu_dev.manifest_complete, true); return 0;
        }
        if (!ret && get_unaligned_le16(ack + 36) == 7) return -ECANCELED;
        if (time_after_eq(jiffies, v->finish_deadline) ||
            time_after_eq(jiffies, v->stage_deadline)) return -ETIMEDOUT;
        if (v->kind) msleep_range(1); /* Existing HWMC poll cadence. */
        else if (msleep_interruptible(!ret && get_unaligned_le16(ack + 36) == 4 ? 1000 : 100))
            return -ERESTARTSYS;
    }
}
static int d585_v2_abort_locked(struct ds5 *state)
{
    struct d585_dfu_v2 *v = state->dfu_v2;
    u8 ack[64];
    int ret;
    if (!v) return -EINVAL;
    /* Read raw terminal error as well: a pre-Flash failed session is cancellable. */
    ret = d585_v2_ack(state, ack, false);
    if (ret || get_unaligned_le64(ack + 8) != v->boot || get_unaligned_le64(ack + 16) != v->session)
        return ret ? ret : -ENODEV;
    if (get_unaligned_le16(ack + 58) & (2 | 8)) return -EBUSY;
    if (get_unaligned_le16(ack + 36) == 3 || get_unaligned_le16(ack + 36) == 4 ||
        get_unaligned_le16(ack + 36) == 5) return -EBUSY;
    d585_v2_control(v, 3);
    ret = regmap_raw_write(state->regmap, D585_V2_CTRL, v->control, 64);
    if (ret) return ret;
    ret = d585_v2_ack(state, ack, false);
    if (!ret && get_unaligned_le16(ack + 36) == 7) {
        state->ds5_dev->v2_owner = NULL; return 0;
    }
    return ret ? ret : -EBUSY;
}
static long d585_v2_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
    struct ds5 *state = file->private_data;
    u8 out[64];
    int ret;
    if (!d585_v2_eligible(state)) return -ENOTTY;
    if (command != D585_V2_CAPS && command != D585_V2_STATUS && !(file->f_mode & FMODE_WRITE))
        return -EBADF;
    /* Read-only monitoring must not wait for a 330-second close/job lock. */
    if (command == D585_V2_CAPS || command == D585_V2_STATUS) {
        if (mutex_lock_interruptible(&state->ds5_dev->v2_lock)) return -ERESTARTSYS;
        ret = command == D585_V2_CAPS ?
            d585_v2_read_cap(state, out, false) :
            d585_v2_read(state, D585_V2_ACK, out, 0x32414447);
        if (!ret && command == D585_V2_STATUS && state->ds5_dev->v2_quarantine_boot) {
            u8 cap[64];
            if (!d585_v2_cap_probe(state, cap, false))
                (void)d585_v2_resolve_owner(state, cap);
        }
        mutex_unlock(&state->ds5_dev->v2_lock);
        if (!ret && copy_to_user((void __user *)arg, out, 64)) ret = -EFAULT;
        return ret;
    }
    if (mutex_lock_interruptible(&state->lock)) return -ERESTARTSYS;
    mutex_lock(&state->ds5_dev->hwmc_lock);
    /* The transparent file adapter owns its session. Bench controls must
     * not start/cancel another session behind its staging/job lifecycle.
     */
    if ((state->dfu_compat || (state->dfu_v2 && state->dfu_v2->kind)) &&
        command != D585_V2_CAPS && command != D585_V2_STATUS) {
        ret = -EBUSY;
        goto out;
    }
    if (command == D585_V2_FINISH) {
        ret = d585_v2_finish(state); /* transport mutex acquired only per poll */
        goto out;
    }
    if (mutex_lock_interruptible(&state->ds5_dev->v2_lock)) { ret = -ERESTARTSYS; goto out; }
    switch (command) {
    case D585_V2_CAPS:
        ret = d585_v2_read_cap(state, out, false);
        if (!ret && copy_to_user((void __user *)arg, out, 64)) ret = -EFAULT;
        break;
    case D585_V2_STATUS:
        ret = d585_v2_ack(state, out, false);
        if (!ret && copy_to_user((void __user *)arg, out, 64)) ret = -EFAULT;
        break;
    case D585_V2_BEGIN: ret = d585_v2_begin_session(state, arg); break;
    case D585_V2_ABORT: ret = d585_v2_abort_locked(state); break;
    default: ret = -ENOTTY; break;
    }
    mutex_unlock(&state->ds5_dev->v2_lock);
out:
    mutex_unlock(&state->ds5_dev->hwmc_lock);
    mutex_unlock(&state->lock); return ret;
}
static void d585_v2_close(struct ds5 *state)
{
    if (!state->dfu_v2) return;
    mutex_lock(&state->ds5_dev->v2_lock);
    (void)d585_v2_abort_locked(state); /* never free/reset Firmware worker */
    state->ds5_dev->v2_quarantine_boot = state->ds5_dev->v2_owner ?
        state->dfu_v2->boot : 0;
    state->ds5_dev->v2_quarantine_session = state->ds5_dev->v2_owner ? state->dfu_v2->session : 0;
    state->ds5_dev->v2_quarantine_total = state->ds5_dev->v2_owner ? state->dfu_v2->total : 0;
    if (!state->ds5_dev->v2_owner) state->ds5_dev->v2_hwmc = false;
    kfree(state->dfu_v2); state->dfu_v2 = NULL;
    mutex_unlock(&state->ds5_dev->v2_lock);
    /* A subsequent BEGIN requires positive terminal or new-boot proof. */
}

static int d585_v2_md5(const u8 *image, size_t size, u8 out[16])
{
    struct crypto_shash *tfm = crypto_alloc_shash("md5", 0, 0);
    struct shash_desc *desc;
    int ret;
    if (IS_ERR(tfm)) return PTR_ERR(tfm);
    desc = kmalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
    if (!desc) { crypto_free_shash(tfm); return -ENOMEM; }
    desc->tfm = tfm;
    ret = crypto_shash_digest(desc, image, size, out);
    kfree(desc); crypto_free_shash(tfm); return ret;
}
/* Called under the camera hwmc_lock. No session mutex is held over backend
 * execution: sibling status queries and the DFU adapter take it per exchange. */
static int d585_v2_hwmc_xfer(struct ds5 *state, u16 length, const struct hwm_cmd *cmd,
                           u8 *data, u16 capacity, u16 *data_len,
                           bool raw_response, bool allow_empty)
{
    struct d585_v2_begin begin = { .version = 2, .flags = 1, .size = length };
    struct ds5_dev *camera = state->ds5_dev;
    struct d585_dfu_v2 *v;
    u8 *response;
    size_t pos;
    u32 size, crc;
    unsigned int attempt;
    bool completed = false;
    int ret;
    if (data_len) *data_len = 0;
    ret = d585_v2_md5((const u8 *)cmd, length, begin.md5);
    if (ret) return ret;
    mutex_lock(&camera->v2_lock);
    ret = d585_v2_begin_kernel(state, &begin, 0);
    mutex_unlock(&camera->v2_lock);
    if (ret) goto close;
    v = state->dfu_v2;
    for (pos = 0; pos < length; pos += D585_V2_PAYLOAD) {
        size_t count = min_t(size_t, length - pos, D585_V2_PAYLOAD);
        memcpy(v->staging, (const u8 *)cmd + pos, count);
        v->fill = count; v->consumed += count;
        ret = d585_v2_send_block(state);
        if (ret) goto close;
    }
    ret = d585_v2_finish(state);
    if (ret) goto close;
    completed = true;
    size = get_unaligned_le32(v->last_ack + 48);
    crc = get_unaligned_le32(v->last_ack + 52);
    if (size > 1024 || (!size && !allow_empty) || (size && size < 4)) {
        ret = -EPROTO; goto close;
    }
    response = kmalloc(max_t(u32, 1, size), GFP_KERNEL);
    if (!response) { ret = -ENOMEM; goto close; }
    ret = -EBADMSG;
    /* FINISH's terminal ACK binds the immutable reply length and CRC. The
     * camera hwmc_lock excludes a successor until this reply is consumed. */
    for (attempt = 0; attempt < 4; attempt++) {
        mutex_lock(&camera->v2_lock);
        ret = size ? regmap_raw_read(state->regmap, D585_V2_RESPONSE, response, size) : 0;
        mutex_unlock(&camera->v2_lock);
        if (!ret && (crc32_le(~0U, response, size) ^ ~0U) == crc) break;
        if (!ret) ret = -EBADMSG;
        if (attempt < 3) msleep(20);
    }
    /* Both native and raw callers receive the complete wire response,
     * including its opcode. Only raw callers may receive a FW error word. */
    if (!ret && size == sizeof(u32) && (s32)get_unaligned_le32(response) < 0 &&
        (!raw_response || !data)) ret = -EREMOTEIO;
    if (!ret && data) {
        if (size > capacity) ret = -ENOBUFS;
        else {
            if (!size) memset(data, 0, capacity);
            else memcpy(data, response, size);
            if (data_len) *data_len = size;
        }
    }
    kfree(response);
close:
    if (state->dfu_v2 && state->dfu_v2->kind) {
        if (completed) {
            /* FINISH already proved this session terminal. A later read
             * failure cannot turn completed work into an uncertain BEGIN. */
            mutex_lock(&camera->v2_lock);
            camera->v2_owner = NULL; camera->v2_hwmc = false;
            kfree(state->dfu_v2); state->dfu_v2 = NULL;
            mutex_unlock(&camera->v2_lock);
        } else d585_v2_close(state);
    }
    return ret;
}
/* A completed DFU retains its shared result until activation. Only the
 * existing GVD/reset path may bypass BEGIN, after positive terminal proof. */
static int d585_v2_legacy_activation(struct ds5 *state, u32 opcode)
{
    struct ds5_dev *camera = state->ds5_dev;
    u8 ack[64];
    int ret = 0;
    mutex_lock(&camera->v2_lock);
    if (camera->v2_quarantine_boot) {
        ret = d585_v2_cap_probe(state, ack, false);
        if (!ret) ret = d585_v2_resolve_owner(state, ack);
        if (ret && ret != -EALREADY) goto out;
        ret = 0;
    }
    if (camera->v2_owner && !camera->v2_hwmc) {
        ret = -EBUSY;
        if ((opcode == 0x10 || opcode == 0x20) &&
            !d585_v2_read(state, D585_V2_ACK, ack, 0x32414447) &&
            get_unaligned_le16(ack + 36) == 5 && !get_unaligned_le16(ack + 38) &&
            !(get_unaligned_le16(ack + 58) & (4 | 8 | 0x40)) &&
            !(s32)get_unaligned_le32(ack + 52)) {
            WRITE_ONCE(camera->v2_owner->dfu_dev.manifest_complete, true);
            ret = 1;
        }
    }
out:
    mutex_unlock(&camera->v2_lock); return ret;
}
/* A DFU file must not inspect or reuse the temporary HWMC context. The
 * file owns its DFU context until close; hwmc_lock excludes BEGIN/close races. */
static bool d585_v2_file_session(struct ds5 *state)
{
    bool owned;
    if (!d585_v2_eligible(state)) return false;
    mutex_lock(&state->ds5_dev->v2_lock);
    owned = state->ds5_dev->v2_owner == state && !state->ds5_dev->v2_hwmc && state->dfu_v2;
    mutex_unlock(&state->ds5_dev->v2_lock); return owned;
}

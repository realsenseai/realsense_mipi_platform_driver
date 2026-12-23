#!/usr/bin/env python3
"""Host-only regression: compile the production REG parser arm and executors.

Run from the repository root: python3 test/standalone_tests/test_descriptor_extent.py
No NVIDIA kernel tree or camera is needed. Scratch stays inside this worktree.
"""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
driver = root / "kernel/realsense"
main = (driver / "d4xx_main.c").read_text()
parser = (driver / "d4xx_desc.c").read_text()
header = "\n".join(line for line in (driver / "d4xx_desc.h").read_text().splitlines()
                   if not line.startswith("#include"))
executors = main[main.index("static int ds5_ctrl_uvc_errno("):
                 main.index("/* HWMC transport")]
intent = main[main.index("static void ds5_intent_default_init("):
              main.index("static struct v4l2_ctrl *ds5_ctrl_new_from_desc(")]
intent_base = "\n".join(line for line in main.splitlines()
                        if line.startswith(("#define D500_INTENT_DEFAULT_",
                                            "#define D500_CAMERA_CID_GLOBAL_INTENT")))
start = parser.index("if (rec->transport == RS_CTRL_XPORT_REG)", parser.index("/* rule 7:"))
end = parser.index("\n\t} else {", start)
reg_arm = parser[start:end] + "\n}"
prefix = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <linux/videodev2.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
typedef int32_t s32; typedef int64_t s64; typedef uint64_t u64;
typedef _Bool bool;
#define true 1
#define false 0
#define BIT(n) (1U << (n))
#define U16_MAX UINT16_MAX
#define GFP_KERNEL 0
#define DS5_CAMERA_CID_BASE 0x00981900
#define I2C_SMBUS_BLOCK_MAX 32
#define I2C_FUNC_I2C 1
#define DS5_HWMC_MAX_TIME 5
#define D500_GMSL_READ_FILL_BYTE 0xff
#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + (c))
#define msecs_to_jiffies(n) (n)
#define time_before(a,b) ((a)<(b))
#define dev_dbg(...) ((void)0)
#define ctrl_warn(...) ((void)0)
struct i2c_adapter_quirks {
    u16 max_write_len, max_read_len, max_comb_1st_msg_len, max_comb_2nd_msg_len;
    int max_num_msgs;
};
struct i2c_adapter { const struct i2c_adapter_quirks *quirks; bool raw; };
struct client { struct i2c_adapter *adapter; int dev; };
struct device { int lock; bool d58x; };
struct ds5 { struct client *client; struct device *ds5_dev; };
static bool ds5_is_d58x(struct ds5 *state) { return state->ds5_dev->d58x; }
union v4l2_ctrl_ptr { u8 *p_u8; };
struct v4l2_ctrl {
    bool is_ptr; u32 elems, elem_size; s32 val;
    union v4l2_ctrl_ptr p_new;
    void *priv;
};
struct ds5_sensor { u8 *intent_default; };
static unsigned allocated, io_count, fail_io, allocations_fail, fail_seq, seq_polls;
static u16 status_word, code_word;
static size_t last_len;
static u16 last_addr;
static u8 wire[1024];
static unsigned long jiffies;
static void *kzalloc(size_t n, int flags) {
    (void)flags; if (allocations_fail) return NULL;
    void *p = calloc(1,n); assert(p); ++allocated; return p;
}
static void kfree(void *p) { assert(p && allocated); --allocated; free(p); }
static void *devm_kzalloc(int *dev, size_t n, int flags) {
    (void)dev; (void)flags; return allocations_fail ? NULL : calloc(1,n);
}
static void mutex_lock(int *p) { assert(!*p); ++*p; }
static void mutex_unlock(int *p) { assert(*p==1); --*p; }
static bool i2c_check_functionality(const struct i2c_adapter *a, int func) {
    (void)func; return a->raw;
}
static void msleep_range(int n) { jiffies += n; }
static u32 sign_extend32(u32 val, int bit) {
    return (s32)(val << (31-bit)) >> (31-bit);
}
static int ds5_raw_write(struct ds5 *s,u16 addr,const void *p,size_t n) {
    assert(s->ds5_dev->lock); ++io_count; last_len=n; last_addr=addr;
    if(fail_io) return -EREMOTEIO;
    memcpy(wire,p,n); return 0;
}
static int ds5_raw_read(struct ds5 *s,u16 addr,void *p,size_t n) {
    (void)s; ++io_count; last_len=n; last_addr=addr;
    memcpy(p,wire,n); return fail_io ? -EREMOTEIO : 0;
}
static int ds5_read(struct ds5 *s,u16 addr,u16 *v) {
    (void)s; if(fail_seq) return -EREMOTEIO;
    *v = addr == 0x401a ? code_word : 12; return 0;
}
static int ds5_read_poll(struct ds5 *s,u16 addr,u16 *v) {
    (void)s; ++seq_polls;
    *v = addr == 0x401e ? status_word : 13; return 0;
}
'''
parser_support = r'''
struct rs_desc_mech_reg { u16 addr, extent, rsvd; };
struct rs_desc_control {
    u16 elems, flags; u8 v4l2_type, transport;
    union { struct rs_desc_mech_reg reg; } mech;
};
struct rs_desc_stream { u16 ctrl_base, status_addr; };
static bool ds5_desc_is_array_type(u8 type) {
    return type==RS_CTRL_T_U8_ARRAY || type==RS_CTRL_T_U16_ARRAY ||
           type==RS_CTRL_T_U32_ARRAY;
}
static int parse_reg(const struct rs_desc_control *rec,
                     const struct rs_desc_stream *st, struct ds5_desc_ctrl *out) {
    struct ds5_desc_ctrl c = {0};
    const struct ds5_desc_ctrl *done = NULL;
    unsigned n_done = 0, i;
    c.elem_size = rec->v4l2_type == RS_CTRL_T_U16_ARRAY ? 2 :
                  rec->v4l2_type == RS_CTRL_T_U32_ARRAY ? 4 : 1;
'''
checks = r'''
int main(void) {
    struct i2c_adapter_quirks q = {0};
    struct i2c_adapter a = {&q,true};
    struct client client = {&a,0}; struct device dev = {0};
    struct ds5 state = {&client,&dev};
    u8 payload[1024], before[1024];
    for (unsigned i=0;i<sizeof(payload);++i) payload[i]=(u8)(i*17);
    struct ds5_desc_ctrl c = {.type=V4L2_CTRL_TYPE_U8,.elems=1024,.elem_size=1,
                             .reg={.addr=0x7000,.extent=1024}};
    struct v4l2_ctrl ctrl = {.is_ptr=true,.elems=1024,.elem_size=1,.p_new={payload}};
    struct rs_desc_control rec = {.elems=1024,.v4l2_type=RS_CTRL_T_U8_ARRAY,
                                  .transport=RS_CTRL_XPORT_REG,
                                  .mech={.reg={.addr=0x7000,.extent=1024}}};
    struct rs_desc_stream st = {.status_addr=0x401e};
    struct ds5_desc_ctrl parsed;
    assert(parse_reg(&rec,&st,&parsed)==0 && parsed.reg.extent==1024);
    rec.v4l2_type=RS_CTRL_T_U16_ARRAY; rec.elems=512;
    assert(parse_reg(&rec,&st,&parsed)==0);
    rec.v4l2_type=RS_CTRL_T_U32_ARRAY; rec.elems=256;
    assert(parse_reg(&rec,&st,&parsed)==0);
    rec.v4l2_type=RS_CTRL_T_U8_ARRAY;
    rec.mech.reg.extent=1025; rec.elems=1025;
    assert(parse_reg(&rec,&st,&parsed)==-EINVAL);
    rec.mech.reg.extent=0; assert(parse_reg(&rec,&st,&parsed)==-EINVAL);
    rec.mech.reg.extent=1024; rec.elems=1023;
    assert(parse_reg(&rec,&st,&parsed)==-EINVAL);
    rec.elems=1024; rec.mech.reg.addr=0xfc01;
    assert(parse_reg(&rec,&st,&parsed)==-EINVAL);
    rec.mech.reg.addr=0xfc00;
    assert(parse_reg(&rec,&st,&parsed)==0);
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==0 && last_len==1024);
    assert(io_count==1 && last_addr==0x7000 && !memcmp(payload,wire,1024));
    memcpy(before,payload,1024); memset(payload,0,1024);
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==0 && last_len==1024);
    assert(!memcmp(payload,before,1024));
    memset(payload,0xa5,1024); memcpy(before,payload,1024);
    fail_io=1;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-EREMOTEIO);
    assert(!memcmp(payload,before,1024) && !allocated);
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==-EREMOTEIO && !allocated && !dev.lock);
    fail_io=0; allocations_fail=1;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-ENOMEM);
    allocations_fail=0; c.status_addr=0x401e; fail_seq=1;
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==-EREMOTEIO && !allocated && !dev.lock);
    fail_seq=0;
    const struct {u16 status,code; int error;} cases[] = {
        {RS_CTRL_STATUS_OK,0,0}, {RS_CTRL_STATUS_BUSY,0,-EBUSY},
        {RS_CTRL_STATUS_ERROR,8,-EINVAL}, {RS_CTRL_STATUS_ERROR,4,-ERANGE},
        {RS_CTRL_STATUS_ERROR,2,-EILSEQ}, {RS_CTRL_STATUS_ERROR,7,-EIO}
    };
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        status_word=cases[i].status; code_word=cases[i].code;
        assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==cases[i].error);
        assert(!allocated && !dev.lock);
    }
    /* Global Intent names its refusals; every other control keeps the UVC table */
    const struct {u16 code; int error;} intent_cases[] = {
        {1,-EBUSY}, {2,-EBUSY}, {4,-EINVAL}, {7,-EACCES}, {8,-ERANGE}, {6,-EIO}
    };
    c.cid=D500_CAMERA_CID_GLOBAL_INTENT; status_word=RS_CTRL_STATUS_ERROR;
    code_word=4;
    assert(!ds5_ctrl_is_global_intent(&state,c.cid));
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==-ERANGE);
    dev.d58x=true;
    assert(ds5_ctrl_is_global_intent(&state,c.cid));
    for(unsigned i=0;i<sizeof(intent_cases)/sizeof(intent_cases[0]);++i) {
        code_word=intent_cases[i].code;
        assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==intent_cases[i].error);
    }
    c.cid=D500_CAMERA_CID_GLOBAL_INTENT+1; code_word=4;
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==-ERANGE);
    c.cid=0;
    io_count=0; q.max_write_len=1025;
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==-EMSGSIZE && !io_count);
    q.max_write_len=1026; q.max_read_len=1023;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-EMSGSIZE && !io_count);
    q.max_read_len=1024; q.max_comb_2nd_msg_len=1023;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-EMSGSIZE && !io_count);
    q.max_comb_2nd_msg_len=1024;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==0 && last_len==1024);
    a.raw=false; io_count=0;
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==-EOPNOTSUPP && !io_count);
    a.raw=true;
    c.reg.extent=4; c.type=V4L2_CTRL_TYPE_INTEGER; c.flags=RS_CTRL_F_LSW_LATCH;
    c.status_addr=0; ctrl.is_ptr=false; ctrl.val=0x12345678; q.max_write_len=4;
    assert(ds5_ctrl_reg_set(&state,&c,&ctrl)==0 && io_count==2 && last_len==2);
    assert(!allocated && !dev.lock);
    c.flags=0; c.type=V4L2_CTRL_TYPE_MENU; c.max=3;
    memset(wire,0,sizeof(wire)); wire[0]=2;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==0 && ctrl.val==2);
    wire[0]=4; ctrl.val=123;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-EBADMSG && ctrl.val==123);
    memset(wire,0xff,4);
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-EBADMSG && ctrl.val==123);
    const u16 menu[] = {5,9};
    c.wire_map=menu; c.max=1; memset(wire,0,4); wire[0]=9;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==0 && ctrl.val==1);
    c.wire_map=NULL; c.type=V4L2_CTRL_TYPE_INTEGER;
    c.min=-128; c.reg.extent=1; wire[0]=0xfe;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==0 && ctrl.val==-2);
    ctrl.val=123; fail_io=1;
    assert(ds5_ctrl_reg_get(&state,&c,&ctrl)==-EREMOTEIO && ctrl.val==123);
    assert(!allocated && !dev.lock);

    /* Global Intent default template: fetched whole from its own window */
    struct ds5_sensor sensor = {0};
    struct ds5_desc_ctrl ic = {.type=V4L2_CTRL_TYPE_U8,.elems=1024,.elem_size=1,
                              .transport=RS_CTRL_XPORT_REG,
                              .reg={.addr=0x7000,.extent=1024}};
    q = (struct i2c_adapter_quirks){0}; fail_io=0;
    memset(wire,0xff,sizeof(wire));
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-ENODATA);
    assert(last_addr==0x7800 && last_len==1024 && !sensor.intent_default);
    memset(wire,0,sizeof(wire));
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-ENODATA);
    for (unsigned i=0;i<sizeof(wire);++i) wire[i]=(u8)(i*7+1);
    fail_io=1;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-EREMOTEIO);
    fail_io=0; allocations_fail=1;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-ENOMEM);
    allocations_fail=0; io_count=0;
    ic.elems=1023;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-EINVAL);
    ic.reg.extent=1023;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-EINVAL);
    ic.reg.extent=1024;
    ic.elems=1024; ic.transport=RS_CTRL_XPORT_REG+1;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-EINVAL);
    ic.transport=RS_CTRL_XPORT_REG; q.max_read_len=1023;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-EMSGSIZE);
    assert(!io_count && !sensor.intent_default && !allocated);
    q.max_read_len=0;
    wire[0]=0;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==0 && !allocated);
    assert(sensor.intent_default && !memcmp(sensor.intent_default,wire,1024));
    wire[0]=0xff;
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==0 && !allocated);
    assert(sensor.intent_default && !memcmp(sensor.intent_default,wire,1024));
    /* a later failed fetch keeps the template */
    memcpy(before,wire,1024); memset(wire,0xff,sizeof(wire));
    assert(ds5_intent_fetch_default(&state,&ic,&sensor)==-ENODATA);
    assert(!memcmp(sensor.intent_default,before,1024));

    /* WHICH_DEF_VAL: init() returns the template under both kernel contracts */
    struct v4l2_ctrl ictrl = {.is_ptr=true,.elems=1024,.elem_size=1,.priv=&sensor};
    u8 def[1024] = {0};
    union v4l2_ctrl_ptr ptr = {def};
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0)
    ds5_intent_default_init(&ictrl,0,ptr);
    assert(!memcmp(def,before,1024));
    memset(def,0,sizeof(def));
    ds5_intent_default_init(&ictrl,1000,ptr);
    assert(!def[999] && !memcmp(def+1000,before+1000,24));
    ds5_intent_default_init(&ictrl,1024,ptr);
#else
    ds5_intent_default_init(&ictrl,5,ptr);
    assert(def[5]==before[5] && !def[4] && !def[6]);
    for (unsigned i=0;i<1024;++i) ds5_intent_default_init(&ictrl,i,ptr);
    assert(!memcmp(def,before,1024));
#endif
    free(sensor.intent_default);
}
'''
out = root / ".build-descriptor-extent"
out.mkdir(exist_ok=True)
cfile, exe = out / "extent.c", out / "extent"
cfile.write_text(prefix + header + "\n" + intent_base + "\n" + executors + intent +
                 parser_support + reg_arm + "\n*out=c; return 0;\n}\n" + checks)
# type_ops->init() fills one element up to 5.x and from an index to the end from 6.0
for kernel in ("KERNEL_VERSION(5,15,0)", "KERNEL_VERSION(6,8,0)"):
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-DLINUX_VERSION_CODE=" + kernel,
                    "-g", str(cfile), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe.unlink()
cfile.unlink()
print("PASS: descriptor bounds, atomic 1024-byte REG sizing, cleanup and completion errno; "
      "Global Intent default template and errno")
out.rmdir()

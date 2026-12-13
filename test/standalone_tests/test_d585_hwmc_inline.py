#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the real shared sender against a recording I2C endpoint."""
import os
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[2] / 'kernel/realsense/d585_dfu_v2_bench.h').read_text()


def between(start, end):
    pos = src.index(start)
    return src[pos:src.index(end, pos)]


test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define ERESTARTSYS 512
#define signal_pending(x) false
#define msecs_to_jiffies(x) (x)
#define time_before(a,b) ((a)<(b))
#define time_after_eq(a,b) ((a)>=(b))
#define mutex_lock_interruptible(x) 0
#define mutex_unlock(x) ((void)0)
#define dev_notice(...) ((void)0)
#define msleep_interruptible(ms) (assert((ms)==20), 0)
#define usleep_range(a,b) ((void)0)
static unsigned long jiffies;
static unsigned int d585_compat_fault, d585_compat_fault_seq;
static u16 get_unaligned_le16(const u8 *p) {return p[0] | p[1]<<8;}
static u32 get_unaligned_le32(const u8 *p) {return get_unaligned_le16(p) | (u32)get_unaligned_le16(p+2)<<16;}
static void put_unaligned_le16(u16 n,u8 *p) {p[0]=n;p[1]=n>>8;}
static void put_unaligned_le32(u32 n,u8 *p) {put_unaligned_le16(n,p);put_unaligned_le16(n>>16,p+2);}
static void put_unaligned_le64(u64 n,u8 *p) {put_unaligned_le32(n,p);put_unaligned_le32(n>>32,p+4);}
static u32 crc32_le(u32 crc,const u8 *p,size_t n) {
 while(n--) {
  crc ^= *p++;
  for(int i=0;i<8;i++)crc=(crc>>1)^((crc&1)?0xedb88320U:0);
 }
 return crc;
}
''' + between('#define D585_V2_CAP ', '#define D585_V2_CAPS ') + between(
    'struct d585_dfu_v2 {', 'static bool d585_v2_eligible('
) + between('static u32 d585_v2_crc(', '/* Caller holds') + r'''
struct ds5 {
 struct d585_dfu_v2 *dfu_v2;
 struct ds5 *ds5_dev,*v2_owner;
 bool v2_hwmc;
 void *regmap;
};
static unsigned writes,acks;
static bool combined;
static u32 wire_crc;
static int regmap_raw_write(void *map,u16 reg,const u8 *data,size_t n) {
 struct d585_dfu_v2 *v=map;
 writes++;
 if(reg==D585_V2_CTRL && n==64) {
  assert(!combined && v->kind && !v->sequence && !memcmp(data,v->control,n));
  return 0;
 }
 unsigned header=combined?64:32;
 assert(reg==(combined?D585_V2_CTRL:D585_V2_DATA));
 assert(n==header+v->fill && n<=1024 && !memcmp(data+header,v->staging,v->fill));
 if(combined) {
  assert(!memcmp(data,v->control,18) && get_unaligned_le16(data+18)==1);
  assert(!memcmp(data+20,v->control+20,40));
 }
 u8 copy[1024];memcpy(copy,data,n);memset(copy+header-4,0,4);
 wire_crc=crc32_le(~0U,copy,n)^~0U;
 assert(get_unaligned_le32(data+header-4)==wire_crc);
 return 0;
}
static int d585_v2_ack(struct ds5 *s,u8 *ack,bool match) {
 struct d585_dfu_v2 *v=s->dfu_v2;
 assert(match);
 if(!acks++)return -EREMOTEIO;
 put_unaligned_le32(v->sequence+1,ack+24);
 put_unaligned_le32(v->accepted+v->fill,ack+28);
 put_unaligned_le16(combined?5:2,ack+36);
 put_unaligned_le32(wire_crc,ack+44);
 return 0;
}
''' + between('static int d585_v2_send_block(', 'static __maybe_unused ssize_t') + r'''
static void check(unsigned kind,unsigned caps,unsigned size,unsigned offset,bool expected) {
 struct d585_dfu_v2 v={.kind=kind,.total=size,.accepted=offset,.fill=size-offset,
                       .sequence=offset!=0,.receive_deadline=100,.session=123};
 struct ds5 state={.dfu_v2=&v,.ds5_dev=&state,.regmap=&v};
 put_unaligned_le16(caps,v.cap+18);
 memset(v.staging,0x5a,v.fill);
 put_unaligned_le64(v.session,v.control+8);
 put_unaligned_le32(size,v.control+20);
 put_unaligned_le16(kind,v.control+42);
 combined=expected;writes=acks=0;
 assert(!d585_v2_send_block(&state));
 assert(acks==2 && writes==(kind && !offset && !expected?4:2));
 assert(v.accepted==size && !v.fill && !get_unaligned_le16(v.control+18));
}
int main(void) {
 check(1,0x3cf,24,0,true);
 check(1,0x3cf,960,0,true);
 check(1,0x3cf,961,0,false);
 check(1,0x3cf,1024,992,false);
 check(1,0x1cf,24,0,false);
 check(1,0x2cf,24,0,false);
 check(0,0x3cf,24,0,false);
 puts("PASS inline HWMC, legacy framing, split requests, DFU and lost ACK");
}
'''
with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / 'sender.c'
    binary = Path(temp) / 'sender'
    source.write_text(test)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra',
                    '-Werror', '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

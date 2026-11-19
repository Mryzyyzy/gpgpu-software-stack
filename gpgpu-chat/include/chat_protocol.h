/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_CHAT_PROTOCOL_H
#define GPGPU_CHAT_PROTOCOL_H
#include <stdint.h>
#include <stddef.h>

/* 独立应用层通道，不是PCI寄存器或内核UAPI。全部整数显式小端编码，
 * 不能把含padding的C结构体直接write出去。Python端用相同黄金字节核对。
 * 头：magic[4] / version:u16 / type:u16 / bytes:u32 / reserved:u32 / id:u64。
 * 固定64KiB收包区，先验证bytes再读payload，禁止按对端长度任意分配。 */
#define CHAT_MAGIC "GCH1"
#define CHAT_VERSION 1U
#define CHAT_HEADER 24U
#define CHAT_MAX_PAYLOAD 65536U
#define CHAT_CONTEXT 256U
#define CHAT_VOCAB 151936U
#define CHAT_MAX_NEW 64U
#define CHAT_STATE_BYTES 112U
#define CHAT_GENERATE_BYTES 56U
#define CHAT_BOOT_BYTES 128U
#define CHAT_OUT_SLOTS 128U
#define CHAT_OUT_BYTES 256U

enum ChatType {
    CHAT_HELLO=1, CHAT_GENERATE, CHAT_CANCEL, CHAT_RESET, CHAT_INFO, CHAT_CLOSE,
    CHAT_LOADING=256, CHAT_READY, CHAT_START, CHAT_TOKEN, CHAT_DONE,
    CHAT_ERROR, CHAT_STOPPING, CHAT_INFORMATION, CHAT_CLOSED
};
enum ChatReason { CHAT_EOS=1, CHAT_LENGTH, CHAT_STOPPED };
enum ChatError {
    CHAT_BAD_REQUEST=1, CHAT_BAD_ID, CHAT_BUSY, CHAT_NOT_READY, CHAT_BAD_MODEL,
    CHAT_BAD_EPOCH, CHAT_BAD_PREFIX, CHAT_BAD_LENGTH, CHAT_BAD_TOKEN,
    CHAT_COMPUTE_FAILED, CHAT_DEVICE_LOST, CHAT_BAD_VERSION
};
enum ChatFlag { CHAT_F_READY=1, CHAT_F_BUSY=2, CHAT_F_LOST=4 };

/* state：epoch/valid两个u64，context/vocab/creates/flags四个u32，
 * ledger SHA/整个boot SHA各32字节，成功dispatch/weight storage各u64。
 * valid只统计实际计算成功的输入，最后采样的next尚未进入KV。 */
static inline uint32_t chat_u32(const uint8_t *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static inline uint64_t chat_u64(const uint8_t *p)
{ return (uint64_t)chat_u32(p)|(uint64_t)chat_u32(p+4)<<32; }
static inline void chat_put32(uint8_t *p,uint32_t v)
{ for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(i*8)); }
static inline void chat_put64(uint8_t *p,uint64_t v)
{ chat_put32(p,(uint32_t)v);chat_put32(p+4,(uint32_t)(v>>32)); }
static inline void chat_head(uint8_t *p,uint16_t type,uint32_t bytes,uint64_t id)
{
    for(unsigned i=0;i<4;i++)p[i]=(uint8_t)CHAT_MAGIC[i];
    p[4]=CHAT_VERSION;p[5]=0;p[6]=(uint8_t)type;p[7]=(uint8_t)(type>>8);
    chat_put32(p+8,bytes);chat_put32(p+12,0);chat_put64(p+16,id);
}
#endif

/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_KERNEL_ABI_H
#define GPGPU_KERNEL_ABI_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "gpgpu_kernel_bodies.h"
#include "gpgpu_operator_bodies.h"
#include "gpgpu_stream_bodies.h"

/* 计算包ABI与PCI设备ABI独立：设备仍1.3，计算包首版1.0。
 * 文件、设备数据均小端；下方读写helper按字节操作，避免未对齐/宿主端序依赖。
 * 头不是签名，ID不是权限；GPUVM仍逐次检查数据的R/W/X。 */
#define GPGPU_KERNEL_ABI_MAJOR 1U
#define GPGPU_KERNEL_ABI_MINOR 0U
#define GPGPU_KERNEL_MAGIC 0x4b504747U /* 逐字节47 47 50 4b，即GGPK。 */
#define GPGPU_KERNEL_HEADER_BYTES 64U
#define GPGPU_KERNEL_ARGS_BYTES 64U
#define GPGPU_KERNEL_ARGS_SLOTS 8U
#define GPGPU_KERNEL_MAX_PACKAGE_BYTES 4096U
#define GPGPU_KERNEL_MAX_RANK 4U
#define GPGPU_KERNEL_SCRATCH_BYTES (256U << 10)
#define GPGPU_KERNEL_STEP_BYTES (64U << 10)
#define GPGPU_KERNEL_STEP_MACS 65536U
#define GPGPU_KERNEL_GPUVA_LIMIT UINT64_C(0x100000000)
/* 固定jal x0,+64：builtin直接跳过元数据。识别需要magic，不能仅凭PC/此指令。 */
#define GPGPU_KERNEL_ENTRY 0x0400006fU
#define GPGPU_KERNEL_HEADER_MAGIC 4U
#define GPGPU_KERNEL_HEADER_MAJOR 8U
#define GPGPU_KERNEL_HEADER_MINOR 10U
#define GPGPU_KERNEL_HEADER_SIZE 12U
#define GPGPU_KERNEL_HEADER_PACKAGE 16U
#define GPGPU_KERNEL_HEADER_ID 20U
#define GPGPU_KERNEL_HEADER_SCHEMA 24U
#define GPGPU_KERNEL_HEADER_FLAGS 28U
#define GPGPU_KERNEL_HEADER_RESERVED 32U

/* ID固定但分清“预留”和“已实现”。5A-5/6已登记ID1..18，DEMO只走builtin；旧ID不改，新格式用新schema。
 * 集合bit = 1ULL << (id-1)，id必须先检查1..64才允许移位。 */
#define GPGPU_KERNEL_DEMO_ADD1 1U
#define GPGPU_KERNEL_GEMM 2U
#define GPGPU_KERNEL_GEMV 3U
#define GPGPU_KERNEL_RMSNORM 4U
#define GPGPU_KERNEL_ROPE 5U
#define GPGPU_KERNEL_SOFTMAX 6U
#define GPGPU_KERNEL_QK 7U
#define GPGPU_KERNEL_PV 8U
#define GPGPU_KERNEL_MLP 9U
#define GPGPU_KERNEL_EMBEDDING 10U
#define GPGPU_KERNEL_LM_HEAD 11U
#define GPGPU_KERNEL_ARGMAX 12U
#define GPGPU_SCHEMA_ADD1_U32 1U
#define GPGPU_KERNEL_VECTOR_ADD 13U /* 新增ID，不能重用原先预留算子ID。 */
#define GPGPU_SCHEMA_GEMM_F32 0x101U
#define GPGPU_SCHEMA_GEMV_F32 0x102U
#define GPGPU_SCHEMA_VECTOR_F32 0x103U
/* FP32连续行主序；地址槽0/1/2，矩阵M/N/K槽3/4/5，6/7保留零。
 * vector只有槽3=n，4..7为零。GEMV强制N=1。输出禁止与输入相交。
 * 首版每次提交一个线程，尺寸<=4096，矩阵总MAC<=2^24，防恶意长任务。 */
#define GPGPU_KERNEL_DIM_LIMIT 4096U
#define GPGPU_KERNEL_MAC_LIMIT (UINT64_C(1) << 24)
#define GPGPU_KERNEL_MATH_ADDRESS_MASK 7U
#define GPGPU_KERNEL_BUILTIN_MASK UINT64_C(0x3ffff)
#define GPGPU_KERNEL_FAST_MASK UINT64_C(0x3fffe) /* 全部FP32算子；DEMO走builtin。 */
#define GPGPU_KERNEL_ADD1_PACKAGE_BYTES 84U
#define GPGPU_KERNEL_ADD1_ADDRESS_MASK 1U /* slot0=u32*，其余七槽必须0。 */

/* 状态是跨宿主/guest的计算契约值，不直接借用Linux负errno。 */
enum gpgpu_contract_status {
    GPGPU_CONTRACT_OK=0, GPGPU_CONTRACT_SHORT, GPGPU_CONTRACT_VERSION,
    GPGPU_CONTRACT_UNKNOWN, GPGPU_CONTRACT_SIZE, GPGPU_CONTRACT_RESERVED,
    GPGPU_CONTRACT_BODY, GPGPU_CONTRACT_ADDRESS, GPGPU_CONTRACT_SHAPE
};
static inline uint32_t gpgpu_kernel_le32(const uint8_t *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static inline uint64_t gpgpu_kernel_le64(const uint8_t *p)
{ return gpgpu_kernel_le32(p)|(uint64_t)gpgpu_kernel_le32(p+sizeof(uint32_t))<<32; }
static inline void gpgpu_kernel_put32(uint8_t *p,uint32_t x)
{ for(unsigned i=0;i<4;i++) p[i]=(uint8_t)(x>>(i*8)); }
static inline void gpgpu_kernel_put64(uint8_t *p,uint64_t x)
{ for(unsigned i=0;i<8;i++) p[i]=(uint8_t)(x>>(i*8)); }

/* 登记表样例完整字节生成：不依赖宿主struct布局或运行时汇编器。
 * body为lw指针/lw数据/addi/sw/ebreak。换body或工具链产物要登记新包。 */
static inline void gpgpu_kernel_add1_package(uint8_t out[GPGPU_KERNEL_ADD1_PACKAGE_BYTES])
{
    static const uint32_t body[]={0x00052283U,0x0002a303U,0x00130313U,0x0062a023U,0x00100073U};
    memset(out,0,GPGPU_KERNEL_ADD1_PACKAGE_BYTES);
    gpgpu_kernel_put32(out,GPGPU_KERNEL_ENTRY);
    gpgpu_kernel_put32(out+GPGPU_KERNEL_HEADER_MAGIC,GPGPU_KERNEL_MAGIC);
    out[GPGPU_KERNEL_HEADER_MAJOR]=GPGPU_KERNEL_ABI_MAJOR; out[GPGPU_KERNEL_HEADER_MINOR]=GPGPU_KERNEL_ABI_MINOR;
    gpgpu_kernel_put32(out+GPGPU_KERNEL_HEADER_SIZE,GPGPU_KERNEL_HEADER_BYTES);
    gpgpu_kernel_put32(out+GPGPU_KERNEL_HEADER_PACKAGE,GPGPU_KERNEL_ADD1_PACKAGE_BYTES);
    gpgpu_kernel_put32(out+GPGPU_KERNEL_HEADER_ID,GPGPU_KERNEL_DEMO_ADD1);
    gpgpu_kernel_put32(out+GPGPU_KERNEL_HEADER_SCHEMA,GPGPU_SCHEMA_ADD1_U32);
    for(unsigned i=0;i<5;i++) gpgpu_kernel_put32(out+GPGPU_KERNEL_HEADER_BYTES+i*4,body[i]);
}

/* 新算子的布局/地址/别名规则，在基本类型与编码定义之后引入。 */
#include "gpgpu_operator_abi.h"
#include "gpgpu_stream_abi.h"
static inline const uint32_t *gpgpu_kernel_body_lookup(uint32_t id,uint32_t *bytes)
{ return id>=14 ? gpgpu_stream_body(id,bytes) : gpgpu_operator_body(id,bytes); }

/* 可信登记表决定长度，guest头部长度只用于比对，绝不用于分配。 */
static inline uint32_t gpgpu_kernel_package_bytes(uint32_t id)
{
    if (id == GPGPU_KERNEL_DEMO_ADD1) return GPGPU_KERNEL_ADD1_PACKAGE_BYTES;
    if (id == GPGPU_KERNEL_VECTOR_ADD) return 64 + sizeof(gpgpu_body_vector_add);
    if (id == GPGPU_KERNEL_GEMM || id == GPGPU_KERNEL_GEMV) return 64 + sizeof(gpgpu_body_gemm);
    uint32_t bytes;
    gpgpu_kernel_body_lookup(id,&bytes);
    return bytes ? 64+bytes : 0;
}
static inline uint32_t gpgpu_kernel_schema(uint32_t id)
{
    switch (id) {
    case GPGPU_KERNEL_DEMO_ADD1: return GPGPU_SCHEMA_ADD1_U32;
    case GPGPU_KERNEL_VECTOR_ADD: return GPGPU_SCHEMA_VECTOR_F32;
    case GPGPU_KERNEL_GEMM: return GPGPU_SCHEMA_GEMM_F32;
    case GPGPU_KERNEL_GEMV: return GPGPU_SCHEMA_GEMV_F32;
    default: return (id>=4 && id<=12) || (id>=14 && id<=18) ? 0x100U+id : 0;
    }
}
/* 返回0表示未登记ID；调用者必须给出MAX_PACKAGE_BYTES容量的目标缓冲区。 */
static inline uint32_t gpgpu_kernel_package(uint32_t id, uint8_t *out)
{
    uint32_t size = gpgpu_kernel_package_bytes(id);
    const uint32_t *body = id == GPGPU_KERNEL_VECTOR_ADD ? gpgpu_body_vector_add : gpgpu_body_gemm;
    if ((id>=4 && id<=12) || (id>=14 && id<=18)) {uint32_t bytes;body=gpgpu_kernel_body_lookup(id,&bytes);}
    if (!size) return 0;
    if (id == GPGPU_KERNEL_DEMO_ADD1) { gpgpu_kernel_add1_package(out); return size; }
    memset(out, 0, size);
    gpgpu_kernel_put32(out, GPGPU_KERNEL_ENTRY);
    gpgpu_kernel_put32(out + 4, GPGPU_KERNEL_MAGIC);
    out[8] = GPGPU_KERNEL_ABI_MAJOR;
    gpgpu_kernel_put32(out + 12, GPGPU_KERNEL_HEADER_BYTES);
    gpgpu_kernel_put32(out + 16, size);
    gpgpu_kernel_put32(out + 20, id);
    gpgpu_kernel_put32(out + 24, gpgpu_kernel_schema(id));
    for (unsigned i = 0; i < (size - 64) / 4; i++) gpgpu_kernel_put32(out + 64 + i * 4, body[i]);
    return size;
}
static inline enum gpgpu_contract_status gpgpu_kernel_validate_header(const uint8_t *p, size_t n)
{
    if (n < GPGPU_KERNEL_HEADER_BYTES) return GPGPU_CONTRACT_SHORT;
    if (gpgpu_kernel_le32(p) != GPGPU_KERNEL_ENTRY || gpgpu_kernel_le32(p+4) != GPGPU_KERNEL_MAGIC) return GPGPU_CONTRACT_UNKNOWN;
    if (p[8] != 1 || p[9] || p[10] || p[11]) return GPGPU_CONTRACT_VERSION;
    uint32_t id = gpgpu_kernel_le32(p+20), size = gpgpu_kernel_package_bytes(id);
    if (!size || gpgpu_kernel_le32(p+24) != gpgpu_kernel_schema(id)) return GPGPU_CONTRACT_UNKNOWN;
    if (gpgpu_kernel_le32(p+12) != 64 || gpgpu_kernel_le32(p+16) != size) return GPGPU_CONTRACT_SIZE;
    for (unsigned i=28; i<64; i++) if (p[i]) return GPGPU_CONTRACT_RESERVED;
    return GPGPU_CONTRACT_OK;
}
static inline enum gpgpu_contract_status gpgpu_kernel_validate(const uint8_t *p, size_t n)
{
    enum gpgpu_contract_status status = gpgpu_kernel_validate_header(p,n);
    uint8_t expected[GPGPU_KERNEL_MAX_PACKAGE_BYTES];
    if (status) return status;
    uint32_t size = gpgpu_kernel_package(gpgpu_kernel_le32(p+20), expected);
    if (n != size) return GPGPU_CONTRACT_SIZE;
    return memcmp(p,expected,size) ? GPGPU_CONTRACT_BODY : GPGPU_CONTRACT_OK;
}
static inline enum gpgpu_contract_status gpgpu_kernel_validate_args(const uint8_t p[64])
{
    uint64_t va = gpgpu_kernel_le64(p);
    if (!va || (va&3) || va>GPGPU_KERNEL_GPUVA_LIMIT-4) return GPGPU_CONTRACT_ADDRESS;
    for (unsigned i=8; i<64; i++) if (p[i]) return GPGPU_CONTRACT_RESERVED;
    return GPGPU_CONTRACT_OK;
}
/* 上界先限制再乘，所有范围以u64计算；拒绝地址截断、空维和输出别名。
 * 校验只是算术条件；每次真正的数据访问仍须通过GPUVM权限/缺页机制。 */
static inline enum gpgpu_contract_status gpgpu_kernel_validate_math_args(uint32_t id, const uint8_t p[64])
{
    if (id == GPGPU_KERNEL_DEMO_ADD1) return gpgpu_kernel_validate_args(p);
    if (id>=4 && id<=12) return gpgpu_operator_validate_args(id,p);
    if (id>=14 && id<=18) return gpgpu_stream_validate(id,p);
    uint64_t a=gpgpu_kernel_le64(p), b=gpgpu_kernel_le64(p+8), c=gpgpu_kernel_le64(p+16);
    uint64_t m=gpgpu_kernel_le64(p+24), n=gpgpu_kernel_le64(p+32), k=gpgpu_kernel_le64(p+40);
    uint64_t as,bs,cs;
    if (id == GPGPU_KERNEL_VECTOR_ADD) {
        if (!m || m>GPGPU_KERNEL_DIM_LIMIT || n || k) return GPGPU_CONTRACT_SHAPE;
        as=bs=cs=m*4;
    } else {
        if (id != GPGPU_KERNEL_GEMM && id != GPGPU_KERNEL_GEMV) return GPGPU_CONTRACT_UNKNOWN;
        if (!m || !n || !k || m>4096 || n>4096 || k>4096 || m*n*k>GPGPU_KERNEL_MAC_LIMIT || (id==GPGPU_KERNEL_GEMV && n!=1)) return GPGPU_CONTRACT_SHAPE;
        as=m*k*4; bs=k*n*4; cs=m*n*4;
    }
    if (gpgpu_kernel_le64(p+48) || gpgpu_kernel_le64(p+56)) return GPGPU_CONTRACT_RESERVED;
    if (!a || !b || !c || ((a|b|c)&3) || a>GPGPU_KERNEL_GPUVA_LIMIT-as || b>GPGPU_KERNEL_GPUVA_LIMIT-bs || c>GPGPU_KERNEL_GPUVA_LIMIT-cs) return GPGPU_CONTRACT_ADDRESS;
    if ((c<a+as && a<c+cs) || (c<b+bs && b<c+cs)) return GPGPU_CONTRACT_ADDRESS;
    return GPGPU_CONTRACT_OK;
}
#endif

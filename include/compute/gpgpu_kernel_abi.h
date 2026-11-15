/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_KERNEL_ABI_H
#define GPGPU_KERNEL_ABI_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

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

/* ID固定但分清“预留”和“已实现”。5A-1只登记DEMO_ADD1，其余不可执行。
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
#define GPGPU_SCHEMA_GEMM_F32 0x101U /* 保留：A/B/C、M/N/K、ld打包、mode。 */
#define GPGPU_KERNEL_BUILTIN_MASK UINT64_C(1)
#define GPGPU_KERNEL_FAST_MASK UINT64_C(0) /* 5A-3前禁止声明fast可用。 */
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

/* 先检查固定头，再按可信表项长度读正文；绝不按guest声称的长度分配内存。
 * 成功仅表示包字节与登记项一致，尚未授权它的数据地址。 */
static inline enum gpgpu_contract_status gpgpu_kernel_validate_header(const uint8_t *p,size_t n)
{
    if(n<GPGPU_KERNEL_HEADER_BYTES) return GPGPU_CONTRACT_SHORT;
    if(gpgpu_kernel_le32(p)!=GPGPU_KERNEL_ENTRY || gpgpu_kernel_le32(p+GPGPU_KERNEL_HEADER_MAGIC)!=GPGPU_KERNEL_MAGIC)
        return GPGPU_CONTRACT_UNKNOWN;
    if(p[GPGPU_KERNEL_HEADER_MAJOR]!=GPGPU_KERNEL_ABI_MAJOR || p[GPGPU_KERNEL_HEADER_MAJOR+1] || p[GPGPU_KERNEL_HEADER_MINOR]!=GPGPU_KERNEL_ABI_MINOR || p[GPGPU_KERNEL_HEADER_MINOR+1]) return GPGPU_CONTRACT_VERSION;
    if(gpgpu_kernel_le32(p+GPGPU_KERNEL_HEADER_ID)!=GPGPU_KERNEL_DEMO_ADD1 ||
       gpgpu_kernel_le32(p+GPGPU_KERNEL_HEADER_SCHEMA)!=GPGPU_SCHEMA_ADD1_U32) return GPGPU_CONTRACT_UNKNOWN;
    if(gpgpu_kernel_le32(p+GPGPU_KERNEL_HEADER_SIZE)!=GPGPU_KERNEL_HEADER_BYTES || gpgpu_kernel_le32(p+GPGPU_KERNEL_HEADER_PACKAGE)!=GPGPU_KERNEL_ADD1_PACKAGE_BYTES) return GPGPU_CONTRACT_SIZE;
    for(unsigned i=GPGPU_KERNEL_HEADER_FLAGS;i<GPGPU_KERNEL_HEADER_BYTES;i++) if(p[i]) return GPGPU_CONTRACT_RESERVED;
    return GPGPU_CONTRACT_OK;
}
static inline enum gpgpu_contract_status gpgpu_kernel_validate(const uint8_t *p,size_t n)
{
    enum gpgpu_contract_status status=gpgpu_kernel_validate_header(p,n);
    uint8_t expected[GPGPU_KERNEL_ADD1_PACKAGE_BYTES];
    if(status) return status;
    if(n!=GPGPU_KERNEL_ADD1_PACKAGE_BYTES) return GPGPU_CONTRACT_SIZE;
    gpgpu_kernel_add1_package(expected);
    return memcmp(p,expected,sizeof(expected)) ? GPGPU_CONTRACT_BODY : GPGPU_CONTRACT_OK;
}
/* 数据地址slot0必须能覆盖完整u32且对齐；零指针不属于首版允许范围。
 * 其他schema尚未实现：不得拿未知schema当任意八槽参数放行。 */
static inline enum gpgpu_contract_status gpgpu_kernel_validate_args(const uint8_t p[GPGPU_KERNEL_ARGS_BYTES])
{
    uint64_t va=gpgpu_kernel_le64(p);
    if(!va || (va&3) || va>GPGPU_KERNEL_GPUVA_LIMIT-4) return GPGPU_CONTRACT_ADDRESS;
    for(unsigned i=8;i<GPGPU_KERNEL_HEADER_BYTES;i++) if(p[i]) return GPGPU_CONTRACT_RESERVED;
    return GPGPU_CONTRACT_OK;
}
#endif

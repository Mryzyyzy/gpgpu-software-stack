// SPDX-License-Identifier: MIT
#include <stddef.h>
#include <stdio.h>
#include "gpgpu_abi.h"
#include "gpgpu_abi_v2.h"
#include "gpgpu_abi_v3.h"

/* v2 复用 64B v1 头：改语义时不允许暗中改变环形队列槽宽。 */
/* 先约束二进制布局，再验证1024*1024*4KiB确实覆盖4GiB、寄存器不碰MSI-X、
 * 地址位与reserved无重叠。这里不启动QEMU，功能正确性由GPUVM QTest负责。 */
_Static_assert(sizeof(GPGPUCommandDescriptor) == GPGPU_V2_DESC_BYTES,
               "descriptor must remain 64 bytes");
_Static_assert(offsetof(GPGPUCommandDescriptor, payload) == 24,
               "payload offset changed");
_Static_assert(GPGPU_V2_TABLE_BYTES == GPGPU_V2_ENTRIES * 8,
               "PTE table size mismatch");
_Static_assert((unsigned long long)GPGPU_V2_ENTRIES * GPGPU_V2_ENTRIES *
               GPGPU_V2_PAGE_BYTES == GPGPU_V2_GPUVA_LIMIT,
               "two-level table does not cover 32-bit GPUVA");
_Static_assert(GPGPU_V2_DESC_VERSION != GPGPU_ABI_VERSION_MAJOR,
               "v1 and v2 descriptors must be distinguishable");
_Static_assert(GPGPU_V2_REG_ENGINE_STATUS < 0xfe000,
               "new MMIO overlaps MSI-X table");
_Static_assert((GPGPU_V2_PTE_ADDR_MASK & GPGPU_V2_PTE_RESERVED_MASK) == 0,
               "address and reserved bits overlap");
_Static_assert(GPGPU_V2_COPY_RESERVED_START < 40,
               "COPY payload reserve region invalid");

/* v3只新增控制/记录格式，descriptor沿用v2。按偏移写DMA记录，静态断言
 * 最后lane+reserved恰好64B、身份字段自然对齐、FQ和mailbox互不覆盖。
 * 此门禁只验证布局，不代表Linux已经启用设备replay或实现fault worker。
 */
_Static_assert(GPGPU_V3_ABI_VERSION == 0x00010002U, "ABI 1.2");
_Static_assert(GPGPU_V3_CAP_REPLAY == (1U << 7), "replay device bit");
_Static_assert(GPGPU_V3_FAULT_BYTES == 64U, "fault record width");
_Static_assert(GPGPU_V3_F_LANE + 2 == GPGPU_V3_FAULT_BYTES, "fault reserved byte");
_Static_assert(GPGPU_V3_F_CONTEXT_EPOCH % 8 == 0 &&
               GPGPU_V3_F_RESET_EPOCH % 8 == 0 &&
               GPGPU_V3_F_SEQNO % 8 == 0 && GPGPU_V3_F_TOKEN % 8 == 0 &&
               GPGPU_V3_F_GPUVA % 8 == 0, "fault u64 alignment");
_Static_assert(GPGPU_V3_REG_TASK_TIMEOUT < GPGPU_V3_REG_CONTROL_CMD,
               "FQ and mailbox overlap");
_Static_assert(GPGPU_V3_REG_EXEC_STATUS < 0xfe000, "mailbox overlaps MSI-X");

int main(void)
{
    puts("GPGPU 设备 ABI v2 布局检查通过（协议检查，非 QEMU 功能测试）");
    return 0;
}

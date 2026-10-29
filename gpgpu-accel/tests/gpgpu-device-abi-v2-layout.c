// SPDX-License-Identifier: MIT
#include <stddef.h>
#include <stdio.h>
#include "gpgpu_abi.h"
#include "gpgpu_abi_v2.h"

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

int main(void)
{
    puts("GPGPU 设备 ABI v2 布局检查通过（协议检查，非 QEMU 功能测试）");
    return 0;
}

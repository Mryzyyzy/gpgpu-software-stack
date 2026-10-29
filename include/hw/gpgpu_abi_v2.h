/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V2_H
#define GPGPU_ABI_V2_H

/* GPUVM 研究线 ABI 1.1；默认设备保留 1.0，软件栈持有逐字节一致的副本。 */
#define GPGPU_V2_ABI_VERSION     0x00010001U
#define GPGPU_V2_DESC_VERSION    2U
#define GPGPU_V2_DESC_BYTES      64U
#define GPGPU_V2_CAP_GPUVM       (1U << 6)
#define GPGPU_V2_CAP_ENGINE_RESET (1U << 8) /* bit7 保留给尚未实现的 fault replay。 */
#define GPGPU_V2_CAP_BATCH_IRQ    (1U << 9)
#define GPGPU_V2_DESC_QUIET       (1U << 0) /* 数据命令不发完成 IRQ，由终态 FENCE 发。 */
#define GPGPU_V2_MAX_CONTEXTS    64U
#define GPGPU_V2_GPUVA_BITS      32U
#define GPGPU_V2_PAGE_BYTES      4096U
#define GPGPU_V2_TABLE_BYTES     8192U
#define GPGPU_V2_ENTRIES         1024U
#define GPGPU_V2_GPUVA_MIN       0x00010000ULL
#define GPGPU_V2_GPUVA_LIMIT     0x100000000ULL

/* BAR0 0x0600-0x0644 为 context/reset 寄存器；MSI-X 位于 0xfe000 之后。 */
#define GPGPU_V2_REG_CTX_SELECT      0x0600U
#define GPGPU_V2_REG_CTX_ROOT_LO     0x0604U
#define GPGPU_V2_REG_CTX_ROOT_HI     0x0608U
#define GPGPU_V2_REG_CTX_CTRL        0x060cU
#define GPGPU_V2_REG_CTX_STATUS      0x0610U
#define GPGPU_V2_REG_CTX_FAULT_LO    0x0614U
#define GPGPU_V2_REG_CTX_FAULT_HI    0x0618U
#define GPGPU_V2_REG_CTX_FAULT_INFO  0x061cU
#define GPGPU_V2_REG_CTX_EPOCH_LO   0x0620U
#define GPGPU_V2_REG_CTX_EPOCH_HI   0x0624U
#define GPGPU_V2_REG_CTX_FAULT_SEQ_LO 0x0628U
#define GPGPU_V2_REG_CTX_FAULT_SEQ_HI 0x062cU
#define GPGPU_V2_REG_CTX_COUNT      0x0630U
#define GPGPU_V2_REG_RESET_EPOCH_LO 0x0634U
#define GPGPU_V2_REG_RESET_EPOCH_HI 0x0638U
#define GPGPU_V2_REG_ENGINE_RESET   0x0640U
#define GPGPU_V2_REG_ENGINE_STATUS  0x0644U

/* 只读设备级64位累计计数；按HI/LO/HI读取，full reset清零。 */
#define GPGPU_V2_REG_TLB_HITS_LO    0x0650U
#define GPGPU_V2_REG_TLB_HITS_HI    0x0654U
#define GPGPU_V2_REG_TLB_MISSES_LO  0x0658U
#define GPGPU_V2_REG_TLB_MISSES_HI  0x065cU
#define GPGPU_V2_REG_PTE_READS_LO   0x0660U
#define GPGPU_V2_REG_PTE_READS_HI   0x0664U
#define GPGPU_V2_REG_TLB_EVICT_LO   0x0668U
#define GPGPU_V2_REG_TLB_EVICT_HI   0x066cU

#define GPGPU_V2_CTX_CREATE        (1U << 0)
#define GPGPU_V2_CTX_DESTROY       (1U << 1)
#define GPGPU_V2_ENGINE_RESET_REQ  (1U << 0)
#define GPGPU_V2_ENGINE_RESET_DONE (1U << 0)
#define GPGPU_V2_ENGINE_RESET_BUSY (1U << 1)
#define GPGPU_V2_CTX_VALID         (1U << 0)
#define GPGPU_V2_CTX_FAULT         (1U << 1)
#define GPGPU_V2_CTX_STOPPED       (1U << 2)
#define GPGPU_V2_CTX_BUSY          (1U << 3)
#define GPGPU_V2_FAULT_ACCESS_MASK 0x3U
#define GPGPU_V2_FAULT_ACCESS_R    0U
#define GPGPU_V2_FAULT_ACCESS_W    1U
#define GPGPU_V2_FAULT_ACCESS_X    2U
#define GPGPU_V2_FAULT_REASON_SHIFT 8U
#define GPGPU_V2_FAULT_UNMAPPED    1U
#define GPGPU_V2_FAULT_FORMAT      2U
#define GPGPU_V2_FAULT_PERMISSION  3U
#define GPGPU_V2_FAULT_DMA         4U
#define GPGPU_V2_FAULT_VRAM        5U
#define GPGPU_V2_FAULT_ENGINE_SHIFT 16U
#define GPGPU_V2_FAULT_ENGINE_COMPUTE 1U
#define GPGPU_V2_FAULT_ENGINE_COPY    2U
/* 目录和 leaf 都是 little-endian u64，非法位必须引发格式 fault。 */
#define GPGPU_V2_PTE_VALID         (1ULL << 0)
#define GPGPU_V2_PTE_TABLE         (1ULL << 1)
#define GPGPU_V2_PTE_READ          (1ULL << 2)
#define GPGPU_V2_PTE_WRITE         (1ULL << 3)
#define GPGPU_V2_PTE_EXEC          (1ULL << 4)
#define GPGPU_V2_PTE_VRAM          (1ULL << 5)
#define GPGPU_V2_PTE_ADDR_MASK     0xfffffffffffff000ULL
#define GPGPU_V2_PTE_RESERVED_MASK 0x0000000000000fc0ULL

#define GPGPU_V2_CMD_VM_BIND       4U
#define GPGPU_V2_CMD_COPY          5U
#define GPGPU_V2_BIND_PUBLISH      1U
#define GPGPU_V2_BIND_INVALIDATE   2U
#define GPGPU_V2_BIND_REPLACE      3U

/* 描述符头沿用 v1: version/opcode/flags/size/reserved/context/seqno。 */
#define GPGPU_V2_BIND_GPUVA_OFF       0U
#define GPGPU_V2_BIND_LENGTH_OFF      8U
#define GPGPU_V2_BIND_ROOT_OFF       16U
#define GPGPU_V2_BIND_OP_OFF         24U
#define GPGPU_V2_BIND_FLAGS_OFF      28U
#define GPGPU_V2_BIND_GENERATION_OFF 32U
#define GPGPU_V2_COPY_SRC_OFF          0U
#define GPGPU_V2_COPY_DST_OFF          8U
#define GPGPU_V2_COPY_LENGTH_OFF      16U
#define GPGPU_V2_COPY_RESERVED_START  20U

#endif

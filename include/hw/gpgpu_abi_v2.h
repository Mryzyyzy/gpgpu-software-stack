/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V2_H
#define GPGPU_ABI_V2_H

/*
 * 设备 GPUVM 协议 v2（设备 ABI 1.1）。
 *
 * 适用范围：
 *   - 默认设备仍按 ABI 1.0 运行；打开 experimental-gpuvm 后才暴露本组
 *     能力位、BAR0 寄存器和 VM_BIND/COPY 命令。
 *   - descriptor 继续使用 v1 的 64 字节头，payload 布局由 opcode 决定。
 *   - 本文件描述设备线协议，不是用户 UAPI；寄存器偏移都相对 BAR0。
 *   - 所有寄存器按 32 位小端访问；LO/HI 成对的 64 位值先写参数，
 *     再由命令寄存器整体提交。
 */

/* ------------------------------------------------------------------------- */
/* 版本、能力和布局限制                                                      */
/* ------------------------------------------------------------------------- */

#define GPGPU_V2_ABI_VERSION      0x00010001U   /* 设备 ABI 1.1 */
#define GPGPU_V2_DESC_VERSION     2U   /* VM_BIND/COPY descriptor 版本号 */
#define GPGPU_V2_DESC_BYTES       64U   /* descriptor 固定 64 字节 */

#define GPGPU_V2_CAP_GPUVM        (1U << 6)   /* 支持 GPUVM 与 GPUVA 命令 */
#define GPGPU_V2_CAP_ENGINE_RESET (1U << 8)   /* 支持 engine reset；bit7 预留给 fault replay */
#define GPGPU_V2_CAP_BATCH_IRQ    (1U << 9)   /* 支持 QUIET 批量完成，只由终态 FENCE 发 IRQ */

#define GPGPU_V2_DESC_QUIET       (1U << 0)   /* 数据命令不发完成 IRQ，由终态 FENCE 发 */

#define GPGPU_V2_MAX_CONTEXTS     64U   /* 设备支持的逻辑 context 数 */
#define GPGPU_V2_GPUVA_BITS       32U   /* GPUVA 位宽 */
#define GPGPU_V2_PAGE_BYTES       4096U   /* GPUVA 映射页大小 */
#define GPGPU_V2_TABLE_BYTES      8192U   /* 页表页大小：1024 项 × 8 字节 */
#define GPGPU_V2_ENTRIES          1024U   /* 每级页表项数 */
#define GPGPU_V2_GPUVA_MIN        0x00010000ULL   /* GPUVA 下界，低 64 KiB 保留 */
#define GPGPU_V2_GPUVA_LIMIT      0x100000000ULL   /* GPUVA 上界，4 GiB */

/* ------------------------------------------------------------------------- */
/* BAR0：context 和 engine reset 寄存器                                      */
/* ------------------------------------------------------------------------- */

/* BAR0 0x0600-0x0644 为 context/reset 寄存器；MSI-X 位于 0xfe000 之后。 */
#define GPGPU_V2_REG_CTX_SELECT       0x0600U   /* 选择 context 索引；0 保留，不指向有效 context */
#define GPGPU_V2_REG_CTX_ROOT_LO      0x0604U   /* 根页表 DMA 地址低 32 位 */
#define GPGPU_V2_REG_CTX_ROOT_HI      0x0608U   /* 根页表 DMA 地址高 32 位 */
#define GPGPU_V2_REG_CTX_CTRL         0x060cU   /* context 控制：CREATE/DESTROY */
#define GPGPU_V2_REG_CTX_STATUS       0x0610U   /* context 状态：VALID/FAULT/STOPPED/BUSY */
#define GPGPU_V2_REG_CTX_FAULT_LO     0x0614U   /* 出错 GPUVA 低 32 位 */
#define GPGPU_V2_REG_CTX_FAULT_HI     0x0618U   /* 出错 GPUVA 高 32 位 */
#define GPGPU_V2_REG_CTX_FAULT_INFO   0x061cU   /* 打包的 access/reason/engine */
#define GPGPU_V2_REG_CTX_EPOCH_LO     0x0620U   /* context epoch 低 32 位 */
#define GPGPU_V2_REG_CTX_EPOCH_HI     0x0624U   /* context epoch 高 32 位 */
#define GPGPU_V2_REG_CTX_FAULT_SEQ_LO 0x0628U   /* 触发 fault 的命令 seqno 低 32 位 */
#define GPGPU_V2_REG_CTX_FAULT_SEQ_HI 0x062cU   /* 触发 fault 的命令 seqno 高 32 位 */
#define GPGPU_V2_REG_CTX_COUNT        0x0630U   /* 设备支持的 context 总数 */
#define GPGPU_V2_REG_RESET_EPOCH_LO   0x0634U   /* 设备 reset epoch 低 32 位 */
#define GPGPU_V2_REG_RESET_EPOCH_HI   0x0638U   /* 设备 reset epoch 高 32 位 */
#define GPGPU_V2_REG_ENGINE_RESET     0x0640U   /* 写 ENGINE_RESET_REQ 请求 engine reset */
#define GPGPU_V2_REG_ENGINE_STATUS    0x0644U   /* engine reset 完成/忙状态 */

/* ------------------------------------------------------------------------- */
/* BAR0：只读 TLB/页表统计                                                   */
/* ------------------------------------------------------------------------- */

/* 设备级 64 位累计计数；按 HI/LO/HI 读取避免撕裂；full reset 清零。 */
#define GPGPU_V2_REG_TLB_HITS_LO      0x0650U
#define GPGPU_V2_REG_TLB_HITS_HI      0x0654U
#define GPGPU_V2_REG_TLB_MISSES_LO    0x0658U
#define GPGPU_V2_REG_TLB_MISSES_HI    0x065cU
#define GPGPU_V2_REG_PTE_READS_LO     0x0660U
#define GPGPU_V2_REG_PTE_READS_HI     0x0664U
#define GPGPU_V2_REG_TLB_EVICT_LO     0x0668U
#define GPGPU_V2_REG_TLB_EVICT_HI     0x066cU

/* ------------------------------------------------------------------------- */
/* context 控制、状态和 engine reset 位                                      */
/* ------------------------------------------------------------------------- */

#define GPGPU_V2_CTX_CREATE       (1U << 0)   /* 写 CTX_CTRL：创建 context */
#define GPGPU_V2_CTX_DESTROY      (1U << 1)   /* 写 CTX_CTRL：销毁 context */

#define GPGPU_V2_ENGINE_RESET_REQ  (1U << 0)   /* 写 ENGINE_RESET：请求复位 */
#define GPGPU_V2_ENGINE_RESET_DONE (1U << 0)   /* 读 ENGINE_STATUS：复位完成 */
#define GPGPU_V2_ENGINE_RESET_BUSY (1U << 1)   /* 读 ENGINE_STATUS：复位进行中 */

#define GPGPU_V2_CTX_VALID        (1U << 0)   /* context 已创建且可用 */
#define GPGPU_V2_CTX_FAULT        (1U << 1)   /* context 记录到 fault */
#define GPGPU_V2_CTX_STOPPED      (1U << 2)   /* context 已停止，不能再执行 */
#define GPGPU_V2_CTX_BUSY         (1U << 3)   /* context 正在执行命令 */

/* ------------------------------------------------------------------------- */
/* fault_info 编码：access(bit0-1) + reason(bit8+) + engine(bit16+)           */
/* ------------------------------------------------------------------------- */

#define GPGPU_V2_FAULT_ACCESS_MASK  0x3U   /* 低 2 位：访问类型 */
#define GPGPU_V2_FAULT_ACCESS_R     0U   /* 读 */
#define GPGPU_V2_FAULT_ACCESS_W     1U   /* 写 */
#define GPGPU_V2_FAULT_ACCESS_X     2U   /* 执行 */

#define GPGPU_V2_FAULT_REASON_SHIFT 8U   /* reason 从 bit8 开始 */
#define GPGPU_V2_FAULT_UNMAPPED     1U   /* GPUVA 未映射 */
#define GPGPU_V2_FAULT_FORMAT       2U   /* PTE/descriptor 格式错误 */
#define GPGPU_V2_FAULT_PERMISSION   3U   /* 权限不足 */
#define GPGPU_V2_FAULT_DMA          4U   /* PCI DMA 访问失败 */
#define GPGPU_V2_FAULT_VRAM         5U   /* VRAM 范围非法 */

#define GPGPU_V2_FAULT_ENGINE_SHIFT 16U   /* engine 从 bit16 开始 */
#define GPGPU_V2_FAULT_ENGINE_COMPUTE 1U   /* COMPUTE 引擎 */
#define GPGPU_V2_FAULT_ENGINE_COPY    2U   /* COPY 引擎 */

/* ------------------------------------------------------------------------- */
/* 页表项（PTE）格式                                                        */
/* ------------------------------------------------------------------------- */

/* 目录和 leaf 都是 little-endian u64；非法保留位必须引发格式 fault。 */
#define GPGPU_V2_PTE_VALID        (1ULL << 0)   /* 项有效 */
#define GPGPU_V2_PTE_TABLE        (1ULL << 1)   /* 指向下一级页表 */
#define GPGPU_V2_PTE_READ         (1ULL << 2)   /* 允许读 */
#define GPGPU_V2_PTE_WRITE        (1ULL << 3)   /* 允许写 */
#define GPGPU_V2_PTE_EXEC         (1ULL << 4)   /* 允许执行 */
#define GPGPU_V2_PTE_VRAM         (1ULL << 5)   /* 地址是 VRAM 偏移，不是 DMA 地址 */
#define GPGPU_V2_PTE_ADDR_MASK    0xfffffffffffff000ULL   /* 4 KiB 对齐的地址位 */
#define GPGPU_V2_PTE_RESERVED_MASK 0x0000000000000fc0ULL   /* bit6-11 必须为 0 */

/* ------------------------------------------------------------------------- */
/* descriptor opcode 和 payload 偏移                                         */
/* ------------------------------------------------------------------------- */

#define GPGPU_V2_CMD_VM_BIND       4U   /* VM_BIND 命令 */
#define GPGPU_V2_CMD_COPY          5U   /* GPUVA COPY 命令 */

#define GPGPU_V2_BIND_PUBLISH      1U   /* 安装新映射 */
#define GPGPU_V2_BIND_INVALIDATE   2U   /* 撤销映射 */
#define GPGPU_V2_BIND_REPLACE      3U   /* 替换映射 */

/* descriptor 头沿用 v1：version/opcode/flags/size/reserved/context/seqno。
 * 以下偏移都从 payload[0] 算起，即整个 descriptor 的 0x18。 */
#define GPGPU_V2_BIND_GPUVA_OFF       0U   /* u64：起始 GPUVA */
#define GPGPU_V2_BIND_LENGTH_OFF      8U   /* u64：映射长度 */
#define GPGPU_V2_BIND_ROOT_OFF       16U   /* u64：新根页表 DMA 地址 */
#define GPGPU_V2_BIND_OP_OFF         24U   /* u32：PUBLISH/INVALIDATE/REPLACE */
#define GPGPU_V2_BIND_FLAGS_OFF      28U   /* u32：命令标志 */
#define GPGPU_V2_BIND_GENERATION_OFF 32U   /* u64：页表/映射代次 */

#define GPGPU_V2_COPY_SRC_OFF          0U   /* u64：源 GPUVA */
#define GPGPU_V2_COPY_DST_OFF          8U   /* u64：目标 GPUVA */
#define GPGPU_V2_COPY_LENGTH_OFF      16U   /* u32：拷贝长度 */
#define GPGPU_V2_COPY_RESERVED_START  20U   /* payload[20..39] 必须为 0 */

#endif   /* GPGPU_ABI_V2_H */

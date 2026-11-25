/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V3_H
#define GPGPU_ABI_V3_H

#include "gpgpu_abi_v2.h"

/*
 * 设备协议 1.2：fault replay + 维护 mailbox 扩展。
 *
 * 适用范围：
 *   - 只在 experimental-replay=on 时启用；descriptor 仍是 v2 的 64 字节。
 *   - 用户进程不直接写这些寄存器；驱动必须先完成范围授权和 DMA 映射。
 *   - 所有寄存器都是 BAR0 字节偏移、自然对齐 32 位、小端。
 *   - LO/HI 只暂存 64 位参数，写 CONTROL_CMD 才整体锁存，因此设备
 *     不会看到写了一半的地址或 token。
 */

/* ------------------------------------------------------------------------- */
/* 版本和资源上限                                                            */
/* ------------------------------------------------------------------------- */

#define GPGPU_V3_ABI_VERSION          0x00010002U   /* 设备 ABI 1.2 */
#define GPGPU_V3_CAP_REPLAY           (1U << 7)   /* 支持 fault replay */
#define GPGPU_V3_USERVA_LIMIT         0x80000000ULL   /* userptr VA 上界：2 GiB */
#define GPGPU_V3_FAULT_VERSION        1U   /* fault 记录版本 */
#define GPGPU_V3_FAULT_BYTES          64U   /* 每条 fault 记录 64 字节 */
#define GPGPU_V3_FAULT_MIN_ENTRIES    2U   /* fault queue 最少 2 项 */
#define GPGPU_V3_FAULT_MAX_ENTRIES    64U   /* fault queue 最多 64 项 */
#define GPGPU_V3_STEP_INSTRUCTIONS    256U   /* 暂停前最多执行的指令数 */
#define GPGPU_V3_REPAIR_TIMEOUT_MS    1000U   /* 设备等待修复命令的毫秒数 */
#define GPGPU_V3_TASK_TIMEOUT_MS      5000U   /* 单任务总超时毫秒数 */
#define GPGPU_V3_MAX_FAULTS           1024U   /* 单任务最多处理的 fault 数 */

/* ------------------------------------------------------------------------- */
/* BAR0：fault queue（FQ）                                                   */
/* ------------------------------------------------------------------------- */

/*
 * fault queue 位于 guest coherent RAM：
 *   - 设备先写完整 64 字节记录，再发布 PRODUCER；
 *   - 驱动先读 PRODUCER 并 dma_rmb()，处理完再写 CONSUMER；
 *   - producer/consumer 是 u32 回绕计数，数组下标 = counter & (size - 1)；
 *   - IRQ ACK 不消费记录，也不恢复被暂停的执行器，恢复必须走 CONTROL_CMD。
 */
#define GPGPU_V3_REG_FQ_BASE_LO       0x0700U   /* FQ DMA 基地址低 32 位 */
#define GPGPU_V3_REG_FQ_BASE_HI       0x0704U   /* FQ DMA 基地址高 32 位 */
#define GPGPU_V3_REG_FQ_SIZE          0x0708U   /* FQ 项数，2..64 */
#define GPGPU_V3_REG_FQ_PRODUCER      0x070cU   /* 设备写入的生产者计数 */
#define GPGPU_V3_REG_FQ_CONSUMER      0x0710U   /* 驱动写入的消费者计数 */
#define GPGPU_V3_REG_FQ_CTRL          0x0714U   /* FQ 控制：ENABLE */
#define GPGPU_V3_REG_FQ_STATUS        0x0718U   /* FQ 状态：ERROR */
#define GPGPU_V3_REG_STEP_BUDGET      0x071cU   /* 单次放行执行的指令预算 */
#define GPGPU_V3_REG_REPAIR_TIMEOUT   0x0720U   /* 等待修复的超时毫秒数 */
#define GPGPU_V3_REG_TASK_TIMEOUT     0x0724U   /* 单任务总超时毫秒数 */

#define GPGPU_V3_FQ_ENABLE            (1U << 0)   /* FQ_CTRL：启用 fault queue */
#define GPGPU_V3_FQ_ERROR             (1U << 0)   /* FQ_STATUS：队列错误 */
#define GPGPU_V3_IRQ_FAULT            (1U << 3)   /* IRQ 原因位：fault replay */
#define GPGPU_V3_MSIX_FAULT           3U   /* MSI-X 向量索引：fault */

/* ------------------------------------------------------------------------- */
/* BAR0：维护 mailbox（独立于普通 command ring）                             */
/* ------------------------------------------------------------------------- */

/*
 * 暂停的任务不占用控制命令的消费位置，所以修复命令走独立 mailbox。
 *
 * 身份字段：
 *   - EPOCH 是任务开始时的 context 代次；
 *   - SEQ 是触发暂停的命令序号；
 *   - TOKEN 在一次暂停内有效，RESUME/ABORT 后失效，reset 后绝不复用；
 *   - ROOT/GEN 用于 INSTALL_ROOT：GEN 是新 PTE 代次，允许递增但不改 EPOCH。
 */
#define GPGPU_V3_REG_CONTROL_CMD      0x0740U   /* 命令码：QUIESCE/INSTALL_ROOT/RESUME/ABORT */
#define GPGPU_V3_REG_CONTROL_CONTEXT  0x0744U   /* 目标 context ID */
#define GPGPU_V3_REG_CONTROL_EPOCH_LO 0x0748U   /* 期望 context epoch 低 32 位 */
#define GPGPU_V3_REG_CONTROL_EPOCH_HI 0x074cU   /* 期望 context epoch 高 32 位 */
#define GPGPU_V3_REG_CONTROL_SEQ_LO   0x0750U   /* 暂停点 seqno 低 32 位 */
#define GPGPU_V3_REG_CONTROL_SEQ_HI   0x0754U   /* 暂停点 seqno 高 32 位 */
#define GPGPU_V3_REG_CONTROL_TOKEN_LO 0x0758U   /* resume/abort token 低 32 位 */
#define GPGPU_V3_REG_CONTROL_TOKEN_HI 0x075cU   /* resume/abort token 高 32 位 */
#define GPGPU_V3_REG_CONTROL_ROOT_LO  0x0760U   /* INSTALL_ROOT 新根 DMA 地址低 32 位 */
#define GPGPU_V3_REG_CONTROL_ROOT_HI  0x0764U   /* INSTALL_ROOT 新根 DMA 地址高 32 位 */
#define GPGPU_V3_REG_CONTROL_GEN_LO   0x0768U   /* 新 PTE 代次低 32 位 */
#define GPGPU_V3_REG_CONTROL_GEN_HI   0x076cU   /* 新 PTE 代次高 32 位 */
#define GPGPU_V3_REG_CONTROL_STATUS   0x0770U   /* 命令完成状态 */
#define GPGPU_V3_REG_TOKEN_LO         0x0774U   /* 设备返回的 token 低 32 位 */
#define GPGPU_V3_REG_TOKEN_HI         0x0778U   /* 设备返回的 token 高 32 位 */
#define GPGPU_V3_REG_EXEC_STATUS      0x0780U   /* 被暂停执行器的状态 */

#define GPGPU_V3_CONTROL_QUIESCE      1U   /* 暂停执行器并返回 fault 身份 */
#define GPGPU_V3_CONTROL_INSTALL_ROOT 2U   /* 安装新的页表根 */
#define GPGPU_V3_CONTROL_RESUME       3U   /* 用 token 恢复暂停的执行器 */
#define GPGPU_V3_CONTROL_ABORT        4U   /* 用 token 放弃暂停的执行器 */
/* 编号 5 预留给 4B 维护复制；当前必须返回 BAD_ARGUMENT，不能宣称迁移已实现。 */

#define GPGPU_V3_CONTROL_DONE         (1U << 0)   /* 命令成功完成 */
#define GPGPU_V3_CONTROL_BAD_IDENTITY (1U << 1)   /* context/epoch/seq/token 不匹配 */
#define GPGPU_V3_CONTROL_BAD_STATE    (1U << 2)   /* 当前状态不允许该命令 */
#define GPGPU_V3_CONTROL_BAD_ARGUMENT (1U << 3)   /* 参数非法或功能未实现 */

#define GPGPU_V3_EXEC_ACTIVE          (1U << 0)   /* 执行器正在运行 */
#define GPGPU_V3_EXEC_PAUSED          (1U << 1)   /* 执行器已暂停 */
#define GPGPU_V3_EXEC_FAULT           (1U << 2)   /* 执行器处于 fault 状态 */

/* ------------------------------------------------------------------------- */
/* fault 记录字段偏移（64 字节记录，little-endian）                          */
/* ------------------------------------------------------------------------- */

/*
 * 不使用宿主结构体布局跨 PCI DMA 传输，避免 padding/endian 歧义。
 * 未列出的最后一个字节 reserved 必须为 0。
 */
#define GPGPU_V3_F_VERSION            0U   /* u16：记录版本 */
#define GPGPU_V3_F_SIZE               2U   /* u16：记录字节数 */
#define GPGPU_V3_F_CONTEXT            4U   /* u32：context ID */
#define GPGPU_V3_F_CONTEXT_EPOCH      8U   /* u64：context 代次 */
#define GPGPU_V3_F_RESET_EPOCH       16U   /* u64：设备 reset 代次 */
#define GPGPU_V3_F_SEQNO             24U   /* u64：触发 fault 的命令序号 */
#define GPGPU_V3_F_TOKEN             32U   /* u64：本次暂停的恢复 token */
#define GPGPU_V3_F_GPUVA             40U   /* u64：出错 GPUVA */
#define GPGPU_V3_F_INFO              48U   /* u32：沿用 v2 的 access/reason/engine */
#define GPGPU_V3_F_PC                52U   /* u32：fault 时程序计数器 */
#define GPGPU_V3_F_BLOCK             56U   /* u32：线性 block 号 */
#define GPGPU_V3_F_WARP              60U   /* u16：warp 号 */
#define GPGPU_V3_F_LANE              62U   /* u8：lane 号；byte63 保留为 0 */

#endif   /* GPGPU_ABI_V3_H */

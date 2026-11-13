/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V3_H
#define GPGPU_ABI_V3_H

#include "gpgpu_abi_v2.h"

/* 阶段4A设备协议1.2：仅experimental-replay=on启用；descriptor仍为v2/64B。
 * 用户进程不直接写这些寄存器，真实驱动必须先完成范围授权和DMA映射。
 * 下列寄存器均为BAR0字节偏移、自然对齐32位、小端；LO/HI只暂存参数，
 * 写CONTROL_CMD才整体锁存，因此参数尚未写完时设备不会访问半个64位地址。 */
#define GPGPU_V3_ABI_VERSION          0x00010002U
#define GPGPU_V3_CAP_REPLAY           (1U << 7)
#define GPGPU_V3_USERVA_LIMIT         0x80000000ULL
#define GPGPU_V3_FAULT_VERSION        1U
#define GPGPU_V3_FAULT_BYTES          64U
#define GPGPU_V3_FAULT_MIN_ENTRIES    2U
#define GPGPU_V3_FAULT_MAX_ENTRIES    64U
#define GPGPU_V3_STEP_INSTRUCTIONS    256U
#define GPGPU_V3_REPAIR_TIMEOUT_MS    1000U
#define GPGPU_V3_TASK_TIMEOUT_MS      5000U
#define GPGPU_V3_MAX_FAULTS           1024U

/* fault queue在guest coherent RAM；设备先写完整64B记录，再发布PRODUCER。
 * 驱动消费时先读producer并dma_rmb()，处理后写CONSUMER；计数是u32回绕，
 * 数组下标是counter&(size-1)。IRQ ACK不消费记录，也不恢复暂停的执行器。 */
#define GPGPU_V3_REG_FQ_BASE_LO       0x0700U
#define GPGPU_V3_REG_FQ_BASE_HI       0x0704U
#define GPGPU_V3_REG_FQ_SIZE          0x0708U
#define GPGPU_V3_REG_FQ_PRODUCER      0x070cU
#define GPGPU_V3_REG_FQ_CONSUMER      0x0710U
#define GPGPU_V3_REG_FQ_CTRL          0x0714U
#define GPGPU_V3_REG_FQ_STATUS        0x0718U
#define GPGPU_V3_REG_STEP_BUDGET      0x071cU
#define GPGPU_V3_REG_REPAIR_TIMEOUT   0x0720U
#define GPGPU_V3_REG_TASK_TIMEOUT     0x0724U
#define GPGPU_V3_FQ_ENABLE            (1U << 0)
#define GPGPU_V3_FQ_ERROR             (1U << 0)
#define GPGPU_V3_IRQ_FAULT            (1U << 3)
#define GPGPU_V3_MSIX_FAULT           3U

/* 维护mailbox与普通ring独立：暂停的任务不占用控制命令的消费位置。
 * EPOCH是本次任务开始时context的代次；INSTALL_ROOT的GEN是新PTE代次。
 * 后者允许递增，不改前者，防止合法换根把当前恢复身份意外作废。
 * TOKEN在一次暂停内有效，RESUME/ABORT之后失效；reset后永不复用旧token。 */
#define GPGPU_V3_REG_CONTROL_CMD      0x0740U
#define GPGPU_V3_REG_CONTROL_CONTEXT  0x0744U
#define GPGPU_V3_REG_CONTROL_EPOCH_LO 0x0748U
#define GPGPU_V3_REG_CONTROL_EPOCH_HI 0x074cU
#define GPGPU_V3_REG_CONTROL_SEQ_LO   0x0750U
#define GPGPU_V3_REG_CONTROL_SEQ_HI   0x0754U
#define GPGPU_V3_REG_CONTROL_TOKEN_LO 0x0758U
#define GPGPU_V3_REG_CONTROL_TOKEN_HI 0x075cU
#define GPGPU_V3_REG_CONTROL_ROOT_LO  0x0760U
#define GPGPU_V3_REG_CONTROL_ROOT_HI  0x0764U
#define GPGPU_V3_REG_CONTROL_GEN_LO   0x0768U
#define GPGPU_V3_REG_CONTROL_GEN_HI   0x076cU
#define GPGPU_V3_REG_CONTROL_STATUS   0x0770U
#define GPGPU_V3_REG_TOKEN_LO         0x0774U
#define GPGPU_V3_REG_TOKEN_HI         0x0778U
#define GPGPU_V3_REG_EXEC_STATUS      0x0780U
#define GPGPU_V3_CONTROL_QUIESCE      1U
#define GPGPU_V3_CONTROL_INSTALL_ROOT 2U
#define GPGPU_V3_CONTROL_RESUME       3U
#define GPGPU_V3_CONTROL_ABORT        4U
/* 编号5留给4B维护复制；当前必须返回BAD_ARGUMENT，不能宣称迁移已实现。 */
#define GPGPU_V3_CONTROL_DONE         (1U << 0)
#define GPGPU_V3_CONTROL_BAD_IDENTITY (1U << 1)
#define GPGPU_V3_CONTROL_BAD_STATE    (1U << 2)
#define GPGPU_V3_CONTROL_BAD_ARGUMENT (1U << 3)
#define GPGPU_V3_EXEC_ACTIVE          (1U << 0)
#define GPGPU_V3_EXEC_PAUSED          (1U << 1)
#define GPGPU_V3_EXEC_FAULT           (1U << 2)

/* 记录字段偏移；不用宿主结构体布局跨PCI DMA传输，避免padding/endian歧义。
 * 未列出的最后一个字节reserved必须为0，所有多字节字段little-endian。 */
#define GPGPU_V3_F_VERSION            0U  /* u16 */
#define GPGPU_V3_F_SIZE               2U  /* u16 */
#define GPGPU_V3_F_CONTEXT            4U  /* u32 */
#define GPGPU_V3_F_CONTEXT_EPOCH      8U  /* u64 */
#define GPGPU_V3_F_RESET_EPOCH       16U  /* u64 */
#define GPGPU_V3_F_SEQNO             24U  /* u64 */
#define GPGPU_V3_F_TOKEN             32U  /* u64 */
#define GPGPU_V3_F_GPUVA             40U  /* u64 */
#define GPGPU_V3_F_INFO              48U  /* u32，沿用v2 access/reason/engine */
#define GPGPU_V3_F_PC                52U  /* u32 */
#define GPGPU_V3_F_BLOCK             56U  /* u32，线性block号 */
#define GPGPU_V3_F_WARP              60U  /* u16 */
#define GPGPU_V3_F_LANE              62U  /* u8 */

#endif

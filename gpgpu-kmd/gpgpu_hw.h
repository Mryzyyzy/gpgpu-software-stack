/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * QEMU 教学 GPGPU 的共享硬件 ABI。
 *
 * 这些数值必须和 QEMU 的 include/hw/gpgpu/gpgpu_abi.h 保持一致；
 * guest 与设备之间传输的 descriptor 全部按小端序编码。
 */
#ifndef _GPGPU_HW_H_
#define _GPGPU_HW_H_

#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/types.h>

#define GPGPU_PCI_VENDOR_ID             0x1234
#define GPGPU_PCI_DEVICE_ID             0x1337

#define GPGPU_BAR_CTRL                  0
#define GPGPU_BAR_VRAM                  2
#define GPGPU_BAR_DOORBELL              4

#define GPGPU_REG_DEVICE_ID             0x0000 /* 设备魔数，验证 BAR 映射正确。 */
#define GPGPU_REG_DEVICE_CAPS           0x0008
#define GPGPU_REG_VRAM_SIZE_LO          0x000c
#define GPGPU_REG_VRAM_SIZE_HI          0x0010
#define GPGPU_REG_ABI_VERSION           0x0014
#define GPGPU_REG_GLOBAL_CTRL           0x0100 /* 全局 enable/reset。 */

#define GPGPU_DEVICE_ID_VALUE           0x47505055 /* ASCII "GPPU" */
#define GPGPU_GLOBAL_CTRL_ENABLE        BIT(0)
#define GPGPU_GLOBAL_CTRL_RESET         BIT(1)

#define GPGPU_CAP_COMMAND_RING          BIT(1)
#define GPGPU_CAP_PCI_DMA               BIT(2)
#define GPGPU_CAP_MSIX                  BIT(3)
#define GPGPU_REQUIRED_CAPS             (GPGPU_CAP_COMMAND_RING | \
					 GPGPU_CAP_PCI_DMA | GPGPU_CAP_MSIX)

#define GPGPU_ABI_MAJOR                 1
#define GPGPU_ABI_MINOR                 0

#define GPGPU_REG_IRQ_ENABLE            0x0200 /* 中断源使能位。 */
#define GPGPU_REG_IRQ_STATUS            0x0204 /* 当前 pending 中断位。 */
#define GPGPU_REG_IRQ_ACK               0x0208 /* 写 1 清除对应 pending 位。 */
#define GPGPU_IRQ_KERNEL_DONE           BIT(0)
#define GPGPU_IRQ_DMA_DONE              BIT(1)
#define GPGPU_IRQ_ERROR                 BIT(2)
#define GPGPU_IRQ_ALL                   (GPGPU_IRQ_KERNEL_DONE | \
					 GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR)

#define GPGPU_REG_QUEUE_CONTEXT         0x0500 /* 当前阶段固定为 context 0。 */
#define GPGPU_REG_QUEUE_BASE_LO         0x0504
#define GPGPU_REG_QUEUE_BASE_HI         0x0508
#define GPGPU_REG_QUEUE_SIZE            0x050c
#define GPGPU_REG_QUEUE_HEAD            0x0510 /* 设备消费位置，软件只读。 */
#define GPGPU_REG_QUEUE_TAIL            0x0514 /* 软件发布位置，doorbell 后设备读取。 */
#define GPGPU_REG_QUEUE_CTRL            0x0518
#define GPGPU_REG_QUEUE_STATUS          0x051c
#define GPGPU_REG_QUEUE_COMPLETED_LO    0x0520 /* 已完成 seqno 的低 32 位。 */
#define GPGPU_REG_QUEUE_COMPLETED_HI    0x0524
#define GPGPU_REG_QUEUE_ERROR           0x0528 /* 错误原因，写 1 清除。 */
#define GPGPU_REG_QUEUE_TIMEOUT         0x052c

#define GPGPU_QUEUE_CTRL_ENABLE         BIT(0)
#define GPGPU_QUEUE_CTRL_STOP           BIT(1)
#define GPGPU_QUEUE_CTRL_RESET          BIT(2)
#define GPGPU_QUEUE_STATUS_ERROR        BIT(3)
#define GPGPU_QUEUE_ERR_TIMEOUT         BIT(8)

#define GPGPU_DOORBELL_QUEUE0           0x0000 /* BAR4 queue 0 的 32 位 tail 通知。 */

#define GPGPU_MSIX_VECTOR_KERNEL        0
#define GPGPU_MSIX_VECTOR_DMA           1
#define GPGPU_MSIX_VECTOR_ERROR         2
#define GPGPU_MSIX_VECTORS              3

#define GPGPU_CMD_NOP                   0
#define GPGPU_CMD_COMPUTE               1
#define GPGPU_CMD_DMA                   2
#define GPGPU_CMD_FENCE                 3

#define GPGPU_DMA_SPACE_VRAM            1
#define GPGPU_DMA_PAYLOAD_SRC           0
#define GPGPU_DMA_PAYLOAD_DST           8
#define GPGPU_DMA_PAYLOAD_LENGTH        16
#define GPGPU_DMA_PAYLOAD_SRC_SPACE     20
#define GPGPU_DMA_PAYLOAD_DST_SPACE     21

#define GPGPU_COMPUTE_KERNEL_ADDR       0
#define GPGPU_COMPUTE_KERNEL_ARGS       8
#define GPGPU_COMPUTE_GRID_X            16
#define GPGPU_COMPUTE_GRID_Y            18
#define GPGPU_COMPUTE_GRID_Z            20
#define GPGPU_COMPUTE_BLOCK_X           22
#define GPGPU_COMPUTE_BLOCK_Y           24
#define GPGPU_COMPUTE_BLOCK_Z           26
#define GPGPU_COMPUTE_ARGS_SIZE         32
#define GPGPU_COMPUTE_MAX_CYCLES        36
#define GPGPU_KERNEL_ARGS_BYTES         64

#define GPGPU_DESC_BYTES                64
#define GPGPU_QUEUE_ENTRIES             256
#define GPGPU_QUEUE_TIMEOUT_MS          10000

/* descriptor 必须严格为 64 字节，字段均为 little-endian。 */
struct gpgpu_command_desc {
	__le16 version;
	u8 opcode;
	u8 flags;
	__le16 size;
	__le16 reserved0;
	__le32 context_id;
	__le32 reserved1;
	__le64 seqno;
	u8 payload[40];
} __packed;

static inline void gpgpu_hw_build_asserts(void)
{
	BUILD_BUG_ON(sizeof(struct gpgpu_command_desc) != GPGPU_DESC_BYTES);
	BUILD_BUG_ON(GPGPU_QUEUE_ENTRIES < 2);
	BUILD_BUG_ON(GPGPU_QUEUE_ENTRIES & (GPGPU_QUEUE_ENTRIES - 1));
}

#endif /* _GPGPU_HW_H_ */

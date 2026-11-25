/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * QEMU 教学 GPGPU 的共享硬件 ABI。
 *
 * 这些数值必须和 QEMU 的 hw/gpgpu/gpgpu_abi.h 保持一致；
 * guest 与设备之间传输的 descriptor 全部按小端序编码。
 */
#ifndef _GPGPU_HW_H_
#define _GPGPU_HW_H_

#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/types.h>

/* PCI 配置空间中的厂商和设备 ID，供 PCI 驱动匹配与 lspci 查询。 */
#define GPGPU_PCI_VENDOR_ID             0x1234 /* lspci/PCI ID 表用的教学厂商号。 */
#define GPGPU_PCI_DEVICE_ID             0x1337 /* 必须与 QEMU 的 device_id 一致。 */
/* DEVICE_ID 寄存器应读到的完整 32 位值。 */
#define GPGPU_DEVICE_ID_VALUE           0x47505055 /* ASCII "GPPU" */
/* ABI 版本字段的值。ABI_VERSION 的高 16 位为主版本，低 16 位为次版本。 */
#define GPGPU_ABI_MAJOR                 1
#define GPGPU_ABI_MINOR                 0

/* BAR 编号，用来选择 PCI 资源窗口。 */
#define GPGPU_BAR_CTRL                  0 /* BAR0：设备控制寄存器。 */
#define GPGPU_BAR_VRAM                  2 /* BAR2：CPU 可映射的模拟 VRAM。 */
#define GPGPU_BAR_DOORBELL              4 /* BAR4：只写的命令队列通知。 */

/*
 * GPGPU_REG_* 是相对于 BAR0 基址的字节偏移，用来找寄存器。
 * gpgpu_readl(gdev, GPGPU_REG_DEVICE_ID) 从 bar0 + 0x0000 读取 32 位，
 */
#define GPGPU_REG_DEVICE_ID             0x0000 /* 设备标识寄存器的偏移。 */
#define GPGPU_REG_DEVICE_CAPS           0x0008 /* QEMU 宣告 command ring、DMA、MSI-X 等能力。 */
#define GPGPU_REG_VRAM_SIZE_LO           0x000c /* 读出容量的 bit[31:0]。 */
#define GPGPU_REG_VRAM_SIZE_HI           0x0010 /* 读出容量的 bit[63:32]。 */
#define GPGPU_REG_ABI_VERSION           0x0014 /* 设备 ABI；与 Linux cdev UAPI 版本独立。 */
#define GPGPU_REG_GLOBAL_CTRL           0x0100 /* 全局 enable/reset。 */

/*
 * GLOBAL_CTRL 寄存器值中的位掩码。BIT(0) 表示第 0 位，数值为 0x1。
 * gpgpu_writel(gdev, GPGPU_REG_GLOBAL_CTRL, GPGPU_GLOBAL_CTRL_ENABLE)
 * 将 0x1 写到 bar0 + 0x0100，使设备进入使能状态。
 */
#define GPGPU_GLOBAL_CTRL_ENABLE        BIT(0) /* COMPUTE descriptor 执行前必须被驱动置位。 */
#define GPGPU_GLOBAL_CTRL_RESET         BIT(1) /* 写 1 触发 QEMU 设备软复位。 */

/* DEVICE_CAPS 寄存器值中的能力位掩码，可用按位与检查对应能力。 */
#define GPGPU_CAP_COMMAND_RING          BIT(1) /* guest RAM 中的 descriptor ring。 */
#define GPGPU_CAP_PCI_DMA               BIT(2) /* QEMU 设备可读写 guest RAM。 */
#define GPGPU_CAP_MSIX                  BIT(3) /* 完成和错误以 MSI-X 通知。 */
#define GPGPU_REQUIRED_CAPS             (GPGPU_CAP_COMMAND_RING | \
					 GPGPU_CAP_PCI_DMA | GPGPU_CAP_MSIX)

/* BAR0 中断寄存器的字节偏移。 */
#define GPGPU_REG_IRQ_ENABLE            0x0200 /* 中断源使能位。 */
#define GPGPU_REG_IRQ_STATUS            0x0204 /* 当前 pending 中断位。 */
#define GPGPU_REG_IRQ_ACK               0x0208 /* 写 1 清除对应 pending 位。 */

/* 中断寄存器值中的位掩码，ENABLE、STATUS 和 ACK 共用同一组位定义。 */
#define GPGPU_IRQ_KERNEL_DONE           BIT(0)
#define GPGPU_IRQ_DMA_DONE              BIT(1)
#define GPGPU_IRQ_ERROR                 BIT(2)
#define GPGPU_IRQ_ALL                   (GPGPU_IRQ_KERNEL_DONE | \
					 GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR)

/*
 * 以下数值是相对于 BAR0 基址的字节偏移。命令描述符存放在 Guest RAM 的 ring。
 * 建队时，驱动把 ring 的设备 DMA 地址和槽位数写入 BASE_LO/HI 和 SIZE，
 * 再用 CTRL 启用队列。提交时，先在 ring 中填好描述符，再写 BAR4 门铃
 * 发布新的 TAIL。驱动读取 HEAD 判断空槽，读取 COMPLETED_LO/HI 判断任务完成。
 *
 * SIZE 是一个 ring 的总槽位数，本驱动配置为 256。按 u32 计算 TAIL - HEAD，
 * 得到已发布但设备尚未消费完的描述符数。例如 TAIL=13、HEAD=10 时有 3 条。
 * seqno 是每条描述符的命令编号，驱动用它跟踪完成进度。
 */
#define GPGPU_REG_QUEUE_CONTEXT         0x0500 /* 当前阶段固定为 context 0。 */
#define GPGPU_REG_QUEUE_BASE_LO         0x0504 /* ring DMA 地址低 32 位。 */
#define GPGPU_REG_QUEUE_BASE_HI         0x0508 /* ring DMA 地址高 32 位。 */
#define GPGPU_REG_QUEUE_SIZE            0x050c /* ring 总槽位数，单位是描述符条数。 */
#define GPGPU_REG_QUEUE_HEAD            0x0510 /* 设备下一条要消费的位置，只读。 */
#define GPGPU_REG_QUEUE_TAIL            0x0514 /* 只读，回显 BAR4 门铃发布的尾指针。 */
#define GPGPU_REG_QUEUE_CTRL            0x0518 /* 写控制位启用、停止或复位队列。 */
#define GPGPU_REG_QUEUE_STATUS          0x051c /* 读队列的空闲、运行、停止和错误状态。 */
#define GPGPU_REG_QUEUE_COMPLETED_LO    0x0520 /* 最近完成的 seqno 低 32 位。 */
#define GPGPU_REG_QUEUE_COMPLETED_HI    0x0524 /* 最近完成的 seqno 高 32 位。 */
#define GPGPU_REG_QUEUE_ERROR           0x0528 /* 错误原因位图，写 1 清对应位。 */
#define GPGPU_REG_QUEUE_TIMEOUT         0x052c /* max_cycles 为 0 时的设备执行预算。 */

/* QUEUE_CTRL、QUEUE_STATUS 和 QUEUE_ERROR 各自寄存器值中的位掩码。 */
#define GPGPU_QUEUE_CTRL_ENABLE         BIT(0) /* 配置完成后允许设备消费 ring。 */
#define GPGPU_QUEUE_CTRL_STOP           BIT(1) /* 停止继续取 descriptor，但不自动清状态。 */
#define GPGPU_QUEUE_CTRL_RESET          BIT(2) /* 丢弃旧 ring 状态，供错误恢复重配。 */
#define GPGPU_QUEUE_STATUS_ERROR        BIT(3) /* 设备锁存过不可继续消费的队列错误。 */
#define GPGPU_QUEUE_ERR_TIMEOUT         BIT(8) /* 内核解释器耗尽 max_cycles。 */

/*
 * queue 0 门铃是 BAR4 的字节偏移。驱动在 bar4 + 0x0000 写入新的
 * 32 位 tail 值，通知设备 ring 中有新的命令。
 */
#define GPGPU_DOORBELL_QUEUE0           0x0000

/* MSI-X 向量索引与驱动申请的向量数量。 */
#define GPGPU_MSIX_VECTOR_KERNEL        0 /* COMPUTE 正常完成。 */
#define GPGPU_MSIX_VECTOR_DMA           1 /* DMA/FENCE 正常完成。 */
#define GPGPU_MSIX_VECTOR_ERROR         2 /* descriptor、DMA 或 kernel 发生不可恢复错误。 */
#define GPGPU_MSIX_VECTORS              3

/* 以下为 guest RAM 中描述符的 opcode 字段值。 */
#define GPGPU_CMD_NOP                   0 /* 只推进 seqno，用于连通性验证。 */
#define GPGPU_CMD_COMPUTE               1 /* 运行 VRAM 中的 RV32 教学 kernel。 */
#define GPGPU_CMD_DMA                   2 /* 在 guest RAM 和 VRAM 间搬运数据。 */
#define GPGPU_CMD_FENCE                 3 /* 建立一个可等待的完成边界。 */

#define GPGPU_DMA_SPACE_VRAM            1 /* descriptor 中地址是相对 BAR2 的 VRAM offset。 */

/*
 * DMA 命令的字段偏移，从 descriptor 的 payload[0] 算起。SRC 和 DST
 * 字段各存一个 64 位地址，地址空间字段决定其含义。0 表示设备可用的
 * SYSTEM DMA 地址，1 表示 VRAM 内的字节偏移。payload[0x16–0x27] 保留为 0。
 */
#define GPGPU_DMA_PAYLOAD_SRC           0x00 /* 8 字节，搬运源地址。 */
#define GPGPU_DMA_PAYLOAD_DST           0x08 /* 8 字节，搬运目标地址。 */
#define GPGPU_DMA_PAYLOAD_LENGTH        0x10 /* 4 字节，搬运字节数。 */
#define GPGPU_DMA_PAYLOAD_SRC_SPACE     0x14 /* 1 字节，源地址空间。 */
#define GPGPU_DMA_PAYLOAD_DST_SPACE     0x15 /* 1 字节，目标地址空间。 */

/*
 * COMPUTE 命令复用同一段 payload，设备按 opcode 选择字段布局。
 * grid 的每一维是线程块数量，block 的每一维是块内线程数量。
 * payload[0x1c–0x1f] 是 shared_mem_size，阶段 2 保留 0。
 */
#define GPGPU_COMPUTE_KERNEL_ADDR       0x00 /* 8 字节，kernel 代码的 VRAM 偏移。 */
#define GPGPU_COMPUTE_KERNEL_ARGS       0x08 /* 8 字节，参数块的 VRAM 偏移。 */
#define GPGPU_COMPUTE_GRID_X            0x10 /* 2 字节，X 方向的线程块数。 */
#define GPGPU_COMPUTE_GRID_Y            0x12 /* 2 字节，Y 方向的线程块数。 */
#define GPGPU_COMPUTE_GRID_Z            0x14 /* 2 字节，Z 方向的线程块数。 */
#define GPGPU_COMPUTE_BLOCK_X           0x16 /* 2 字节，块内 X 方向的线程数。 */
#define GPGPU_COMPUTE_BLOCK_Y           0x18 /* 2 字节，块内 Y 方向的线程数。 */
#define GPGPU_COMPUTE_BLOCK_Z           0x1a /* 2 字节，块内 Z 方向的线程数。 */
#define GPGPU_COMPUTE_ARGS_SIZE         0x20 /* 4 字节，参数块大小，取 0 或 64。 */
#define GPGPU_COMPUTE_MAX_CYCLES        0x24 /* 4 字节，执行预算。0 时用 QUEUE_TIMEOUT。 */

/* 独立 kernel 参数块的字节数。 */
#define GPGPU_KERNEL_ARGS_BYTES         64

#define GPGPU_DESC_BYTES                64    /* ring 中一条命令的字节数。 */
#define GPGPU_QUEUE_ENTRIES             256   /* 槽位数，可用计数器按位与掩码定位槽位。 */
#define GPGPU_QUEUE_TIMEOUT_MS          10000 /* 驱动在软件中等待队列进展的毫秒数。 */

/*
 * ring 的每个槽位放一条描述符。前 24 字节是通用头部，后 40 字节是 payload。
 * 从整个描述符的起点找 payload 字段时，要在字段偏移上加 0x18。
 * 驱动先清零整个槽位，再按 opcode 填写字段。多字节字段按小端序编码。
 * 设备的完成序号达到 job 的终态 seqno 后，驱动回收该 job 的 DMA 资源。
 *
 * 类型说明：__le16/__le32/__le64 是“小端序”的注解类型，只用于描述设备
 * 二进制布局；写入时用 cpu_to_le*() 转换，读取时用 le*_to_cpu() 转换，
 * 这样在大小端机器上都能生成正确字节。__packed 禁止编译器插入对齐填充，
 * 保证 sizeof(struct gpgpu_command_desc) 严格等于 64 字节。
 */
struct gpgpu_command_desc {
	__le16 version;    /* 当前为 ABI major 1。 */
	u8 opcode;         /* GPGPU_CMD_*，决定 payload 的解释方式。 */
	u8 flags;          /* 当前提交路径固定为 0，保留将来扩展。 */
	__le16 size;       /* 必须为 64，防止协议版本错配。 */
	__le16 reserved0;  /* 必须为 0。 */
	__le32 context_id; /* 当前仅支持 context 0。 */
	__le32 reserved1;  /* 必须为 0。 */
	__le64 seqno;      /* 命令序号，建队后从 1 开始逐条递增。 */
	u8 payload[40];    /* DMA 或 COMPUTE 的专用字段；其余字节必须清零。 */
} __packed;

/*
 * gpgpu_hw_build_asserts - 编译期 ABI 防线。
 * BUILD_BUG_ON() 在编译时检查条件，失败会直接产生编译错误，不占运行时代价；
 * 这里防止结构体填充或队列大小被改动后静默破坏设备 ABI。
 */
static inline void gpgpu_hw_build_asserts(void)
{
	/* 编译期防线：结构体填充或队列大小的改动不能静默破坏设备 ABI。 */
	BUILD_BUG_ON(sizeof(struct gpgpu_command_desc) != GPGPU_DESC_BYTES);
	BUILD_BUG_ON(GPGPU_QUEUE_ENTRIES < 2);
	BUILD_BUG_ON(GPGPU_QUEUE_ENTRIES & (GPGPU_QUEUE_ENTRIES - 1));
}

#endif /* _GPGPU_HW_H_ */

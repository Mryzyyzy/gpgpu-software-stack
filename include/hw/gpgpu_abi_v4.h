/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GPGPU_ABI_V4_H
#define GPGPU_ABI_V4_H

/*
 * 设备 ABI 1.2 的可选维护扩展（4B-0）。
 *
 * 适用范围：
 *   - 设备仍协商 ABI 1.2；使用前必须检查 GPGPU_V4_CAP_MAINT。
 *   - 4 KiB 有界同步命令，独立于 command ring 和当前暂停的 PC。
 *   - 寄存器均为 BAR0 偏移、32 位小端。
 *   - SYSTEM 字段是 PCI DMA 地址；VRAM 字段是显存内部 offset，
 *     绝不是 PRIVATE PFN，也不是 CPU 指针。
 */

#define GPGPU_V4_REG_DEVICE_CAPS        0x0008U   /* 复用原有设备能力只读寄存器 */
#define GPGPU_V4_CAP_MAINT              (1U << 10)   /* 设备能力位：维护扩展可用 */

/* 维护 mailbox：先写参数，最后写 COMMAND 触发一次同步操作。 */
#define GPGPU_V4_REG_MAINT_DMA_LO       0x0800U   /* SYSTEM 侧 DMA 地址低 32 位 */
#define GPGPU_V4_REG_MAINT_DMA_HI       0x0804U   /* SYSTEM 侧 DMA 地址高 32 位 */
#define GPGPU_V4_REG_MAINT_VRAM_LO      0x0808U   /* VRAM 内部偏移低 32 位 */
#define GPGPU_V4_REG_MAINT_VRAM_HI      0x080cU   /* VRAM 内部偏移高 32 位 */
#define GPGPU_V4_REG_MAINT_LENGTH       0x0810U   /* 本次操作字节数，1..4096 */
#define GPGPU_V4_REG_MAINT_VALUE        0x0814U   /* XOR32 使用的 32 位值 */
#define GPGPU_V4_REG_MAINT_COMMAND      0x0818U   /* 命令码：H2D/D2H/XOR32 */
#define GPGPU_V4_REG_MAINT_STATUS       0x081cU   /* 完成状态，见下方 MAINT_* */
#define GPGPU_V4_REG_MAINT_BYTES_LO     0x0820U   /* 累计搬运字节数低 32 位 */
#define GPGPU_V4_REG_MAINT_BYTES_HI     0x0824U   /* 累计搬运字节数高 32 位 */
#define GPGPU_V4_REG_MAINT_XORS         0x0828U   /* XOR32 累计执行次数 */

#define GPGPU_V4_MAINT_H2D             1U   /* SYSTEM DMA 地址 → VRAM */
#define GPGPU_V4_MAINT_D2H             2U   /* VRAM → SYSTEM DMA 地址 */
#define GPGPU_V4_MAINT_XOR32           3U   /* 4 字节对齐读-改-写；仅 spike 验证设备端最新内容 */

/* STATUS 取值；REENTRANT 表示命令重入被拒绝。 */
#define GPGPU_V4_MAINT_DONE            1U   /* 操作成功完成 */
#define GPGPU_V4_MAINT_BAD_ARG         2U   /* 参数/范围非法 */
#define GPGPU_V4_MAINT_DMA_ERROR       4U   /* PCI DMA 失败 */
#define GPGPU_V4_MAINT_REENTRANT       8U   /* 保留：重入状态；当前 busy 时直接返回，不写此值 */

#define GPGPU_V4_MAINT_MAX_BYTES       4096U   /* 单次维护命令最大字节数 */

#endif   /* GPGPU_ABI_V4_H */

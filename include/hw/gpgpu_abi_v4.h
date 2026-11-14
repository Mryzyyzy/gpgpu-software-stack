/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GPGPU_ABI_V4_H
#define GPGPU_ABI_V4_H
/* 4B-0可选维护扩展，设备仍协商ABI1.2；必须另外检查MAINT能力位。
 * 4KiB有界同步命令，独立于command ring/当前暂停PC；寄存器均为32位小端。
 * SYSTEM字段是PCI DMA地址，VRAM字段是显存内部offset，绝不是PRIVATE PFN。
 */
#define GPGPU_V4_REG_DEVICE_CAPS        0x0008U /* 复用原有设备能力只读寄存器。 */
#define GPGPU_V4_CAP_MAINT              (1U << 10)
#define GPGPU_V4_REG_MAINT_DMA_LO       0x0800U
#define GPGPU_V4_REG_MAINT_DMA_HI       0x0804U
#define GPGPU_V4_REG_MAINT_VRAM_LO      0x0808U
#define GPGPU_V4_REG_MAINT_VRAM_HI      0x080cU
#define GPGPU_V4_REG_MAINT_LENGTH       0x0810U
#define GPGPU_V4_REG_MAINT_VALUE        0x0814U
#define GPGPU_V4_REG_MAINT_COMMAND      0x0818U
#define GPGPU_V4_REG_MAINT_STATUS       0x081cU
#define GPGPU_V4_REG_MAINT_BYTES_LO     0x0820U
#define GPGPU_V4_REG_MAINT_BYTES_HI     0x0824U
#define GPGPU_V4_REG_MAINT_XORS         0x0828U
#define GPGPU_V4_MAINT_H2D             1U
#define GPGPU_V4_MAINT_D2H             2U
#define GPGPU_V4_MAINT_XOR32           3U /* 仅spike验证设备端最新内容，不等同SIMT kernel。 */
#define GPGPU_V4_MAINT_DONE            1U
#define GPGPU_V4_MAINT_BAD_ARG         2U
#define GPGPU_V4_MAINT_DMA_ERROR       4U
#define GPGPU_V4_MAINT_REENTRANT       8U
#define GPGPU_V4_MAINT_MAX_BYTES       4096U
#endif

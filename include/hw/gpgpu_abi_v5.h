/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GPGPU_ABI_V5_H
#define GPGPU_ABI_V5_H

/*
 * 设备 ABI 1.2 的可选访问采样扩展。
 *
 * 语义：
 *   - 按 VRAM 物理页置位，一个 bit 表示一个 4 KiB 页；
 *   - GPUVM TLB 命中的访问也算；
 *   - SYSTEM 访问、probe 自检和迁移 DMA 不置位；
 *   - 不是每页时间戳，也不改变旧能力位；
 *   - DATA 读取原子取走并清零一个 32 位字；
 *   - CLEAR 按 W1C 只清指定字中的位，避免复用旧访问位。
 */

#define GPGPU_V5_CAP_ACCESS        (1U << 11)   /* 设备能力位：访问采样可用 */

#define GPGPU_V5_REG_ACCESS_INDEX  0x0840U   /* 选择 32 位采样字的下标 */
#define GPGPU_V5_REG_ACCESS_DATA   0x0844U   /* 读：返回该字并原子清零 */
#define GPGPU_V5_REG_ACCESS_WORDS  0x0848U   /* 只读：采样字总数 */
#define GPGPU_V5_REG_ACCESS_CLEAR  0x084cU   /* 写 1 清除当前字中的对应位 */

#define GPGPU_V5_PAGE_SHIFT        12U   /* 采样粒度为 4 KiB 页 */
#define GPGPU_V5_MAX_PAGES         16384U   /* 最多跟踪 16384 个 VRAM 页 */
#define GPGPU_V5_ACCESS_WORDS      (GPGPU_V5_MAX_PAGES / 32U)   /* 512 个 32 位字 */

#endif   /* GPGPU_ABI_V5_H */

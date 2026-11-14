/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GPGPU_ABI_V5_H
#define GPGPU_ABI_V5_H
/* 可选访问采样扩展，设备ABI仍1.2；不是每页时间戳，也不改变旧cap。
 * 按VRAM物理槽置位（包含GPUVM TLB命中）；SYSTEM访问、probe及迁移DMA不置位。
 * DATA读取原子取走并清零一个32位字，CLEAR按W1C只清指定槽，防复用旧访问位。
 */
#define GPGPU_V5_CAP_ACCESS        (1U << 11)
#define GPGPU_V5_REG_ACCESS_INDEX  0x0840U
#define GPGPU_V5_REG_ACCESS_DATA   0x0844U
#define GPGPU_V5_REG_ACCESS_WORDS  0x0848U
#define GPGPU_V5_REG_ACCESS_CLEAR  0x084cU
#define GPGPU_V5_PAGE_SHIFT        12U
#define GPGPU_V5_MAX_PAGES         16384U
#define GPGPU_V5_ACCESS_WORDS      (GPGPU_V5_MAX_PAGES / 32U)
#endif

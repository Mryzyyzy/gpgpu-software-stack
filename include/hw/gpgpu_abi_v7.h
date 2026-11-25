/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V7_H
#define GPGPU_ABI_V7_H

/*
 * 5A-1 计算契约扩展。
 *
 * 适用范围：
 *   - 设备 ABI 仍为 1.3，计算包 ABI 独立为 1.0；
 *   - 通过 GPGPU_V7_CAP_KERNEL_ABI 单独协商，不改变旧能力位；
 *   - fast mask 为 0 表示没有 fast 实现，不能因为寄存器存在就猜测可加速。
 */

/* ------------------------------------------------------------------------- */
/* 版本和单步限制                                                            */
/* ------------------------------------------------------------------------- */

#define GPGPU_V7_KERNEL_ABI_VERSION 0x00010000U   /* 计算包 ABI 1.0 */
#define GPGPU_V7_STEP_BYTES         65536U   /* 单步最多处理 64 KiB */
#define GPGPU_V7_STEP_MACS          65536U   /* 单步最多 65536 次 MAC */
#define GPGPU_V7_CAP_KERNEL_ABI     (1U << 13)   /* 设备能力位：计算契约可用 */

/* ------------------------------------------------------------------------- */
/* 只读契约寄存器                                                            */
/* ------------------------------------------------------------------------- */

#define GPGPU_V7_REG_KERNEL_ABI     0x08c0U   /* 计算包 ABI 版本 */
/* builtin_mask/fast_mask 的 bit0 对应 DEMO_ADD1；fast mask 为 0 表示未实现。 */
#define GPGPU_V7_REG_BUILTIN_MASK_LO 0x08c4U   /* builtin kernel 能力位低 32 位 */
#define GPGPU_V7_REG_BUILTIN_MASK_HI 0x08c8U   /* builtin kernel 能力位高 32 位 */
#define GPGPU_V7_REG_FAST_MASK_LO   0x08ccU   /* fast kernel 能力位低 32 位 */
#define GPGPU_V7_REG_FAST_MASK_HI   0x08d0U   /* fast kernel 能力位高 32 位 */
#define GPGPU_V7_REG_PACKAGE_LIMIT  0x08d4U   /* 单包最大字节数 */
#define GPGPU_V7_REG_SCRATCH_LIMIT  0x08d8U   /* scratch 最大字节数 */
#define GPGPU_V7_REG_BACKEND        0x08dcU   /* 当前后端：BUILTIN/FAST */

#define GPGPU_V7_BACKEND_BUILTIN    1U   /* builtin 解释后端 */
#define GPGPU_V7_BACKEND_FAST       2U   /* fast 后端；未登记/DEMO 程序有计数地回退 builtin */

/* ------------------------------------------------------------------------- */
/* 只读 64 位累计诊断（LO 在低地址，HI 在 +4）                               */
/* ------------------------------------------------------------------------- */

/*
 * 读取时按 高/低/高 采样避免撕裂；engine reset 保留这些计数。
 * MAX_STEP_NS 只用于观测，不是实时保证。
 */
#define GPGPU_V7_REG_FAST_JOBS      0x08e0U   /* fast job 数 */
#define GPGPU_V7_REG_FALLBACK_JOBS  0x08e8U   /* 回退 builtin 的 job 数 */
#define GPGPU_V7_REG_FAST_STEPS     0x08f0U   /* fast step 数 */
#define GPGPU_V7_REG_FAST_BYTES     0x08f8U   /* fast 处理字节数 */
#define GPGPU_V7_REG_FAST_MACS      0x0900U   /* fast MAC 数 */
#define GPGPU_V7_REG_FAST_SCRATCH   0x0908U   /* fast scratch 字节数 */
#define GPGPU_V7_REG_MAX_STEP_NS    0x0910U   /* 观测到的最大单步耗时 */

/* ------------------------------------------------------------------------- */
/* 当前执行对象的只读进度                                                    */
/* ------------------------------------------------------------------------- */

/*
 * 无执行对象时读 0；FAULT/YIELD 期间保持最后值。
 * OUTPUT 是下一个未提交输出索引；K 是当前输出已完成的归约项数。
 */
#define GPGPU_V7_REG_FAST_OUTPUT    0x0918U   /* 下一个未提交输出索引 */
#define GPGPU_V7_REG_FAST_K         0x091cU   /* 当前输出已完成的归约项数 */
#define GPGPU_V7_REG_FAST_PHASE     0x0920U   /* 0 读 A / 1 读 B / 2 写 C */
#define GPGPU_V7_REG_FAST_ID        0x0924U   /* 当前 package/job ID */

#endif   /* GPGPU_ABI_V7_H */

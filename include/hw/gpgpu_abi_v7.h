/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V7_H
#define GPGPU_ABI_V7_H
/* 5A-1计算契约是独立cap扩展，沿用设备ABI1.3，计算包ABI另为1.0。
 * fast mask为0表示没有fast实现；不能根据存在这些寄存器猜测可加速。 */
#define GPGPU_V7_KERNEL_ABI_VERSION 0x00010000U
#define GPGPU_V7_STEP_BYTES 65536U
#define GPGPU_V7_STEP_MACS 65536U
#define GPGPU_V7_CAP_KERNEL_ABI (1U << 13)
#define GPGPU_V7_REG_KERNEL_ABI 0x08c0U
#define GPGPU_V7_REG_BUILTIN_MASK_LO 0x08c4U
#define GPGPU_V7_REG_BUILTIN_MASK_HI 0x08c8U
#define GPGPU_V7_REG_FAST_MASK_LO 0x08ccU
#define GPGPU_V7_REG_FAST_MASK_HI 0x08d0U
#define GPGPU_V7_REG_PACKAGE_LIMIT 0x08d4U
#define GPGPU_V7_REG_SCRATCH_LIMIT 0x08d8U
#define GPGPU_V7_REG_BACKEND 0x08dcU
#define GPGPU_V7_BACKEND_BUILTIN 1U
#define GPGPU_V7_BACKEND_FAST 2U /* 显式fast：未登记/DEMO程序有计数地回退builtin。 */
/* 只读64位累计诊断，LO在前。高/低/高采样避免撕裂；engine reset保留。
 * 每次step字节<=64KiB、运算<=65536；MAX_STEP_NS仅观测，不是实时保证。 */
#define GPGPU_V7_REG_FAST_JOBS 0x08e0U
#define GPGPU_V7_REG_FALLBACK_JOBS 0x08e8U
#define GPGPU_V7_REG_FAST_STEPS 0x08f0U
#define GPGPU_V7_REG_FAST_BYTES 0x08f8U
#define GPGPU_V7_REG_FAST_MACS 0x0900U
#define GPGPU_V7_REG_FAST_SCRATCH 0x0908U
#define GPGPU_V7_REG_MAX_STEP_NS 0x0910U
/* 当前执行对象的只读进度；无对象时0，FAULT/YIELD期间保持。
 * OUTPUT是下一个未提交输出索引；K是当前输出已完成的归约项数。 */
#define GPGPU_V7_REG_FAST_OUTPUT 0x0918U
#define GPGPU_V7_REG_FAST_K 0x091cU
#define GPGPU_V7_REG_FAST_PHASE 0x0920U /* 0读A/1读B/2写C。 */
#define GPGPU_V7_REG_FAST_ID 0x0924U
#endif

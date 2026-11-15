/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V6_H
#define GPGPU_ABI_V6_H
/* 5P：文件v6对应设备ABI1.3，不是ABI major=6。旧descriptor/PTE布局不变。
 * 独立同步清零邮箱：写COMMAND返回后操作已结束，无后台DMA或延迟写入。
 * offset/length只由可信KMD提供；应用没有直接写本邮箱的UAPI。 */
#define GPGPU_V6_ABI_VERSION       0x00010003U
#define GPGPU_V6_CAP_VRAM_ZERO     (1U << 12)
#define GPGPU_V6_MIN_VRAM          (64ULL << 20)
#define GPGPU_V6_MAX_VRAM          (16ULL << 30)
#define GPGPU_V6_ZERO_MAX_BYTES    (2U << 20)
#define GPGPU_V6_ZERO_ALIGN        4096U
#define GPGPU_V6_REG_ZERO_LO       0x0880U
#define GPGPU_V6_REG_ZERO_HI       0x0884U
#define GPGPU_V6_REG_ZERO_LENGTH   0x0888U
#define GPGPU_V6_REG_ZERO_SEQ      0x088cU
#define GPGPU_V6_REG_ZERO_COMMAND  0x0890U
#define GPGPU_V6_REG_ZERO_STATUS   0x0894U
#define GPGPU_V6_REG_ZERO_DONE_SEQ 0x0898U
#define GPGPU_V6_REG_ZERO_EPOCH    0x089cU
#define GPGPU_V6_REG_ZERO_LIMIT    0x08a0U
#define GPGPU_V6_ZERO_EXEC         1U
#define GPGPU_V6_ZERO_IDLE         0U
#define GPGPU_V6_ZERO_DONE         1U
#define GPGPU_V6_ZERO_BAD_ARG      2U
#define GPGPU_V6_ZERO_IO_ERROR     3U
#endif

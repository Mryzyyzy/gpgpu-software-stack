/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_ABI_V6_H
#define GPGPU_ABI_V6_H

/*
 * 文件 v6 对应设备 ABI 1.3，不是 ABI major=6。
 *
 * 可选 VRAM 清零 mailbox（5P）：
 *   - 旧 descriptor/PTE 布局不变；
 *   - 同步命令：写 COMMAND 返回时操作已经结束，没有后台 DMA 或延迟写入；
 *   - offset/length 只由可信 KMD 提供；应用没有直接写本 mailbox 的 UAPI。
 */

#define GPGPU_V6_ABI_VERSION       0x00010003U   /* 设备 ABI 1.3 */
#define GPGPU_V6_CAP_VRAM_ZERO     (1U << 12)   /* 设备能力位：VRAM 清零 mailbox */
#define GPGPU_V6_MIN_VRAM          (64ULL << 20)   /* 支持该扩展的最小 VRAM：64 MiB */
#define GPGPU_V6_MAX_VRAM          (16ULL << 30)   /* 支持该扩展的最大 VRAM：16 GiB */
#define GPGPU_V6_ZERO_MAX_BYTES    (2U << 20)   /* 单次最多清零 2 MiB */
#define GPGPU_V6_ZERO_ALIGN        4096U   /* offset/length 必须 4 KiB 对齐 */

/* mailbox 寄存器；先写 offset/length/seq，再写 COMMAND 触发。 */
#define GPGPU_V6_REG_ZERO_LO       0x0880U   /* VRAM 偏移低 32 位 */
#define GPGPU_V6_REG_ZERO_HI       0x0884U   /* VRAM 偏移高 32 位 */
#define GPGPU_V6_REG_ZERO_LENGTH   0x0888U   /* 清零字节数 */
#define GPGPU_V6_REG_ZERO_SEQ      0x088cU   /* 请求序号，由驱动填写 */
#define GPGPU_V6_REG_ZERO_COMMAND  0x0890U   /* 写 ZERO_EXEC 触发一次同步清零 */
#define GPGPU_V6_REG_ZERO_STATUS   0x0894U   /* 命令状态 */
#define GPGPU_V6_REG_ZERO_DONE_SEQ 0x0898U   /* 完成时回显的请求序号 */
#define GPGPU_V6_REG_ZERO_EPOCH    0x089cU   /* reset 代次，用于识别旧结果 */
#define GPGPU_V6_REG_ZERO_LIMIT    0x08a0U   /* 只读：单次最大字节数 */

#define GPGPU_V6_ZERO_EXEC         1U   /* COMMAND：执行清零 */
#define GPGPU_V6_ZERO_IDLE         0U   /* STATUS：空闲/未执行 */
#define GPGPU_V6_ZERO_DONE         1U   /* STATUS：成功完成 */
#define GPGPU_V6_ZERO_BAD_ARG      2U   /* STATUS：参数或范围非法 */
#define GPGPU_V6_ZERO_IO_ERROR     3U   /* STATUS：VRAM 访问失败 */

#endif   /* GPGPU_ABI_V6_H */

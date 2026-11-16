/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_SHA256_H
#define GPGPU_SHA256_H
#include <stddef.h>
#include <stdint.h>
/* 小型流式SHA-256，只负责完整性。长度/身份和可信来源仍须单独验证。
 * 固定64B块，不按模型文件大小分配内存；不能把CRC32当权重身份。 */
typedef struct {uint32_t h[8];uint64_t bytes;size_t used;uint8_t block[64];} gpgpu_sha256;
void gpgpuSha256Init(gpgpu_sha256 *);
void gpgpuSha256Update(gpgpu_sha256 *,const void *,size_t);
void gpgpuSha256Final(gpgpu_sha256 *,uint8_t digest[32]);
#endif

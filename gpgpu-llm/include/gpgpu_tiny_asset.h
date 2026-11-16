/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_TINY_ASSET_H
#define GPGPU_TINY_ASSET_H
#include "gpgpu_llm.h"
/* 仅用于受控tiny夹具，不宣称可解析safetensors或真实Qwen模型。
 * parser拥有解码后数组，weight指向这些数组，Free后全部失效。
 * 磁盘为小端、version1、有界总长与CRC32，实际资产另用SHA256冻结身份。 */
typedef struct gpgpu_tiny_asset {
    gpgpu_llm_config config;
    gpgpu_llm_weight weights[GPGPU_LLM_MAX_WEIGHTS];
    uint32_t nweights;
} gpgpu_tiny_asset;
gpgpu_status gpgpuTinyParse(const void *,size_t,gpgpu_tiny_asset **);
void gpgpuTinyFree(gpgpu_tiny_asset *);
#endif

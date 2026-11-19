/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_CHAT_ENGINE_H
#define GPGPU_CHAT_ENGINE_H
#include "../../gpgpu-llm/include/gpgpu_qwen.h"

/* 只有worker计算线程调用此适配层。接口仅包住已有LLM生命周期，
 * 测试构建可另链接明确标记的fake/tiny实现，不向产品添加CPU回退。 */
typedef struct {
    gpgpu_device *device;
    gpgpu_qwen_archive *archive;
    gpgpu_llm_model *model;
    float *logits;                 /* 词表工作区只分配一次，保留原有限性检查。 */
} ChatEngine;
gpgpu_status chat_engine_open(ChatEngine *,const char *,const uint8_t boot[128]);
gpgpu_status chat_engine_step(ChatEngine *,const uint32_t *,unsigned,uint32_t *);
gpgpu_status chat_engine_reset(ChatEngine *);
gpgpu_status chat_engine_stats(ChatEngine *,gpgpu_llm_stats *);
void chat_engine_close(ChatEngine *);
#endif

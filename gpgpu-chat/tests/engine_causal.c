/* SPDX-License-Identifier: MIT */
/* 可单独关闭的应用策略：只在真实模型创建完成边界开启可见KV裁剪。
 * 不改权重、token、argmax、GPU预算或提交接口；产品基线ELF仍不链接本文件。 */
#include <stdio.h>
#include "../include/chat_engine.h"
gpgpu_status __real_chat_engine_open(ChatEngine *,const char *,const uint8_t *);
gpgpu_status __wrap_chat_engine_open(ChatEngine *e,const char *path,const uint8_t *boot)
{
    gpgpu_status r=__real_chat_engine_open(e,path,boot);if(r)return r;
    r=gpgpuLlmCausalBounds(e->model,1);
    if(r)chat_engine_close(e);else fprintf(stderr,"6_CAUSAL_BOUNDS=1\n");
    return r;
}

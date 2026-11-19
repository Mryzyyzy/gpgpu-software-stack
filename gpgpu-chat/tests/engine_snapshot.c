/* SPDX-License-Identifier: MIT */
/* A/B独立ELF只改变已有参数来源策略，不改变模型、精度、prompt或数学。
 * 默认产品仍走direct；此包装只在明确命名的snapshot二进制链接。 */
#include "../include/chat_engine.h"
gpgpu_status __real_chat_engine_open(ChatEngine *,const char *,const uint8_t *);
gpgpu_status __wrap_chat_engine_open(ChatEngine *e,const char *path,const uint8_t *boot)
{
    gpgpu_status r=__real_chat_engine_open(e,path,boot);
    return r?r:gpgpuLlmDirectArgs(e->model,0);
}

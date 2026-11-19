/* SPDX-License-Identifier: MIT */
/* 聊天低开销策略：沿用原模型、可见KV裁剪和CPU值参数接口，只在真实
 * fence成功后复用一个SYSTEM参数页。每个算子仍SUBMIT/Wait，不跳过驱动
 * 或用CPU模型生成答案。独立ELF保留causal旧基线，可随时切回对比。 */
#include <stdio.h>
#include "include/chat_engine.h"
gpgpu_status __real_chat_engine_open(ChatEngine *,const char *,const uint8_t *);
gpgpu_status __wrap_chat_engine_open(ChatEngine *e,const char *path,const uint8_t *boot)
{
    gpgpu_status r=__real_chat_engine_open(e,path,boot);if(r)return r;
    r=gpgpuLlmCausalBounds(e->model,1);
    /* 当前执行器同一时间只等一个算子，单空闲槽足够；不为“可能并行”
     * 预留大池。将来多任务时runtime仍给在途job独占页，绝不覆盖。 */
    if(!r)r=gpgpuSetLaunchCache(e->device,1);
    if(r)chat_engine_close(e);
    else fprintf(stderr,"6_CAUSAL_BOUNDS=1\n6_LAUNCH_CACHE_PAGES=1\n");
    return r;
}

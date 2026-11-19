/* SPDX-License-Identifier: MIT */
/* 仅host协议/所有权测试链接。它不计算模型，不是GPU推理证据，产品
 * Makefile从不链接本文件。固定短等待使测试能构造在途CANCEL/断连。 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../include/chat_engine.h"
static unsigned valid,calls;static int lost;
gpgpu_status chat_engine_open(ChatEngine *e,const char *path,const uint8_t boot[128])
{
    (void)path;(void)boot;memset(e,0,sizeof(*e));e->model=(void *)1;valid=calls=0;lost=0;
    return GPGPU_STATUS_OK;
}
gpgpu_status chat_engine_step(ChatEngine *e,const uint32_t *input,unsigned n,uint32_t *next)
{
    (void)e;struct timespec delay={0,50000000};nanosleep(&delay,NULL);
    /* 仅fake测试的明确故障值，不暴露给产品worker或真实模型。 */
    if(input[n-1]==998){lost=1;return GPGPU_STATUS_DEVICE_LOST;}
    if(input[n-1]==999)return GPGPU_STATUS_IO;
    valid+=n;calls++;if(input[n-1]==997)valid++;
    *next=input[n-1]+1;return GPGPU_STATUS_OK;
}
gpgpu_status chat_engine_reset(ChatEngine *e){(void)e;if(lost)return GPGPU_STATUS_DEVICE_LOST;valid=0;return GPGPU_STATUS_OK;}
gpgpu_status chat_engine_stats(ChatEngine *e,gpgpu_llm_stats *s)
{(void)e;memset(s,0,sizeof(*s));s->valid_tokens=valid;s->dispatches=calls;return GPGPU_STATUS_OK;}
void chat_engine_close(ChatEngine *e){memset(e,0,sizeof(*e));}
gpgpu_status gpgpuLlmGetProfile(const gpgpu_llm_model *m,gpgpu_llm_profile *p)
{(void)m;memset(p,0,sizeof(*p));return GPGPU_STATUS_OK;}
gpgpu_status gpgpuGetMemoryStats(gpgpu_device *d,gpgpu_memory_stats *s,int reset)
{(void)d;(void)reset;memset(s,0,sizeof(*s));return GPGPU_STATUS_OK;}

/* SPDX-License-Identifier: MIT */
/* 单独的定位ELF：原数值入口、原GPU计算，只打开既有profile观察者。
 * 每层仅写两条进度；计时包含这些观察开销，不作为direct/snapshot正式A/B。
 * 完整256输入超时之后，先用冻结首问的同一prefill定位，避免盲目改M分块。 */
#include <stdio.h>
#include <time.h>
#include "../include/chat_engine.h"
static uint64_t started[26];
gpgpu_status __real_chat_engine_open(ChatEngine *,const char *,const uint8_t *);
gpgpu_status __real_chat_engine_step(ChatEngine *,const uint32_t *,unsigned,uint32_t *);
static uint64_t now(void)
{struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
static void observe(void *unused,unsigned bucket,int enter)
{
    (void)unused;if(bucket>=26)return;
    if(enter)started[bucket]=now();
    fprintf(stderr,"6_LAYER bucket=%u phase=%s elapsed_ns=%llu\n",bucket,enter?"enter":"exit",
        (unsigned long long)(enter?0:now()-started[bucket]));
}
gpgpu_status __wrap_chat_engine_open(ChatEngine *e,const char *path,const uint8_t *boot)
{
    gpgpu_status r=__real_chat_engine_open(e,path,boot);if(r)return r;
#if defined(CHAT_PROFILE_CAUSAL) && CHAT_PROFILE_CAUSAL
    r=gpgpuLlmCausalBounds(e->model,1);
    if(r){chat_engine_close(e);return r;}
    fprintf(stderr,"6_CAUSAL_BOUNDS=1\n");
#endif
    r=gpgpuLlmProfileReset(e->model,1);
    if(!r)r=gpgpuLlmSetProfileObserver(e->model,observe,NULL);
    if(r)chat_engine_close(e);
    return r;
}
gpgpu_status __wrap_chat_engine_step(ChatEngine *e,const uint32_t *tokens,unsigned n,uint32_t *next)
{
    gpgpu_status r=__real_chat_engine_step(e,tokens,n,next);
    gpgpu_llm_profile p={0};gpgpuLlmGetProfile(e->model,&p);
    /* 按算子合并提交/等待，而非用总时间除以token数猜测瓶颈。 */
    for(unsigned id=0;id<GPGPU_LLM_PROFILE_OPS;id++){
        uint64_t calls=0,submit=0,wait=0;
        for(unsigned b=0;b<GPGPU_LLM_PROFILE_BUCKETS;b++){
            calls+=p.op[b][id].calls;submit+=p.op[b][id].submit_ns;wait+=p.op[b][id].wait_ns;
        }
        if(calls)fprintf(stderr,"6_OPERATOR id=%u calls=%llu submit_ns=%llu wait_ns=%llu\n",id,
            (unsigned long long)calls,(unsigned long long)submit,(unsigned long long)wait);
    }
    return r;
}

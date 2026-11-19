/* SPDX-License-Identifier: MIT */
/* 真实GPU诊断适配器：链接原tiny执行器，而非fake。它刻意使用独立ELF、
 * 独立boot身份和16-token容量；只验证worker生命周期，不冒充Instruct。
 * tiny词表只有64项，诊断客户端只发送该范围内的ID。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/chat_engine.h"
#include "../include/chat_protocol.h"
#include "../../gpgpu-llm/include/gpgpu_tiny_asset.h"
#include "../../gpgpu-llm/include/gpgpu_sha256.h"

void chat_engine_close(ChatEngine *e)
{
    /* model持有上传后的权重；先等模型析构，再关闭其借用的device。 */
    gpgpuLlmDestroy(e->model);
    if(e->device)gpgpuClose(e->device);
    free(e->logits);memset(e,0,sizeof(*e));
}

gpgpu_status chat_engine_open(ChatEngine *e,const char *path,const uint8_t boot[128])
{
    memset(e,0,sizeof(*e));
    FILE *f=fopen(path,"rb");if(!f)return GPGPU_STATUS_INVALID;
    /* 仅测试夹具，绝不按不可信长度无限分配。CRC由原parser再次核对。 */
    unsigned char *data=malloc(1U<<20),actual[32];
    if(!data){fclose(f);return GPGPU_STATUS_NO_MEMORY;}
    size_t bytes=fread(data,1,1U<<20,f);int bad=ferror(f)||fgetc(f)!=EOF;
    fclose(f);gpgpu_sha256 hash;gpgpuSha256Init(&hash);
    gpgpuSha256Update(&hash,data,bytes);gpgpuSha256Final(&hash,actual);
    gpgpu_tiny_asset *asset=NULL;gpgpu_status r=GPGPU_STATUS_INVALID;
    if(bad||memcmp(actual,boot+96,32)||chat_u32(boot+12)!=16)goto done;
    r=gpgpuTinyParse(data,bytes,&asset);if(r)goto done;
    r=gpgpuOpen(&e->device);if(r)goto done;
    r=gpgpuLlmCreate(e->device,&asset->config,asset->weights,asset->nweights,&e->model);
    if(!r)r=gpgpuLlmDirectArgs(e->model,1);
done:
    /* Create已复制并上传，不能把parser拥有的host数组留到下次请求。 */
    gpgpuTinyFree(asset);free(data);if(r)chat_engine_close(e);return r;
}

gpgpu_status chat_engine_step(ChatEngine *e,const uint32_t *tokens,unsigned n,uint32_t *next)
{
    /* tiny原API允许不下载logits，next仍由GPU argmax产生。产品完整模型
     * 的全词表检查保持原样；此处不是绕过产品检查的性能策略。 */
    return gpgpuLlmAppend(e->model,tokens,n,NULL,0,next,NULL,NULL);
}
gpgpu_status chat_engine_reset(ChatEngine *e){return gpgpuLlmReset(e->model);}
gpgpu_status chat_engine_stats(ChatEngine *e,gpgpu_llm_stats *s){return gpgpuLlmGetStats(e->model,s);}

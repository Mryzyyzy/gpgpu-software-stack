/* SPDX-License-Identifier: MIT */
/* 产品适配层：每个模型算子仍经runtime、DRM/accel、GPUVM、QEMU fast。
 * CPU流式SHA只验证文件身份；不调用任何CPU模型库或host argmax。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "include/chat_engine.h"
#include "include/chat_protocol.h"
#include "../gpgpu-llm/include/gpgpu_sha256.h"

static int file_identity(const char *path,const uint8_t expected[32])
{
    FILE *f=fopen(path,"rb");
    if(!f)return 0;
    gpgpu_sha256 sha;gpgpuSha256Init(&sha);
    unsigned char data[32768],digest[32];size_t n;
    while((n=fread(data,1,sizeof(data),f)))gpgpuSha256Update(&sha,data,n);
    int failed=ferror(f);fclose(f);gpgpuSha256Final(&sha,digest);
    return !failed&&!memcmp(digest,expected,32);
}

void chat_engine_close(ChatEngine *e)
{
    /* 先结束使用者和fence，再释放模型/借用文件与device；部分Create失败
     * 也允许走此路径。模型析构必须在archive关闭前完成。 */
    gpgpuLlmDestroy(e->model);e->model=NULL;
    if(e->device)gpgpuClose(e->device);
    e->device=NULL;
    gpgpuQwenClose(e->archive);e->archive=NULL;
    free(e->logits);e->logits=NULL;
}

gpgpu_status chat_engine_open(ChatEngine *e,const char *path,const uint8_t boot[128])
{
    char error[192];memset(e,0,sizeof(*e));
    if(!file_identity(path,boot+96))return GPGPU_STATUS_INVALID;
    if(gpgpuQwenOpen(path,&e->archive,error,sizeof(error)))return GPGPU_STATUS_INVALID;
    gpgpu_status status=GPGPU_STATUS_INVALID;
    if(memcmp(gpgpuQwenMetadataHash(e->archive),boot+64,32))goto fail;
    status=gpgpuOpen(&e->device);if(status)goto fail;
    gpgpu_qwen_options options={chat_u32(boot+12),GPGPU_QWEN_AUTO,0,0};
    status=gpgpuLlmCreateFull(e->device,e->archive,&options,&e->model);
    if(status)goto fail;
    /* 已有可关闭优化，启动时显式选择；计算和错误边界不变。 */
    status=gpgpuLlmDirectArgs(e->model,1);if(status)goto fail;
    e->logits=malloc(CHAT_VOCAB*sizeof(float));
    if(!e->logits){status=GPGPU_STATUS_NO_MEMORY;goto fail;}
    return GPGPU_STATUS_OK;
fail:
    chat_engine_close(e);return status;
}

gpgpu_status chat_engine_step(ChatEngine *e,const uint32_t *tokens,unsigned count,uint32_t *next)
{
    return gpgpuLlmGenerateStep(e->model,tokens,count,e->logits,CHAT_VOCAB,next,NULL,NULL);
}
gpgpu_status chat_engine_reset(ChatEngine *e){return gpgpuLlmReset(e->model);}
gpgpu_status chat_engine_stats(ChatEngine *e,gpgpu_llm_stats *out)
{return gpgpuLlmGetStats(e->model,out);}

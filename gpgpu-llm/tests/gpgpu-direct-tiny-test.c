/* SPDX-License-Identifier: MIT */
/* 复用原tiny独立double oracle，但所有成功创建的model显式启用CPU值快照。
 * 这样新增策略/当前剖析结构在真实诊断内核也覆盖prefill、decode、KV、
 * poison/reset和部分创建，不能只依赖host mock或较早完整模型的ELF。 */
#include "../include/gpgpu_tiny_asset.h"
#include <stdio.h>
#include <stdlib.h>
/* 观察器只记区间，不重入model；真实成功/数值失败/tap失败都必须成对。 */
static unsigned profile_enters,profile_exits,profile_active;
static void profile_observer(void *ctx,unsigned bucket,int enter)
{
    (void)ctx;(void)bucket;
    if((enter&&profile_active)||(!enter&&!profile_active)){fputs("5REVIEW_PROFILE_FAIL\n",stderr);abort();}
    profile_active=!!enter;if(enter)profile_enters++;else profile_exits++;
}
static unsigned profiled_models;
static gpgpu_status profiled_create(gpgpu_device *d,const gpgpu_llm_config *c,
    const gpgpu_llm_weight *w,uint32_t n,gpgpu_llm_model **out)
{
    gpgpu_status status=gpgpuLlmCreate(d,c,w,n,out);
    if(status==GPGPU_STATUS_OK){
        status=gpgpuLlmDirectArgs(*out,1);
        if(status==GPGPU_STATUS_OK)status=gpgpuLlmProfileReset(*out,1);
        if(status==GPGPU_STATUS_OK)status=gpgpuLlmSetProfileObserver(*out,profile_observer,NULL);
        if(status==GPGPU_STATUS_OK)profiled_models++;
        else {gpgpuLlmDestroy(*out);*out=NULL;}
    }
    return status;
}
static void profiled_destroy(gpgpu_llm_model *m)
{
    if(m){gpgpu_llm_profile profile;/* 同一实际model结构，检查新增观察接口可安全复制。 */
        if(gpgpuLlmGetProfile(m,&profile)!=GPGPU_STATUS_OK)__builtin_trap();}
    if(profile_active||profile_enters!=profile_exits)__builtin_trap();
    gpgpuLlmDestroy(m);
}
#define gpgpuLlmCreate profiled_create
#define gpgpuLlmDestroy profiled_destroy
#define main original_tiny_main
#include "gpgpu-tiny-test.c"
#undef main
#undef gpgpuLlmDestroy
#undef gpgpuLlmCreate
int main(int argc,char **argv)
{
    int status=original_tiny_main(argc,argv);
    if(!status){REQUIRE(profiled_models>=3&&!profile_active&&profile_enters==profile_exits);printf("5REVIEW_PROFILE=PASS paired=%u\n",profile_exits);printf("5B56_DIRECT_TINY=PASS models=%u\n",profiled_models);}
    return status;
}

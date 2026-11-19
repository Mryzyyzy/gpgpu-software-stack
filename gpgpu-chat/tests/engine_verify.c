/* SPDX-License-Identifier: MIT */
/* 只用于独立验收ELF的链接包装。真实worker每个step仍调用产品engine，
 * 这里只读取黄金文件比较其全词表输出，不生成或替换GPU next。
 * 因此一次真实文字对话同时覆盖协议、KV和数值，避免重复数小时推理。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/chat_engine.h"
#include "../include/chat_protocol.h"
#include "../../gpgpu-llm/include/gpgpu_sha256.h"

#define GOLDEN_MAX 512U
typedef struct {uint8_t digest[32];off_t offset;uint32_t token;} Golden;
static Golden golden[GOLDEN_MAX];static unsigned count,valid,verified;
static uint32_t history[CHAT_CONTEXT];static FILE *file;static float *reference;
gpgpu_status __real_chat_engine_open(ChatEngine *,const char *,const uint8_t *);
gpgpu_status __real_chat_engine_step(ChatEngine *,const uint32_t *,unsigned,uint32_t *);
gpgpu_status __real_chat_engine_reset(ChatEngine *);
void __real_chat_engine_close(ChatEngine *);
static void digest(const uint32_t *tokens,unsigned n,uint8_t out[32])
{
    uint8_t raw[CHAT_CONTEXT*4];for(unsigned i=0;i<n;i++)chat_put32(raw+i*4,tokens[i]);
    gpgpu_sha256 sha;gpgpuSha256Init(&sha);gpgpuSha256Update(&sha,raw,n*4);gpgpuSha256Final(&sha,out);
}
static int readn(void *out,size_t n){return fread(out,1,n,file)==n;}
static void clear(void){if(file)fclose(file);file=NULL;free(reference);reference=NULL;count=valid=0;}
void __wrap_chat_engine_close(ChatEngine *e){__real_chat_engine_close(e);clear();}
gpgpu_status __wrap_chat_engine_open(ChatEngine *e,const char *path,const uint8_t *boot)
{
    gpgpu_status r=__real_chat_engine_open(e,path,boot);if(r)return r;
#if defined(CHAT_VERIFY_CAUSAL) && CHAT_VERIFY_CAUSAL
    /* 同一独立黄金比较器也覆盖优化分支，next仍由原GPU引擎返回。 */
    r=gpgpuLlmCausalBounds(e->model,1);
    if(r){__real_chat_engine_close(e);return r;}
    fprintf(stderr,"6_CAUSAL_BOUNDS=1\n");
#endif
#if defined(CHAT_VERIFY_POOLED) && CHAT_VERIFY_POOLED
    /* 与产品使用同一runtime缓存，后面的全词表黄金比较不参与计算结果。 */
    r=gpgpuSetLaunchCache(e->device,1);
    if(r){__real_chat_engine_close(e);return r;}
    fprintf(stderr,"6_LAUNCH_CACHE_PAGES=1\n");
#endif
    char name[1024];const char *slash=strrchr(path,'/');
    if(!slash||snprintf(name,sizeof(name),"%.*s/reference.bin",(int)(slash-path),path)>=(int)sizeof(name))goto bad;
    file=fopen(name,"rb");if(!file)goto bad;
    uint8_t header[64];if(!readn(header,64)||memcmp(header,"GCHATRF1",8)||chat_u32(header+8)!=1||
        chat_u32(header+12)!=24||chat_u32(header+16)||chat_u32(header+24)!=CHAT_VOCAB||memcmp(header+32,boot+64,32))goto bad;
    unsigned cases=chat_u32(header+20);if(!cases||cases>8)goto bad;
    for(unsigned c=0;c<cases;c++){
        uint8_t sizes[8],raw[CHAT_CONTEXT*4],ids[CHAT_MAX_NEW*4];
        if(!readn(sizes,8))goto bad;
        unsigned n=chat_u32(sizes),steps=chat_u32(sizes+4);
        if(!n||!steps||n>CHAT_CONTEXT||steps>CHAT_MAX_NEW||n+steps-1>CHAT_CONTEXT||count+steps>GOLDEN_MAX)goto bad;
        if(!readn(raw,n*4)||!readn(ids,steps*4))goto bad;
        uint32_t tokens[CHAT_CONTEXT];for(unsigned j=0;j<n;j++)tokens[j]=chat_u32(raw+j*4);
        for(unsigned j=0;j<steps;j++){
            Golden *g=&golden[count++];digest(tokens,n+j,g->digest);g->token=chat_u32(ids+j*4);g->offset=ftello(file);
            if(fseeko(file,(off_t)CHAT_VOCAB*4,SEEK_CUR))goto bad;
            if(j+1<steps)tokens[n+j]=g->token;
        }
    }
    if(fgetc(file)!=EOF)goto bad;
    reference=malloc(CHAT_VOCAB*4);if(!reference)goto bad;
    valid=0;verified=0;return GPGPU_STATUS_OK;
bad:
    fprintf(stderr,"6_VERIFY_FAIL=bad-fixture\n");__wrap_chat_engine_close(e);return GPGPU_STATUS_INVALID;
}
gpgpu_status __wrap_chat_engine_reset(ChatEngine *e)
{gpgpu_status r=__real_chat_engine_reset(e);if(!r)valid=0;return r;}
gpgpu_status __wrap_chat_engine_step(ChatEngine *e,const uint32_t *tokens,unsigned n,uint32_t *next)
{
    if(!n||n>CHAT_CONTEXT-valid)return GPGPU_STATUS_INVALID;
    memcpy(history+valid,tokens,n*4);
    uint8_t key[32];digest(history,valid+n,key);Golden *g=NULL;
    for(unsigned i=0;i<count;i++)if(!memcmp(key,golden[i].digest,32)){g=&golden[i];break;}
    if(!g){fprintf(stderr,"6_VERIFY_FAIL=unregistered-history tokens=%u\n",valid+n);return GPGPU_STATUS_INVALID;}
    gpgpu_status r=__real_chat_engine_step(e,tokens,n,next);if(r)return r;
    if(fseeko(file,g->offset,SEEK_SET)||!readn(reference,CHAT_VOCAB*4))return GPGPU_STATUS_IO;
    double max_abs=0,dot=0,aa=0,bb=0;
    for(unsigned i=0;i<CHAT_VOCAB;i++){
        double x=e->logits[i],y=reference[i],error=fabs(x-y);
        if(!isfinite(x)||!isfinite(y)||error>0.01+0.001*fabs(y)){
            fprintf(stderr,"6_VERIFY_FAIL vocab=%u actual=%.9g reference=%.9g\n",i,x,y);return GPGPU_STATUS_IO;
        }
        if(error>max_abs)max_abs=error;
        dot+=x*y;aa+=x*x;bb+=y*y;
    }
    unsigned ta[5],tb[5],overlap=0;
    for(unsigned k=0;k<5;k++){
        ta[k]=tb[k]=UINT32_MAX;
        for(unsigned i=0;i<CHAT_VOCAB;i++){
            int a=0,b=0;for(unsigned j=0;j<k;j++){a|=ta[j]==i;b|=tb[j]==i;}
            if(!a&&(ta[k]==UINT32_MAX||e->logits[i]>e->logits[ta[k]]))ta[k]=i;
            if(!b&&(tb[k]==UINT32_MAX||reference[i]>reference[tb[k]]))tb[k]=i;
        }
    }
    for(unsigned i=0;i<5;i++)for(unsigned j=0;j<5;j++)overlap+=ta[i]==tb[j];
    /* NaN < 阈值为false，不能用反向比较放行零范数/坏指标。
     * 先要求两向量范数非零，再显式检查有限值和原来的冻结阈值。 */
    double cosine=(aa>0&&bb>0)?dot/sqrt(aa*bb):NAN;
    if(*next!=g->token||!isfinite(cosine)||cosine<0.999||overlap<4){
        fprintf(stderr,"6_VERIFY_FAIL next=%u expected=%u top5=%u cosine=%.12g\n",*next,g->token,overlap,cosine);return GPGPU_STATUS_IO;
    }
    valid+=n;verified++;
    fprintf(stderr,"6_VERIFY step=%u valid=%u logits=%u next=%u max_abs=%.9g cosine=%.12g top5=%u PASS\n",verified,valid,CHAT_VOCAB,*next,max_abs,cosine,overlap);
    return GPGPU_STATUS_OK;
}

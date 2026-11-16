/* SPDX-License-Identifier: MIT */
/* Linux guest：逐张量double oracle、prefill/decode、三次greedy及真实资源。
 * 参考来自独立Python完整前缀重计算，不使用设备结果生成期望。
 * 模型数学全在正式GPU算子，CPU只读取诊断/最终logits并检查误差。 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../include/gpgpu_tiny_asset.h"
#define REQUIRE(X) do{if(!(X)){fprintf(stderr,"5A78 line=%d check=%s\n",__LINE__,#X);exit(1);}}while(0)
#define OK(X) do{gpgpu_status r=(X);if(r){fprintf(stderr,"5A78 line=%d status=%d\n",__LINE__,r);exit(1);}}while(0)
static uint64_t ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
static void readn(FILE *f,void *p,size_t n){REQUIRE(fread(p,1,n,f)==n);}
static uint32_t u32(FILE *f){unsigned char b[4];readn(f,b,4);return gpgpu_kernel_le32(b);}
static double number(FILE *f){unsigned char b[8];readn(f,b,8);uint64_t raw=gpgpu_kernel_le64(b);double v;memcpy(&v,&raw,8);return v;}
static gpgpu_tiny_asset *load_asset(unsigned layers,int changed)
{
    char path[80];snprintf(path,sizeof(path),"/tiny-%u%s.bin",layers,changed?"-changed":"");
    FILE *f=fopen(path,"rb");REQUIRE(f);REQUIRE(!fseek(f,0,SEEK_END));long size=ftell(f);REQUIRE(size>0&&size<1048576);rewind(f);
    void *data=malloc(size);REQUIRE(data);readn(f,data,size);fclose(f);
    gpgpu_tiny_asset *a;OK(gpgpuTinyParse(data,size,&a));free(data);return a;
}
struct comparison {FILE *file;unsigned remaining,seen;double max_abs,max_rel,squares;size_t elements;};
/* 非有限值仅允许causal score中的同符号-Inf；不让NaN通过普通误差比较。 */
static gpgpu_status compare(void *ctx,uint32_t layer,uint32_t stage,const float *v,size_t count)
{
    struct comparison *c=ctx;REQUIRE(c->remaining&&stage<LLM_STAGE_COUNT);
    uint32_t expected_layer=u32(c->file),expected_stage=u32(c->file),expected_count=u32(c->file);
    REQUIRE(layer==expected_layer&&stage==expected_stage&&count==expected_count);
    for(size_t i=0;i<count;i++){
        double gold=number(c->file);
        if(isinf(gold)){REQUIRE(stage==LLM_SCORE&&gold<0&&v[i]==gold);continue;}
        double diff=fabs((double)v[i]-gold),atol=stage==LLM_LOGITS?1e-3:5e-5,rtol=stage==LLM_LOGITS?1e-3:5e-4;
        if(!isfinite(v[i])||diff>atol+rtol*fabs(gold)){
            fprintf(stderr,"5A78 first mismatch layer=%u stage=%u index=%zu gpu=%.9g cpu=%.17g diff=%.9g\n",layer,stage,i,v[i],gold,diff);exit(1);
        }
        double rel=diff/fmax(fabs(gold),1e-6);if(diff>c->max_abs)c->max_abs=diff;if(rel>c->max_rel)c->max_rel=rel;
        c->squares+=diff*diff;c->elements++;
    }
    c->remaining--;c->seen++;return GPGPU_STATUS_OK;
}
/* 故意在GPU已经写过KV之后终止诊断。它不是伪装成硬件缺页：真实fault
 * 回归另由QTest验证；这里专门检查模型级事务边界和poison语义。 */
static gpgpu_status fail_after_kv(void *ctx,uint32_t layer,uint32_t stage,const float *v,size_t n)
{
    (void)ctx;(void)layer;(void)v;(void)n;
    return stage==LLM_K_ROPE?GPGPU_STATUS_IO:GPGPU_STATUS_OK;
}
static void state_checks(gpgpu_device *d,gpgpu_llm_model *m,const gpgpu_llm_config *config)
{
    uint32_t good=1,bad=config->vocab,next=UINT32_MAX;gpgpu_llm_stats before,after;
    OK(gpgpuLlmReset(m));OK(gpgpuLlmGetStats(m,&before));
    REQUIRE(gpgpuLlmAppend(m,&bad,1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_INVALID);
    REQUIRE(gpgpuLlmAppend(m,&good,config->capacity+1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_INVALID);
    float guard=123;REQUIRE(gpgpuLlmAppend(m,&good,1,&guard,0,&next,NULL,NULL)==GPGPU_STATUS_INVALID);
    OK(gpgpuLlmGetStats(m,&after));REQUIRE(after.dispatches==before.dispatches&&!after.valid_tokens&&!after.poisoned&&guard==123&&next==UINT32_MAX);
    REQUIRE(gpgpuLlmAppend(m,&good,1,NULL,0,&next,fail_after_kv,NULL)==GPGPU_STATUS_IO);
    OK(gpgpuLlmGetStats(m,&after));REQUIRE(after.poisoned&&!after.valid_tokens&&next==UINT32_MAX);
    before=after;REQUIRE(gpgpuLlmAppend(m,&good,1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_DEVICE_LOST);
    OK(gpgpuLlmGetStats(m,&after));REQUIRE(after.dispatches==before.dispatches);
    /* Reset只清逻辑长度，重算后新的有效前缀完全覆盖旧尾部，CPU可继续核对。 */
    OK(gpgpuLlmReset(m));OK(gpgpuLlmAppend(m,&good,1,NULL,0,&next,NULL,NULL));
    OK(gpgpuLlmGetStats(m,&after));REQUIRE(after.valid_tokens==1&&!after.poisoned);
    uint32_t full[16];for(unsigned i=0;i<config->capacity;i++)full[i]=i%config->vocab;
    OK(gpgpuLlmReset(m));OK(gpgpuLlmAppend(m,full,config->capacity,NULL,0,&next,NULL,NULL));
    OK(gpgpuLlmGetStats(m,&before));REQUIRE(before.valid_tokens==config->capacity);
    REQUIRE(gpgpuLlmAppend(m,&good,1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_INVALID);
    OK(gpgpuLlmGetStats(m,&after));REQUIRE(after.dispatches==before.dispatches&&!after.poisoned);
    gpgpu_memory_stats memory;REQUIRE(gpgpuGetMemoryStats(d,&memory,0)==GPGPU_STATUS_OK);
    printf("5A78_STATE layers=%u invalid-token/capacity/no-partial-commit/poison/reset PASS\n",config->layers);
}
/* 真实VRAM耗尽：只留四页，让Create上传若干公共权重后失败。
 * 这验证部分初始化回收，不用malloc mock冒充设备容量压力。filler不映射
 * GPUVA，利用5P稀疏storage避免64MiB CPU填零和额外host驻留。 */
static void allocation_failure(gpgpu_device *d,const gpgpu_tiny_asset *a)
{
    gpgpu_memory_limits limits;gpgpu_memory_stats before,after;
    OK(gpgpuGetMemoryLimits(d,&limits));OK(gpgpuGetMemoryStats(d,&before,0));
    REQUIRE(!before.vram&&!before.system);
    uint64_t available=limits.vram<limits.file?limits.vram:limits.file;
    REQUIRE(available>16384&&available-16384<=limits.max_bo);
    gpgpu_storage *filler;OK(gpgpuStorageAlloc(d,(available-16384)&~UINT64_C(4095),&filler));
    OK(gpgpuGetMemoryStats(d,&before,0));
    gpgpu_llm_model *partial=(void *)1;
    REQUIRE(gpgpuLlmCreate(d,&a->config,a->weights,a->nweights,&partial)==GPGPU_STATUS_NO_MEMORY&&!partial);
    OK(gpgpuGetMemoryStats(d,&after,0));REQUIRE(after.vram==before.vram&&after.system==before.system);
    OK(gpgpuStorageFree(filler));OK(gpgpuGetMemoryStats(d,&after,0));REQUIRE(!after.vram&&!after.system);
    printf("5A78_ALLOC layers=%u real-VRAM-exhaustion/partial-create-cleanup PASS\n",a->config.layers);
}
/* 有限输入不等于有限输出：tied embedding/head的一行巨大正权重，
 * 经过RMSNorm后再点积会产生Inf。必须在argmax和KV长度提交前返回IO。
 * 这是真实GPU算术溢出，不靠tap返回错误模拟数值异常。 */
static void numeric_failure(gpgpu_device *d,gpgpu_tiny_asset *asset)
{
    float *embed=(float *)asset->weights[0].data;
    uint32_t raw=0x7effffffU;float large;memcpy(&large,&raw,4);
    for(unsigned i=0;i<asset->config.hidden;i++)embed[asset->config.hidden+i]=large;
    gpgpu_llm_model *m;OK(gpgpuLlmCreate(d,&asset->config,asset->weights,asset->nweights,&m));
    uint32_t input=1,next=UINT32_MAX;
    REQUIRE(gpgpuLlmAppend(m,&input,1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_IO);
    gpgpu_llm_stats stats;OK(gpgpuLlmGetStats(m,&stats));
    REQUIRE(stats.poisoned&&!stats.valid_tokens&&next==UINT32_MAX);
    REQUIRE(stats.dispatches==3+20*asset->config.layers);
    gpgpuLlmDestroy(m);
    printf("5A78_NUMERIC_ERROR layers=%u finite-weight-overflow/no-token-commit PASS\n",asset->config.layers);
}
static void test_model(gpgpu_device *d,unsigned layers)
{
    gpgpu_tiny_asset *asset=load_asset(layers,0);gpgpu_llm_model *model;
    allocation_failure(d,asset);
    OK(gpgpuLlmCreate(d,&asset->config,asset->weights,asset->nweights,&model));
    char path[80];snprintf(path,sizeof(path),"/golden-%u.bin",layers);FILE *f=fopen(path,"rb");REQUIRE(f);
    char magic[8];readn(f,magic,8);REQUIRE(!memcmp(magic,"GPGGLD1\0",8)&&u32(f)==layers);
    unsigned cases=u32(f);REQUIRE(cases==9);
    float full_last[64]={0},decode_last[64]={0},baseline[3*64]={0};
    for(unsigned ci=0;ci<cases;ci++){
        char name[65]={0};readn(f,name,64);unsigned nt=u32(f),tensors=u32(f);REQUIRE(nt&&nt<=16&&tensors==3+17*layers);
        uint32_t input[16];for(unsigned i=0;i<nt;i++)input[i]=u32(f);
        if(!strcmp(name,"weight-change")){
            gpgpuLlmDestroy(model);gpgpuTinyFree(asset);asset=load_asset(layers,1);
            OK(gpgpuLlmCreate(d,&asset->config,asset->weights,asset->nweights,&model));
        }
        if(strncmp(name,"decode-",7)||!strcmp(name,"decode-0"))OK(gpgpuLlmReset(model));
        struct comparison check={.file=f,.remaining=tensors};float logits[16*64];uint32_t next;
        OK(gpgpuLlmAppend(model,input,nt,logits,16*64,&next,compare,&check));REQUIRE(!check.remaining&&check.seen==tensors);
        unsigned vocab=asset->config.vocab;
        if(!strcmp(name,"prefill"))memcpy(baseline,logits,nt*vocab*4);
        if(!strcmp(name,"input-change")||!strcmp(name,"weight-change")){
            double change=0;for(unsigned i=0;i<nt*vocab;i++)if(fabs(logits[i]-baseline[i])>change)change=fabs(logits[i]-baseline[i]);REQUIRE(change>1e-4);
        }
        if(!strcmp(name,"sequence"))memcpy(full_last,logits+(nt-1)*vocab,vocab*4);
        if(!strcmp(name,"decode-4"))memcpy(decode_last,logits,vocab*4);
        printf("5A78_TRACE layers=%u case=%s tensors=%u elements=%zu max_abs=%.9g max_rel=%.9g rms=%.9g PASS\n",layers,name,tensors,check.elements,check.max_abs,check.max_rel,sqrt(check.squares/check.elements));
    }
    double difference=0;for(unsigned i=0;i<asset->config.vocab;i++){
        double e=fabs(full_last[i]-decode_last[i]);REQUIRE(e<=1e-3+1e-3*fabs(full_last[i]));if(e>difference)difference=e;
    }
    printf("5A78_KV layers=%u full-vs-incremental max_abs=%.9g PASS\n",layers,difference);
    /* 生成使用原资产。三次Reset复用同一model权重，检查旧KV尾部不影响新请求。 */
    gpgpuLlmDestroy(model);gpgpuTinyFree(asset);asset=load_asset(layers,0);
    OK(gpgpuLlmCreate(d,&asset->config,asset->weights,asset->nweights,&model));
    unsigned prompt_n=u32(f),steps=u32(f);REQUIRE(prompt_n==3&&steps==8);
    uint32_t prompt[16],expected[8];double gold[8][64];
    for(unsigned i=0;i<prompt_n;i++)prompt[i]=u32(f);
    for(unsigned i=0;i<steps;i++)expected[i]=u32(f);
    for(unsigned i=0;i<steps;i++)for(unsigned j=0;j<asset->config.vocab;j++)gold[i][j]=number(f);
    REQUIRE(fgetc(f)==EOF);fclose(f);
    for(unsigned round=0;round<3;round++){
        OK(gpgpuLlmReset(model));gpgpu_memory_stats memory;OK(gpgpuGetMemoryStats(d,&memory,1));
        uint32_t token=0;uint64_t begin=ns(),prefill=0;double error=0;gpgpu_llm_stats before,after;OK(gpgpuLlmGetStats(model,&before));
        printf("5A78_GREEDY layers=%u round=%u tokens=",layers,round);
        for(unsigned step=0;step<steps;step++){
            float logits[16*64];uint64_t start=ns();
            OK(gpgpuLlmAppend(model,step?&token:prompt,step?1:prompt_n,logits,16*64,&token,NULL,NULL));
            if(!step)prefill=ns()-start;
            unsigned offset=step?0:(prompt_n-1)*asset->config.vocab;
            for(unsigned j=0;j<asset->config.vocab;j++){
                double diff=fabs(logits[offset+j]-gold[step][j]);REQUIRE(isfinite(logits[offset+j])&&diff<=1e-3+1e-3*fabs(gold[step][j]));if(diff>error)error=diff;
            }
            REQUIRE(token==expected[step]);printf("%s%u",step?",":"",token);
        }
        uint64_t elapsed=ns()-begin;OK(gpgpuLlmGetStats(model,&after));OK(gpgpuGetMemoryStats(d,&memory,0));
        REQUIRE(after.valid_tokens==prompt_n+steps-1&&!after.poisoned);
        printf(" PASS\n5A78_BENCH layers=%u round=%u prefill_ns=%llu decode_total_ns=%llu total_ns=%llu dispatches=%llu peak_vram=%llu peak_system=%llu h2d=%llu d2h=%llu arena=%llu kv_bytes=%llu max_abs=%.9g PASS\n",layers,round,
            (unsigned long long)prefill,(unsigned long long)(elapsed-prefill),(unsigned long long)elapsed,
            (unsigned long long)(after.dispatches-before.dispatches),(unsigned long long)memory.peak_vram,(unsigned long long)memory.peak_system,
            (unsigned long long)memory.h2d_bytes,(unsigned long long)memory.d2h_bytes,(unsigned long long)after.arena_bytes,
            (unsigned long long)(after.kv_bytes_written-before.kv_bytes_written),error);
    }
    state_checks(d,model,&asset->config);gpgpuLlmDestroy(model);
    numeric_failure(d,asset);gpgpuTinyFree(asset);
    gpgpu_memory_stats memory;OK(gpgpuGetMemoryStats(d,&memory,0));REQUIRE(!memory.vram&&!memory.system);
    printf("5A78_RESOURCE layers=%u runtime-BO-zero PASS\n",layers);
}
int main(int argc,char **argv)
{
    if(argc==2&&!strcmp(argv[1],"--help")){
        puts("guest用法：/gpgpu-tiny-test [--layers 1|2|4]\n默认验证1/2/4层tiny、独立逐张量参考、KV和三轮greedy。\n宿主请使用gpgpu-llm/scripts/运行阶段5A78验收.py；本程序需要guest的/dev/accel设备。");
        return 0;
    }
    unsigned filter=0;
    if(argc==3&&!strcmp(argv[1],"--layers")){
        char *end;unsigned long value=strtoul(argv[2],&end,10);
        REQUIRE(argv[2][0]&&!*end&&(value==1||value==2||value==4));filter=(unsigned)value;
    }else REQUIRE(argc==1);
    gpgpu_device *device;OK(gpgpuOpen(&device));gpgpu_compute_info info;OK(gpgpuGetComputeInfo(device,&info));
    REQUIRE((info.builtin_mask&0x3ffff)==0x3ffff);printf("5A78_BACKEND=%u\n",info.backend);
    const unsigned layers[]={1,2,4};for(unsigned i=0;i<3;i++)if(!filter||filter==layers[i])test_model(device,layers[i]);
    gpgpuClose(device);puts("5A78_GUEST=PASS");return 0;
}

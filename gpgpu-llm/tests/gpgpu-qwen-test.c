/* SPDX-License-Identifier: MIT */
/* 真实guest对照器：只读取冻结的官方CPU结果；测试代码中的误差、top-k
 * 是诊断，绝不成为设备的输入。第一处错误立即退出，不用后续均值掩盖。
 * golden与model metadata/tokenizer绑定，防止文件名相同却使用另一套资产。 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/gpgpu_qwen.h"
#include "../include/gpgpu_sha256.h"
#define REQUIRE(x) do{if(!(x)){fprintf(stderr,"5B12 FAIL line=%d %s\n",__LINE__,#x);exit(1);}}while(0)
#define OK(x) do{gpgpu_status s=(x);if(s){fprintf(stderr,"5B12 STATUS line=%d status=%d\n",__LINE__,s);exit(1);}}while(0)
static void readn(FILE *f,void *p,size_t n){REQUIRE(fread(p,1,n,f)==n);}
static uint32_t u32(FILE *f){uint8_t b[4];readn(f,b,4);return gpgpu_kernel_le32(b);}
struct compare_context {FILE *f;unsigned left,layers,prompt;uint64_t tensors;};
static gpgpu_status compare(void *context,uint32_t layer,uint32_t stage,const float *values,size_t count)
{
    struct compare_context *c=context;REQUIRE(c->left>0);c->left--;
    REQUIRE(u32(c->f)==layer&&u32(c->f)==stage&&u32(c->f)==count);
    float *gold=malloc(count*4);REQUIRE(gold);readn(c->f,gold,count*4);
    double max=0,relative=0,square=0,dot=0,aa=0,bb=0;size_t worst=0,masked=0;
    for(size_t i=0;i<count;i++){
        if(values[i]==gold[i]){
            /* 只有causal score允许-Inf。NaN或其他producer的Inf不能被
             * 当作“双方相等”放行；明确统计合法mask，而非混入RMS/cosine。 */
            if(!isfinite(values[i])){REQUIRE(stage==LLM_SCORE&&signbit(values[i]));masked++;continue;}
        }
        else if(!isfinite(values[i])||!isfinite(gold[i])){
            fprintf(stderr,"5B12 NONFINITE layer=%u stage=%u index=%zu actual=%g expected=%g\n",layer,stage,i,values[i],gold[i]);exit(1);}
        double diff=fabs((double)values[i]-gold[i]);
        if(diff>0.01+0.001*fabs(gold[i])){
            fprintf(stderr,"5B12 FIRST_MISMATCH layers=%u prompt=%u layer=%u stage=%u flat=%zu actual=%.9g expected=%.9g abs=%.9g\n",c->layers,c->prompt,layer,stage,i,values[i],gold[i],diff);exit(1);}
        /* 近零分母固定下限，避免微小绝对误差显示成无穷相对误差。
         * 门禁始终用abs+rel组合，不用单一max_relative替代。 */
        double rel=diff/fmax(fabs(gold[i]),1e-6);if(rel>relative)relative=rel;
        if(diff>max){max=diff;worst=i;}square+=diff*diff;
        dot+=(double)values[i]*gold[i];aa+=(double)values[i]*values[i];bb+=(double)gold[i]*gold[i];
    }
    double cosine=aa&&bb?dot/sqrt(aa*bb):1;
    if(stage==LLM_LOGITS){
        REQUIRE(count==151936&&cosine>=0.999);
        unsigned actual[5],expected[5];
        /* 测试用top5：固定平分选小ID，只用于核对排序，绝不生成token。 */
        for(unsigned j=0;j<5;j++){
            actual[j]=expected[j]=UINT32_MAX;
            for(unsigned i=0;i<count;i++){
                int used_a=0,used_b=0;for(unsigned z=0;z<j;z++){used_a|=actual[z]==i;used_b|=expected[z]==i;}
                if(!used_a&&(actual[j]==UINT32_MAX||values[i]>values[actual[j]]))actual[j]=i;
                if(!used_b&&(expected[j]==UINT32_MAX||gold[i]>gold[expected[j]]))expected[j]=i;
            }
        }
        unsigned overlap=0;for(unsigned i=0;i<5;i++)for(unsigned j=0;j<5;j++)overlap+=actual[i]==expected[j];
        printf("5B12_TOP5 overlap=%u actual=%u,%u,%u,%u,%u reference=%u,%u,%u,%u,%u\n",overlap,actual[0],actual[1],actual[2],actual[3],actual[4],expected[0],expected[1],expected[2],expected[3],expected[4]);REQUIRE(overlap>=4);
    }
    printf("5B12_TENSOR layer=%u stage=%u count=%zu max_abs=%.9g max_rel=%.9g rms=%.9g worst=%zu cosine=%.12g nan=0 unexpected_inf=0 masked_inf=%zu PASS\n",layer,stage,count,max,relative,sqrt(square/count),worst,cosine,masked);
    fflush(stdout);free(gold);c->tensors++;return GPGPU_STATUS_OK;
}
static void file_hash(const char *path,uint8_t digest[32])
{
    FILE *f=fopen(path,"rb");REQUIRE(f);uint8_t b[8192];size_t n;gpgpu_sha256 h;gpgpuSha256Init(&h);
    while((n=fread(b,1,sizeof(b),f)))gpgpuSha256Update(&h,b,n);
    REQUIRE(!ferror(f));fclose(f);gpgpuSha256Final(&h,digest);
}
int main(int argc,char **argv)
{
    setvbuf(stdout,NULL,_IOLBF,0);REQUIRE(argc>=3);
    char model_path[1024],tokenizer_path[1024],error[128];
    REQUIRE(snprintf(model_path,sizeof(model_path),"%s/model.gpq",argv[1])<(int)sizeof(model_path));
    REQUIRE(snprintf(tokenizer_path,sizeof(tokenizer_path),"%s/tokenizer.json",argv[1])<(int)sizeof(tokenizer_path));
    gpgpu_qwen_archive *a=NULL;REQUIRE(!gpgpuQwenOpen(model_path,&a,error,sizeof(error)));
    uint8_t tokenizer_hash[32];file_hash(tokenizer_path,tokenizer_hash);
    gpgpu_device *d=NULL;OK(gpgpuOpen(&d));gpgpu_compute_info info;OK(gpgpuGetComputeInfo(d,&info));REQUIRE(info.backend==2);
    uint64_t tensors=0;unsigned cases=0;
    /* 同一archive缓存选用tensor校验结果；每case重建model，验证资源生命周期。
     * 先Open/Verify再Create，坏容器不会先上传部分权重。 */
    for(int index=2;index<argc;index++){
        FILE *f=fopen(argv[index],"rb");REQUIRE(f);char magic[8];readn(f,magic,8);REQUIRE(!memcmp(magic,"QWGOLD1\0",8));
        unsigned layers=u32(f),ntokens=u32(f),calls=u32(f);REQUIRE(u32(f)==0);
        REQUIRE((layers==1||layers==2||layers==4)&&ntokens&&ntokens<=16&&(calls==1||calls==2));
        uint8_t metadata_hash[32],expected_tokenizer[32];readn(f,metadata_hash,32);readn(f,expected_tokenizer,32);
        REQUIRE(!memcmp(metadata_hash,gpgpuQwenMetadataHash(a),32)&&!memcmp(expected_tokenizer,tokenizer_hash,32));
        uint32_t tokens[16];for(unsigned i=0;i<ntokens;i++)tokens[i]=u32(f);
        printf("5B12_CASE file=%s original_layers=24 selected_layers=%u H=896 F=4864 V=151936 TRUNCATED_REAL_MODEL\n",argv[index],layers);
        REQUIRE(!gpgpuQwenVerify(a,layers,error,sizeof(error)));
        gpgpu_llm_model *m=NULL;OK(gpgpuLlmCreateArchive(d,a,layers,&m));
        float *logits=malloc(151936*4);REQUIRE(logits);
        struct compare_context c={f,0,layers,(unsigned)index,0};
        for(unsigned call=0;call<calls;call++){
            unsigned pos=u32(f),t=u32(f);c.left=u32(f);REQUIRE(c.left==3+17*layers&&pos+t<=ntokens);
            gpgpu_llm_stats stats;OK(gpgpuLlmGetStats(m,&stats));REQUIRE(stats.valid_tokens==pos);
            OK(gpgpuLlmEvaluate(m,tokens+pos,t,logits,151936,compare,&c));REQUIRE(!c.left);
            OK(gpgpuLlmGetStats(m,&stats));REQUIRE(stats.valid_tokens==pos+t&&!stats.poisoned);
            printf("5B12_CALL pos=%u t=%u dispatches=%llu arena=%llu PASS\n",pos,t,(unsigned long long)stats.dispatches,(unsigned long long)stats.arena_bytes);
        }
        REQUIRE(fgetc(f)==EOF);fclose(f);tensors+=c.tensors;cases++;
        free(logits);gpgpuLlmDestroy(m);
        gpgpu_memory_stats memory;OK(gpgpuGetMemoryStats(d,&memory,0));REQUIRE(!memory.vram&&!memory.system);
        printf("5B12_RESOURCE vram=0 system=0 peak_vram=%llu peak_system=%llu h2d=%llu d2h=%llu PASS\n",(unsigned long long)memory.peak_vram,(unsigned long long)memory.peak_system,(unsigned long long)memory.h2d_bytes,(unsigned long long)memory.d2h_bytes);
    }
    gpgpuClose(d);gpgpuQwenClose(a);
    printf("5B12_GUEST=PASS cases=%u tensors=%llu\n",cases,(unsigned long long)tensors);return 0;
}

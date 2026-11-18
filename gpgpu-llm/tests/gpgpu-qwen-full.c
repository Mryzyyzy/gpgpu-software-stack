/* SPDX-License-Identifier: MIT */
/* 完整24层真实guest验收与token-ID CLI。所有推理结果由原runtime/设备
 * 产生，下面CPU浮点仅核对冻结reference与统计，不参与生成token的选择。
 * benchmark固定8步忽略EOS；--tokens普通CLI按模型EOS停止，二者明确分开。 */
#include <math.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include "../include/gpgpu_qwen.h"
#define V 151936U
#define STEPS 8U
#define EOS 151643U
#define REQUIRE(x) do{if(!(x)){fprintf(stderr,"5B34 FAIL line=%d %s\n",__LINE__,#x);exit(1);}}while(0)
#define OK(x) do{gpgpu_status r=(x);if(r){fprintf(stderr,"5B34 STATUS line=%d status=%d\n",__LINE__,r);exit(1);}}while(0)
/* fixture只保留小型索引。两个大logits区按步fseek读一行，避免把全部
 * 3*2*8*151936个float同时驻留guest；n表示prompt长度，不是生成长度。 */
struct sample {unsigned id,n;uint32_t tokens[64],greedy[8],teacher[8];off_t own_offset,teacher_offset;};
static void readn(FILE *f,void *p,size_t n){REQUIRE(fread(p,1,n,f)==n);}
static uint32_t u32(FILE *f){uint8_t b[4];readn(f,b,4);return gpgpu_kernel_le32(b);}
static uint64_t available_kib(void)
{
    /* MemAvailable包含可回收page cache。不能把MemFree低直接视为OOM，
     * 也不能只看进程RSS，就断言整个2GiB guest仍有足够运行余量。 */
    FILE *f=fopen("/proc/meminfo","r");REQUIRE(f);char line[256];unsigned long long value=0;
    while(fgets(line,sizeof(line),f))if(sscanf(line,"MemAvailable: %llu kB",&value)==1)break;
    fclose(f);REQUIRE(value>0);return value;
}
static void top5(const float *v,unsigned out[5])
{
    /* 诊断排序，平分取小ID；不会把该输出反馈给gpgpuLlmGenerateStep。 */
    for(unsigned k=0;k<5;k++){
        out[k]=UINT32_MAX;
        for(unsigned i=0;i<V;i++){
            int used=0;for(unsigned j=0;j<k;j++)used|=out[j]==i;
            if(!used&&(out[k]==UINT32_MAX||v[i]>v[out[k]]))out[k]=i;
        }
    }
}
static void compare(const float *actual,const float *reference,uint32_t next,unsigned id,unsigned round,unsigned step,const char *kind)
{
    /* 完整151936词表逐项检查，而不是只对top-5抽样。接近零的reference
     * 会使max_rel很大，判定用预先冻结的atol+rtol*abs(reference)。 */
    double maximum=0,relative=0,square=0,dot=0,aa=0,bb=0;size_t worst=0;
    for(unsigned i=0;i<V;i++){
        REQUIRE(isfinite(actual[i])&&isfinite(reference[i]));
        double error=fabs((double)actual[i]-reference[i]);
        if(error>0.01+0.001*fabs(reference[i])){
            fprintf(stderr,"5B34 FIRST_MISMATCH case=%u round=%u kind=%s step=%u vocab_index=%u actual=%.9g reference=%.9g abs=%.9g\n",id,round,kind,step,i,actual[i],reference[i],error);exit(1);
        }
        if(error>maximum){maximum=error;worst=i;}
        double rel=error/fmax(fabs(reference[i]),1e-6);if(rel>relative)relative=rel;
        square+=error*error;dot+=(double)actual[i]*reference[i];aa+=(double)actual[i]*actual[i];bb+=(double)reference[i]*reference[i];
    }
    unsigned a[5],b[5];top5(actual,a);top5(reference,b);unsigned overlap=0;
    for(unsigned i=0;i<5;i++)for(unsigned j=0;j<5;j++)overlap+=a[i]==b[j];
    double cosine=dot/sqrt(aa*bb),margin=(double)reference[b[0]]-reference[b[1]];
    if(next!=b[0]){
        /* 即使margin小也不能硬改GPU token；保留精度问题并终止，之后
         * 才能按逐层dump/更高精度策略定位，不换prompt掩盖分叉。 */
        fprintf(stderr,"5B34 TOKEN_MISMATCH case=%u step=%u GPU=%u CPU=%u margin=%.9g max_abs=%.9g\n",id,step,next,b[0],margin,maximum);exit(1);
    }
    REQUIRE(cosine>=0.999&&overlap>=4&&next==a[0]);
    printf("5B34_LOGITS case=%u round=%u kind=%s step=%u count=%u next=%u max_abs=%.9g max_rel=%.9g rms=%.9g worst=%zu cosine=%.12g top5=%u margin=%.9g nan=0 inf=0 PASS\n",id,round,kind,step,V,next,maximum,relative,sqrt(square/V),worst,cosine,overlap,margin);
}
static void load_cases(FILE *f,gpgpu_qwen_archive *a,struct sample cases[3])
{
    /* metadata SHA把golden绑定到这一份模型；全文件SHA由启动前host
     * 门禁检查。每个seek之前先证明完整区间落在普通fixture文件内。 */
    struct stat st;REQUIRE(!fstat(fileno(f),&st));char magic[8];uint8_t digest[32];readn(f,magic,8);
    REQUIRE(!memcmp(magic,"QWFULL1\0",8)&&u32(f)==1&&u32(f)==24&&u32(f)==V&&u32(f)==3&&u32(f)==8&&u32(f)==EOS);
    readn(f,digest,32);REQUIRE(!memcmp(digest,gpgpuQwenMetadataHash(a),32));
    for(unsigned i=0;i<3;i++){
        /* 先比较上界，不做n+8：恶意u32长度可能相加回绕成小整数。 */
        struct sample *s=&cases[i];s->id=u32(f);s->n=u32(f);REQUIRE(s->id==i&&s->n&&s->n<=64-STEPS);
        for(unsigned j=0;j<s->n;j++){s->tokens[j]=u32(f);REQUIRE(s->tokens[j]<V);}
        for(unsigned j=0;j<8;j++){s->greedy[j]=u32(f);REQUIRE(s->greedy[j]<V);}
        for(unsigned j=0;j<8;j++){s->teacher[j]=u32(f);REQUIRE(s->teacher[j]<V);}
        s->own_offset=ftello(f);s->teacher_offset=s->own_offset+(off_t)STEPS*V*4;
        REQUIRE(s->teacher_offset>=s->own_offset&&s->teacher_offset+(off_t)STEPS*V*4<=st.st_size);
        REQUIRE(!fseeko(f,s->teacher_offset+(off_t)STEPS*V*4,SEEK_SET));
    }
    REQUIRE(ftello(f)==st.st_size);
}
static unsigned expected_dispatches(unsigned t,unsigned profile)
{
    /* 独立冻结dispatch清单：F32每层36*T投影，低精度256列时68*T；
     * attention为3*T；Q与两个残差按896列、K/V bias按128列各切4096元素。
     * 两个norm和两个RoPE各按16行切片，不能把长prefill也固定算成4次。
     * 全局为embedding、分片final norm、297或594个head tile、38局部
     * argmax和1 merge。此处独立冻结公式，不读内部执行游标得出期望。 */
    unsigned rows=(t+15)/16;
    unsigned layer=(profile?71:39)*t+3*((t*896+4095)/4096)+
        2*((t*128+4095)/4096)+(t*4864+4095)/4096+4*rows;
    return 24*layer+(profile?634:337)+rows;
}
int main(int argc,char **argv)
{
    /* 串口一行一行刷新，运行中就能定位卡在打开模型、哪个prompt/step。
     * 普通CLI与固定数量验收共用GenerateStep，但EOS策略明确分开。 */
    setvbuf(stdout,NULL,_IOLBF,0);
    if(argc<2||!strcmp(argv[1],"--help")){
        puts("guest用法：/gpgpu-qwen-full /model [--mode both|greedy|teacher] [--rounds 1|3] [--residency stream|resident|auto] [--case 0|1|2] [--tokens token文件 --max-new N --context 1..256]；普通tokens模式遇EOS停止，验收固定8步。");return argc<2?2:0;
    }
    const char *directory=argv[1],*mode="both",*token_file=NULL;unsigned rounds=3,residency=GPGPU_QWEN_AUTO,only=UINT32_MAX,max_new=8,context=64;
    for(int i=2;i<argc;i++){
        /* 只接受固定选项/范围，不把用户文本拼接成shell或传给设备猜测。
         * 不认识的选项直接报错，不能默默忽略使复现实验配置发生变化。 */
        REQUIRE(i+1<argc);const char *key=argv[i],*value=argv[++i];char *end=NULL;
        if(!strcmp(key,"--mode")){mode=value;REQUIRE(!strcmp(mode,"both")||!strcmp(mode,"greedy")||!strcmp(mode,"teacher"));}
        else if(!strcmp(key,"--residency")){
            REQUIRE(!strcmp(value,"auto")||!strcmp(value,"stream")||!strcmp(value,"resident"));
            residency=!strcmp(value,"auto")?GPGPU_QWEN_AUTO:!strcmp(value,"stream")?GPGPU_QWEN_STREAM:GPGPU_QWEN_RESIDENT;
        }else if(!strcmp(key,"--tokens"))token_file=value;
        else{
            unsigned long n=strtoul(value,&end,10);REQUIRE(*value&&end&&!*end&&n<=UINT32_MAX);
            if(!strcmp(key,"--rounds")){REQUIRE(n==1||n==3);rounds=n;}
            else if(!strcmp(key,"--case")){REQUIRE(n<3);only=n;}
            else if(!strcmp(key,"--max-new")){REQUIRE(n&&n<=32);max_new=n;}
            else if(!strcmp(key,"--context")){REQUIRE(n&&n<=GPGPU_QWEN_CONTEXT_LIMIT);context=n;}
            else REQUIRE(0);
        }
    }
    /* 原冻结fixture仍在64上下文验收；普通CLI可显式扩到资产允许的256。 */
    REQUIRE(token_file||context==64);
    char path[1024],error[128];REQUIRE(snprintf(path,sizeof(path),"%s/model.gpq",directory)<(int)sizeof(path));
    gpgpu_qwen_archive *a=NULL;if(gpgpuQwenOpen(path,&a,error,sizeof(error))){fprintf(stderr,"5B34 ASSET_REJECT %s\n",error);return 1;}
    struct sample cases[3];FILE *fixture=NULL;
    if(!token_file){REQUIRE(snprintf(path,sizeof(path),"%s/reference.bin",directory)<(int)sizeof(path));fixture=fopen(path,"rb");REQUIRE(fixture);load_cases(fixture,a,cases);}
    printf("5B34_BEGIN model_layers=24 hidden=896 intermediate=4864 vocab=%u profile=%u context=%u eos_acceptance=fixed8 eos_cli=stop\n",V,gpgpuQwenProfile(a),context);
    gpgpu_device *d=NULL;OK(gpgpuOpen(&d));gpgpu_llm_model *m=NULL;gpgpu_qwen_options options={context,residency,0,0};
    /* Create先验证全部24层权重；4G+resident只做一次大权重H2D，
     * 64M+stream每个tile搬运。下面核对实际策略，防止请求被静默替换。 */
    OK(gpgpuLlmCreateFull(d,a,&options,&m));gpgpu_llm_stats info;OK(gpgpuLlmGetStats(m,&info));
    REQUIRE(info.layers==24&&info.context==context&&(residency==0||info.residency==residency));
    printf("5B34_MODEL residency=%u storage_required=%llu layers=24 context=%u profile=%u\n",info.residency,(unsigned long long)info.weight_storage_bytes,context,info.profile);
    float *actual=malloc(V*4),*reference=malloc(V*4);REQUIRE(actual&&reference);
    uint64_t minimum=available_kib(),calls=0,expected=0,checked=0,sequences=0;
    if(token_file){
        FILE *tokens=fopen(token_file,"r");REQUIRE(tokens);uint32_t prompt[GPGPU_QWEN_CONTEXT_LIMIT],n=0,next=0; char word[64];
        /* 先读文本再检查范围，避免%u把超过32位的输入悄悄截断。 */
        while(fscanf(tokens,"%63s",word)==1){
            char *end;errno=0;unsigned long long value=strtoull(word,&end,10);
            REQUIRE(word[0]!='-'&&!errno&&!*end&&n<context&&value<V);
            prompt[n++]=(uint32_t)value;
        }/* 最后一次生成的next尚未回灌，实际消耗n+max_new-1个KV位置。 */
        REQUIRE(feof(tokens)&&n&&max_new-1<=context-n);fclose(tokens);
        printf("5B34_CLI_GENERATED tokens=");
        for(unsigned step=0;step<max_new;step++){
            OK(gpgpuLlmGenerateStep(m,step?&next:prompt,step?1:n,actual,V,&next,NULL,NULL));
            printf("%s%u",step?",":"",next);if(next==EOS)break;
        }
        puts("");
    }else for(unsigned kind=0;kind<2;kind++){
        /* greedy反馈GPU自己生成的next；teacher反馈冻结的原模型continuation。
         * 后者故意不使用GPU next，目的是保证两边在相同历史上比较logits，
         * 不能拿teacher-forcing的通过代替真实greedy重复性。 */
        if((kind==0&&!strcmp(mode,"teacher"))||(kind==1&&!strcmp(mode,"greedy")))continue;
        unsigned repetitions=kind?1:rounds;
        for(unsigned round=0;round<repetitions;round++)for(unsigned ci=0;ci<3;ci++){
            if(only!=UINT32_MAX&&ci!=only)continue;
            struct sample *s=&cases[ci];OK(gpgpuLlmReset(m));uint32_t next=0,generated[8];
            /* Reset清逻辑KV长度、保留预分配权重和buffer。每轮重新prefill，
             * 每步都跑完整24层，不能复用上次8步的输出来凑重复轮次。 */
            for(unsigned step=0;step<STEPS;step++){
                uint32_t input=kind?s->teacher[step?step-1:0]:next;unsigned t=step?1:s->n;
                printf("5B34_STEP_BEGIN case=%u round=%u kind=%s step=%u position=%u\n",ci,round,kind?"teacher":"greedy",step,step?s->n+step-1:0);
                OK(gpgpuLlmGenerateStep(m,step?&input:s->tokens,t,actual,V,&next,NULL,NULL));
                off_t offset=(kind?s->teacher_offset:s->own_offset)+(off_t)step*V*4;
                REQUIRE(!fseeko(fixture,offset,SEEK_SET));readn(fixture,reference,V*4);
                compare(actual,reference,next,ci,round,step,kind?"teacher":"greedy");
                if(!kind)REQUIRE(next==s->greedy[step]);
                generated[step]=next;
                calls++;checked++;expected+=expected_dispatches(t,info.profile);uint64_t avail=available_kib();if(avail<minimum)minimum=avail;
                /* valid_tokens在完整调用成功后才增长；dispatch是累计值，
                 * Reset不会归零，因此能检出少跑层/少跑tile或偷偷走CPU。 */
                OK(gpgpuLlmGetStats(m,&info));REQUIRE(!info.poisoned&&info.valid_tokens==s->n+step&&info.dispatches==expected);
            }
            printf("5B34_SEQUENCE case=%u round=%u kind=%s tokens=",ci,round,kind?"teacher":"greedy");
            for(unsigned step=0;step<STEPS;step++)printf("%s%u",step?",":"",generated[step]);
            puts(" PASS");
            sequences++;
        }
    }
    if(fixture)fclose(fixture);
    gpgpu_memory_stats memory;OK(gpgpuGetMemoryStats(d,&memory,0));
    /* ru_maxrss由内核记录进程历史峰值，包含模型mmap实际触达页；
     * runtime另外记录设备VRAM和SYSTEM BO，二者不能混用或相加作guest RAM。 */
    struct rusage usage;REQUIRE(!getrusage(RUSAGE_SELF,&usage));
    printf("5B34_MEMORY profile=%u maxrss_kib=%ld min_available_kib=%llu peak_vram=%llu peak_system=%llu h2d=%llu d2h=%llu\n",info.profile,usage.ru_maxrss,(unsigned long long)minimum,(unsigned long long)memory.peak_vram,(unsigned long long)memory.peak_system,(unsigned long long)memory.h2d_bytes,(unsigned long long)memory.d2h_bytes);
    if(info.profile){REQUIRE(usage.ru_maxrss<1536*1024&&minimum>=128*1024);}
    free(reference);free(actual);gpgpuLlmDestroy(m);OK(gpgpuGetMemoryStats(d,&memory,0));REQUIRE(!memory.vram&&!memory.system);
    /* model先释放其拥有的GPU资源，再关闭runtime，最后撤销借用的archive。
     * host runner还会读全设备debugfs统计，检查驱动层也确实回收到零。 */
    gpgpuClose(d);gpgpuQwenClose(a);
    printf("5B34_GUEST=PASS sequences=%llu calls=%llu logits=%llu dispatches=%llu resources_zero=1\n",(unsigned long long)sequences,(unsigned long long)calls,(unsigned long long)checked,(unsigned long long)expected);return 0;
}

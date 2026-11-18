/* SPDX-License-Identifier: MIT */
/* 性能与数值共用原24层验收读入/比较器，避免另写宽松reference。
 * 这里只替换“参数送达方式”；矩阵、分块、精度、prompt和8步均固定。 */
#define main full_validation_main
#include "gpgpu-qwen-full.c"
#undef main
#include <time.h>
#define DBG "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats"
static uint64_t clock_ns(void)
{
    struct timespec t; REQUIRE(!clock_gettime(CLOCK_MONOTONIC,&t));
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
/* 全设备计数只在本实验独占guest内取差。一次读取不是设备原子快照；
 * 我们仅在串行层边界、所有Finish之后采样，不把跨设备并发计数归因此层。 */
static const char *keys[]={"fast_jobs","fallback_jobs","copy_bytes","pt_allocs",
    "pt_build_ns","queue_ns","run_ns","sync_objects","sync_ns","fast_macs","fast_bytes"};
#define NK (sizeof(keys)/sizeof(keys[0]))
struct observation {
    gpgpu_device *device; /* 借用，回调结束前不会Close。 */
    uint64_t before[NK],delta[26][NK],overhead;
    gpgpu_memory_stats memory_before;
    uint64_t allocations[26],h2d[26],d2h[26];
};
static void snapshot(uint64_t out[NK])
{
    FILE *f=fopen(DBG,"r");REQUIRE(f);char line[256],key[96];unsigned long long value;unsigned found=0;
    memset(out,0,NK*sizeof(*out));
    while(fgets(line,sizeof(line),f))if(sscanf(line,"%95s %llu",key,&value)==2)
        for(unsigned i=0;i<NK;i++)if(!strcmp(key,keys[i])){out[i]=value;found++;}
    REQUIRE(found==NK&&!ferror(f));fclose(f);
}
static void observe(void *opaque,unsigned bucket,int enter)
{
    struct observation *o=opaque;REQUIRE(bucket<26);uint64_t begin=clock_ns(),now[NK];snapshot(now);
    gpgpu_memory_stats memory;OK(gpgpuGetMemoryStats(o->device,&memory,0));
    if(enter){memcpy(o->before,now,sizeof(now));o->memory_before=memory;}
    else {
        for(unsigned i=0;i<NK;i++){REQUIRE(now[i]>=o->before[i]);o->delta[bucket][i]+=now[i]-o->before[i];}
        /* runtime计费只含本进程成功物理BO分配；KMD的pt_allocs另计页表。
         * H2D/D2H是逻辑payload，不是PCIe TLP字节，也不包含CPU标量写页。 */
        o->allocations[bucket]+=memory.allocations-o->memory_before.allocations;
        o->h2d[bucket]+=memory.h2d_bytes-o->memory_before.h2d_bytes;
        o->d2h[bucket]+=memory.d2h_bytes-o->memory_before.d2h_bytes;
    }
    o->overhead+=clock_ns()-begin;
}
int main(int argc,char **argv)
{
    /* --single只选择一轮direct，内核是否启用KASAN由host单独证明。
     * 总验收可在普通/诊断两类guest使用同一入口，避免把轮数误当内核身份。
     * 保留--diagnostic旧拼法以便复现5B56；两者都不改变数学/参考或8步。 */
    setvbuf(stdout,NULL,_IOLBF,0);REQUIRE(argc==2||(argc==3&&
        (!strcmp(argv[2],"--diagnostic")||!strcmp(argv[2],"--single")||!strcmp(argv[2],"--context-256"))));
    unsigned rounds=argc==3?1:6;const unsigned order[]={0,1,1,0,0,1};
    char path[1024],error[128];REQUIRE(snprintf(path,sizeof(path),"%s/model.gpq",argv[1])<(int)sizeof(path));
    uint64_t begin=clock_ns();gpgpu_qwen_archive *a=NULL;REQUIRE(!gpgpuQwenOpen(path,&a,error,sizeof(error)));
    uint64_t open_ns=clock_ns()-begin;REQUIRE(gpgpuQwenProfile(a)==1);
    REQUIRE(snprintf(path,sizeof(path),"%s/reference.bin",argv[1])<(int)sizeof(path));
    FILE *fixture=fopen(path,"rb");REQUIRE(fixture);struct sample cases[3];load_cases(fixture,a,cases);REQUIRE(cases[0].n==1);
    gpgpu_device *d=NULL;OK(gpgpuOpen(&d));gpgpu_llm_model *m=NULL;unsigned context=argc==3&&!strcmp(argv[2],"--context-256")?256:64;
    gpgpu_qwen_options options={context,GPGPU_QWEN_RESIDENT,0,0};
    begin=clock_ns();OK(gpgpuLlmCreateFull(d,a,&options,&m));uint64_t create_ns=clock_ns()-begin;
    if(context==256){gpgpu_llm_stats actual;OK(gpgpuLlmGetStats(m,&actual));REQUIRE(actual.context==256);puts("5REVIEW_FULL_CONTEXT=256");}
    gpgpu_llm_profile initial;OK(gpgpuLlmGetProfile(m,&initial));
    printf("5B56_CREATE open_ns=%llu create_ns=%llu pack_ns=%llu upload_ns=%llu map_ns=%llu upload_bytes=%llu verify_ns=%llu shared_once=1 cache=resident_weights\n",
        (unsigned long long)open_ns,(unsigned long long)create_ns,(unsigned long long)initial.weight_pack_ns,
        (unsigned long long)initial.weight_upload_ns,(unsigned long long)initial.weight_map_ns,(unsigned long long)initial.weight_upload_bytes,(unsigned long long)initial.verify_ns);
    float *actual=malloc(V*4),*reference=malloc(V*4);REQUIRE(actual&&reference);uint64_t minimum=available_kib(),expected=0;
    for(unsigned round=0;round<rounds;round++){
        unsigned direct=argc==3?1:order[round];const char *strategy=direct?"direct":"snapshot";
        /* 共享Create明确单列；Reset只清KV有效长度。A/B都保留相同resident权重、
         * 相同plan/session；不存在把首次大权重H2D只算给A的偏置。 */
        OK(gpgpuLlmReset(m));OK(gpgpuLlmDirectArgs(m,direct));OK(gpgpuLlmProfileReset(m,1));
        struct observation obs={.device=d};OK(gpgpuLlmSetProfileObserver(m,observe,&obs));
        gpgpu_runtime_profile rb,ra;gpgpu_memory_stats mb,ma;OK(gpgpuGetRuntimeProfile(d,&rb));OK(gpgpuGetMemoryStats(d,&mb,0));
        uint64_t prefill=0,decode=0,verify=0,started=clock_ns();uint32_t next=0,generated[8];
        for(unsigned step=0;step<8;step++){
            printf("5B56_STEP_BEGIN round=%u strategy=%s step=%u\n",round,strategy,step);
            uint64_t t=clock_ns();OK(gpgpuLlmGenerateStep(m,step?&next:cases[0].tokens,1,actual,V,&next,NULL,NULL));
            uint64_t elapsed=clock_ns()-t;if(step)decode+=elapsed;else prefill+=elapsed;
            t=clock_ns();REQUIRE(!fseeko(fixture,cases[0].own_offset+(off_t)step*V*4,SEEK_SET));readn(fixture,reference,V*4);
            compare(actual,reference,next,0,round,step,"greedy");REQUIRE(next==cases[0].greedy[step]);verify+=clock_ns()-t;
            generated[step]=next;expected+=expected_dispatches(1,1);gpgpu_llm_stats s;OK(gpgpuLlmGetStats(m,&s));
            REQUIRE(!s.poisoned&&s.valid_tokens==step+1&&s.dispatches==expected);uint64_t avail=available_kib();if(avail<minimum)minimum=avail;
        }
        uint64_t total=clock_ns()-started;gpgpu_llm_profile prof;OK(gpgpuLlmGetProfile(m,&prof));
        OK(gpgpuGetRuntimeProfile(d,&ra));OK(gpgpuGetMemoryStats(d,&ma,0));
        /* CSV按轮输出原始值；wait是原fence等待和收尾，run_ns包含设备调度。
         * 观测回调开销单列但仍计入total，不能相减后冒称真实端到端吞吐。 */
        uint64_t submit=0,wait=0,calls=0;
        for(unsigned b=0;b<26;b++){
            printf("5B56_LAYER round=%u strategy=%s bucket=%u wall_ns=%llu weight_ns=%llu",round,strategy,b,(unsigned long long)prof.layer_ns[b],(unsigned long long)prof.weight_ns[b]);
            for(unsigned i=0;i<NK;i++)printf(" %s=%llu",keys[i],(unsigned long long)obs.delta[b][i]);
            printf(" bo_allocs=%llu h2d_bytes=%llu d2h_bytes=%llu\n",(unsigned long long)obs.allocations[b],(unsigned long long)obs.h2d[b],(unsigned long long)obs.d2h[b]);
            for(unsigned op=0;op<20;op++)if(prof.op[b][op].calls){
                gpgpu_llm_op_profile *p=&prof.op[b][op];calls+=p->calls;submit+=p->submit_ns;wait+=p->wait_ns;
                printf("5B56_OP round=%u bucket=%u op=%u calls=%llu submit_ns=%llu wait_ns=%llu\n",round,b,op,(unsigned long long)p->calls,(unsigned long long)p->submit_ns,(unsigned long long)p->wait_ns);
            }
        }
        REQUIRE(calls==20824&&ra.computes-rb.computes==20824);
        printf("5B56_CSV %u,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",round,strategy,
            (unsigned long long)prefill,(unsigned long long)decode,(unsigned long long)total,(unsigned long long)verify,
            (unsigned long long)obs.overhead,(unsigned long long)submit,(unsigned long long)wait,(unsigned long long)prof.move_ns,
            (unsigned long long)(ma.allocations-mb.allocations),(unsigned long long)(ra.vm_binds-rb.vm_binds),
            (unsigned long long)(ra.copies-rb.copies),(unsigned long long)(ma.h2d_bytes-mb.h2d_bytes),(unsigned long long)(ma.d2h_bytes-mb.d2h_bytes),
            (unsigned long long)prof.kv_bytes,(unsigned long long)(prof.weight_upload_bytes-initial.weight_upload_bytes));
        printf("5B56_ROUND round=%u strategy=%s tokens=",round,strategy);for(unsigned i=0;i<8;i++)printf("%s%u",i?",":"",generated[i]);puts(" PASS");
    }
    struct rusage u;REQUIRE(!getrusage(RUSAGE_SELF,&u));REQUIRE(u.ru_maxrss<1536*1024&&minimum>=128*1024);
    printf("5B56_MEMORY maxrss_kib=%ld min_available_kib=%llu\n",u.ru_maxrss,(unsigned long long)minimum);
    OK(gpgpuLlmSetProfileObserver(m,NULL,NULL));gpgpuLlmDestroy(m);gpgpu_memory_stats memory;OK(gpgpuGetMemoryStats(d,&memory,0));REQUIRE(!memory.vram&&!memory.system);
    gpgpuClose(d);gpgpuQwenClose(a);fclose(fixture);free(reference);free(actual);
    printf("5B56_BENCH_TOTAL=PASS rounds=%u resources_zero=1\n",rounds);return 0;
}

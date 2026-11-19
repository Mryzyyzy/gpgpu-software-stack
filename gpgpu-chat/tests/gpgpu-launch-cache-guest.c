/* SPDX-License-Identifier: MIT */
/* 真实guest机制/性能对照：相同kernel、矩阵、提交次数及最大周期，只切换
 * runtime参数页缓存。CPU reference仅验收GPU输出，不参与产品推理。
 * 多轮交错0/1避免把第一次冷启动或固定执行顺序误当缓存收益。 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include "../../gpgpu-ops/include/gpgpu_stream.h"
#define N 128U
#define K 256U
#define RUNS 64U
#define OK(x) do{gpgpu_status r_=(x);if(r_){fprintf(stderr,"CACHE_GUEST_FAIL line=%d status=%s\n",__LINE__,gpgpuStatusString(r_));exit(1);}}while(0)
static uint64_t ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return(uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
static void upload(gpgpu_device *d,gpgpu_buffer *b,const void *p,size_t n)
{gpgpu_job j;OK(gpgpuMemcpyH2D(b,0,p,n,&j));OK(gpgpuWait(d,j,UINT64_MAX));}
int main(void)
{
    gpgpu_device *d;gpgpu_buffer *a,*w,*c,*window;gpgpu_operator_session *op;
    float input[K],weight[N*K],reference[N],actual[N];
    /* 小整数/二进制分数给出可精确比较的结果；这里测参数机制，不另放宽
     * 数学阈值。权重连续布局与模型的typed QMAT一致。 */
    for(unsigned k=0;k<K;k++)input[k]=(int)(k%7)-3;
    for(unsigned n=0;n<N;n++){
        reference[n]=0;
        for(unsigned k=0;k<K;k++){
            float value=((int)((n+k)%9)-4)*0.125f;
            weight[n*K+k]=value;reference[n]+=input[k]*value;
        }
    }
    OK(gpgpuOpen(&d));OK(gpgpuMalloc(d,sizeof(input),&a));
    OK(gpgpuMalloc(d,sizeof(weight),&w));OK(gpgpuMalloc(d,sizeof(actual),&c));
    /* 保留512KiB普通映射以观察真实全根重建代价，不使用裸BAR地址。
     * 它只用于这个有界微基准，不冒充完整模型的驻留权重。 */
    OK(gpgpuMalloc(d,512U<<10,&window));
    upload(d,a,input,sizeof(input));upload(d,w,weight,sizeof(weight));
    OK(gpgpuOperatorOpen(d,GPGPU_KERNEL_QMAT,&op));OK(gpgpuOperatorDirectArgs(op,1));
    gpgpu_operator_params p={0};p.binding[0]=(gpgpu_arg_binding){a,0};
    p.binding[1]=(gpgpu_arg_binding){w,0};p.binding[3]=(gpgpu_arg_binding){c,0};
    p.scalar[4]=(uint64_t)N<<32|1;p.scalar[5]=(uint64_t)GPGPU_WEIGHT_F32<<32|K;
    p.scalar[6]=GPGPU_QMAT_CACHE_A;
    for(unsigned round=0;round<6;round++){
        unsigned policy=round&1;gpgpu_runtime_profile before,after;
        gpgpu_memory_stats mb,ma;
        OK(gpgpuSetLaunchCache(d,policy));OK(gpgpuGetRuntimeProfile(d,&before));
        OK(gpgpuGetMemoryStats(d,&mb,0));uint64_t start=ns();
        for(unsigned i=0;i<RUNS;i++){OK(gpgpuOperatorEnqueue(op,&p));OK(gpgpuOperatorFinish(op));}
        uint64_t elapsed=ns()-start;
        OK(gpgpuGetRuntimeProfile(d,&after));OK(gpgpuGetMemoryStats(d,&ma,0));
        /* 不只检查更快：还要求执行次数不减、COPY不增加，分配与绑定次数
         * 符合缓存所有权，防止“跳过GPU任务”产生假的性能提升。 */
        if(after.computes-before.computes!=RUNS||after.copies!=before.copies||
           ma.allocations-mb.allocations!=(policy?1U:RUNS)||
           after.vm_binds-before.vm_binds!=(policy?1U:2U*RUNS)){
            fprintf(stderr,"CACHE_GUEST_FAIL=mechanism\n");return 1;
        }
        gpgpu_job j;OK(gpgpuMemcpyD2H(actual,c,0,sizeof(actual),&j));OK(gpgpuWait(d,j,UINT64_MAX));
        for(unsigned n=0;n<N;n++)if(!isfinite(actual[n])||actual[n]!=reference[n]){
            fprintf(stderr,"CACHE_GUEST_FAIL column=%u actual=%g expected=%g\n",n,actual[n],reference[n]);return 1;
        }
        printf("6_LAUNCH_CACHE round=%u pages=%u calls=%u ns=%llu allocations=%llu vm_binds=%llu system_bytes=%llu numeric=PASS\n",
            round,policy,RUNS,(unsigned long long)elapsed,
            (unsigned long long)(ma.allocations-mb.allocations),
            (unsigned long long)(after.vm_binds-before.vm_binds),(unsigned long long)ma.system);
        fflush(stdout);
        /* 每轮主动清池，从相同空闲状态开始；这个UNMAP不混入下一轮计时。 */
        OK(gpgpuSetLaunchCache(d,0));
    }
    OK(gpgpuOperatorClose(op));gpgpuFree(window);gpgpuFree(c);gpgpuFree(w);gpgpuFree(a);
    gpgpu_memory_stats end;OK(gpgpuGetMemoryStats(d,&end,0));
    if(end.vram||end.system){fprintf(stderr,"CACHE_GUEST_FAIL=resource-leak\n");return 1;}
    gpgpuClose(d);puts("6_LAUNCH_CACHE_TOTAL=PASS");return 0;
}

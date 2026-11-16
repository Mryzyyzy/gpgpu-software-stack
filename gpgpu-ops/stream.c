/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "include/gpgpu_stream.h"
/* 单调时钟测端到端；TCG时间不能外推真实GPU性能。 */
static uint64_t clock_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
/* 内部请求已限幅，页对齐不会发生uint64溢出。 */
static uint64_t page(uint64_t n)
{
    return (n+4095)&~UINT64_C(4095);
}
static uint32_t min32(uint32_t a,uint32_t b)
{
    return a<b?a:b;
}
/* COPY也必须等待；H2D已快照host指针不等于设备数据已可用。 */
static gpgpu_status copy(gpgpu_device *d,gpgpu_buffer *b,void *p,size_t n,int read)
{
    gpgpu_job j;
    gpgpu_status r=read?gpgpuMemcpyD2H(p,b,0,n,&j):gpgpuMemcpyH2D(b,0,p,n,&j);
    return r==GPGPU_STATUS_OK?gpgpuWait(d,j,UINT64_MAX):r;
}
/* 容量模型包括实际页对齐BO、session及1MiB机制余量。tile的K从32倍数
 * 开始，最后一片保留真实K；因此scale/nibble切片不会跨原量化组。
 * GEMV用M=1/N=32，矩阵用M<=4/N<=8；不是吞吐硬件的通用自动调优器。 */
gpgpu_status gpgpuPlanTiles(uint32_t fmt,uint32_t m,uint32_t n,uint32_t k, uint64_t vram,uint64_t file,
    uint64_t max_bo,uint64_t system, const gpgpu_stream_options *o,gpgpu_tile_plan *out)
{
    size_t w,s;
    if (!out||!o||!m||m>4096||o->buffers<1||o->buffers>2||o->cache>1|| gpgpuWeightLayout(fmt,n,k,&w,
        &s)!=GPGPU_STATUS_OK)return GPGPU_STATUS_INVALID;
    if (max_bo<8192)return GPGPU_STATUS_NO_MEMORY;
    uint64_t limit=vram<file?vram:file;
    if (o->vram_budget&&o->vram_budget<limit)limit=o->vram_budget;
    gpgpu_tile_plan p= {
        min32(m,4),min32(n,m==1?32:8),min32(k,fmt==1?1024:128),o->buffers,0,0,0
    };
    if (p.k>=32)p.k=p.k/32*32;
    for (;;) {
        uint64_t a=(uint64_t)p.m*p.k*4,b=(uint64_t)p.n*gpgpu_weight_row_bytes(fmt,p.k);
        uint64_t scales=fmt>=3?(uint64_t)p.n*((p.k+31)/32)*4:0,c=(uint64_t)p.m*p.n*4;
        p.device_workspace=o->buffers*(page(a)+page(b)+(scales?page(scales):0)+16384)+page(c);
        uint64_t largest=a>b?a:b;
        if (scales>largest)largest=scales;
        if (c>largest)largest=c;
        p.system_staging=page(largest)+8192;
        p.host_workspace=o->buffers*(a+b+scales)+c;
        if (largest<=max_bo&&p.device_workspace+(1U<<20)<=limit&& p.system_staging+(1U<<20)<=system&&
            p.device_workspace<(1ULL<<30)) {
            *out=p;
            return GPGPU_STATUS_OK;
        }
        /* 小预算优先缩N，再缩M，最后缩K。K不拆断32元素scale组。 */
        if (p.n>1)p.n=(p.n+1)/2;
        else if (p.m>1)p.m=(p.m+1)/2;
        else if (p.k>32)p.k=((p.k/2)/32)*32;
        else return GPGPU_STATUS_NO_MEMORY;
    }
}
struct tile_slot {
    gpgpu_operator_session *session;
    gpgpu_buffer *a,*w,*scales;
    unsigned char *host;
};
/* 权重只按原存储编码切片。既不在host也不在设备构造整矩阵FP32副本。
 * 每slot有独立输入、code/args/stack；复用前Finish等待原fence。C是同一
 * 输出tile，由同一file FIFO按K顺序C+=；不能跨file乱序累加。
 * 双缓冲仅允许CPU打包与前一任务在途重叠；单engine/同步argsCOPY仍可能
 * 串行，不能据此宣称DMA和compute的硬件并发。 */
gpgpu_status gpgpuMatmulHost(gpgpu_device *d,uint32_t fmt,const float *a,size_t a_bytes, const void *weight,
    size_t weight_bytes,const float *scales,size_t scale_bytes, float *c,size_t c_bytes,uint32_t m,
    uint32_t n,uint32_t k, const gpgpu_stream_options *o,gpgpu_stream_stats *stats)
{
    size_t wb,sb;
    if (!d||!a||!weight||!c||!stats||!o||!m||m>4096|| gpgpuWeightLayout(fmt,n,k,&wb,&sb)!=GPGPU_STATUS_OK||
        weight_bytes<wb|| a_bytes<(uint64_t)m*k*4||c_bytes<(uint64_t)m*n*4|| (sb&&(!scales||
        scale_bytes<sb)))return GPGPU_STATUS_INVALID;
    /* Host输出不得覆盖仍要逐tile读取的输入，避免后续tile读取被改写。 */
    uintptr_t cs=(uintptr_t)c;
    uint64_t cn=(uint64_t)m*n*4;
    const void *inputs[3]= {
        a,weight,scales
    };
    uint64_t lengths[3]= {
        (uint64_t)m*k*4,wb,sb
    };
    if (cn>UINTPTR_MAX-cs)return GPGPU_STATUS_INVALID;
    for (unsigned i=0;i<3;i++)if (lengths[i]) {
        uintptr_t start=(uintptr_t)inputs[i];
        if (lengths[i]>UINTPTR_MAX-start|| (cs<start+lengths[i]&&start<cs+cn))return GPGPU_STATUS_INVALID;
    }
    memset(stats,0,sizeof(*stats));
    uint64_t begin=clock_ns();
    gpgpu_memory_limits limits;
    gpgpu_status r=gpgpuGetMemoryLimits(d,&limits);
    if (r!=GPGPU_STATUS_OK)return r;
    r=gpgpuPlanTiles(fmt,m,n,k,limits.vram,limits.file,limits.max_bo,limits.system,o,&stats->tile);
    if (r!=GPGPU_STATUS_OK)return r;
    gpgpu_tile_plan p=stats->tile;
    struct tile_slot slot[2]= {
       {
            0
        }
    };
    size_t ab=(size_t)p.m*p.k*4,bbytes=(size_t)p.n*gpgpu_weight_row_bytes(fmt,p.k);
    size_t sbytes=fmt>=3?(size_t)p.n*((p.k+31)/32)*4:0,cb=(size_t)p.m*p.n*4;
    gpgpu_buffer *output=NULL;
    float *result=malloc(cb);
    if (!result)return GPGPU_STATUS_NO_MEMORY;
    r=gpgpuMalloc(d,cb,&output);
    if (r!=GPGPU_STATUS_OK)goto done;
    for (unsigned i=0;i<p.buffers;i++) {
        slot[i].host=malloc(ab+bbytes+sbytes);
        if (!slot[i].host) {
            r=GPGPU_STATUS_NO_MEMORY;
            goto done;
        }
        r=gpgpuMalloc(d,ab,&slot[i].a);
        if (r!=GPGPU_STATUS_OK)goto done;
        r=gpgpuMalloc(d,bbytes,&slot[i].w);
        if (r!=GPGPU_STATUS_OK)goto done;
        if (sbytes) {
            r=gpgpuMalloc(d,sbytes,&slot[i].scales);
            if (r!=GPGPU_STATUS_OK)goto done;
        }
        r=gpgpuOperatorOpen(d,GPGPU_KERNEL_QMAT,&slot[i].session);
        if (r!=GPGPU_STATUS_OK)goto done;
    }
    size_t original_row=wb/n;
    unsigned original_groups=(k+31)/32;
    for (uint32_t m0=0;m0<m;m0+=p.m)for (uint32_t n0=0;n0<n;n0+=p.n) {
        uint32_t tm=min32(p.m,m-m0),tn=min32(p.n,n-n0);
        unsigned seq=0;
        for (uint32_t k0=0;k0<k;k0+=p.k,seq++) {
            uint32_t tk=min32(p.k,k-k0),groups=(tk+31)/32;
            struct tile_slot *s=&slot[seq%p.buffers];
            uint64_t tick=clock_ns();
            r=gpgpuOperatorFinish(s->session);
            stats->wait_ns+=clock_ns()-tick;
            if (r!=GPGPU_STATUS_OK)goto done;
            tick=clock_ns();
            size_t row=gpgpu_weight_row_bytes(fmt,tk);
            unsigned char *ha=s->host,*hw=ha+ab,*hs=hw+bbytes;
            for (unsigned i=0;i<tm;i++)memcpy(ha+(size_t)i*tk*4,a+(uint64_t)(m0+i)*k+k0,tk*4);
            size_t koffset=fmt==1?k0*4:fmt==2?k0*2:fmt>=5?k0/2:k0;
            for (unsigned i=0;i<tn;i++) {
                memcpy(hw+i*row,(const unsigned char *)weight+(uint64_t)(n0+i)*original_row+koffset,row);
                if (sb)memcpy(hs+(size_t)i*groups*4,scales+(uint64_t)(n0+i)*original_groups+k0/32,groups*4);
            }
            stats->pack_ns+=clock_ns()-tick;
            r=copy(d,s->a,ha,(size_t)tm*tk*4,0);
            if (r!=GPGPU_STATUS_OK)goto done;
            r=copy(d,s->w,hw,tn*row,0);
            if (r!=GPGPU_STATUS_OK)goto done;
            if (sb) {
                r=copy(d,s->scales,hs,(size_t)tn*groups*4,0);
                if (r!=GPGPU_STATUS_OK)goto done;
            }
            gpgpu_operator_params args= {
                0
            };
            args.binding[0]=(gpgpu_arg_binding) {
                s->a,0
            };
            args.binding[1]=(gpgpu_arg_binding) {
                s->w,0
            };
            if (sb)args.binding[2]=(gpgpu_arg_binding) {
                s->scales,0
            };
            args.binding[3]=(gpgpu_arg_binding) {
                output,0
            };
            args.scalar[4]=(uint64_t)tn<<32|tm;
            args.scalar[5]=(uint64_t)fmt<<32|tk;
            args.scalar[6]=(k0?GPGPU_QMAT_ACCUMULATE:0)|(o->cache?6:0);
            r=gpgpuOperatorEnqueue(s->session,&args);
            if (r!=GPGPU_STATUS_OK)goto done;
            stats->dispatches++;
        }
        for (unsigned i=0;i<p.buffers;i++) {
            uint64_t tick=clock_ns();
            r=gpgpuOperatorFinish(slot[i].session);
            stats->wait_ns+=clock_ns()-tick;
            if (r!=GPGPU_STATUS_OK)goto done;
        }
        r=copy(d,output,result,(size_t)tm*tn*4,1);
        if (r!=GPGPU_STATUS_OK)goto done;
        for (unsigned i=0;i<tm;i++)memcpy(c+(uint64_t)(m0+i)*n+n0,result+(size_t)i*tn,tn*4);
    }
    done:
    /* 错误路径同样先等待session，再解除数据BO；保持首个错误而非cleanup覆盖。 */
    for (unsigned i=0;i<2;i++) {
        gpgpu_status end=gpgpuOperatorClose(slot[i].session);
        if (r==GPGPU_STATUS_OK)r=end;
        gpgpuFree(slot[i].scales);
        gpgpuFree(slot[i].w);
        gpgpuFree(slot[i].a);
        free(slot[i].host);
    }
    gpgpuFree(output);
    free(result);
    stats->elapsed_ns=clock_ns()-begin;
    return r;
}
/* 按begin排序的稳定first-fit。候选地址仅为0或活动区间末端，复杂度O(n³)，
 * n<=32，代替复杂通用allocator。时间为闭区间，同一算子读与写不可复用。
 * 先算在局部副本中，失败不发布部分offset/peak。 */
gpgpu_status gpgpuPlanActivations(gpgpu_activation *a,uint32_t count,int reuse,uint64_t budget,uint64_t *peak)
{
    if (!a||!peak||!count||count>32||(reuse!=0&&reuse!=1))return GPGPU_STATUS_INVALID;
    gpgpu_activation tmp[32];
    unsigned order[32];
    memcpy(tmp,a,count*sizeof(*a));
    for (unsigned i=0;i<count;i++) {
        if (!a[i].bytes||a[i].bytes>UINT64_MAX-63||a[i].begin>a[i].end)return GPGPU_STATUS_INVALID;
        tmp[i].bytes=(a[i].bytes+63)&~UINT64_C(63);
        order[i]=i;
        for (unsigned j=i;j&&a[order[j]].begin<a[order[j-1]].begin;j--) {
            unsigned x=order[j];
            order[j]=order[j-1];
            order[j-1]=x;
        }
    }
    uint64_t high=0;
    for (unsigned k=0;k<count;k++) {
        unsigned i=order[k];
        uint64_t pos=reuse?0:high;
        for (;;) {
            int moved=0;
            for (unsigned z=0;z<k;z++) {
                unsigned j=order[z];
                if (tmp[j].end<tmp[i].begin)continue;
                if (tmp[i].bytes>UINT64_MAX-pos)return GPGPU_STATUS_NO_MEMORY;
                if (pos<tmp[j].offset+tmp[j].bytes&&tmp[j].offset<pos+tmp[i].bytes) {
                    pos=tmp[j].offset+tmp[j].bytes;
                    moved=1;
                    break;
                }
            }
            if (!moved)break;
        }
        if (pos>budget||tmp[i].bytes>budget-pos)return GPGPU_STATUS_NO_MEMORY;
        tmp[i].offset=pos;
        if (pos+tmp[i].bytes>high)high=pos+tmp[i].bytes;
    }
    for (unsigned i=0;i<count;i++)a[i].offset=tmp[i].offset;
    *peak=high;
    return GPGPU_STATUS_OK;
}

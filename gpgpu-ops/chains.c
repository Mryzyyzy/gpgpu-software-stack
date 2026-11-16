/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "include/gpgpu_stream.h"
static uint64_t ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static gpgpu_status move(gpgpu_device *d,gpgpu_buffer *b,size_t offset,void *p,size_t bytes,int read)
{
    gpgpu_job j;
    gpgpu_status r=read?gpgpuMemcpyD2H(p,b,offset,bytes,&j):gpgpuMemcpyH2D(b,offset,p,bytes,&j);
    return r==GPGPU_STATUS_OK?gpgpuWait(d,j,UINT64_MAX):r;
}
static gpgpu_status run(gpgpu_device *d,uint32_t id,gpgpu_operator_params *p,gpgpu_stream_stats *s)
{
    gpgpu_status r=gpgpuOperatorRun(d,id,p);
    if (r==GPGPU_STATUS_OK)s->dispatches++;
    return r;
}
/* 小形状MLP融合/生命周期对照。此接口故意限制单算子的工作量；大权重
 * 用MatmulHost分块接口，而非在一次COMPUTE内突破watchdog。
 * G/U在gate结束后死亡，因此Y允许复用G；SiLU和multiply同一op内禁止别名。
 * 一块arena、offset绑定即可验证物理复用，不靠仅减少host数组宣称节约VRAM。 */
gpgpu_status gpgpuMlpHost(gpgpu_device *d,const float *x,const float *wg,const float *wu,const float *wd,
    float *y,uint32_t t,uint32_t h,uint32_t f,int fusion,int reuse,gpgpu_stream_stats *stats)
{
    if (!d||!x||!wg||!wu||!wd||!y||!stats||!t||!h||!f||t>4096||h>4096||f>4096|| (uint64_t)t*h*f>8192||
        (fusion!=0&&fusion!=1)||(reuse!=0&&reuse!=1))return GPGPU_STATUS_INVALID;
    memset(stats,0,sizeof(*stats));
    uint64_t start=ns(),peak;
    /* X读到projection2；G/U读到gate；S读到down；Y最后下载。
     * 非融合多一份SiLU中间量，线性基线保留全部activation。 */
    gpgpu_activation act[6]= {
       {
            (uint64_t)t*h*4,0,0,1
        }, {
            (uint64_t)t*f*4,0,0,2
        }, {
            (uint64_t)t*f*4,0,1,fusion?2:3
        }, {
            (uint64_t)t*f*4,0,fusion?2:3,4
        }, {
            (uint64_t)t*h*4,0,4,5
        }, {
            (uint64_t)t*f*4,0,2,3
        }
    };
    gpgpu_status r=gpgpuPlanActivations(act,fusion?5:6,reuse,64U<<20,&peak);
    if (r!=GPGPU_STATUS_OK)return r;
    gpgpu_buffer *arena=NULL,*weights[3]= {
        0
    };
    const float *src[3]= {
        wg,wu,wd
    };
    r=gpgpuMalloc(d,peak,&arena);
    if (r!=GPGPU_STATUS_OK)goto done;
    r=move(d,arena,act[0].offset,(void *)x,(size_t)t*h*4,0);
    if (r!=GPGPU_STATUS_OK)goto done;
    for (unsigned i=0;i<3;i++) {
        r=gpgpuMalloc(d,(size_t)h*f*4,&weights[i]);
        if (r!=GPGPU_STATUS_OK)goto done;
        r=move(d,weights[i],0,(void *)src[i],(size_t)h*f*4,0);
        if (r!=GPGPU_STATUS_OK)goto done;
    }
    for (unsigned i=0;i<2;i++) {
        gpgpu_operator_params p= {
            0
        };
        p.binding[0]=(gpgpu_arg_binding) {
            arena,act[0].offset
        };
        p.binding[1]=(gpgpu_arg_binding) {
            weights[i],0
        };
        p.binding[3]=(gpgpu_arg_binding) {
            arena,act[1+i].offset
        };
        p.scalar[4]=(uint64_t)f<<32|t;
        p.scalar[5]=(uint64_t)GPGPU_WEIGHT_F32<<32|h;
        r=run(d,GPGPU_KERNEL_QMAT,&p,stats);
        if (r!=GPGPU_STATUS_OK)goto done;
    }
    gpgpu_operator_params gate= {
        0
    };
    gate.scalar[3]=(uint64_t)t*f;
    gate.binding[0]=(gpgpu_arg_binding) {
        arena,act[1].offset
    };
    gate.binding[2]=(gpgpu_arg_binding) {
        arena,act[fusion?3:5].offset
    };
    if (fusion)gate.binding[1]=(gpgpu_arg_binding) {
        arena,act[2].offset
    };
    r=run(d,fusion?GPGPU_KERNEL_GATE:GPGPU_KERNEL_SILU,&gate,stats);
    if (r!=GPGPU_STATUS_OK)goto done;
    if (!fusion) {
        gate.binding[0]=(gpgpu_arg_binding) {
            arena,act[5].offset
        };
        gate.binding[1]=(gpgpu_arg_binding) {
            arena,act[2].offset
        };
        gate.binding[2]=(gpgpu_arg_binding) {
            arena,act[3].offset
        };
        r=run(d,GPGPU_KERNEL_MULTIPLY,&gate,stats);
        if (r!=GPGPU_STATUS_OK)goto done;
    }
    gpgpu_operator_params down= {
        0
    };
    down.binding[0]=(gpgpu_arg_binding) {
        arena,act[3].offset
    };
    down.binding[1]=(gpgpu_arg_binding) {
        weights[2],0
    };
    down.binding[3]=(gpgpu_arg_binding) {
        arena,act[4].offset
    };
    down.scalar[4]=(uint64_t)h<<32|t;
    down.scalar[5]=(uint64_t)GPGPU_WEIGHT_F32<<32|f;
    r=run(d,GPGPU_KERNEL_QMAT,&down,stats);
    if (r!=GPGPU_STATUS_OK)goto done;
    r=move(d,arena,act[4].offset,y,(size_t)t*h*4,1);
    done: for (unsigned i=0;i<3;i++)gpgpuFree(weights[i]);
    gpgpuFree(arena);
    stats->tile.device_workspace=peak;
    stats->elapsed_ns=ns()-start;
    return r;
}
/* 在线路径按query/head提交，一个KV head的K/V只上传一次，其所属query
 * heads共用。保留Q/K/V/O小片段，没有hq*tq*tk score。每次job有自己的
 * 在线m/l/acc进度，V读fault后只重试未完成维度，不重复更新分母。
 * native每query限制Tk*D<=8192，使builtin同样在1M周期内结束；
 * 这里选择小而清楚的调度，不添加线程池/跨file队列。 */
gpgpu_status gpgpuAttentionHost(gpgpu_device *dev,const float *q,const float *k,const float *v,float *out,
    uint32_t tq,uint32_t tk,uint32_t hq,uint32_t hkv,uint32_t d,uint32_t position, float scale,int causal,
    int all_mask,int online,gpgpu_stream_stats *stats)
{
    uint32_t sb;
    memcpy(&sb,&scale,4);
    if (!dev||!q||!k||!v||!out||!stats||!tq||tq>4096||!tk||tk>2048||!hq||hq>256|| !hkv||hkv>hq||hq%hkv||!d||
        d>128||(uint64_t)tk*d>8192||position>4096-tq|| !gpgpu_operator_positive_f32(sb)||(causal!=0&&
        causal!=1)|| (all_mask!=0&&all_mask!=1)||(online!=0&&online!=1))return GPGPU_STATUS_INVALID;
    memset(stats,0,sizeof(*stats));
    uint64_t begin=ns();
    gpgpu_status r=GPGPU_STATUS_OK;
    gpgpu_buffer *b[6]= {
        0
    };
    float *host=NULL;
    gpgpu_operator_session *session=NULL;
    if (!online) {
        /* 保留原QK->Softmax->PV全score算法作为独立对照。明确拒绝超预算，
         * 避免“基线”意外申请S²巨型BO或单个超长kernel。 */
        if ((uint64_t)tq*tk*hq*d>8192) {
            r=GPGPU_STATUS_INVALID;
            goto done;
        }
        size_t sizes[6]= {
            (size_t)tq*hq*d*4,(size_t)tk*hkv*d*4,(size_t)tk*hkv*d*4, (size_t)hq*tq*tk*4,(size_t)hq*tq*tk*4,
                (size_t)tq*hq*d*4
        };
        for (unsigned i=0;i<6;i++) {
            r=gpgpuMalloc(dev,sizes[i],&b[i]);
            if (r!=GPGPU_STATUS_OK)goto done;
        }
        const float *src[3]= {
            q,k,v
        };
        for (unsigned i=0;i<3;i++) {
            r=move(dev,b[i],0,(void *)src[i],sizes[i],0);
            if (r!=GPGPU_STATUS_OK)goto done;
        }
        gpgpu_operator_params p= {
            0
        };
        p.binding[0]=(gpgpu_arg_binding) {
            b[0],0
        };
        p.binding[1]=(gpgpu_arg_binding) {
            b[1],0
        };
        p.binding[2]=(gpgpu_arg_binding) {
            b[3],0
        };
        p.scalar[3]=(uint64_t)tk<<32|tq;
        p.scalar[4]=(uint64_t)d<<32|(uint64_t)hkv<<16|hq;
        p.scalar[5]=(uint64_t)causal<<32|sb;
        p.scalar[6]=position;
        if (!all_mask) {
            r=run(dev,GPGPU_KERNEL_QK,&p,stats);
            if (r!=GPGPU_STATUS_OK)goto done;
        } else {
            host=malloc(sizes[3]);
            if (!host) {
                r=GPGPU_STATUS_NO_MEMORY;
                goto done;
            }
            uint32_t neginf=0xff800000;
            for (size_t i=0;i<sizes[3]/4;i++)memcpy(host+i,&neginf,4);
            r=move(dev,b[3],0,host,sizes[3],0);
            if (r!=GPGPU_STATUS_OK)goto done;
        }
        p=(gpgpu_operator_params) {
            0
        };
        p.binding[0]=(gpgpu_arg_binding) {
            b[3],0
        };
        p.binding[1]=(gpgpu_arg_binding) {
            b[4],0
        };
        p.scalar[2]=(uint64_t)hq*tq;
        p.scalar[3]=tk;
        r=run(dev,GPGPU_KERNEL_SOFTMAX,&p,stats);
        if (r!=GPGPU_STATUS_OK)goto done;
        p=(gpgpu_operator_params) {
            0
        };
        p.binding[0]=(gpgpu_arg_binding) {
            b[4],0
        };
        p.binding[1]=(gpgpu_arg_binding) {
            b[2],0
        };
        p.binding[2]=(gpgpu_arg_binding) {
            b[5],0
        };
        p.scalar[3]=(uint64_t)tk<<32|tq;
        p.scalar[4]=(uint64_t)d<<32|(uint64_t)hkv<<16|hq;
        r=run(dev,GPGPU_KERNEL_PV,&p,stats);
        if (r!=GPGPU_STATUS_OK)goto done;
        r=move(dev,b[5],0,out,sizes[5],1);
    } else {
        size_t kv=(size_t)tk*d*4;
        host=malloc(kv*2+d*4);
        if (!host) {
            r=GPGPU_STATUS_NO_MEMORY;
            goto done;
        }
        for (unsigned i=0;i<4;i++) {
            r=gpgpuMalloc(dev,i==1||i==2?kv:d*4,&b[i]);
            if (r!=GPGPU_STATUS_OK)goto done;
        }
        r=gpgpuOperatorOpen(dev,GPGPU_KERNEL_ONLINE,&session);
        if (r!=GPGPU_STATUS_OK)goto done;
        for (unsigned kh=0;kh<hkv;kh++) {
            for (unsigned key=0;key<tk;key++) {
                memcpy(host+(size_t)key*d,k+((size_t)key*hkv+kh)*d,d*4);
                memcpy(host+(size_t)tk*d+(size_t)key*d,v+((size_t)key*hkv+kh)*d,d*4);
            }
            r=move(dev,b[1],0,host,kv,0);
            if (r!=GPGPU_STATUS_OK)goto done;
            r=move(dev,b[2],0,host+(size_t)tk*d,kv,0);
            if (r!=GPGPU_STATUS_OK)goto done;
            for (unsigned h=kh*(hq/hkv);h<(kh+1)*(hq/hkv);h++)for (unsigned row=0;row<tq;row++) {
                r=move(dev,b[0],0,(void *)(q+((size_t)row*hq+h)*d),d*4,0);
                if (r!=GPGPU_STATUS_OK)goto done;
                gpgpu_operator_params p= {
                    0
                };
                for (unsigned i=0;i<4;i++)p.binding[i]=(gpgpu_arg_binding) {
                    b[i],0
                };
                p.scalar[4]=(uint64_t)tk<<32|1;
                p.scalar[5]=(uint64_t)d<<32|UINT64_C(1)<<16|1;
                p.scalar[6]=(uint64_t)(position+row)<<34|(uint64_t)all_mask<<33|(uint64_t)causal<<32|sb;
                r=gpgpuOperatorEnqueue(session,&p);
                if (r!=GPGPU_STATUS_OK)goto done;
                r=gpgpuOperatorFinish(session);
                if (r!=GPGPU_STATUS_OK)goto done;
                stats->dispatches++;
                r=move(dev,b[3],0,out+((size_t)row*hq+h)*d,d*4,1);
                if (r!=GPGPU_STATUS_OK)goto done;
            }
        }
    }
    done: {
        gpgpu_status end=gpgpuOperatorClose(session);
        if (r==GPGPU_STATUS_OK)r=end;
    }
    for (unsigned i=0;i<6;i++)gpgpuFree(b[i]);
    free(host);
    stats->elapsed_ns=ns()-begin;
    return r;
}

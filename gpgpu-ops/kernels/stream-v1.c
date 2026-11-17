/* SPDX-License-Identifier: MIT */
/* 低精度/online的真正RV32正文。只保留当前标量或128维在线累加器。
 * 没有完整解压权重、S²分配、动态栈或host数学回退；非法数据以原job错误结束。 */
#include "math-v1.h"
typedef unsigned u32;typedef unsigned long long u64;
static inline float value(u32 u){union{u32 u;float f;}v={u};return v.f;}
static inline u32 bits(float f){union{float f;u32 u;}v={f};return v.u;}
static inline void invalid(void){__asm__ volatile(".word 0");__builtin_unreachable();}
static inline void finite(float f){if((bits(f)&0x7fffffffU)>=0x7f800000U)invalid();}
static inline float decode(const unsigned char *w,u32 k,u32 format)
{
    if(format==1){float f=((const float *)w)[k];finite(f);return f;}
    if(format==2){u32 x=((const unsigned short *)w)[k];float f=value(x<<16);finite(f);return f;}
    u32 x=format>=5?(w[k/2]>>((k&1)*4))&15:w[k],sign=x>>(format>=5?3:7),mag=x&(format>=5?7:127);
    float result;
    if(format==6){if(x==8)invalid();return (float)(int)(x&8?(int)x-16:(int)x);}
    if(format==5){u32 exp=mag>>1,mant=mag&1;result=exp?value((exp+126)<<23|mant<<22):(float)(int)mant*0.5f;}
    else if(format==3){if(mag==127)invalid();u32 exp=mag>>3,mant=mag&7;result=exp?value((exp+120)<<23|mant<<20):(float)(int)mant*0.001953125f;}
    else {u32 exp=mag>>2,mant=mag&3;if(exp==31)invalid();result=exp?value((exp+112)<<23|mant<<21):(float)(int)mant*0.0000152587890625f;}
    return sign?-result:result;
}
void operator_main(const u64 *p)
{
#if OP == 14
    /* output-major权重，group32 scales。每次只解一个权重再FP32累加。
     * CACHE_A仅改变fast策略，builtin保持相同数学顺序。 */
    const float *a=(const float *)(u32)p[0],*sc=(const float *)(u32)p[2];
    const unsigned char *w=(const unsigned char *)(u32)p[1];float *c=(float *)(u32)p[3];
    u32 m=p[4],n=p[4]>>32,k=p[5],format=p[5]>>32,flags=p[6];
    u32 stride=format==1?k*4:format==2?k*2:format>=5?(k+1)/2:k,groups=(k+31)/32;
    for(u32 r=0;r<m;r++)for(u32 col=0;col<n;col++) {
        float sum=flags&1?c[r*n+col]:0;const unsigned char *row=w+col*stride;
        if(format>=5&&(k&1)&&(row[stride-1]&240))invalid();
        for(u32 z=0;z<k;z++) {
            float weight=decode(row,z,format);
            if(format>=3){float scale=sc[col*groups+z/32];if(!(scale>0))invalid();finite(scale);weight*=scale;}
            sum+=a[r*k+z]*weight;
        }
        c[r*n+col]=sum;
    }
#elif OP == 15
    /* 每次一个query/head，按key顺序更新m/l/o，scratch与Tk无关。
     * 有限域中与显式QK->softmax->PV对照；NaN/Inf/溢出score明确失败。
     * allmask直接零输出，避免-Inf减-Inf；不会物理重复GQA的KV头。 */
    const float *q=(const float *)(u32)p[0],*k=(const float *)(u32)p[1],*v=(const float *)(u32)p[2];
    float *out=(float *)(u32)p[3];u32 tq=p[4],tk=p[4]>>32,hq=p[5]&65535,hkv=(p[5]>>16)&65535,d=p[5]>>32;
    u32 flags=(p[6]>>32)&3,pos=p[6]>>34;float scale=value(p[6]);
    for(u32 row=0;row<tq;row++)for(u32 head=0;head<hq;head++) {
        float accum[128],max=value(0xff800000U),denom=0;
        for(u32 z=0;z<d;z++)accum[z]=0;
        if(!(flags&2))for(u32 key=0;key<tk;key++) {
            if((flags&1)&&key>pos+row)continue;
            u32 kv=head/(hq/hkv);float score=0;
            for(u32 z=0;z<d;z++){float x=q[(row*hq+head)*d+z],y=k[(key*hkv+kv)*d+z];finite(x);finite(y);score+=x*y;}
            score*=scale;finite(score);
            float next=score>max?score:max,alpha=denom==0?0:gpgpu_exp_v1(max-next),prob=gpgpu_exp_v1(score-next);
            denom=denom*alpha+prob;
            for(u32 z=0;z<d;z++){float y=v[(key*hkv+kv)*d+z];finite(y);accum[z]=accum[z]*alpha+prob*y;}
            max=next;
        }
        for(u32 z=0;z<d;z++)out[(row*hq+head)*d+z]=denom==0?0:accum[z]/denom;
    }
#elif OP == 19
    /* 大词表分层argmax：ID12先对<=4096元素块归约，此处把局部索引
     * 还原全局索引并读取候选logit。CPU不参与选择；相等时选较小ID。 */
    const float *logits=(const float *)(u32)p[0];const u32 *local=(const u32 *)(u32)p[1];
    u32 *out=(u32 *)(u32)p[2],vocab=p[3],chunk=p[4],count=p[5],winner=0xffffffffU;
    float best=value(0xff800000U);
    for(u32 i=0;i<count;i++) {
        u32 index=local[i];if(index>=chunk||i*chunk+index>=vocab)invalid();
        index+=i*chunk;float x=logits[index];finite(x);
        if(winner==0xffffffffU||x>best||(x==best&&index<winner)){best=x;winner=index;}
    }
    *out=winner;

#else
    /* 保留SiLU与multiply两dispatch基线，gate为它们的局部融合。 */
    const float *a=(const float *)(u32)p[0],*b=(const float *)(u32)p[1];float *c=(float *)(u32)p[2];u32 n=p[3];
    for(u32 i=0;i<n;i++) {
#if OP == 16
        c[i]=gpgpu_silu_v1(a[i])*b[i];
#elif OP == 17
        c[i]=gpgpu_silu_v1(a[i]);
#else
        c[i]=a[i]*b[i];
#endif
    }
#endif
}

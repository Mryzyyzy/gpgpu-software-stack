/* SPDX-License-Identifier: MIT */
/* Host资产量化。FP32累加在设备中进行，这里不负责代替GPU算矩阵。
 * CPU reference另用Python的ldexp/round公式，不与本文件共用编码helper。 */
#include <float.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "include/gpgpu_stream.h"
/* memcpy取IEEE位型，避免严格别名规则下的指针强转未定义行为。 */
static uint32_t bits(float f)
{
    uint32_t b;
    memcpy(&b,&f,4);
    return b;
}
static float value(uint32_t b)
{
    float f;
    memcpy(&f,&b,4);
    return f;
}
/* 输出行独立补齐到byte，不能把N*K直接除2，否则奇数K会串行。
 * N/K限幅后仍检查size_t，避免32位host容量截断。 */
gpgpu_status gpgpuWeightLayout(uint32_t fmt,uint32_t n,uint32_t k,size_t *bytes,size_t *scale_bytes)
{
    if (!bytes||!scale_bytes||!n||!k||fmt<1||fmt>6||k>65536||n>262144)return GPGPU_STATUS_INVALID;
    uint64_t row=fmt==1?(uint64_t)k*4:fmt==2?(uint64_t)k*2:fmt>=5?((uint64_t)k+1)/2:k;
    uint64_t b=row*n,s=fmt>=3?(uint64_t)n*((k+31)/32)*4:0;
    if (b>SIZE_MAX||s>SIZE_MAX)return GPGPU_STATUS_INVALID;
    *bytes=b;
    *scale_bytes=s;
    return GPGPU_STATUS_OK;
}
/* 精确扩展到FP32；subnormal使用最小指数，单值保留NaN/Inf分类。 */
gpgpu_status gpgpuDecodeOne(uint32_t fmt,uint16_t code,float *out)
{
    if (!out||fmt<2||fmt>6)return GPGPU_STATUS_INVALID;
    if (fmt==2) {
        *out=value((uint32_t)code<<16);
        return GPGPU_STATUS_OK;
    }
    if (code>(fmt>=5?15:255))return GPGPU_STATUS_INVALID;
    if (fmt==6) {
        if (code==8)return GPGPU_STATUS_INVALID;
        *out=(float)(code&8?(int)code-16:(int)code);
        return GPGPU_STATUS_OK;
    }
    unsigned sign=code>>(fmt==5?3:7),mag=code&(fmt==5?7:127),exp,mant;
    float f;
    if (fmt==5) {
        exp=mag>>1;
        mant=mag&1;
        f=exp?value((exp+126)<<23|mant<<22):mant*0.5f;
    } else if (fmt==3) {
        if (mag==127) {
            *out=value(0x7fc00000U);
            return GPGPU_STATUS_OK;
        }
        exp=mag>>3;
        mant=mag&7;
        f=exp?value((exp+120)<<23|mant<<20):mant*0.001953125f;
    } else {
        exp=mag>>2;
        mant=mag&3;
        if (exp==31) {
            *out=mant?value(0x7fc00000U):value((sign<<31)|0x7f800000U);
            return GPGPU_STATUS_OK;
        }
        f=exp?value((exp+112)<<23|mant<<21):mant*0.0000152587890625f;
    }
    *out=sign?-f:f;
    return GPGPU_STATUS_OK;
}
/* BF16加0x7fff+保留位LSB实现nearest-even。FP8/FP4正码单调二分，
 * tie取偶码，再恢复符号；不改变调用线程fenv。 */
gpgpu_status gpgpuEncodeOne(uint32_t fmt,float f,uint16_t *out)
{
    if (!out||fmt<2||fmt>6||fegetround()!=FE_TONEAREST)return GPGPU_STATUS_INVALID;
    uint32_t b=bits(f),sign=b>>31,mag=b&0x7fffffffU;
    if (fmt==2) {
        *out=mag>0x7f800000U?0x7fc0U:(uint16_t)((b+0x7fffU+((b>>16)&1U))>>16);
        return GPGPU_STATUS_OK;
    }
    if (fmt==6) {
        if (!isfinite(f))return GPGPU_STATUS_INVALID;
        /* round-to-even，不能用roundf（它按远离0处理tie）。 */
        double lo=floor((double)f),delta=(double)f-lo;
        int n=lo<-7?-7:lo>7?7:(int)lo;
        if (lo>=-7&&lo<=7&&(delta>0.5||(delta==0.5&&(n&1))))n++;
        if (n>7)n=7;
        if (n<-7)n=-7;
        *out=(uint16_t)(n&15);
        return GPGPU_STATUS_OK;
    }
    if (mag>0x7f800000U) {
        if (fmt==5)return GPGPU_STATUS_INVALID;
        *out=fmt==3?0x7f:0x7e;
        return GPGPU_STATUS_OK;
    }
    unsigned max=fmt==3?126:fmt==4?123:7;
    if (!mag) {
        *out=sign<<(fmt==5?3:7);
        return GPGPU_STATUS_OK;
    }
    float x=fabsf(f),limit;
    gpgpuDecodeOne(fmt,max,&limit);
    if (x>=limit) {
        *out=max|(sign<<(fmt==5?3:7));
        return GPGPU_STATUS_OK;
    }
    /* 正有限编码单调，用二分而不是每元素扫描256个候选。 */
    unsigned lo=0,hi=max;
    while (lo+1<hi) {
        unsigned mid=(lo+hi)/2;
        float v;
        gpgpuDecodeOne(fmt,mid,&v);
        if (v<=x)lo=mid;
        else hi=mid;
    }
    float left,right;
    gpgpuDecodeOne(fmt,lo,&left);
    gpgpuDecodeOne(fmt,hi,&right);
    double dl=(double)x-left,dr=(double)right-x;
    unsigned chosen=dl<dr?lo:dr<dl?hi:(lo&1)?hi:lo;
    *out=chosen|(sign<<(fmt==5?3:7));
    return GPGPU_STATUS_OK;
}
/* 先完整验证，再group32量化。零组scale=1，非零组至少FLT_MIN，
 * INT4对称[-7,7]。压缩容量包含N*ceil(K/32)*4的scale。 */
gpgpu_status gpgpuQuantizeRows(uint32_t fmt,const float *src,uint32_t n,uint32_t k, void *dst,
    size_t capacity,float *scales,size_t scale_capacity)
{
    size_t bytes,sbytes;
    if (!src||!dst||gpgpuWeightLayout(fmt,n,k,&bytes,&sbytes)!=GPGPU_STATUS_OK||capacity<bytes|| (sbytes&&
        (!scales||scale_capacity<sbytes))||fegetround()!=FE_TONEAREST)return GPGPU_STATUS_INVALID;
    /* 输出与输入/scale不得重叠，memset打包区之前先完整验证。
     * 数值范围先检查再改dst，坏资产不会留下部分可用的权重文件。 */
    uintptr_t starts[3]= {
        (uintptr_t)src,(uintptr_t)dst,(uintptr_t)scales
    };
    uint64_t lengths[3]= {
        (uint64_t)n*k*4,bytes,sbytes
    };
    for (unsigned i=0;i<3;i++)if (lengths[i]>UINTPTR_MAX-starts[i])return GPGPU_STATUS_INVALID;
    for (unsigned i=0;i<3;i++)for (unsigned j=i+1;j<3;j++)if (lengths[i]&&lengths[j]&&
        starts[i]<starts[j]+lengths[j]&&starts[j]<starts[i]+lengths[i])return GPGPU_STATUS_INVALID;
    for (uint64_t i=0;i<(uint64_t)n*k;i++)if (!isfinite(src[i]))return GPGPU_STATUS_INVALID;
    unsigned groups=(k+31)/32;
    size_t row=bytes/n;
    uint8_t *out=dst;
    memset(out,0,bytes);
    for (unsigned r=0;r<n;r++) {
        if (fmt>=3)for (unsigned g=0;g<groups;g++) {
            float max=0;
            for (unsigned z=g*32;z<k&&
                z<(g+1)*32;z++)if (fabsf(src[(uint64_t)r*k+z])>max)max=fabsf(src[(uint64_t)r*k+z]);
            float ceiling=fmt==3?448.0f:fmt==4?57344.0f:fmt==5?6.0f:7.0f;
            float scale=max?max/ceiling:1.0f;
            if (max&&scale<FLT_MIN)scale=FLT_MIN;
            scales[(uint64_t)r*groups+g]=scale;
        }
        for (unsigned z=0;z<k;z++) {
            float x=src[(uint64_t)r*k+z];
            uint16_t code;
            if (fmt==1) {
                gpgpu_kernel_put32(out+(uint64_t)r*row+z*4,bits(x));
                continue;
            }
            if (fmt>=3)x/=scales[(uint64_t)r*groups+z/32];
            gpgpu_status result=gpgpuEncodeOne(fmt,x,&code);
            if (result!=GPGPU_STATUS_OK)return result;
            /* BF16资产保持有限：单值编码仍IEEE，矩阵资产有限溢出饱和。 */
            if (fmt==2) {
                if ((code&0x7fff)>=0x7f80)code=(code&0x8000)|0x7f7f;
                out[(uint64_t)r*row+z*2]=code;
                out[(uint64_t)r*row+z*2+1]=code>>8;
            } else if (fmt>=5)out[(uint64_t)r*row+z/2]|=(uint8_t)code<<((z&1)*4);
            else out[(uint64_t)r*row+z]=code;
        }
    }
    return GPGPU_STATUS_OK;
}

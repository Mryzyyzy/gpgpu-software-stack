/* SPDX-License-Identifier: MIT */
/* 5A-4真正执行的freestanding RV32参考程序，编译时OP=4..12。
 * 不是host reference：这里的load/store/浮点计算由设备builtin逐条解释。
 * 所有维度/参数/地址范围先由包schema检查；数据相关坏token/NaN索引
 * 则用非法指令结束原job，不能用ebreak把错误伪装成成功。
 * 禁FP融合、无递归/动态栈/动态链接，各张量连续，权重output-major。 */
#include "math-v1.h"
typedef unsigned u32;
typedef unsigned long long u64;
static inline float from_bits(u32 u) { union { u32 u; float f; } v={u}; return v.f; }
static inline u32 bits(float f) { union { float f; u32 u; } v={f}; return v.u; }
static inline float root(float f)
{
    float value;
    __asm__("fsqrt.s %0,%1,rne" : "=f"(value) : "f"(f));
    return value;
}
static inline void bad_input(void)
{
    __asm__ volatile(".word 0");
    __builtin_unreachable();
}

void operator_main(const u64 *p)
{
#if OP == 4
    /* RMSNorm：用max(abs(x),sqrt(eps))缩放，避免x*x溢出以及小数下溢。
     * eps在根号内；计算次序固定为统计scale、归约scaled平方、逐项输出。
     * 输入含NaN/Inf的整行输出canonical NaN，不让Inf/Inf污染控制流。 */
    const float *x=(const float *)(u32)p[0], *w=(const float *)(u32)p[1];
    float *y=(float *)(u32)p[2], eps=from_bits((u32)p[5]);
    u32 rows=p[3], n=p[4];
    for(u32 r=0;r<rows;r++) {
        float scale=root(eps), sum=0;u32 invalid=0;
        for(u32 j=0;j<n;j++) {
            u32 a=bits(x[r*n+j])&0x7fffffffU;
            if(a>=0x7f800000U)invalid=1;
            else if(from_bits(a)>scale)scale=from_bits(a);
        }
        for(u32 j=0;j<n;j++) {float z=x[r*n+j]/scale;sum+=z*z;}
        float denom=root(sum/(float)(int)n + eps/scale/scale);
        for(u32 j=0;j<n;j++) y[r*n+j]=invalid?from_bits(0x7fc00000U):(x[r*n+j]/scale)/denom*w[j];
    }
#elif OP == 5
    /* 半区RoPE：[x0..x(D/2-1),x(D/2)..x(D-1)]，不是相邻偶奇旋转。
     * cos/sin表为[position,D/2]，同一表由CPU工具生成一次，所有head复用。
     * position+p中的p为本次token索引，decode不从位置0重新开始。 */
    const float *x=(const float *)(u32)p[0],*c=(const float *)(u32)p[1],*s=(const float *)(u32)p[2];
    float *y=(float *)(u32)p[3];u32 t=p[4], h=(u32)p[5], d=p[5]>>32, pos=p[6], half=d/2;
    for(u32 i=0;i<t;i++)for(u32 head=0;head<h;head++)for(u32 j=0;j<half;j++) {
        u32 base=(i*h+head)*d+j, table=(pos+i)*half+j;
        float a=x[base],b=x[base+half],co=c[table],si=s[table];
        y[base]=a*co-b*si;y[base+half]=b*co+a*si;
    }
#elif OP == 6
    /* 三遍稳定softmax：max -> exp之和 -> 归一化。没有整行host scratch。
     * -Inf表示mask；整行mask输出0。+Inf均分，NaN行整体canonical NaN。
     * 普通有限行先减max，指数参数<=0；<-80饱和0不产生正向溢出。 */
    const float *x=(const float *)(u32)p[0];float *y=(float *)(u32)p[1];u32 rows=p[2],n=p[3];
    for(u32 r=0;r<rows;r++) {
        float max=from_bits(0xff800000U),sum=0;u32 nan=0,positive_inf=0;
        for(u32 j=0;j<n;j++) {
            float a=x[r*n+j];u32 b=bits(a);
            if((b&0x7fffffffU)>0x7f800000U)nan=1;
            if(b==0x7f800000U)positive_inf++;
            if(a>max)max=a;
        }
        if(!nan&&!positive_inf&&bits(max)!=0xff800000U)
            for(u32 j=0;j<n;j++)sum+=gpgpu_exp_v1(x[r*n+j]-max);
        for(u32 j=0;j<n;j++) {
            float value;
            if(nan)value=from_bits(0x7fc00000U);
            else if(positive_inf)value=bits(x[r*n+j])==0x7f800000U?1.0f/(float)(int)positive_inf:0;
            else if(bits(max)==0xff800000U)value=0;
            else value=gpgpu_exp_v1(x[r*n+j]-max)/sum;
            y[r*n+j]=value;
        }
    }
#elif OP == 7 || OP == 8
    /* Q/K/V是token-major [T,H,D]；score/P是head-major [Hq,Tq,Tk]。
     * GQA用head/(Hq/Hkv)选KV头，绝不复制K/V。
     * QK causal边界是key<=position+query，适用于非方形decode。 */
    const float *a=(const float *)(u32)p[0],*b=(const float *)(u32)p[1];float *c=(float *)(u32)p[2];
    u32 tq=(u32)p[3],tk=p[3]>>32,hq=(u32)p[4]&65535,hkv=((u32)p[4]>>16),d=p[4]>>32;
#if OP == 7
    float scale=from_bits((u32)p[5]);u32 causal=p[5]>>32,pos=p[6];
    for(u32 h=0;h<hq;h++)for(u32 q=0;q<tq;q++)for(u32 key=0;key<tk;key++) {
        float sum=0;u32 target=(h*tq+q)*tk+key;
        if(causal&&key>pos+q){c[target]=from_bits(0xff800000U);continue;}
        for(u32 z=0;z<d;z++)sum+=a[(q*hq+h)*d+z]*b[(key*hkv+h/(hq/hkv))*d+z];
        c[target]=sum*scale;
    }
#else
    for(u32 q=0;q<tq;q++)for(u32 h=0;h<hq;h++)for(u32 z=0;z<d;z++) {
        float sum=0;
        for(u32 key=0;key<tk;key++)sum+=a[(h*tq+q)*tk+key]*b[(key*hkv+h/(hq/hkv))*d+z];
        c[(q*hq+h)*d+z]=sum;
    }
#endif
#elif OP == 9
    /* 完整无bias gated MLP：显式G、U、SiLU(G)*U三个中间面，再down。
     * tmp容量是3*T*F，不把只实现一个SiLU乘法冒充完整MLP。
     * Qwen目标的MLP投影无bias；带bias的其他模型必须另行协商schema。 */
    const float *x=(const float *)(u32)p[0],*wg=(const float *)(u32)p[1],*wu=(const float *)(u32)p[2],*wd=(const float *)(u32)p[3];
    float *tmp=(float *)(u32)p[4],*y=(float *)(u32)p[5];
    u32 t=p[6]&65535,h=(p[6]>>16)&65535,f=(p[6]>>32)&65535,tf=t*f;
    for(u32 r=0;r<t;r++)for(u32 j=0;j<f;j++) {
        float g=0,u=0;
        for(u32 z=0;z<h;z++){g+=x[r*h+z]*wg[j*h+z];u+=x[r*h+z]*wu[j*h+z];}
        tmp[r*f+j]=g;tmp[tf+r*f+j]=u;
    }
    for(u32 i=0;i<tf;i++)tmp[2*tf+i]=gpgpu_silu_v1(tmp[i])*tmp[tf+i];
    for(u32 r=0;r<t;r++)for(u32 j=0;j<h;j++) {
        float sum=0;
        for(u32 z=0;z<f;z++)sum+=tmp[2*tf+r*f+z]*wd[j*f+z];
        y[r*h+j]=sum;
    }
#elif OP == 10
    /* embedding只gather实际token行；token越界报错，不能读到邻接张量。 */
    const u32 *tokens=(const u32 *)(u32)p[0];const float *w=(const float *)(u32)p[1];
    float *y=(float *)(u32)p[2];u32 t=p[3],v=p[4],h=p[5];
    for(u32 r=0;r<t;r++){u32 token=tokens[r];if(token>=v)bad_input();for(u32 j=0;j<h;j++)y[r*h+j]=w[token*h+j];}
#elif OP == 11
    /* LM head读取output-major [vocab,hidden]，可与embedding共享只读权重。
     * 这里输出完整logits，流式argmax/词表分块优化留给后续内存计划。 */
    const float *x=(const float *)(u32)p[0],*w=(const float *)(u32)p[1];float *y=(float *)(u32)p[2];
    u32 t=p[3],v=p[4],h=p[5];
    for(u32 r=0;r<t;r++)for(u32 j=0;j<v;j++){float sum=0;for(u32 z=0;z<h;z++)sum+=x[r*h+z]*w[j*h+z];y[r*v+j]=sum;}
#elif OP == 12
    /* argmax稳定tie：只在严格更大时更新，最小token ID获胜。
     * NaN logits明确报错；+/-Inf可参与比较，全-Inf仍选0。 */
    const float *x=(const float *)(u32)p[0];u32 *y=(u32 *)(u32)p[1],rows=p[2],n=p[3];
    for(u32 r=0;r<rows;r++) {
        float best=from_bits(0xff800000U);u32 winner=0;
        for(u32 j=0;j<n;j++){float a=x[r*n+j];if((bits(a)&0x7fffffffU)>0x7f800000U)bad_input();if(a>best){best=a;winner=j;}}
        y[r]=winner;
    }
#else
#error "unknown operator"
#endif
}

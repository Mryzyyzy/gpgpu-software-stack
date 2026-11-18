/* SPDX-License-Identifier: MIT */
/* guest复审：直接调用产品norm()/rope()分片helper，数据真的由GPU计算。
 * CPU double独立公式验证每一行/每个元素，尤其16行边界、最后position255。
 * 不用完整256-token Qwen的巨大工作量掩盖一个可用最小尺寸定位的偏移错误。 */
#include "../llm.c"
#include <stdio.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"5REVIEW_PRIMITIVE_FAIL line=%d: %s\n",__LINE__,#x);exit(1);}}while(0)
#define OK(x) CHECK((x)==GPGPU_STATUS_OK)
static float sample(size_t i){return (float)((int)(i%97)-48)/31.0f;}
static void primitive(gpgpu_device *d,unsigned rows,unsigned position)
{
    /* 保留真实模型的896列、14个query head、64维head，仅减少层数和算子。
     * 这使单个旧提交在T=256时真实超过100万tick，而不是用小toy尺寸蒙混。 */
    const unsigned h=896,heads=14,dim=64,half=32;
    gpgpu_llm_model m={.dev=d,.cfg={.hidden=h,.head_dim=dim,.epsilon_bits=0x358637bd}};
    gpgpu_buffer *x,*w,*y;OK(gpgpuMalloc(d,(size_t)rows*h*4,&x));OK(gpgpuMalloc(d,h*4,&w));OK(gpgpuMalloc(d,(size_t)rows*h*4,&y));
    OK(gpgpuMalloc(d,256*half*4,&m.weight[2]));OK(gpgpuMalloc(d,256*half*4,&m.weight[3]));
    OK(gpgpuOperatorOpen(d,GPGPU_KERNEL_RMSNORM,&m.op[GPGPU_KERNEL_RMSNORM]));OK(gpgpuOperatorOpen(d,GPGPU_KERNEL_ROPE,&m.op[GPGPU_KERNEL_ROPE]));
    OK(gpgpuOperatorDirectArgs(m.op[GPGPU_KERNEL_RMSNORM],1));OK(gpgpuOperatorDirectArgs(m.op[GPGPU_KERNEL_ROPE],1));
    float *input=malloc((size_t)rows*h*4),*output=malloc((size_t)rows*h*4),weights[896],cosines[256*32],sines[256*32];CHECK(input&&output);
    for(size_t i=0;i<(size_t)rows*h;i++)input[i]=sample(i);
    for(unsigned i=0;i<h;i++)weights[i]=0.5f+(float)(i%13)/17.0f;
    for(unsigned p=0;p<256;p++)for(unsigned j=0;j<half;j++){
        double angle=(double)p/pow(1000000.0,(double)(2*j)/dim);
        cosines[p*half+j]=(float)cos(angle);sines[p*half+j]=(float)sin(angle);
    }
    OK(move(&m,x,0,input,(size_t)rows*h*4,0));OK(move(&m,w,0,weights,h*4,0));
    OK(move(&m,m.weight[2],0,cosines,sizeof(cosines),0));OK(move(&m,m.weight[3],0,sines,sizeof(sines),0));
    /* 调用产品helper而不是测试自行切片，防止“测试会分块、产品仍不分块”。
     * norm与rope使用同一输入，但CPU公式、double归约不复用设备SoftFloat。 */
    OK(norm(&m,(gpgpu_arg_binding){x,0},(gpgpu_arg_binding){w,0},(gpgpu_arg_binding){y,0},rows));
    OK(move(&m,y,0,output,(size_t)rows*h*4,1));double norm_error=0,rope_error=0;
    float epsilon;uint32_t bits=m.cfg.epsilon_bits;memcpy(&epsilon,&bits,4);
    for(unsigned row=0;row<rows;row++){
        double sum=0;for(unsigned j=0;j<h;j++)sum+=(double)input[(size_t)row*h+j]*input[(size_t)row*h+j];
        double inv=1/sqrt(sum/h+epsilon);
        for(unsigned j=0;j<h;j++){size_t i=(size_t)row*h+j;double gold=input[i]*inv*weights[j],e=fabs(output[i]-gold);CHECK(isfinite(output[i])&&e<=5e-5+5e-4*fabs(gold));if(e>norm_error)norm_error=e;}
    }
    /* RoPE为前半/后半配对，而非相邻偶奇配对；表索引用绝对position+row。
     * rows=31/position=225刻意让最后一行正好落在资产表最后位置255。 */
    OK(rope(&m,(gpgpu_arg_binding){x,0},(gpgpu_arg_binding){y,0},rows,heads,position));
    OK(move(&m,y,0,output,(size_t)rows*h*4,1));
    for(unsigned row=0;row<rows;row++)for(unsigned head=0;head<heads;head++)for(unsigned j=0;j<dim;j++){
        size_t base=((size_t)row*heads+head)*dim;unsigned k=j%half,index=(position+row)*half+k;
        double gold=j<half?(double)input[base+k]*cosines[index]-(double)input[base+k+half]*sines[index]:(double)input[base+k+half]*cosines[index]+(double)input[base+k]*sines[index];
        double e=fabs(output[base+j]-gold);CHECK(isfinite(output[base+j])&&e<=5e-5+5e-4*fabs(gold));if(e>rope_error)rope_error=e;
    }
    /* 不只看数值，还检查真实提交数，证明确实按16行切片；随后按使用者
     * session→数据BO顺序销毁，最后由main检查用户态和debugfs双方资源。 */
    unsigned count=(rows+15)/16;CHECK(m.stats.dispatches==2*count);
    printf("5REVIEW_PRIMITIVE rows=%u position=%u norm_calls=%u rope_calls=%u norm_max_abs=%.9g rope_max_abs=%.9g PASS\n",rows,position,count,count,norm_error,rope_error);
    OK(gpgpuOperatorClose(m.op[GPGPU_KERNEL_RMSNORM]));OK(gpgpuOperatorClose(m.op[GPGPU_KERNEL_ROPE]));
    gpgpuFree(m.weight[2]);gpgpuFree(m.weight[3]);gpgpuFree(x);gpgpuFree(w);gpgpuFree(y);free(input);free(output);
}
int main(void)
{
    setvbuf(stdout,NULL,_IOLBF,0);gpgpu_device *d;OK(gpgpuOpen(&d));
    primitive(d,17,0);primitive(d,31,225);primitive(d,256,0);
    gpgpu_memory_stats s;OK(gpgpuGetMemoryStats(d,&s,0));CHECK(!s.vram&&!s.system);gpgpuClose(d);
    puts("5REVIEW_PRIMITIVES_TOTAL=PASS cases=3 resources_zero=1");return 0;
}

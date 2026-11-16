/* SPDX-License-Identifier: MIT */
/* 真实guest门禁。30个fixture的double预期由独立Python导出，bench另用
 * double/libm逐项计算。CPU只做reference和打包，所有被测结果来自GPU。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../include/gpgpu_stream.h"
#define REQUIRE(x) do{if(!(x)){fprintf(stderr,"5A56 line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
#define OK(x) do{gpgpu_status status=(x);if(status){fprintf(stderr,"5A56 status=%d line=%d\n",status,__LINE__);exit(1);}}while(0)
static void readn(FILE *f,void *p,size_t n)
{
    REQUIRE(fread(p,1,n,f)==n);
}
static uint32_t u32(FILE *f)
{
    unsigned char b[4];
    readn(f,b,4);
    return gpgpu_kernel_le32(b);
}
static uint64_t u64(FILE *f)
{
    unsigned char b[8];
    readn(f,b,8);
    return gpgpu_kernel_le64(b);
}
static void move(gpgpu_device *d,gpgpu_buffer *b,void *p,size_t n,int read)
{
    gpgpu_job j;
    if (read)OK(gpgpuMemcpyD2H(p,b,0,n,&j));
    else OK(gpgpuMemcpyH2D(b,0,p,n,&j));
    OK(gpgpuWait(d,j,UINT64_MAX));
}
static void fixtures(gpgpu_device *d)
{
    FILE *f=fopen("/gpgpu-stream-vectors.bin","rb");
    REQUIRE(f);
    char magic[8];
    readn(f,magic,8);
    REQUIRE(!memcmp(magic,"GPGSV1\0\0",8));
    unsigned count=u32(f);
    REQUIRE(count==30);
    for (unsigned ci=0;ci<count;ci++) {
        unsigned id=u32(f),slots=u32(f);
        char name[65]= {
            0
        };
        readn(f,name,64);
        REQUIRE(id>=14&&id<=18&&slots<=4);
        gpgpu_operator_params p= {
            0
        };
        for (unsigned i=0;i<7;i++)p.scalar[i]=u64(f);
        gpgpu_buffer *buffers[7]= {
            0
        };
        unsigned char *host[7]= {
            0
        };
        double *gold[7]= {
            0
        };
        size_t bytes[7]= {
            0
        };
        unsigned expected[7]= {
            0
        };
        for (unsigned s=0;s<slots;s++) {
            unsigned i=u32(f),in=u32(f),out=u32(f);
            REQUIRE(i<4&&!buffers[i]&&in<65536&&out<65536);
            bytes[i]=in>out*4?in:out*4;
            REQUIRE(bytes[i]);
            expected[i]=out;
            host[i]=malloc(bytes[i]+128);
            REQUIRE(host[i]);
            memset(host[i],0xa5,bytes[i]+128);
            readn(f,host[i]+64,in);
            if (out) {
                gold[i]=malloc(out*8);
                REQUIRE(gold[i]);
                for (unsigned z=0;z<out;z++) {
                    uint64_t raw=u64(f);
                    memcpy(gold[i]+z,&raw,8);
                }
            }
            OK(gpgpuMalloc(d,bytes[i]+128,&buffers[i]));
            move(d,buffers[i],host[i],bytes[i]+128,0);
            p.binding[i]=(gpgpu_arg_binding) {
                buffers[i],64
            };
        }
        OK(gpgpuOperatorRun(d,id,&p));
        double error=0;
        for (unsigned i=0;i<7;i++)if (buffers[i]) {
            move(d,buffers[i],host[i],bytes[i]+128,1);
            for (unsigned z=0;z<64;z++)REQUIRE(host[i][z]==0xa5&&host[i][bytes[i]+64+z]==0xa5);
            for (unsigned z=0;z<expected[i];z++) {
                float x;
                memcpy(&x,host[i]+64+z*4,4);
                double diff=fabs(x-gold[i][z]);
                REQUIRE(isfinite(x)&&diff<=(id==14?1e-5:5e-5)+(id==14?1e-4:5e-4)*fabs(gold[i][z]));
                if (diff>error)error=diff;
            }
            free(host[i]);
            free(gold[i]);
            gpgpuFree(buffers[i]);
        }
        printf("5A56_FIXTURE %s max_abs=%.9g PASS\n",name,error);
    }
    REQUIRE(fgetc(f)==EOF);
    fclose(f);
}
static void report(gpgpu_device *d,const char *name,unsigned round,const gpgpu_stream_stats *s,double error)
{
    gpgpu_memory_stats m;
    OK(gpgpuGetMemoryStats(d,&m,0));
    REQUIRE(!m.vram&&!m.system);
    printf("5A56_BENCH %s round=%u ns=%llu pack_ns=%llu wait_ns=%llu dispatches=%llu peak_vram=%llu peak_system=%llu h2d=%llu d2h=%llu arena=%llu max_abs=%.9g PASS\n",name,round, (unsigned long long)s->elapsed_ns,(unsigned long long)s->pack_ns,(unsigned long long)s->wait_ns, (unsigned long long)s->dispatches,(unsigned long long)m.peak_vram,(unsigned long long)m.peak_system, (unsigned long long)m.h2d_bytes,(unsigned long long)m.d2h_bytes,(unsigned long long)s->tile.device_workspace,error);
}
static float sample(unsigned i)
{
    return ((int)(i%19)-9)*0.0625f;
}
static void matmul_bench(gpgpu_device *d)
{
    enum {
        M=1,N=33,K=257
    };
    float a[M*K],original[N*K],out[M*N];
    for (unsigned i=0;i<M*K;i++)a[i]=sample(i+5);
    for (unsigned i=0;i<N*K;i++)original[i]=sample(i);
    for (unsigned fmt=1;fmt<=6;fmt++) {
        size_t wb,sb;
        OK(gpgpuWeightLayout(fmt,N,K,&wb,&sb));
        unsigned char *w=malloc(wb);
        float *scales=malloc(sb?sb:4);
        REQUIRE(w&&scales);
        OK(gpgpuQuantizeRows(fmt,original,N,K,w,wb,scales,sb));
        double gold[N];
        for (unsigned n=0;n<N;n++) {
            double sum=0;
            size_t row=wb/N;
            for (unsigned k=0;k<K;k++) {
                float x;
                if (fmt==1)memcpy(&x,w+n*row+k*4,4);
                else {
                    uint16_t bits=fmt==2?w[n*row+k*2]|(uint16_t)w[n*row+k*2+1]<<8:fmt>=5?(w[n*row+k/2]>>((k&1)*4))&15:w[n*row+k];
                    OK(gpgpuDecodeOne(fmt,bits,&x));
                    if (sb)x*=scales[n*((K+31)/32)+k/32];
                }
                sum+=(double)a[k]*x;
            }
            gold[n]=sum;
        }
        /* baseline/cache/double各3次。顺序固定便于复现，报告全部原始轮次；
         * 不把较慢轮次删除，不把双缓冲默认当成速度提升。 */
        for (unsigned config=0;config<3;config++)for (unsigned r=0;r<3;r++) {
            gpgpu_memory_stats m;
            OK(gpgpuGetMemoryStats(d,&m,1));
            gpgpu_stream_options o= {
                .buffers=config==2?2:1,.cache=config!=0
            };
            gpgpu_stream_stats s;
            OK(gpgpuMatmulHost(d,fmt,a,sizeof(a),w,wb,sb?scales:NULL,sb,out,sizeof(out),M,N,K,&o,&s));
            double error=0;
            for (unsigned i=0;i<N;i++) {
                double e=fabs(out[i]-gold[i]);
                REQUIRE(e<=1e-5+1e-4*fabs(gold[i]));
                if (e>error)error=e;
            }
            char label[64];
            snprintf(label,sizeof(label),"mat-f%u-cache%u-buf%u",fmt,o.cache,o.buffers);
            report(d,label,r,&s,error);
        }
        free(scales);
        free(w);
    }
}
/* 多M tile、N/K三重尾块：7x9x259既不是micro-kernel整块，也不是
 * 只有M=1的GEMV。独立FP32和INT4路径都经真实上传/累加/下载验证。 */
static void tile_tail(gpgpu_device *d)
{
    enum {
        M=7,N=9,K=259
    };
    float a[M*K],original[N*K],output[M*N];
    for (unsigned i=0;i<M*K;i++)a[i]=sample(i+1);
    for (unsigned i=0;i<N*K;i++)original[i]=sample(i+4);
    for (unsigned fmt=1;fmt<=6;fmt+=5) {
        size_t wb,sb;
        OK(gpgpuWeightLayout(fmt,N,K,&wb,&sb));
        unsigned char *w=malloc(wb);
        float *scales=malloc(sb?sb:4);
        REQUIRE(w&&scales);
        OK(gpgpuQuantizeRows(fmt,original,N,K,w,wb,scales,sb));
        gpgpu_stream_options o= {
            .buffers=2,.cache=1
        };
        gpgpu_stream_stats stats;
        OK(gpgpuMatmulHost(d,fmt,a,sizeof(a),w,wb,sb?scales:NULL,sb,output,sizeof(output),M,N,K,&o,&stats));
        for (unsigned m=0;m<M;m++)for (unsigned n=0;n<N;n++) {
            double reference=0;
            for (unsigned k=0;k<K;k++) {
                float v;
                if (fmt==1)memcpy(&v,w+((size_t)n*K+k)*4,4);
                else {
                    unsigned code=(w[n*(wb/N)+k/2]>>((k&1)*4))&15;
                    v=(float)(code&8?(int)code-16:(int)code);
                    v*=scales[n*((K+31)/32)+k/32];
                }
                reference+=(double)a[m*K+k]*v;
            }
            REQUIRE(fabs(output[m*N+n]-reference)<=1e-5+1e-4*fabs(reference));
        }
        free(w);
        free(scales);
        printf("5A56_TILE_TAIL fmt=%u M7-N9-K259 PASS\n",fmt);
    }
}
static void mlp_bench(gpgpu_device *d)
{
    enum {
        T=2,H=8,F=256
    };
    float x[T*H],wg[F*H],wu[F*H],wd[H*F],out[T*H];
    double gold[T*H],gate[T*F];
    for (unsigned i=0;i<T*H;i++)x[i]=sample(i);
    for (unsigned i=0;i<H*F;i++) {
        wg[i]=sample(i+3)*0.1f;
        wu[i]=sample(i+9)*0.1f;
        wd[i]=sample(i+1)*0.1f;
    }
    for (unsigned t=0;t<T;t++)for (unsigned f=0;f<F;f++) {
        double g=0,u=0;
        for (unsigned h=0;h<H;h++) {
            g+=(double)x[t*H+h]*wg[f*H+h];
            u+=(double)x[t*H+h]*wu[f*H+h];
        }
        gate[t*F+f]=g/(1+exp(-g))*u;
    }
    for (unsigned t=0;t<T;t++)for (unsigned h=0;h<H;h++) {
        double y=0;
        for (unsigned f=0;f<F;f++)y+=gate[t*F+f]*wd[h*F+f];
        gold[t*H+h]=y;
    }
    for (unsigned fusion=0;fusion<2;fusion++)for (unsigned reuse=0;reuse<2;reuse++)for (unsigned r=0;r<3;r++) {
        gpgpu_memory_stats m;
        OK(gpgpuGetMemoryStats(d,&m,1));
        gpgpu_stream_stats s;
        OK(gpgpuMlpHost(d,x,wg,wu,wd,out,T,H,F,fusion,reuse,&s));
        double error=0;
        for (unsigned i=0;i<T*H;i++) {
            double e=fabs(out[i]-gold[i]);
            REQUIRE(e<=5e-5+5e-4*fabs(gold[i]));
            if (e>error)error=e;
        }
        char label[64];
        snprintf(label,sizeof(label),"mlp-fusion%u-reuse%u",fusion,reuse);
        report(d,label,r,&s,error);
    }
}
static void attention_bench(gpgpu_device *dev)
{
    enum {
        TQ=8,TK=65,HQ=2,HKV=1,D=7
    };
    float q[TQ*HQ*D],k[TK*HKV*D],v[TK*HKV*D],out[TQ*HQ*D];
    double gold[TQ*HQ*D];
    for (unsigned i=0;i<TQ*HQ*D;i++)q[i]=sample(i);
    for (unsigned i=0;i<TK*HKV*D;i++) {
        k[i]=sample(i+3);
        v[i]=sample(i+7);
    }
    float scale=1/sqrtf(D);
    for (unsigned row=0;row<TQ;row++)for (unsigned head=0;head<HQ;head++) {
        double score[TK],max=-INFINITY,den=0;
        for (unsigned key=0;key<TK;key++) {
            double s=0;
            for (unsigned z=0;z<D;z++)s+=(double)q[(row*HQ+head)*D+z]*k[key*D+z];
            score[key]=s*scale;
            if (score[key]>max)max=score[key];
        }
        for (unsigned key=0;key<TK;key++) {
            score[key]=exp(score[key]-max);
            den+=score[key];
        }
        for (unsigned z=0;z<D;z++) {
            double s=0;
            for (unsigned key=0;key<TK;key++)s+=score[key]*v[key*D+z];
            gold[(row*HQ+head)*D+z]=s/den;
        }
    }
    for (unsigned online=0;online<2;online++)for (unsigned r=0;r<3;r++) {
        gpgpu_memory_stats m;
        OK(gpgpuGetMemoryStats(dev,&m,1));
        gpgpu_stream_stats s;
        OK(gpgpuAttentionHost(dev,q,k,v,out,TQ,TK,HQ,HKV,D,0,scale,0,0,online,&s));
        double error=0;
        for (unsigned i=0;i<TQ*HQ*D;i++) {
            double e=fabs(out[i]-gold[i]);
            REQUIRE(e<=5e-5+5e-4*fabs(gold[i]));
            if (e>error)error=e;
        }
        char label[64];
        snprintf(label,sizeof(label),"attention-online%u",online);
        report(dev,label,r,&s,error);
    }
}
static void large(gpgpu_device *d)
{
    /* 单个W=4097²*4=67,141,636字节，超过64MiB全部显存。
     * reference真实遍历K，不能用输出常数替代矩阵验收。 */
    const unsigned n=4097,k=4097;
    float *a=malloc(k*4),*w=malloc((size_t)n*k*4),*out=malloc(n*4);
    REQUIRE(a&&w&&out);
    for (unsigned z=0;z<k;z++)a[z]=sample(z)*0.125f;
    for (size_t z=0;z<(size_t)n*k;z++)w[z]=sample(z)*0.0625f;
    gpgpu_memory_stats m;
    OK(gpgpuGetMemoryStats(d,&m,1));
    gpgpu_stream_options o= {
        .vram_budget=4U<<20,.buffers=1,.cache=1
    };
    gpgpu_stream_stats s;
    OK(gpgpuMatmulHost(d,1,a,k*4,w,(size_t)n*k*4,NULL,0,out,n*4,1,n,k,&o,&s));
    double error=0;
    for (unsigned i=0;i<n;i++) {
        double ref=0;
        for (unsigned z=0;z<k;z++)ref+=(double)a[z]*w[(size_t)i*k+z];
        double e=fabs(out[i]-ref);
        REQUIRE(e<=1e-5+1e-4*fabs(ref));
        if (e>error)error=e;
    }
    report(d,"large-W67141636-budget4M",0,&s,error);
    free(a);
    free(w);
    free(out);
}
int main(int argc,char **argv)
{
    gpgpu_device *d;
    OK(gpgpuOpen(&d));
    gpgpu_compute_info info;
    OK(gpgpuGetComputeInfo(d,&info));
    printf("5A56_BACKEND=%u\n",info.backend);
    if(argc>1&&!strcmp(argv[1],"large"))large(d);
    else {
        fixtures(d);
        tile_tail(d);
        matmul_bench(d);
        mlp_bench(d);
        attention_bench(d);
    }
    gpgpu_memory_stats m;
    OK(gpgpuGetMemoryStats(d,&m,0));
    REQUIRE(!m.vram&&!m.system);
    gpgpuClose(d);
    puts("5A56_GUEST=PASS");
    return 0;
}

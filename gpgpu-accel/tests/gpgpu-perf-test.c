// SPDX-License-Identifier: MIT
/* 普通内核基准：每个样本都实际H2D+D2H并比对全部字节；不拿KASAN开销当性能结论。 */
#include "gpgpu-test.h"
#include "gpgpu.h"
#include <time.h>
#include <sys/wait.h>

/* wall时间与进程CPU时间分开；后者不包含QEMU宿主线程和所有内核worker。 */
static uint64_t ns(clockid_t clock)
{struct timespec t;REQUIRE(!clock_gettime(clock,&t));return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
static void ok(gpgpu_status s)
{if(s!=GPGPU_STATUS_OK)fprintf(stderr,"runtime状态=%s\n",gpgpuStatusString(s));REQUIRE(s==GPGPU_STATUS_OK);}
/* 设备统计是全局窗口差值，多worker时包含其他进程，不能求和作独占计数。 */
enum { COUNTERS = 9 };
static void counters(const char *path,uint64_t v[COUNTERS])
{
    memset(v,0,COUNTERS*sizeof(*v));if(!strcmp(path,"-"))return;
    const char *keys[]={"irq","doorbells","vm_reuse","vm_replace","pt_allocs",
        "tlb_hits","tlb_misses","pte_reads","tlb_evictions"};
    char line[160],key[80];unsigned long long x;FILE *f=fopen(path,"r");REQUIRE(f);
    while(fgets(line,sizeof(line),f))
        if(sscanf(line,"%79s %llu",key,&x)==2)
            for(unsigned i=0;i<COUNTERS;i++)if(!strcmp(key,keys[i]))v[i]=x;
    fclose(f);
}
/* direct组不做VRAM CPU mmap，数据必须通过设备COPY往返。 */
static struct bo device_bo(int fd,size_t size)
{
    struct drm_gpgpu_bo_create a={INIT(a),.bytes=size,.domain=GPGPU_ACCEL_DOMAIN_VRAM};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_BO_CREATE,&a));return (struct bo){.h=a.handle,.bytes=size};
}
/* direct比较同快照换根策略；accel/legacy比较同分块runtime，不能混为单因素。 */
static void workload(const char *transport,const char *node,const char *stats,unsigned workers,unsigned mode,size_t bytes)
{
    /* 输入/BO在采样循环外准备；direct因预绑定而不承担每次staging分配，
     * runtime组仍包含其内部暂存生命周期，二者不能当成纯驱动快慢对照。 */
    unsigned char *input=malloc(bytes),*output=malloc(bytes);REQUIRE(input&&output);
    memset(input,0x5a,bytes);gpgpu_device *dev=NULL;gpgpu_buffer *buffer=NULL;
    int fd=-1;struct bo src={0},dst={0},back={0};
    bool direct=!strcmp(transport,"direct");
    if(direct){
        fd=open(node,O_RDWR|O_CLOEXEC);REQUIRE(fd>=0);
        src=create(fd,bytes);dst=device_bo(fd,bytes);back=create(fd,bytes);
        cpu(fd,src,0);memcpy(src.map,input,bytes);cpu(fd,src,1);
        struct drm_gpgpu_bind_op ops[]={mapping(src,0x10000,RW),mapping(dst,0x2000000,RW),mapping(back,0x4000000,RW)};
        bind_wait(fd,ops,3);
    }else{setenv("GPGPU_DEVICE",node,1);ok(gpgpuOpen(&dev));ok(gpgpuMalloc(dev,bytes,&buffer));}
    /* 负编号为3次预热，只做完整校验不输出样本；随后21次全部输出，不择优。
     * host解析器还会核对round/worker/size/sample矩阵，避免丢行被当成快。 */
    for(int sample=-3;sample<21;sample++){
        uint64_t before[COUNTERS],after[COUNTERS];counters(stats,before);
        uint64_t wall=ns(CLOCK_MONOTONIC),cpu_time=ns(CLOCK_PROCESS_CPUTIME_ID);
        if(direct){
            REQUIRE(!wait_sync(fd,copy_async(fd,0x10000,0x2000000,bytes)));
            REQUIRE(!wait_sync(fd,copy_async(fd,0x2000000,0x4000000,bytes)));
        }else{
            /* 两种runtime都采用256KiB有界分块。即使非页对齐且每页物理分散，
             * 最多65个页段+FENCE；1MiB可能跨257页，仍超过256项ring。 */
            for (size_t at=0;at<bytes;) {
                size_t n=bytes-at < 262144 ? bytes-at : 262144;
                gpgpu_job h;ok(gpgpuMemcpyH2D(buffer,at,input+at,n,&h));
                ok(gpgpuWait(dev,h,UINT64_MAX));at+=n;
            }
            for (size_t at=0;at<bytes;) {
                size_t n=bytes-at < 262144 ? bytes-at : 262144;
                gpgpu_job d;ok(gpgpuMemcpyD2H(output+at,buffer,at,n,&d));
                ok(gpgpuWait(dev,d,UINT64_MAX));at+=n;
            }
        }
        cpu_time=ns(CLOCK_PROCESS_CPUTIME_ID)-cpu_time;wall=ns(CLOCK_MONOTONIC)-wall;
        counters(stats,after);
        /* 数据校验不计入吞吐时间；direct不额外memcpy，但CPU_PREP后逐字节memcmp完整校验。 */
        if(direct){cpu(fd,back,0);REQUIRE(!memcmp(back.map,input,bytes));cpu(fd,back,1);}
        else REQUIRE(!memcmp(output,input,bytes));
        /* BENCH固定列依次为路径/复用模式/并发数/尺寸/样本号、wall/CPU时间、
         * 额外CPU复制字节、checksum、9个设备计数差和pid；不是应用稳定ABI。 */
        if(sample>=0)printf("BENCH,%s,%u,%u,%zu,%d,%llu,%llu,%zu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%ld\n",
            transport,mode,workers,bytes,sample,(unsigned long long)wall,(unsigned long long)cpu_time,
            !strcmp(transport,"accel")?bytes*2:0,(unsigned long long)bytes*0x5a,
            (unsigned long long)(after[0]-before[0]),(unsigned long long)(after[1]-before[1]),
            (unsigned long long)(after[2]-before[2]),(unsigned long long)(after[3]-before[3]),
            (unsigned long long)(after[4]-before[4]),
            (unsigned long long)(after[5]-before[5]),(unsigned long long)(after[6]-before[6]),
            (unsigned long long)(after[7]-before[7]),(unsigned long long)(after[8]-before[8]),(long)getpid());
    }
    if(direct){destroy(fd,src);destroy(fd,back);struct drm_gem_close c={.handle=dst.h};
        REQUIRE(!ioctl(fd,DRM_IOCTL_GEM_CLOSE,&c));close(fd);}
    else{gpgpuFree(buffer);gpgpuClose(dev);}
    free(input);free(output);
}
int main(int argc,char **argv)
{
    REQUIRE(argc==6);const char *transport=argv[1],*node=argv[2],*stats=argv[3];
    unsigned workers=strtoul(argv[4],NULL,0),mode=strtoul(argv[5],NULL,0);
    REQUIRE(workers==1||workers==2||workers==4||workers==8);
    setvbuf(stdout,NULL,_IOLBF,0);
    if(workers==1){size_t sizes[]={4096,65536,1048576,16777216};
        for(unsigned i=0;i<4;i++)workload(transport,node,stats,workers,mode,sizes[i]);
    }else{
        /* 统一放行屏障；父进程没有打开GPU fd，确保各worker是独立context。 */
        int gate[2];REQUIRE(!pipe(gate));pid_t children[8];
        for(unsigned i=0;i<workers;i++){
            children[i]=fork();REQUIRE(children[i]>=0);
            if(!children[i]){close(gate[1]);char ch;REQUIRE(read(gate[0],&ch,1)==1);close(gate[0]);
                workload(transport,node,stats,workers,mode,65536);_exit(0);}
        }
        close(gate[0]);REQUIRE(write(gate[1],"xxxxxxxx",workers)==(ssize_t)workers);close(gate[1]);
        for(unsigned i=0;i<workers;i++){int status;REQUIRE(waitpid(children[i],&status,0)==children[i]);
            REQUIRE(WIFEXITED(status)&&WEXITSTATUS(status)==0);}
    }
    return 0;
}

/* SPDX-License-Identifier: MIT */
/* 真实模型46页片段。应用只布局/核对，Q投影由原正式ID14执行；
 * 不用BO COPY冒充managed，页表fault与PRIVATE回迁来自真实HMM路径。 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../include/gpgpu_qwen.h"
#include "../include/gpgpu_sha256.h"
#define P 4096U
#define ARENA (46U*P)
/* 布局单位都是字节，P是4KiB页。栈顶指向独立第46页的末尾。 */
#define WEIGHT_OFFSET (2U*P)
#define OUTPUT_OFFSET (44U*P)
#define STACK_TOP ARENA
/* 串口仍用固定数字协议；源码用名字区分“驻留”与“准备页表”。 */
enum memory_mode {
    SYSTEM_DEMAND, PRIVATE_DEMAND, PRIVATE_RESIDENCY,
    SYSTEM_PREPARED, PRIVATE_PREPARED, SYSTEM_SINGLE_ROW, MODE_COUNT
};
#define ROOT "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/"
#define CHECK(x) do {if(!(x)){fprintf(stderr,"5B56_MANAGED_FAIL line=%d %s errno=%d\n",__LINE__,#x,errno);exit(1);}}while(0)
#define OK(x) CHECK((x)==GPGPU_STATUS_OK)
static uint64_t ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
/* debugfs全局量只在独占实验guest中取差；不冒称原子多计数器快照。 */
static uint64_t stat(const char *key)
{
    FILE *f=fopen(ROOT "stats","r");CHECK(f);char name[96];unsigned long long v;int found=0;uint64_t out=0;
    while(fscanf(f,"%95s %llu",name,&v)==2)if(!strcmp(name,key)){out=v;found=1;}
    CHECK(!ferror(f));fclose(f);CHECK(found);return out;
}
static void check_output(const float *actual,const float *gold,unsigned rows)
{
    for(unsigned i=0;i<rows*48;i++)CHECK(isfinite(actual[i])&&fabsf(actual[i]-gold[i])<=1e-4f+1e-4f*fabsf(gold[i]));
}
/* 正式包还要求独立一页栈，top在46P，数据C在44P，两者不能重叠。
 * 初始45页夹具遗漏栈在contract阶段被拒绝，现保留该失败而不绕过校验。
 * 同一个正式包/相同参数用于所有模式，唯一变化是内存/准备策略。 */
static gpgpu_job launch(gpgpu_device *d,gpgpu_buffer *code,void *arena,unsigned rows,unsigned mode)
{
    uint64_t args[8]={(uintptr_t)arena,(uintptr_t)arena+WEIGHT_OFFSET,0,(uintptr_t)arena+OUTPUT_OFFSET,
        (uint64_t)48<<32|rows,(uint64_t)GPGPU_WEIGHT_F32<<32|896,GPGPU_QMAT_CACHE_A,(uintptr_t)arena+STACK_TOP};
    gpgpu_launch_info info={.kernel=code,.grid={1,1,1},.block={1,1,1},.max_cycles=1000000};gpgpu_job j;
    if(mode==SYSTEM_PREPARED||mode==PRIVATE_PREPARED)OK(gpgpuLaunchManagedStart(d,&info,args,mode==PRIVATE_PREPARED?GPGPU_MANAGED_PRIVATE:GPGPU_MANAGED_SYSTEM,&j));
    else if(mode==PRIVATE_DEMAND)OK(gpgpuLaunchManagedPrivate(d,&info,args,1,&j));
    else OK(gpgpuLaunchManaged(d,&info,args,1,&j));
    return j;
}
int main(int argc,char **argv)
{
    CHECK(argc==2);setvbuf(stdout,NULL,_IOLBF,0);FILE *f=fopen(argv[1],"rb");CHECK(f);
    uint8_t header[128];CHECK(fread(header,1,128,f)==128);CHECK(!memcmp(header,"QWFRAG1\0",8));
    CHECK(gpgpu_kernel_le32(header+8)==1&&gpgpu_kernel_le32(header+12)==128);
    CHECK(gpgpu_kernel_le32(header+16)==2&&gpgpu_kernel_le32(header+20)==48&&gpgpu_kernel_le32(header+24)==896);
    CHECK(gpgpu_kernel_le32(header+28)==7168&&gpgpu_kernel_le32(header+32)==172032&&gpgpu_kernel_le32(header+36)==384);
    CHECK(gpgpu_kernel_le64(header+40)==7168+172032+384);for(unsigned i=112;i<128;i++)CHECK(!header[i]);
    size_t bytes=7168+172032+384;uint8_t *data=malloc(bytes);CHECK(data&&fread(data,1,bytes,f)==bytes&&fgetc(f)==EOF);fclose(f);
    uint8_t digest[32];gpgpu_sha256 h;gpgpuSha256Init(&h);gpgpuSha256Update(&h,data,bytes);gpgpuSha256Final(&h,digest);CHECK(!memcmp(digest,header+48,32));
    const float *gold=(float *)(data+7168+172032);
    uint64_t cold=0,prepared=0,once=0;
    /* 每种模式新open/new arena；warm另在同一arena内第二任务重建租期。
     * PRIVATE驻留预取先搬数据，不假称已安装下一job的PTE。 */
    for(unsigned mode=0;mode<MODE_COUNT;mode++){
        uint64_t mode_started=ns();
        gpgpu_device *d=NULL;OK(gpgpuOpen(&d));gpgpu_buffer *code=NULL;OK(gpgpuMalloc(d,4096,&code));
        uint8_t package[GPGPU_KERNEL_MAX_PACKAGE_BYTES];unsigned length=gpgpu_kernel_package(GPGPU_KERNEL_QMAT,package);CHECK(length);
        gpgpu_job copy;OK(gpgpuMemcpyH2D(code,0,package,length,&copy));OK(gpgpuWait(d,copy,UINT64_MAX));
        void *arena=mmap(NULL,ARENA,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);CHECK(arena!=MAP_FAILED);
        if(madvise(arena,ARENA,MADV_NOHUGEPAGE))CHECK(errno==EINVAL);
        memset(arena,0x5a,ARENA);memcpy(arena,data,7168);memcpy((char *)arena+WEIGHT_OFFSET,data+7168,172032);
        OK(gpgpuManagedRegister(d,arena,ARENA));
        gpgpu_managed_stats migration={0},initial;OK(gpgpuManagedQuery(d,&initial));CHECK(!initial.resident_pages);
        uint64_t retry_before=stat("userptr_retries");
        uint64_t setup=ns();if(mode==PRIVATE_RESIDENCY)OK(gpgpuManagedPrefetch(d,arena,ARENA,GPGPU_MANAGED_PRIVATE,16,&migration));setup=ns()-setup;
        unsigned rows=mode==SYSTEM_SINGLE_ROW?1:2;uint64_t before=stat("fault_received"),pages=stat("start_prepare_pages"),prep_ns=stat("start_prepare_ns"),priv=stat("private_pte_installs");
        uint64_t started=ns();gpgpu_job j=launch(d,code,arena,rows,mode);OK(gpgpuWait(d,j,UINT64_MAX));uint64_t elapsed=ns()-started;
        uint64_t faults=stat("fault_received")-before,prepared_pages=stat("start_prepare_pages")-pages,ptes=stat("private_pte_installs")-priv,preparation=stat("start_prepare_ns")-prep_ns;
        CHECK(!stat("userptr_pins")&&!stat("userptr_dma_maps")&&!stat("userptr_private_refs"));
        if(mode==SYSTEM_DEMAND){cold=faults;CHECK(cold>=16);}
        if(mode==SYSTEM_PREPARED){prepared=faults;CHECK(prepared_pages==46&&prepared*2<=cold);}
        if(mode==PRIVATE_PREPARED)CHECK(prepared_pages==46&&faults*2<=cold);
        if(mode==PRIVATE_DEMAND||mode==PRIVATE_RESIDENCY||mode==PRIVATE_PREPARED)CHECK(ptes>0);
        if(mode==SYSTEM_SINGLE_ROW){once=faults;CHECK(once>=16&&cold==once+1);}
        /* CPU仅在Wait确认撤根/归还引用后读取C；PRIVATE页在这里真实fault回迁。 */
        gpgpu_managed_stats before_cpu,after_cpu;OK(gpgpuManagedQuery(d,&before_cpu));uint64_t cpu_started=ns();
        check_output((float *)((char *)arena+OUTPUT_OFFSET),gold,rows);
        for(unsigned i=rows*48*4;i<P;i++)CHECK(*((uint8_t *)arena+OUTPUT_OFFSET+i)==0x5a);
        OK(gpgpuManagedQuery(d,&after_cpu));uint64_t cpu_ns=ns()-cpu_started;
        if(mode==PRIVATE_DEMAND||mode==PRIVATE_RESIDENCY||mode==PRIVATE_PREPARED)CHECK(after_cpu.d2h_bytes>before_cpu.d2h_bytes);
        printf("5B56_MANAGED mode=%u m=%u faults=%llu prepared=%llu prep_ns=%llu private_ptes=%llu setup_ns=%llu elapsed_ns=%llu cpu_ns=%llu h2d=%llu d2h=%llu peak_pin=%llu retries=%llu PASS\n",mode,rows,(unsigned long long)faults,(unsigned long long)prepared_pages,(unsigned long long)preparation,(unsigned long long)ptes,(unsigned long long)setup,(unsigned long long)elapsed,(unsigned long long)cpu_ns,(unsigned long long)(after_cpu.h2d_bytes-initial.h2d_bytes),(unsigned long long)(after_cpu.d2h_bytes-initial.d2h_bytes),(unsigned long long)stat("peak_userptr_pins"),(unsigned long long)(stat("userptr_retries")-retry_before));
        if(mode==PRIVATE_DEMAND){
            /* C已因CPU验证回迁，A/W仍PRIVATE。新job必须重新装PTE；
             * 不要求0迁移/0fault，也不隐藏C的首次访问。 */
            before=stat("fault_received");j=launch(d,code,arena,2,1);OK(gpgpuWait(d,j,UINT64_MAX));
            CHECK(stat("fault_received")-before>=16);check_output((float *)((char *)arena+OUTPUT_OFFSET),gold,2);
            printf("5B56_CROSS_JOB faults=%llu PASS\n",(unsigned long long)(stat("fault_received")-before));
        }
        /* 确认未写坏真实输入与权重；读取也会回迁剩余PRIVATE页。 */
        CHECK(!memcmp(arena,data,7168)&&!memcmp((char *)arena+WEIGHT_OFFSET,data+7168,172032));
        /* primary行只计首次计算及C回迁；这里另计A/W完整CPU核对后的迁移。
         * mode1还包含明确标记的第二任务，不能拿它和单任务mode比吞吐。
         * peak_pin是整个独占guest自probe以来高水位，不冒称每个mode都pin了46页。 */
        gpgpu_managed_stats final;OK(gpgpuManagedQuery(d,&final));
        OK(gpgpuManagedUnregister(d));CHECK(!munmap(arena,ARENA));
        /* GPU租期引用为0不等于CPU PTE已经不在PRIVATE；二者是不同生命周期。
         * A/W/C回读后栈页仍可能驻留，munmap必须释放它，不能只查pin/map数。 */
        gpgpu_managed_stats released;OK(gpgpuManagedQuery(d,&released));CHECK(!released.resident_pages);
        printf("5B56_RESIDENCY mode=%u resident=0 PASS\n",mode);
        gpgpuFree(code);gpgpuClose(d);
        printf("5B56_MANAGED_FINAL mode=%u jobs=%u lifecycle_ns=%llu h2d=%llu d2h=%llu PASS\n",mode,mode==PRIVATE_DEMAND?2:1,
            (unsigned long long)(ns()-mode_started),(unsigned long long)(final.h2d_bytes-initial.h2d_bytes),(unsigned long long)(final.d2h_bytes-initial.d2h_bytes));
    }
    CHECK(prepared*2<=cold&&once+1==cold);free(data);
    puts("5B56_MANAGED_TOTAL=PASS modes=6 cross_job=1 real_projection=layer0.Q_pre_bias pages=46");return 0;
}

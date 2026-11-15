// SPDX-License-Identifier: MIT
/* 4A/4B复审新增真实guest门禁。三个地址域仍由公开接口表达：
 * runtime用CPU指针，原始KMD测试用GPUVA，显式MIGRATE只接受本进程低VA。
 * 调试门闩只控制时序，不修改设备结果；所有加一都由真实RV32指令执行。 */
#include "gpgpu-test.h"
#include "gpgpu.h"
#include <time.h>
#define DEBUG_ROOT "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/"
#define FAST_PATH "/sys/module/gpgpu_accel/parameters/private_resident_fastpath"
#define P 4096U
#define OK(x) do { gpgpu_status s_=(x); if(s_!=GPGPU_STATUS_OK) { \
    fprintf(stderr,"复审第%d行 %s: %s\n",__LINE__,#x,gpgpuStatusString(s_)); exit(1); } } while(0)
/* lw指针；lw数据；addi +1；sw回原地址；ebreak。重放前缀会使CPU校验多加。 */
static const uint32_t add_one[]={0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073};
static long counter(const char *name)
{
    FILE *f=fopen(DEBUG_ROOT "stats","r"); char line[256],key[80]; long v,out=-1; REQUIRE(f);
    while(fgets(line,sizeof(line),f))
        if(sscanf(line,"%79s %ld",key,&v)==2&&!strcmp(key,name)) out=v;
    REQUIRE(!ferror(f)); fclose(f); REQUIRE(out>=0); return out;
}
static void text(const char *path,const char *value)
{
    int fd=open(path,O_WRONLY|O_CLOEXEC); REQUIRE(fd>=0);
    REQUIRE(write(fd,value,strlen(value))==(ssize_t)strlen(value)); close(fd);
}
/* 只在四项功能题捕获内存trace；A/B计时前关闭，避免把日志成本当优化成本。
 * trace中不包含DMA/PFN；默认tracefs仅root可读，本程序也只在独占验收guest执行。 */
static void trace_begin(void)
{
    text("/sys/kernel/tracing/tracing_on","0");
    text("/sys/kernel/tracing/events/gpgpu_accel/gpgpu_accel_memory/enable","0");
    /* 两个vCPU间使用global时钟，不能用不同CPU的local时间误判撤销顺序。 */
    text("/sys/kernel/tracing/trace_clock","global");
    text("/sys/kernel/tracing/trace","\n");
    text("/sys/kernel/tracing/events/gpgpu_accel/gpgpu_accel_memory/enable","1");
    text("/sys/kernel/tracing/tracing_on","1");
}
static void trace_end(void)
{
    text("/sys/kernel/tracing/events/gpgpu_accel/gpgpu_accel_memory/enable","0");
    text("/sys/kernel/tracing/tracing_on","0");
    FILE *f=fopen("/sys/kernel/tracing/trace","r"); REQUIRE(f);
    char line[512]; size_t total=0; puts("4AB_TRACE_BEGIN");
    while(fgets(line,sizeof(line),f)) { total+=strlen(line); REQUIRE(total<=1024*1024); fputs(line,stdout); }
    REQUIRE(!ferror(f)); fclose(f); puts("4AB_TRACE_END");
}
static uint64_t ns(clockid_t id)
{
    struct timespec t; REQUIRE(!clock_gettime(id,&t));
    return (uint64_t)t.tv_sec*1000000000ULL+t.tv_nsec;
}
static void pause_ms(unsigned ms)
{
    struct timespec t={.tv_sec=ms/1000,.tv_nsec=(ms%1000)*1000000UL};
    while(nanosleep(&t,&t)) REQUIRE(errno==EINTR);
}
static void clean(void)
{
    REQUIRE(!counter("userptr_private_refs"));
    REQUIRE(!counter("userptr_pins")&&!counter("userptr_dma_maps"));
}
static gpgpu_buffer *upload(gpgpu_device *d)
{
    gpgpu_buffer *code; gpgpu_job job;
    OK(gpgpuMalloc(d,sizeof(add_one),&code));
    OK(gpgpuMemcpyH2D(code,0,add_one,sizeof(add_one),&job)); OK(gpgpuWait(d,job,UINT64_MAX));
    return code;
}
static void launch(gpgpu_device *d,gpgpu_buffer *code,uint32_t *p)
{
    uint64_t args[8]={(uintptr_t)p}; gpgpu_job job;
    gpgpu_launch_info info={.kernel=code,.grid={1,1,1},.block={1,1,1}};
    OK(gpgpuLaunchManagedPrivate(d,&info,args,1,&job)); OK(gpgpuWait(d,job,UINT64_MAX));
}
static void policy_cooldown(unsigned ms)
{
    int fd=open("/dev/accel/accel0",O_RDWR|O_CLOEXEC); REQUIRE(fd>=0);
    struct drm_gpgpu_migrate_policy a={INIT(a),.op=GPGPU_POLICY_CONFIG,
        .high_percent=90,.low_percent=75,.scan_limit=128,.prefetch_pages=4,.cooldown_ms=ms};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE_POLICY,&a)); close(fd);
}
static void runtime_paths(void)
{
    gpgpu_device *d; uint32_t *p; gpgpu_managed_stats before,after,result;
    OK(gpgpuOpen(&d)); OK(gpgpuManagedAlloc(d,P,(void **)&p));
    gpgpu_buffer *code=upload(d); *p=41;
    pause_ms(120); OK(gpgpuManagedPrefetch(d,p,P,GPGPU_MANAGED_PRIVATE,1,&result));
    REQUIRE(result.private_pages==1);
    long attempts=counter("private_fault_attempts"),ptes=counter("private_pte_installs");
    OK(gpgpuManagedQuery(d,&before)); launch(d,code,p); clean();
    REQUIRE(counter("private_fault_attempts")==attempts&&counter("private_pte_installs")>ptes);
    OK(gpgpuManagedQuery(d,&after)); REQUIRE(after.h2d_bytes==before.h2d_bytes);
    /* 第一次CPU访问前调用公开SYSTEM预取，必须真正D2H，不能由测试直接读触发回迁
     * 再冒称API有效。结果为42、驻留为0且复制量增加一页，共同证明接口生效。 */
    OK(gpgpuManagedPrefetch(d,p,P,GPGPU_MANAGED_SYSTEM,1,&result));
    REQUIRE(result.processed_pages==1&&result.system_pages==1&&!result.failed_pages);
    REQUIRE(result.d2h_bytes==after.d2h_bytes+P&&*p==42);
    puts("4AB_REVIEW 01 PASS resident PRIVATE bypass and public SYSTEM prefetch performs D2H");
    *p=43; pause_ms(120); attempts=counter("private_fault_attempts");
    OK(gpgpuManagedQuery(d,&before)); launch(d,code,p); clean();
    OK(gpgpuManagedQuery(d,&after));
    REQUIRE(counter("private_fault_attempts")==attempts+1&&after.h2d_bytes==before.h2d_bytes+P);
    REQUIRE(*p==44);
    /* 拉长冷却只为确定性证明真实SYSTEM fallback和DMA unmap trace，避免依赖
     * KASAN/慢TCG恰好在100ms内完成。结束恢复默认，不混入后面的性能A/B。 */
    policy_cooldown(10000); OK(gpgpuManagedQuery(d,&before)); launch(d,code,p);
    OK(gpgpuManagedQuery(d,&after)); REQUIRE(after.h2d_bytes==before.h2d_bytes&&*p==45);
    policy_cooldown(100);
    puts("4AB_REVIEW 02 PASS cold migration revalidates HMM and SYSTEM fallback unmaps before unpin");
    OK(gpgpuManagedFree(d,p)); gpgpuFree(code); gpgpuClose(d);
}

struct fixture { int fd; struct bo code; uint32_t *p,*spare; uint32_t handle; };
static uint32_t *area(void)
{
    uint32_t *p=mmap(NULL,P,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(p!=MAP_FAILED); if(madvise(p,P,MADV_NOHUGEPAGE)) REQUIRE(errno==EINVAL); return p;
}
static void move_private(int fd,void *p)
{
    struct drm_gpgpu_migrate_page result={0};
    struct drm_gpgpu_migrate m={INIT(m),.op=GPGPU_MIGRATE_TO_VRAM,
        .count=1,.cpu_va=(uintptr_t)p,.results_ptr=(uintptr_t)&result};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&m)); REQUIRE(!result.status&&result.state==GPGPU_PAGE_GPU);
}
static uint64_t h2d(int fd)
{
    struct drm_gpgpu_migrate q={INIT(q),.op=GPGPU_MIGRATE_QUERY};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&q)); return q.h2d_bytes;
}
static struct fixture setup(bool resident)
{
    struct fixture f={.fd=open("/dev/accel/accel0",O_RDWR|O_CLOEXEC)}; REQUIRE(f.fd>=0);
    f.p=area(); f.spare=area(); *f.p=9; *f.spare=123;
    struct drm_gpgpu_userptr_register reg={INIT(reg),.cpu_va=(uintptr_t)f.p,.bytes=P,.perms=RW};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&reg)); f.handle=reg.handle;
    if(resident) move_private(f.fd,f.p);
    f.code=create(f.fd,P); cpu(f.fd,f.code,false); memcpy(f.code.map,add_one,sizeof(add_one));
    *(uint64_t *)(f.code.map+256)=(uintptr_t)f.p; cpu(f.fd,f.code,true);
    struct drm_gpgpu_bind_op op=mapping(f.code,0x80000000ULL,RW|GPGPU_ACCEL_PERM_EXEC); bind_wait(f.fd,&op,1);
    return f;
}
static uint32_t submit(struct fixture f)
{
    uint32_t sync=sync_new(f.fd);
    struct drm_gpgpu_submit s={INIT(s),.flags=GPGPU_SUBMIT_MANAGED|GPGPU_SUBMIT_PRIVATE,
        .kernel_gpuva=0x80000000,.args_gpuva=0x80000100,.args_bytes=64,
        .grid={1,1,1},.block={1,1,1},.userptr_handle=f.handle,.out_syncobj=sync};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&s)); return sync;
}
static void teardown(struct fixture f)
{
    clean(); REQUIRE(!munmap(f.p,P)&&!munmap(f.spare,P));
    REQUIRE(!munmap(f.code.map,f.code.bytes)); close(f.fd);
}
static void races(void)
{
    struct fixture f=setup(true); text(DEBUG_ROOT "control","fault_gate 2");
    long retries=counter("userptr_retries"); uint32_t sync=submit(f); bool reached=false;
    for(unsigned i=0;i<1000;i++) {
        if(counter("fault_gate_reached")==2) { reached=true; break; } pause_ms(1);
    }
    REQUIRE(reached&&!counter("userptr_private_refs"));
    /* HMM已返回PRIVATE PFN，但还没有get_page。CPU先回迁原页，再让另一个VA
     * 迁入复用空槽。若worker只相信旧PFN、不复查notifier代次，就会把spare加到124。 */
    REQUIRE(*f.p==9); move_private(f.fd,f.spare); text(DEBUG_ROOT "control","fault_gate 0");
    REQUIRE(!wait_sync(f.fd,sync)); REQUIRE(*f.spare==123&&*f.p==10);
    REQUIRE(counter("userptr_retries")>retries); teardown(f);
    puts("4AB_REVIEW 03 PASS CPU return and PRIVATE slot reuse invalidate pre-install HMM snapshot");
    f=setup(false); cpu(f.fd,f.code,false);
    /* 直接sw，不先load：第一个managed访存就是写，避免合法读取先迁入掩盖检查次序。 */
    const uint32_t write_first[]={0x00052283,0x00200313,0x0062a023,0x00100073};
    memcpy(f.code.map,write_first,sizeof(write_first)); cpu(f.fd,f.code,true);
    REQUIRE(!mprotect(f.p,P,PROT_READ)); uint64_t bytes=h2d(f.fd);
    long attempts=counter("private_fault_attempts"); sync=submit(f);
    REQUIRE(wait_sync(f.fd,sync)<0); REQUIRE(h2d(f.fd)==bytes&&counter("private_fault_attempts")==attempts);
    REQUIRE(*f.p==9); teardown(f);
    puts("4AB_REVIEW 04 PASS VMA write denial precedes migration preparation and data copy");
}
static void benchmark(bool diagnostic)
{
    if(diagnostic) { puts("4AB_REVIEW_PERF_MODE=diagnostic-skip"); return; }
    gpgpu_device *d; uint32_t *p; gpgpu_managed_stats result,before,after;
    OK(gpgpuOpen(&d)); OK(gpgpuManagedAlloc(d,P,(void **)&p)); gpgpu_buffer *code=upload(d); *p=7;
    pause_ms(120); OK(gpgpuManagedPrefetch(d,p,P,GPGPU_MANAGED_PRIVATE,1,&result)); REQUIRE(result.private_pages==1);
    /* 两种策略共享同一个实际PRIVATE页，轮间不CPU读。无新H2D/D2H，唯一自变量
     * 是是否重复执行幂等迁移准备；计时包含全部16次API提交/等待，不摘最佳一轮。 */
    for(unsigned fast=0;fast<2;fast++) for(unsigned round=0;round<3;round++) {
        text(FAST_PATH,fast?"1":"0"); long attempts=counter("private_fault_attempts");
        OK(gpgpuManagedQuery(d,&before)); uint64_t wall=ns(CLOCK_MONOTONIC),cpu_ns=ns(CLOCK_PROCESS_CPUTIME_ID);
        for(unsigned j=0;j<16;j++) launch(d,code,p);
        cpu_ns=ns(CLOCK_PROCESS_CPUTIME_ID)-cpu_ns; wall=ns(CLOCK_MONOTONIC)-wall;
        OK(gpgpuManagedQuery(d,&after)); clean();
        REQUIRE(after.h2d_bytes==before.h2d_bytes&&after.d2h_bytes==before.d2h_bytes);
        long tried=counter("private_fault_attempts")-attempts; REQUIRE(tried==(fast?0:16));
        printf("4AB_REVIEW_PERF fast=%u round=%u jobs=16 wall_ns=%llu cpu_ns=%llu attempts=%ld h2d=0 d2h=0 refs=0\n",
            fast,round,(unsigned long long)wall,(unsigned long long)cpu_ns,tried);
    }
    text(FAST_PATH,"1"); REQUIRE(*p==7+96); OK(gpgpuManagedFree(d,p)); gpgpuFree(code); gpgpuClose(d);
    puts("4AB_REVIEW_PERF_TOTAL=6 PASS");
}
int main(int argc,char **argv)
{
    bool diagnostic=argc==2&&!strcmp(argv[1],"--diagnostic");
    REQUIRE(argc==1||diagnostic); text(FAST_PATH,"1"); trace_begin(); runtime_paths(); races(); trace_end(); benchmark(diagnostic);
    clean(); puts("4AB_REVIEW_TOTAL=4 PASS"); return 0;
}

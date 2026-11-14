// SPDX-License-Identifier: MIT
/* 4B-3/4真实guest：小配额便于反复造成压力，数据量可超过配额4倍。
 * 冷热来自设备XOR/真实访问位图，不用CPU写一个“热页”标志冒充硬件观察。
 * 生命周期用sysfs门闩/pipe建立确定先后，不靠sleep猜CPU是否已经进入回调。
 */
#include "gpgpu-test.h"
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <glob.h>

#define P 4096U
#define W (P/4)
#define PARAM "/sys/module/gpgpu_accel/parameters/"
static int fd;
static unsigned cases;
static struct drm_gpgpu_migrate_page pages[64];
struct area { uint32_t *base, *data; unsigned n; uint32_t seed; };

static void pass(const char *name) { printf("4B34 %02u PASS %s\n",++cases,name); fflush(stdout); }
static int open_gpu(void)
{
    /* 本门禁只有一个PCI设备，但旧隔离pgmap仍持DRM引用时minor0不会复用，
     * 新probe可能是accel1。必须发现当前节点，不能误判成驱动没有上线。 */
    glob_t nodes={0};
    REQUIRE(!glob("/dev/accel/accel*",0,NULL,&nodes)); REQUIRE(nodes.gl_pathc==1);
    int f=open(nodes.gl_pathv[0],O_RDWR|O_CLOEXEC);globfree(&nodes);REQUIRE(f>=0);return f;
}
static uint32_t word(struct area a,unsigned i) { return a.seed ^ (i*0x140913U); }
static struct area allocate(unsigned n,uint32_t seed)
{
    uint32_t *p=mmap(NULL,(size_t)(n+2)*P,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(p!=MAP_FAILED); REQUIRE(!madvise(p,(size_t)(n+2)*P,MADV_NOHUGEPAGE));
    struct area a={p,p+W,n,seed};
    for(unsigned i=0;i<(n+2)*W;i++)p[i]=word(a,i);
    return a;
}
/* mask只修改前hot页word17，guard和其余每个word必须保持CPU reference。 */
static void check(struct area a,unsigned hot)
{
    for(unsigned i=0;i<(a.n+2)*W;i++) {
        uint32_t expected=word(a,i);
        if(i/W>0&&i/W<=hot&&i%W==17)expected^=0xa5;
        REQUIRE(a.base[i]==expected);
    }
}
static void release(struct area a) { REQUIRE(!munmap(a.base,(size_t)(a.n+2)*P)); }
static struct drm_gpgpu_migrate migrate(unsigned op,void *va,unsigned n,bool soft)
{
    struct drm_gpgpu_migrate a={INIT(a),.op=op,.count=n,.cpu_va=(uintptr_t)va,
        .flags=soft?GPGPU_MIGRATE_ALLOW_SYSTEM:0,.results_ptr=n?(uintptr_t)pages:0};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&a)); return a;
}
static struct drm_gpgpu_migrate_policy policy(void)
{
    struct drm_gpgpu_migrate_policy a={INIT(a)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE_POLICY,&a)); return a;
}
static void configure(unsigned high,unsigned low,unsigned scan,unsigned window,unsigned cooldown)
{
    struct drm_gpgpu_migrate_policy a={INIT(a),.op=GPGPU_POLICY_CONFIG,.high_percent=high,
        .low_percent=low,.scan_limit=scan,.prefetch_pages=window,.cooldown_ms=cooldown};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE_POLICY,&a));
}
static void inject(unsigned code,unsigned value)
{
    struct drm_gpgpu_migrate_policy a={INIT(a),.op=GPGPU_POLICY_INJECT,.inject=code,.inject_arg=value};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE_POLICY,&a));
}
static void device_xor(void *va,uint64_t generation)
{
    struct drm_gpgpu_migrate a={INIT(a),.op=GPGPU_MIGRATE_XOR32,.count=1,.cpu_va=(uintptr_t)va,
        .generation=generation,.word_offset=17*4,.value=0xa5,.results_ptr=(uintptr_t)pages};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&a)); REQUIRE(!pages[0].status);
}
static void all_gpu(unsigned n) { for(unsigned i=0;i<n;i++)REQUIRE(!pages[i].status&&pages[i].state==GPGPU_PAGE_GPU); }
static void write_text(const char *path,const char *s)
{
    int f=open(path,O_WRONLY|O_CLOEXEC); REQUIRE(f>=0);
    REQUIRE(write(f,s,strlen(s))==(ssize_t)strlen(s)); close(f);
}
static unsigned read_number(const char *path)
{
    char buf[64]; int f=open(path,O_RDONLY|O_CLOEXEC); REQUIRE(f>=0);
    ssize_t n=read(f,buf,sizeof(buf)-1); REQUIRE(n>0); buf[n]=0;close(f);return strtoul(buf,NULL,0);
}
static void wait_number(const char *path,unsigned old,bool different)
{
    for(unsigned i=0;i<1000;i++) {
        unsigned now=read_number(path);
        if(different?now!=old:now==old)return;
        usleep(1000);
    }
    REQUIRE(false);
}
static void join(pid_t child,bool sigbus)
{
    int status; REQUIRE(waitpid(child,&status,0)==child);
    if(sigbus) REQUIRE(WIFSIGNALED(status)&&WTERMSIG(status)==SIGBUS);
    else REQUIRE(WIFEXITED(status)&&!WEXITSTATUS(status));
}
static void wait_clean(void)
{
    for(unsigned i=0;i<2000;i++) {
        struct drm_gpgpu_migrate_policy q=policy();
        if(!q.resident&&!q.quarantined&&q.pools==1)return;
        usleep(1000);
    }
    REQUIRE(false);
}
struct reader { uint32_t *address; uint32_t expected; };
static void *read_one(void *arg)
{
    struct reader *r=arg;
    volatile uint32_t value=*r->address; REQUIRE(value==r->expected); return NULL;
}
static void *unbind_device(void *unused)
{
    (void)unused; write_text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0"); return NULL;
}
int main(int argc,char **argv)
{
    alarm(300);fd=open_gpu();
    if(argc>1) { (void)argv; wait_clean(); close(fd);puts("4B34_RELOAD_CHECK=PASS");return 0; }
    struct drm_gpgpu_query caps={INIT(caps)}; REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_QUERY,&caps));
    REQUIRE(caps.accel_caps&GPGPU_ACCEL_CAP_PRIVATE_POLICY);
    struct drm_gpgpu_migrate_policy q=policy(); REQUIRE(q.pools==1&&!q.resident&&!q.quarantined&&q.emergency_pages==64);
    pass("explicit tracking capability, small real VRAM quota and reserved RAM");

    struct drm_gpgpu_migrate_policy bad={INIT(bad),.op=GPGPU_POLICY_CONFIG,.high_percent=75,.low_percent=90,.scan_limit=1,.prefetch_pages=4};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE_POLICY,&bad)==-1&&errno==EINVAL);
    bad=(struct drm_gpgpu_migrate_policy){INIT(bad),.reserved=1};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE_POLICY,&bad)==-1&&errno==EINVAL);
    pass("policy bounds and reserved fields rejected before state changes");

    configure(90,50,128,16,0);
    struct area a=allocate(96,0x11335577);
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data,48,false); all_gpu(48);
    q=policy(); REQUIRE(!q.sampled); pass("H2D admissions do not fabricate device hotness");
    uint64_t generations[8];for(unsigned i=0;i<8;i++)generations[i]=pages[i].generation;
    for(unsigned i=0;i<8;i++)device_xor(a.data+i*W,generations[i]);
    q=policy(); REQUIRE(q.sampled==8); uint64_t sampled=q.sampled;
    REQUIRE(policy().sampled==sampled); pass("device RMW hot bits sampled once with atomic clear");
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data+48*W,24,true);
    q=policy(); REQUIRE(q.evicted>=16&&q.resident<=57);
    migrate(GPGPU_MIGRATE_INSPECT,a.data,32,false);
    for(unsigned i=0;i<8;i++)REQUIRE(pages[i].state==GPGPU_PAGE_GPU);
    for(unsigned i=8;i<24;i++)REQUIRE(pages[i].state==GPGPU_PAGE_CPU);
    pass("sampled hot pages survive while colder pages are actually copied to RAM");

    configure(90,25,1,16,0); q=policy();uint64_t scanned=q.scanned,fallback=q.fallback;
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data+80*W,16,true);
    q=policy(); REQUIRE(q.scanned-scanned<=1&&q.fallback>fallback);
    /* SYSTEM fallback还要能被真正GPU访问：沿用DEMAND COPY授权/页表/IRQ，
     * 混合PRIVATE页先由HMM回迁。没有用CPU memcpy代替这次设备数据搬运。 */
    struct drm_gpgpu_userptr_register up={INIT(up),.cpu_va=(uintptr_t)(a.data+80*W),.bytes=16*P,.perms=RW};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&up));
    struct bo mirror=create(fd,16*P);struct drm_gpgpu_bind_op bind=mapping(mirror,0x90000000ULL,RW);
    bind_wait(fd,&bind,1);
    struct drm_gpgpu_userptr_copy copy={INIT(copy),.flags=GPGPU_USERPTR_COPY_DEMAND,.handle=up.handle,
        .direction=GPGPU_USERPTR_TO_GPUVA,.gpuva=0x90000000ULL,.bytes=16*P};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_USERPTR_COPY,&copy));cpu(fd,mirror,false);
    for(unsigned i=0;i<16*W;i++)REQUIRE(((uint32_t *)mirror.map)[i]==word(a,i+81*W));
    cpu(fd,mirror,true);bind=(struct drm_gpgpu_bind_op){.gpuva=0x90000000ULL,.bytes=16*P,.op=GPGPU_ACCEL_BIND_UNMAP};
    bind_wait(fd,&bind,1);destroy(fd,mirror);
    struct drm_gpgpu_userptr_unregister un={INIT(un),.handle=up.handle};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_USERPTR_UNREGISTER,&un));
    check(a,8);release(a);wait_clean(); pass("scan budget bounds pressure, SYSTEM fallback remains usable by real GPU demand COPY");

    /* 四倍工作集逐批访问，真正淘汰/回迁；最后每个word都校验，不能只看resident。 */
    configure(90,50,128,16,0);a=allocate(256,0x22446688);q=policy();uint64_t evicted=q.evicted;
    struct drm_gpgpu_migrate traffic=migrate(GPGPU_MIGRATE_QUERY,NULL,0,false);
    for(unsigned i=0;i<a.n;i+=16) {
        migrate(GPGPU_MIGRATE_TO_VRAM,a.data+i*W,16,true);
        for(unsigned j=0;j<16;j++)REQUIRE(!pages[j].status);
    }
    q=policy(); REQUIRE(q.evicted>evicted&&q.resident<=57);
    struct drm_gpgpu_migrate pressure=migrate(GPGPU_MIGRATE_QUERY,NULL,0,false);
    printf("4B34_PRESSURE pages=256 quota=64 high=90 low=50 resident=%llu evicted=%llu h2d=%llu d2h=%llu\n",
        (unsigned long long)q.resident,(unsigned long long)(q.evicted-evicted),
        (unsigned long long)(pressure.h2d_bytes-traffic.h2d_bytes),
        (unsigned long long)(pressure.d2h_bytes-traffic.d2h_bytes));
    check(a,0);release(a);wait_clean();pass("4x quota working set preserves data under repeated sampled-LRU eviction");

    a=allocate(65,0x33445599);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,64,false);all_gpu(64);
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data+64*W,1,false);REQUIRE(pages[0].status==-ENOSPC);
    check(a,0);release(a);pass("strict old request retains ENOSPC semantics instead of silently evicting");

    const unsigned windows[]={1,4,16};
    for(unsigned k=0;k<3;k++) {
      const unsigned failures[]={GPGPU_MIGRATE_FAIL_MAP,GPGPU_MIGRATE_FAIL_COPY,GPGPU_MIGRATE_FAIL_COMMIT};
      for(unsigned j=0;j<3;j++) {
        configure(100,50,128,windows[k],0);a=allocate(16,0x44556600+k);
        struct drm_gpgpu_migrate f={INIT(f),.op=GPGPU_MIGRATE_INJECT,.word_offset=1,.value=failures[j]};
        REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&f));
        struct drm_gpgpu_migrate r=migrate(GPGPU_MIGRATE_TO_VRAM,a.data,16,true);
        REQUIRE(r.migrated==15&&pages[1].state==GPGPU_PAGE_CPU&&!pages[1].status);
        check(a,0);release(a);
      }
    }
    pass("1/4/16 bounded prefetch keeps required page, optional map/copy/commit failure falls back");

    configure(100,50,128,4,10000);a=allocate(4,0x55667700);
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data,4,false);all_gpu(4);check(a,0);
    struct drm_gpgpu_migrate before=migrate(GPGPU_MIGRATE_QUERY,NULL,0,false);
    q=policy();uint64_t skipped=q.bounce_skips;
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data,4,true);
    for(unsigned i=0;i<4;i++)REQUIRE(!pages[i].status&&pages[i].state==GPGPU_PAGE_CPU);
    REQUIRE(policy().bounce_skips>=skipped+4);
    REQUIRE(migrate(GPGPU_MIGRATE_QUERY,NULL,0,false).h2d_bytes==before.h2d_bytes);
    configure(100,50,128,4,0);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,4,true);all_gpu(4);
    printf("4B34_BOUNCE pages=4 cooldown_h2d=0 disabled_h2d=%llu\n",
        (unsigned long long)(migrate(GPGPU_MIGRATE_QUERY,NULL,0,false).h2d_bytes-before.h2d_bytes));
    check(a,0);release(a);pass("short CPU-GPU ping-pong stays SYSTEM without permanent pin or extra H2D");

    a=allocate(64,0x66778800);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,64,false);all_gpu(64);
    inject(GPGPU_POLICY_REPLENISH_OOM,1);check(a,0);REQUIRE(!policy().emergency_pages);
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data,16,true);
    for(unsigned i=0;i<16;i++)REQUIRE(!pages[i].status&&pages[i].state==GPGPU_PAGE_CPU);
    migrate(GPGPU_MIGRATE_TO_VRAM,a.data,1,false);REQUIRE(pages[0].status==-ENOSPC);
    inject(GPGPU_POLICY_REPLENISH_OOM,0);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,16,false);all_gpu(16);
    check(a,0);release(a);pass("allocator failure cannot consume CPU return reserve, later admissions backpressure safely");

    close(fd);pid_t child=fork();REQUIRE(child>=0);
    if(!child) {
        fd=open_gpu();struct area c=allocate(1,0x77889900);migrate(GPGPU_MIGRATE_TO_VRAM,c.data,1,false);
        inject(GPGPU_POLICY_D2H_ONCE,1);volatile uint32_t v=c.data[0];(void)v;_exit(1);
    }
    join(child,true);fd=open_gpu();wait_clean();REQUIRE(policy().copy_errors>0);
    pass("real CPU-return DMA error gives SIGBUS, process exit releases private folio");

    /* 门闩置于CPU回调gate外，观察reached后再reset；全局复位不能清仍驻留VRAM。 */
    a=allocate(1,0x88990011);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,1,false);
    struct reader reader={a.data,word(a,W)};pthread_t cpu_thread;
    write_text(PARAM "migration_fault_gate","1");REQUIRE(!pthread_create(&cpu_thread,NULL,read_one,&reader));
    wait_number(PARAM "migration_fault_reached",1,false);
    int control=open("/sys/kernel/debug/accel/0000:00:04.0/gpgpu/control",O_WRONLY|O_CLOEXEC);REQUIRE(control>=0);
    REQUIRE(write(control,"full_reset",10)==-1&&errno==EBUSY);
    REQUIRE(write(control,"engine_reset",12)==12);close(control);
    write_text(PARAM "migration_fault_gate","0");REQUIRE(!pthread_join(cpu_thread,NULL));check(a,0);release(a);
    close(fd);fd=open_gpu();pass("held CPU fault races full/engine reset without losing private data");

    a=allocate(1,0x99001122);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,1,false);reader=(struct reader){a.data,word(a,W)};
    write_text(PARAM "migration_fault_gate","1");REQUIRE(!pthread_create(&cpu_thread,NULL,read_one,&reader));
    wait_number(PARAM "migration_fault_reached",1,false);unsigned stops=read_number(PARAM "migration_stop_reached");
    pthread_t remove_thread;REQUIRE(!pthread_create(&remove_thread,NULL,unbind_device,NULL));
    wait_number(PARAM "migration_stop_reached",stops,true);
    write_text(PARAM "migration_fault_gate","0");REQUIRE(!pthread_join(cpu_thread,NULL));REQUIRE(!pthread_join(remove_thread,NULL));
    check(a,0);release(a);close(fd);write_text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");fd=open_gpu();wait_clean();
    pass("deterministic CPU fault versus unbind progresses before BAR and pgmap teardown");

    a=allocate(8,0xaa112233);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,8,false);all_gpu(8);close(fd);
    check(a,0);release(a);fd=open_gpu();wait_clean();pass("private pages outlive final device file and return using reserved targets");

    /* 子进程先报告驻留，再SIGKILL。父进程不持其VMA，页最后归还必须释放引用。 */
    int pipefd[2];REQUIRE(!pipe(pipefd));child=fork();REQUIRE(child>=0);
    if(!child) {
        close(pipefd[0]);close(fd);fd=open_gpu();struct area c=allocate(16,0xbb223344);
        migrate(GPGPU_MIGRATE_TO_VRAM,c.data,16,false);all_gpu(16);char b=1;REQUIRE(write(pipefd[1],&b,1)==1);
        for(;;)pause();
    }
    close(pipefd[1]);char b;REQUIRE(read(pipefd[0],&b,1)==1);close(pipefd[0]);REQUIRE(policy().resident==16);
    REQUIRE(!kill(child,SIGKILL));int status;REQUIRE(waitpid(child,&status,0)==child&&WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL);
    wait_clean();pass("SIGKILL of resident owner releases MM, module residency and all slots");

    /* 永久失败是显式注入的模型故障，不等同物理热拔。解绑隔离旧pgmap；
     * 新设备上线仍显示旧隔离资源，最后旧VMA销毁才允许回收，而不是提前free。 */
    a=allocate(1,0xcc334455);migrate(GPGPU_MIGRATE_TO_VRAM,a.data,1,false);all_gpu(1);
    inject(GPGPU_POLICY_D2H_STICKY,1);close(fd);write_text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    write_text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");fd=open_gpu();q=policy();REQUIRE(q.quarantined==1&&q.pools==2);
    close(fd);REQUIRE(system("rmmod gpgpu_accel >/dev/null 2>&1")!=0);fd=open_gpu();
    child=fork();REQUIRE(child>=0);
    if(!child){volatile uint32_t v=a.data[0];(void)v;_exit(1);}
    join(child,true);release(a);wait_clean();pass("persistent DMA failure quarantines old pgmap, SIGBUS and last-VMA cleanup are real");

    /* 并发4个mm在4倍总工作量下反复预取/CPU读；不同seed检测跨进程旧槽泄露。 */
    configure(90,50,128,4,0);pid_t children[4];
    for(unsigned k=0;k<4;k++) {
        children[k]=fork();REQUIRE(children[k]>=0);
        if(!children[k]) {
            close(fd);fd=open_gpu();struct area c=allocate(64,0xdd000000+k);
            for(unsigned round=0;round<8;round++) {
                migrate(GPGPU_MIGRATE_TO_VRAM,c.data,64,true);
                for(unsigned i=0;i<64;i++)REQUIRE(!pages[i].status||pages[i].status==-EBUSY);
                check(c,0);
            }
            release(c);close(fd);_exit(0);
        }
    }
    for(unsigned k=0;k<4;k++)join(children[k],false);
    wait_clean();pass("four processes repeatedly oversubscribe without stale contents or leaked residency");
    close(fd);REQUIRE(cases==18);printf("4B34_TOTAL=%u PASS\n",cases);return 0;
}

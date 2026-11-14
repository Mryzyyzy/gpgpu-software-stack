// SPDX-License-Identifier: MIT
/* 4B-0真实guest单页门禁。迁入后不先读CPU源页（否则会提前回迁），
 * 先QUERY确认驻留，再让设备维护通道改VRAM，最后普通CPU读触发migrate_to_ram。
 * 每轮都校验整页花纹与guard，不把test_hmm的RAM模拟当成本设备VRAM证明。 */
#include "gpgpu-test.h"
#include <sys/wait.h>
#include <sys/socket.h>
#include <signal.h>
#include <time.h>
#define PAGE_BYTES 4096U
static const char *node="/dev/accel/accel0";
static int open_gpu(void) { int fd=open(node,O_RDWR|O_CLOEXEC); REQUIRE(fd>=0); return fd; }
static struct drm_gpgpu_private_spike invoke(int fd,unsigned op,void *p,unsigned index,uint32_t value)
{
    struct drm_gpgpu_private_spike a={INIT(a),.op=op,.cpu_va=(uintptr_t)p,.word_offset=index,.value=value};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_PRIVATE_SPIKE,&a)); return a;
}
static unsigned cases;
static void pass(const char *name) { printf("4B0 %02u PASS %s\n",++cases,name); fflush(stdout); }
static uint32_t pattern(unsigned i) { return 0x12340000U ^ (i*0x19287U); }
static uint32_t *allocate(void)
{
    uint32_t *p=mmap(NULL,PAGE_BYTES*3,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(p!=MAP_FAILED); REQUIRE(!madvise(p,PAGE_BYTES*3,MADV_NOHUGEPAGE));
    for(unsigned i=0;i<3*PAGE_BYTES/4;i++) p[i]=pattern(i);
    return p;
}
/* 整个CPU VMA三页，只有中间页允许迁移；左右两页guard必须保持原花纹。 */
static void verify(uint32_t *p,unsigned word,uint32_t mask)
{
    for(unsigned i=0;i<3*PAGE_BYTES/4;i++)
        REQUIRE(p[i]==(pattern(i)^((i==PAGE_BYTES/4+word)?mask:0)));
}
static void release(uint32_t *p) { REQUIRE(!munmap(p,3*PAGE_BYTES)); }
static void write_text(const char *path,const char *text)
{ int fd=open(path,O_WRONLY|O_CLOEXEC); REQUIRE(fd>=0); REQUIRE(write(fd,text,strlen(text))==(ssize_t)strlen(text)); close(fd); }
static void transfer(int fd,uint32_t *p,unsigned word,uint32_t mask)
{
    struct drm_gpgpu_private_spike q=invoke(fd,GPGPU_PRIVATE_MIGRATE,p+PAGE_BYTES/4,0,0);
    REQUIRE(q.resident==1); REQUIRE(q.metadata_bytes>=2U<<20);
    invoke(fd,GPGPU_PRIVATE_XOR32,p+PAGE_BYTES/4,word*4,mask);
}
int main(int argc,char **argv)
{
    alarm(120);
    if(argc>1) node=argv[1];
    int fd=open_gpu(); struct drm_gpgpu_query query={INIT(query)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_QUERY,&query));
    REQUIRE(query.accel_caps&GPGPU_ACCEL_CAP_PRIVATE_SPIKE);
    struct drm_gpgpu_private_spike q=invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0);
    REQUIRE(!q.resident); printf("4B0_METADATA_BYTES=%llu\n",(unsigned long long)q.metadata_bytes);
    pass("explicit capability, pgmap metadata resource and empty resident ledger");

    uint32_t *p=allocate(); uint64_t before=q.cpu_faults;
    transfer(fd,p,17,0xabcdef01); verify(p,17,0xabcdef01);
    q=invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0); REQUIRE(!q.resident&&q.cpu_faults==before+1); release(p);
    pass("real H2D/private-PTE/device-VRAM-write/CPU-fault-D2H and guards");

    p=allocate(); transfer(fd,p,21,0x56781234);
    /* 显式回迁和CPU fault是两条不同路径，不能混报cpu_faults计数。 */
    before=q.cpu_faults; invoke(fd,GPGPU_PRIVATE_RETURN,NULL,0,0); verify(p,21,0x56781234);
    q=invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0); REQUIRE(!q.resident&&q.cpu_faults==before); release(p);
    pass("PFN-based explicit return without pretending a CPU fault");

    p=allocate(); transfer(fd,p,1,0x8899);
    /* 关闭DRM file之后，PRIVATE页和模块仍须保活；CPU load才触发自动回迁。 */
    close(fd); verify(p,1,0x8899); release(p); fd=open_gpu();
    REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident);
    pass("private CPU VMA survives final device-file close");

    p=allocate(); transfer(fd,p,5,0xdead);
    release(p); REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident);
    pass("munmap releases private folio and returns residency/module reference");

    for(unsigned code=1;code<=3;code++) {
        p=allocate(); invoke(fd,GPGPU_PRIVATE_INJECT,NULL,0,code);
        struct drm_gpgpu_private_spike bad={INIT(bad),.op=GPGPU_PRIVATE_MIGRATE,.cpu_va=(uintptr_t)(p+PAGE_BYTES/4)};
        REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_PRIVATE_SPIKE,&bad)==-1);
        REQUIRE(errno==ENOMEM||errno==EIO); verify(p,0,0);
        REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident); release(p);
    }
    pass("DMA-map/copy/emergency-reserve injection rolls back CPU authority");

    /* 两次迁入之间补充应急RAM；每轮改不同word，所有数据必须来自真实VRAM。 */
    for(unsigned round=0;round<32;round++) {
        p=allocate(); transfer(fd,p,round,round+1); verify(p,round,round+1); release(p);
        REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident);
    }
    pass("32 roundtrips replenish emergency capacity and recycle one private slot");

    p=allocate(); transfer(fd,p,7,0x77);
    int control=open("/sys/kernel/debug/accel/0000:00:04.0/gpgpu/control",O_WRONLY|O_CLOEXEC);
    REQUIRE(control>=0); errno=0;
    REQUIRE(write(control,"full_reset",10)==-1&&errno==EBUSY); close(control); verify(p,7,0x77); release(p);
    pass("full reset refuses to destroy live private VRAM contents");

    /* fork子进程迁入后直接退出，不调用RETURN。父进程通过QUERY确认MM退出真的归还页。 */
    close(fd); pid_t child=fork(); REQUIRE(child>=0);
    if(!child) { int cfd=open_gpu(); uint32_t *c=allocate(); transfer(cfd,c,9,0x99); _exit(0); }
    int status; REQUIRE(waitpid(child,&status,0)==child&&WIFEXITED(status)&&!WEXITSTATUS(status));
    fd=open_gpu(); REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident);
    pass("process exit drops private PTE after device file closes");

    p=allocate(); transfer(fd,p,11,0x1111); close(fd);
    /* 正常unbind必须在BAR仍有效时按PFN台账回迁，即使没有可遍历的file。 */
    write_text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    verify(p,11,0x1111); release(p);
    write_text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");
    fd=open_gpu(); REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident);
    pass("unbind drains private VMA without live fd, pgmap teardown and reprobe");

    /* 只验证参数与单槽预算；不把mlock当成额外DMA pin的替代测试。 */
    struct drm_gpgpu_private_spike bad={INIT(bad),.op=GPGPU_PRIVATE_QUERY,.reserved=1};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_PRIVATE_SPIKE,&bad)==-1&&errno==EINVAL);
    bad=(struct drm_gpgpu_private_spike){INIT(bad),.op=GPGPU_PRIVATE_MIGRATE,.cpu_va=0x100000000ULL};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_PRIVATE_SPIKE,&bad)==-1&&errno==EINVAL);
    p=allocate(); transfer(fd,p,0,0); uint32_t *other=allocate();
    bad=(struct drm_gpgpu_private_spike){INIT(bad),.op=GPGPU_PRIVATE_MIGRATE,.cpu_va=(uintptr_t)(other+PAGE_BYTES/4)};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_PRIVATE_SPIKE,&bad)==-1&&errno==EBUSY);
    verify(p,0,0); release(p); release(other);
    pass("reserved/high-VA/single-slot backpressure, no overcommit without reserve");
    close(fd); child=fork(); REQUIRE(child>=0);
    if(!child) {
        int cfd=open_gpu(); uint32_t *c=allocate(); transfer(cfd,c,0,0);
        invoke(cfd,GPGPU_PRIVATE_INJECT,NULL,0,2);
        /* 模拟D2H失败，CPU不能读回伪造的0或旧shadow，必须得到SIGBUS。 */
        volatile uint32_t value=c[PAGE_BYTES/4]; (void)value; _exit(1);
    }
    REQUIRE(waitpid(child,&status,0)==child&&WIFSIGNALED(status)&&WTERMSIG(status)==SIGBUS);
    fd=open_gpu(); REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident);
    pass("CPU-fault D2H failure reports SIGBUS and process exit frees private page");
    p=allocate(); transfer(fd,p,19,0x1919); invoke(fd,GPGPU_PRIVATE_INJECT,NULL,0,2); close(fd);
    write_text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    verify(p,19,0x1919); release(p);
    write_text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");
    fd=open_gpu(); REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident); close(fd);
    pass("unbind retries transient D2H error using reserved RAM without discarding data");
    /* 未触达的匿名VMA：迁入前没有CPU写入，不允许沿用上次VRAM槽残留。
     * 明确不调用allocate()的花纹初始化，验证无源页/零页分支和保守dirty路径。 */
    p=mmap(NULL,3*PAGE_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(p!=MAP_FAILED); REQUIRE(!madvise(p,3*PAGE_BYTES,MADV_NOHUGEPAGE));
    fd=open_gpu(); transfer(fd,p,19,0x10293847);
    for(unsigned i=0;i<3*PAGE_BYTES/4;i++) REQUIRE(p[i]==(i==PAGE_BYTES/4+19?0x10293847U:0U));
    REQUIRE(!invoke(fd,GPGPU_PRIVATE_QUERY,NULL,0,0).resident); release(p); close(fd);
    pass("untouched zero-page admission clears old VRAM, device write survives CPU return");
    printf("4B0_TOTAL=%u PASS\n",cases); return 0;
}

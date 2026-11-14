// SPDX-License-Identifier: MIT
/* 4B-1/2真实guest门禁：内核逐页结果、真实VRAM、普通CPU fault分别断言。
 * pattern覆盖左右guard及每个word，不以“ioctl返回0”代替迁移成功。
 * 测试只用低地址匿名页；结果数组在独立栈/数据区，不能和迁移源相互覆盖。
 */
#include "gpgpu-test.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <signal.h>

#define P 4096U
#define WORDS (P/4)
static unsigned cases;
static int fd;
static struct drm_gpgpu_migrate_page result[GPGPU_MIGRATE_MAX_PAGES];
struct area { uint32_t *base, *data; unsigned n; uint32_t seed; };

static int open_gpu(void)
{
    int handle = open("/dev/accel/accel0", O_RDWR | O_CLOEXEC);
    REQUIRE(handle >= 0);
    return handle;
}

static void pass(const char *name)
{
    printf("4B12 %02u PASS %s\n", ++cases, name);
    fflush(stdout);
}

static uint32_t pattern(uint32_t seed, unsigned word)
{
    return seed ^ (word * 0x1050307U);
}

static struct area allocate(unsigned n, uint32_t seed)
{
    uint32_t *p = mmap(NULL, (size_t)(n+2)*P, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    REQUIRE(p != MAP_FAILED);
    REQUIRE(!madvise(p, (size_t)(n+2)*P, MADV_NOHUGEPAGE));
    for (unsigned i=0; i<(n+2)*WORDS; i++) p[i] = pattern(seed, i);
    return (struct area){p, p+WORDS, n, seed};
}

/* xor_each只修改数据页word17，左右guard仍必须逐字保持不变。普通CPU读将
 * 触发真实migrate_to_ram，不能在设备改VRAM前提前check，否则测试失去意义。 */
static void check(struct area a, bool xor_each)
{
    for (unsigned i=0; i<(a.n+2)*WORDS; i++) {
        uint32_t expected = pattern(a.seed, i);
        unsigned page = i/WORDS;
        if (xor_each && page>0 && page<=a.n && i%WORDS==17)
            expected ^= 0x01000000U + page-1;
        REQUIRE(a.base[i] == expected);
    }
}

static void release(struct area a)
{
    REQUIRE(!munmap(a.base, (size_t)(a.n+2)*P));
}

static struct drm_gpgpu_migrate call(unsigned op, void *va, unsigned count)
{
    struct drm_gpgpu_migrate a = {INIT(a), .op=op, .count=count,
        .cpu_va=(uintptr_t)va, .results_ptr=count && op!=GPGPU_MIGRATE_PIN ? (uintptr_t)result : 0};
    memset(result, 0x5a, sizeof(result));
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_MIGRATE, &a));
    return a;
}

static void all(unsigned n, unsigned state)
{
    for (unsigned i=0; i<n; i++) {
        REQUIRE(!result[i].status);
        REQUIRE(result[i].state == state);
    }
}

static void inject(unsigned code, unsigned index)
{
    struct drm_gpgpu_migrate a = {INIT(a), .op=GPGPU_MIGRATE_INJECT, .value=code, .word_offset=index};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_MIGRATE, &a));
}

static int device_xor(void *va, uint64_t generation, uint32_t mask)
{
    struct drm_gpgpu_migrate a = {INIT(a), .op=GPGPU_MIGRATE_XOR32, .count=1,
        .cpu_va=(uintptr_t)va, .generation=generation, .word_offset=17*4, .value=mask,
        .results_ptr=(uintptr_t)result};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_MIGRATE, &a));
    return result[0].status;
}

static void text(const char *path, const char *s)
{
    int f = open(path, O_WRONLY | O_CLOEXEC);
    REQUIRE(f>=0); REQUIRE(write(f,s,strlen(s))==(ssize_t)strlen(s)); close(f);
}

static void send_byte(int f) { char b=1; REQUIRE(write(f,&b,1)==1); }
static void receive_byte(int f) { char b; REQUIRE(read(f,&b,1)==1); }
static void join(pid_t child)
{
    int status;
    REQUIRE(waitpid(child,&status,0)==child);
    REQUIRE(WIFEXITED(status) && !WEXITSTATUS(status));
}

struct reader { struct area a; atomic_bool stop; };
static void *read_pages(void *arg)
{
    struct reader *r=arg;
    while (!atomic_load(&r->stop)) check(r->a,false);
    return NULL;
}

int main(void)
{
    alarm(300);
    fd=open_gpu();
    struct drm_gpgpu_query caps={INIT(caps)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_QUERY,&caps));
    REQUIRE(caps.accel_caps & GPGPU_ACCEL_CAP_PRIVATE_MIGRATE);
    REQUIRE(!(caps.accel_caps & GPGPU_ACCEL_CAP_PRIVATE_SPIKE));
    struct drm_gpgpu_migrate q=call(GPGPU_MIGRATE_QUERY,NULL,0);
    REQUIRE(q.quota_bytes==8U*1024*1024 && q.emergency_bytes==q.quota_bytes && !q.resident);
    pass("explicit capability, 8MiB shared VRAM reservation and matching emergency RAM");

    struct area a=allocate(8,0xa0102030);
    uint64_t gen[8];
    q=call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    REQUIRE(q.resident==a.n && q.migrated==a.n && q.h2d_bytes==a.n*P);
    for (unsigned i=0;i<a.n;i++) {
        gen[i]=result[i].generation; REQUIRE(gen[i]);
        for (unsigned j=0;j<i;j++) REQUIRE(gen[j]!=gen[i]);
    }
    /* 再次请求同一批已驻留页：不能重复占槽、复制、更新代次或消耗应急页。 */
    uint64_t copied=q.h2d_bytes;
    q=call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    REQUIRE(q.resident==a.n && q.h2d_bytes==copied);
    for (unsigned i=0;i<a.n;i++) REQUIRE(result[i].generation==gen[i]);
    pass("one migrate_vma batch publishes eight pages with unique slot generations");
    for (unsigned i=0;i<a.n;i++) REQUIRE(!device_xor(a.data+i*WORDS,gen[i],0x01000000U+i));
    check(a,true); q=call(GPGPU_MIGRATE_QUERY,NULL,0); REQUIRE(!q.resident && q.d2h_bytes==8*P);
    release(a); pass("device modifies real VRAM, CPU faults return every word and guards");

    a=allocate(12,0xb0); call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    call(GPGPU_MIGRATE_TO_RAM,a.data,a.n); all(a.n,GPGPU_PAGE_CPU); check(a,false); release(a);
    pass("explicit multi-page D2H commits system PTEs and recycles records");

    const char *failures[]={"map failure", "copy failure", "reserve refusal", "real device bad DMA", "metadata commit rejection"};
    for (unsigned code=1;code<=5;code++) {
        a=allocate(6,0xc0+code); inject(code,2);
        q=call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n);
        REQUIRE(q.migrated==a.n-1 && q.resident==a.n-1);
        for (unsigned i=0;i<a.n;i++) {
            REQUIRE((i==2) == (result[i].status<0));
            REQUIRE(result[i].state==(i==2 ? GPGPU_PAGE_CPU : GPGPU_PAGE_GPU));
        }
        /* 失败页仍用原RAM，邻页已迁入；一个batch不能误报整批原子回滚。 */
        check(a,false); REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident); release(a);
        pass(failures[code-1]);
    }

    /* 分别覆盖根本未分配的页与已读过的共享零页；源区不做CPU初始化。 */
    uint32_t *zero=mmap(NULL,4*P,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(zero!=MAP_FAILED); REQUIRE(!madvise(zero,4*P,MADV_NOHUGEPAGE));
    volatile uint32_t observed=zero[WORDS]; REQUIRE(!observed);
    call(GPGPU_MIGRATE_TO_VRAM,zero,4); all(4,GPGPU_PAGE_GPU);
    uint64_t zgen=result[2].generation;
    REQUIRE(!device_xor(zero+2*WORDS,zgen,0x12345678));
    for (unsigned i=0;i<4*WORDS;i++) REQUIRE(zero[i]==(i==2*WORDS+17 ? 0x12345678U : 0U));
    REQUIRE(!munmap(zero,4*P)); pass("untouched and shared-zero pages clear old slot data, preserve device dirty data");

    a=allocate(3,0xd0); REQUIRE(!mprotect(a.data,3*P,PROT_READ));
    call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    REQUIRE(device_xor(a.data,result[0].generation,1)==-EACCES);
    check(a,false); REQUIRE(!mprotect(a.data,3*P,PROT_READ|PROT_WRITE)); release(a);
    pass("read-only VMA migrates read data without granting device write permission");

    a=allocate(3,0xe0); REQUIRE(!mprotect(a.data+WORDS,P,PROT_NONE));
    call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n);
    REQUIRE(!result[0].status && result[1].status==-EACCES && !result[2].status);
    REQUIRE(!mprotect(a.data+WORDS,P,PROT_READ|PROT_WRITE)); check(a,false); release(a);
    pass("batch crosses VMA permission boundary with per-page partial success");

    a=allocate(4,0xf0); call(GPGPU_MIGRATE_PIN,a.data+WORDS,1);
    call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n);
    REQUIRE(result[1].status==-EBUSY && result[1].state==GPGPU_PAGE_UNRESOLVED);
    REQUIRE(!result[0].status && !result[2].status && !result[3].status);
    call(GPGPU_MIGRATE_UNPIN,NULL,0); call(GPGPU_MIGRATE_TO_VRAM,a.data+WORDS,1); all(1,GPGPU_PAGE_GPU);
    check(a,false); release(a); pass("real FOLL_PIN blocks only its page, unpin permits retry");

    a=allocate(1,0x101); call(GPGPU_MIGRATE_TO_VRAM,a.data,1); uint64_t old=result[0].generation;
    call(GPGPU_MIGRATE_TO_RAM,a.data,1); call(GPGPU_MIGRATE_TO_VRAM,a.data,1);
    REQUIRE(result[0].generation>old); REQUIRE(device_xor(a.data,old,1)==-ESTALE);
    check(a,false); release(a); pass("generation rejects stale device write after slot reuse");

    a=allocate(3,0x202);
    struct drm_gpgpu_userptr_register up={INIT(up),.cpu_va=(uintptr_t)a.data,.bytes=3*P,.perms=RW};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&up));
    uint64_t notifications=call(GPGPU_MIGRATE_QUERY,NULL,0).owner_notifications;
    call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    REQUIRE(call(GPGPU_MIGRATE_QUERY,NULL,0).owner_notifications>notifications);
    /* 已迁入PRIVATE的数据再交给原DEMAND COPY：HMM/GUP必须先真实回迁，
     * 随后走SYSTEM租期和原GPU COPY。不能把这个兼容路径称为PRIVATE GPU PTE。 */
    struct bo mirror=create(fd,3*P);
    struct drm_gpgpu_bind_op binding=mapping(mirror,0x90000000ULL,RW);
    bind_wait(fd,&binding,1);
    struct drm_gpgpu_userptr_copy copy={INIT(copy),.flags=GPGPU_USERPTR_COPY_DEMAND,
        .handle=up.handle,.direction=GPGPU_USERPTR_TO_GPUVA,.gpuva=0x90000000ULL,.bytes=3*P};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_USERPTR_COPY,&copy));
    cpu(fd,mirror,false);
    for (unsigned i=0;i<3*WORDS;i++) REQUIRE(((uint32_t *)mirror.map)[i]==pattern(a.seed,i+WORDS));
    cpu(fd,mirror,true);
    binding=(struct drm_gpgpu_bind_op){.gpuva=0x90000000ULL,.bytes=3*P,.op=GPGPU_ACCEL_BIND_UNMAP};
    bind_wait(fd,&binding,1); destroy(fd,mirror);
    check(a,false);
    struct drm_gpgpu_userptr_unregister un={INIT(un),.handle=up.handle};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_USERPTR_UNREGISTER,&un)); release(a);
    pass("owner notifier remains active; existing HMM demand COPY safely returns private pages first");

    /* fork前共享系统页再迁入：设备诊断写必须拒绝尚未COW的物理共享页。
     * parent CPU写经回迁+内核COW，child必须仍看到原花纹；pipe保证执行次序。 */
    for (unsigned after=0;after<2;after++) {
        a=allocate(2,0x303+after); int go[2]; REQUIRE(!pipe(go));
        if (after) { call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU); }
        pid_t child=fork(); REQUIRE(child>=0);
        if (!child) { close(go[1]); receive_byte(go[0]); check(a,false); a.data[0]=0xfeed; _exit(0); }
        close(go[0]);
        if (!after) { call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU); }
        call(GPGPU_MIGRATE_INSPECT,a.data,1); REQUIRE(device_xor(a.data,result[0].generation,1)==-EACCES);
        a.data[0]=0xface; send_byte(go[1]); close(go[1]); join(child);
        REQUIRE(a.data[0]==0xface); release(a);
        REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
        pass(after ? "fork of private PTE preserves CPU COW and denies shared device writes" :
                     "fork before migration preserves parent/child COW isolation");
    }

    /* 相同数值VA属于不同mm；child重建同址匿名页，不能看到parent的旧VRAM槽。 */
    a=allocate(4,0x404); call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    pid_t child=fork(); REQUIRE(child>=0);
    if (!child) {
        close(fd); fd=open_gpu();
        REQUIRE(mmap(a.base,(size_t)(a.n+2)*P,PROT_READ|PROT_WRITE,
            MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS,-1,0)==a.base);
        REQUIRE(!madvise(a.base,(size_t)(a.n+2)*P,MADV_NOHUGEPAGE));
        call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
        for (unsigned i=0;i<a.n*WORDS;i++) REQUIRE(!a.data[i]);
        _exit(0);
    }
    join(child); check(a,false); release(a); REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("same numerical VA in another process gets zeroed independent VRAM slots");

    a=allocate(8,0x505); struct reader reader={.a=a}; pthread_t thread;
    REQUIRE(!pthread_create(&thread,NULL,read_pages,&reader));
    for (unsigned round=0;round<32;round++) {
        call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n);
        for (unsigned i=0;i<a.n;i++) REQUIRE(!result[i].status || result[i].status==-EBUSY);
        call(GPGPU_MIGRATE_TO_RAM,a.data,a.n);
    }
    atomic_store(&reader.stop,true); REQUIRE(!pthread_join(thread,NULL));
    check(a,false); release(a); REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("CPU ordinary reads race 32 multi-page roundtrips without stale data or lock inversion");

    unsigned quota=call(GPGPU_MIGRATE_QUERY,NULL,0).quota_bytes/P;
    a=allocate(quota,0x606);
    for (unsigned i=0;i<quota;i+=GPGPU_MIGRATE_MAX_PAGES) {
        call(GPGPU_MIGRATE_TO_VRAM,a.data+i*WORDS,GPGPU_MIGRATE_MAX_PAGES);
        all(GPGPU_MIGRATE_MAX_PAGES,GPGPU_PAGE_GPU);
    }
    struct area extra=allocate(1,0x707); call(GPGPU_MIGRATE_TO_VRAM,extra.data,1);
    REQUIRE(result[0].status==-ENOSPC); REQUIRE(call(GPGPU_MIGRATE_QUERY,NULL,0).resident==quota);
    /* 普通BO实际占满其余drm_mm空间；下一页BO必须ENOSPC，证明预算不重复。 */
    struct drm_gpgpu_bo_create bo={INIT(bo),.bytes=caps.vram_bytes-P-(uint64_t)quota*P,.domain=GPGPU_ACCEL_DOMAIN_VRAM};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_BO_CREATE,&bo));
    struct drm_gpgpu_bo_create overflow={INIT(overflow),.bytes=P,.domain=GPGPU_ACCEL_DOMAIN_VRAM};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_BO_CREATE,&overflow)==-1 && errno==ENOSPC);
    struct drm_gem_close close_bo={.handle=bo.handle}; REQUIRE(!ioctl(fd,DRM_IOCTL_GEM_CLOSE,&close_bo));
    check(a,false); release(a); check(extra,false); release(extra);
    REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("2048 private pages and ordinary VRAM BOs share one hard capacity budget");

    a=allocate(2,0x808); call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    /* CPU非对齐写跨两个PRIVATE页，两个fault都应回迁；其余字节和guard不变。 */
    unsigned char *expected=malloc(4*P); REQUIRE(expected); memcpy(expected,a.base,4*P);
    call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    uint32_t value=0x13572468; memcpy((unsigned char *)a.data+P-2,&value,4);
    memcpy(expected+2*P-2,&value,4); REQUIRE(!memcmp(expected,a.base,4*P)); free(expected); release(a);
    pass("unaligned CPU store crossing two private pages preserves surrounding bytes");

    a=allocate(16,0x909); call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    close(fd); check(a,false); release(a); fd=open_gpu();
    REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("sixteen private pages survive final DRM file close and return on CPU access");

    a=allocate(16,0xa0a); call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU); close(fd);
    text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    check(a,false); release(a); text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");
    fd=open_gpu(); REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("normal unbind drains all PFNs without live file, then cleanly rebinds");

    struct drm_gpgpu_migrate bad={INIT(bad),.op=GPGPU_MIGRATE_QUERY,.reserved=1};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&bad)==-1 && errno==EINVAL);
    a=allocate(1,0xabc);
    bad=(struct drm_gpgpu_migrate){INIT(bad),.op=GPGPU_MIGRATE_TO_VRAM,.count=1,
        .cpu_va=(uintptr_t)a.data,.results_ptr=1};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&bad)==-1 && errno==EFAULT);
    REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident); check(a,false); release(a);
    bad=(struct drm_gpgpu_migrate){INIT(bad),.op=GPGPU_MIGRATE_TO_VRAM,.count=65,.cpu_va=0x10000,.results_ptr=(uintptr_t)result};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&bad)==-1 && errno==EINVAL);
    child=fork(); REQUIRE(child>=0);
    if (!child) {
        struct drm_gpgpu_migrate wrong={INIT(wrong),.op=GPGPU_MIGRATE_QUERY};
        REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_MIGRATE,&wrong)==-1 && errno==EXDEV); _exit(0);
    }
    join(child); pass("reserved/count/foreign-mm validation rejects requests before migration");

    a=allocate(4,0xb0b); call(GPGPU_MIGRATE_TO_VRAM,a.data,a.n); all(a.n,GPGPU_PAGE_GPU);
    inject(GPGPU_MIGRATE_BAD_DMA,2); q=call(GPGPU_MIGRATE_TO_RAM,a.data,a.n);
    REQUIRE(q.resident==1 && q.migrated==3);
    REQUIRE(result[2].status==-EIO && result[2].state==GPGPU_PAGE_GPU);
    check(a,false); release(a); REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("real device D2H failure keeps only that VRAM page authoritative, CPU retry recovers");
    /* mremap移动PRIVATE PTE后，旧VA可被新匿名页复用。缓存中的(mm,VA)
     * 仍指向旧record，不能凭旧generation修改已移动页，必须核验实际CPU PTE。 */
    a=allocate(1,0xc0c); call(GPGPU_MIGRATE_TO_VRAM,a.data,1);
    uint64_t moved_gen=result[0].generation;
    void *destination=mmap(NULL,P,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(destination!=MAP_FAILED);
    REQUIRE(mremap(a.data,P,P,MREMAP_MAYMOVE|MREMAP_FIXED,destination)==destination);
    REQUIRE(mmap(a.data,P,PROT_READ|PROT_WRITE,MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS,-1,0)==a.data);
    REQUIRE(!madvise(a.data,P,MADV_NOHUGEPAGE));
    REQUIRE(device_xor(a.data,moved_gen,0xff)==-ESTALE);
    call(GPGPU_MIGRATE_PIN,a.data,1);
    call(GPGPU_MIGRATE_TO_VRAM,a.data,1);
    REQUIRE(result[0].status==-EBUSY); /* 缓存旧PRIVATE记录不能掩盖新RAM被pin。 */
    call(GPGPU_MIGRATE_UNPIN,NULL,0);
    call(GPGPU_MIGRATE_INSPECT,a.data,1); all(1,GPGPU_PAGE_CPU);
    call(GPGPU_MIGRATE_INSPECT,destination,1); all(1,GPGPU_PAGE_GPU);
    REQUIRE(result[0].generation==moved_gen);
    for (unsigned i=0;i<WORDS;i++) {
        REQUIRE(((uint32_t *)destination)[i]==pattern(a.seed,i+WORDS));
        REQUIRE(!a.data[i]);
    }
    REQUIRE(!munmap(destination,P)); release(a);
    REQUIRE(!call(GPGPU_MIGRATE_QUERY,NULL,0).resident);
    pass("mremap and old-VA reuse reject cached identity, preserve moved private contents");
    close(fd);
    REQUIRE(cases==26); printf("4B12_TOTAL=%u PASS\n",cases);
    return 0;
}

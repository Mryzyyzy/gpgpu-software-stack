// SPDX-License-Identifier: MIT
/* 真guest 4A-3：每个数据断言都经设备COPY，不以CPU memcpy冒充SYSTEM PTE。
 * 测试CPU初始化/读回与设备访问有同步边界；并发VMA撤销另用延迟门铃构造。
 * 本测试不触发缺页worker/replay，也不声称覆盖4A-4或完整4A-5压力门禁。
 */
#include "gpgpu-test.h"
#include <pthread.h>
#include <sys/wait.h>
#include <stddef.h>
#include <time.h>

_Static_assert(sizeof(struct drm_gpgpu_userptr_register) == 40, "register layout");
_Static_assert(sizeof(struct drm_gpgpu_userptr_unregister) == 24, "unregister layout");
_Static_assert(sizeof(struct drm_gpgpu_userptr_copy) == 48, "copy layout");
_Static_assert(offsetof(struct drm_gpgpu_userptr_copy, offset) == 24, "aligned offset");
#define BO_VA 0x1000000ULL
#define N 8192U
static const char *stats_path = "/sys/kernel/debug/accel/0/gpgpu/stats";
static const char *control_path = "/sys/kernel/debug/accel/0/gpgpu/control";
static unsigned cases;
/* 编号是host严格解析器的验收输入。只有所有断言已完成才调用pass，不能
 * 先打印“通过”再做可能失败的检查；最终还必须有TOTAL和进程返回码。 */
static void pass(const char *name) { printf("4A3 %02u PASS %s\n", ++cases, name); }

/* debugfs这里读的是驱动活跃计数，不是GPU PTE。每次重新打开获取新快照，
 * 找不到字段必须失败，不能把默认0当成“没有泄漏”的证据。 */
static long stat_value(const char *name)
{
    FILE *f = fopen(stats_path, "r");
    char key[80];
    long value, found = -1;
    REQUIRE(f);
    while (fscanf(f, "%79s %ld", key, &value) == 2)
        if (!strcmp(name, key)) { found = value; break; }
    fclose(f);
    REQUIRE(found >= 0);
    return found;
}
/* root验收专用故障注入/暂停入口；普通应用没有这个权限，也不应依赖它。
 * 返回时只证明命令已提交，具体硬件pending仍通过统计/数据断言观察。 */
static void control(const char *command)
{
    int fd = open(control_path, O_WRONLY);
    REQUIRE(fd >= 0);
    REQUIRE(write(fd, command, strlen(command)) == (ssize_t)strlen(command));
    close(fd);
}
/* p是当前进程CPU指针；内核验证后保留相同数值GPUVA。返回的是file私有
 * userptr handle，既不是GEM handle，也不是DMA地址，不能拿去mmap/PRIME。 */
static uint32_t reg(int fd, void *p, uint32_t perms)
{
    struct drm_gpgpu_userptr_register a = {INIT(a), .cpu_va=(uintptr_t)p, .bytes=N, .perms=perms};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &a));
    REQUIRE(a.handle);
    return a.handle;
}
/* 同步注销应已经排空该范围的COPY；测试后续仍主动munmap应用自己的VMA，
 * 说明“注销GPU登记”与“释放CPU虚拟内存”是两个不同动作。 */
static void unreg(int fd, uint32_t h)
{
    struct drm_gpgpu_userptr_unregister a = {INIT(a), .handle=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &a));
}
/* 普通端始终来自已经VM_BIND的BO_VA，userptr端则由handle+offset确定。
 * ioctl同步返回后才检查CPU数据，所以没有把CPU/GPU无锁竞争当作一致性测试。 */
static int upcopy(int fd, uint32_t h, bool to_cpu, uint64_t off, uint64_t bytes)
{
    struct drm_gpgpu_userptr_copy a = {INIT(a), .handle=h, .direction=to_cpu,
                                      .offset=off, .gpuva=BO_VA+off, .bytes=bytes};
    return ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_COPY, &a);
}
/* 当前核心只有RV32，必须显式申请2GiB以下的匿名私有VMA；随后核对整个范围，
 * 不能只将普通64位malloc指针截成u32。注册和短pin职责由内核完成。 */
static unsigned char *anon(void)
{
    void *p = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    REQUIRE(p != MAP_FAILED && (uintptr_t)p + N <= 0x80000000ULL);
    /* 没有编译THP的内核对该建议返回EINVAL；此时也不存在THP可被误映射。 */
    int advice = madvise(p, N, MADV_NOHUGEPAGE);
    REQUIRE(!advice || errno == EINVAL);
    return p;
}
/* REGISTER本身允许长期存在，但物理pin/DMA租期必须每次COPY后归零。
 * 最后注销还会检查ranges=0，分别验证登记对象和任务物理资源的生命周期。 */
static void counters_clean(void)
{
    REQUIRE(stat_value("userptr_pins") == 0);
    REQUIRE(stat_value("userptr_dma_maps") == 0);
}
struct thread_args { int fd; uint32_t h; int result, error; uint64_t bytes; };
static void *copy_thread(void *arg)
{
    struct thread_args *a = arg;
    a->result = upcopy(a->fd, a->h, true, 0, a->bytes ? a->bytes : N);
    a->error = errno; /* errno属于线程本地，join后不能读取主线程errno代替它。 */
    return NULL;
}
int main(int argc, char **argv)
{
    const char *node = argc > 1 ? argv[1] : "/dev/accel/accel0";
    if (argc > 2) stats_path = argv[2];
    if (argc > 3) control_path = argv[3];
    int fd = open(node, O_RDWR | O_CLOEXEC);
    REQUIRE(fd >= 0);
    struct drm_gpgpu_query q = {INIT(q)};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_QUERY, &q));
    REQUIRE(q.accel_caps & GPGPU_ACCEL_CAP_USERPTR_COPY);
    struct drm_gpgpu_userptr_query limits = {INIT(limits)};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_QUERY, &limits));
    REQUIRE(limits.max_range_bytes == GPGPU_USERPTR_MAX_BYTES);
    REQUIRE(limits.max_ranges == GPGPU_USERPTR_MAX_RANGES);
    REQUIRE(limits.copy_timeout_ms == GPGPU_USERPTR_COPY_TIMEOUT_MS);
    struct bo b = create(fd, N);
    struct drm_gpgpu_bind_op op = mapping(b, BO_VA, RW);
    bind_wait(fd, &op, 1);
    unsigned char *p = anon();
    uint32_t h = reg(fd, p, RW);
    if (argc > 4) {
        /* 单独进程运行reset/unbind，因为这些操作会有意使旧context失效。
         * 用HANG固定硬件pending且不发doorbell，避免reset/unbind与100ms复制竞速。
         * reset应主动取消；unbind先等待drm_dev_enter退出，COPY自身2秒或硬件
         * 1秒超时必须能结束，不能让remove等待一个永不完成的租期。
         */
        bool unbind_mode = !strcmp(argv[4], "unbind");
        int snapshot = open(stats_path, O_RDONLY);
        REQUIRE(snapshot >= 0);
        control("inject 4");
        struct thread_args args = {.fd=fd, .h=h, .result=-1};
        pthread_t thread;
        REQUIRE(!pthread_create(&thread, NULL, copy_thread, &args));
        unsigned attempt;
        for (attempt=0; attempt<20000; attempt++) {
            if (stat_value("userptr_dma_maps") && stat_value("pending")) break;
            usleep(50);
        }
        REQUIRE(attempt < 20000);
        struct timespec begin, end;
        REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &begin));
        if (unbind_mode) {
            int sys = open("/sys/bus/pci/drivers/gpgpu_accel/unbind", O_WRONLY);
            REQUIRE(sys >= 0);
            REQUIRE(write(sys, "0000:00:04.0", 12) == 12);
            close(sys);
        } else {
            control("engine_reset");
        }
        REQUIRE(!pthread_join(thread, NULL));
        REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &end));
        double elapsed = end.tv_sec-begin.tv_sec + (end.tv_nsec-begin.tv_nsec)/1e9;
        REQUIRE(elapsed < 5.0);
        REQUIRE(args.result < 0 && (args.error == ETIMEDOUT || args.error == ECANCELED ||
                                   args.error == EIO || args.error == ENODEV));
        REQUIRE(!mprotect(p, N, PROT_READ));
        if (!unbind_mode) {
            unreg(fd, h);
            destroy(fd, b);
        } else {
            REQUIRE(!munmap(b.map, N));
        }
        REQUIRE(!munmap(p, N));
        close(fd); /* unplug后不再发GEM_CLOSE/ioctl，由postclose回收登记。 */
        FILE *saved = fdopen(snapshot, "r");
        REQUIRE(saved);
        char key[80]; long value;
        unsigned zero = 0;
        while (fscanf(saved, "%79s %ld", key, &value) == 2) {
            if (!strcmp(key, "userptr_ranges") || !strcmp(key, "userptr_pins") ||
                !strcmp(key, "userptr_dma_maps")) {
                REQUIRE(value == 0);
                zero++;
            }
        }
        if (unbind_mode) {
            /* debugfs安全代理在remove后拒绝旧fd的read(EIO)，它不是可持久统计
             * 接口。不能把读不到数据误报为pin泄漏；remove中的WARN_ON检查
             * drm_dev_unplug排空后pin/map归零，guest解析器会拒绝任何该告警。
             */
            REQUIRE(zero == 3 || (ferror(saved) && errno == EIO));
        } else {
            REQUIRE(zero == 3);
        }
        fclose(saved);
        printf("4A3_LIFETIME_%s=PASS\n", unbind_mode ? "unbind" : "reset");
        return 0;
    }
    REQUIRE(stat_value("userptr_ranges") == 1);
    counters_clean(); /* REGISTER绝不能常驻pin/map，未触达页也不主动fault。 */
    pass("register-no-pin");

    /* 未触达匿名页通常是共享零页，READ快照不得擅自要求可写。 */
    REQUIRE(!upcopy(fd, h, false, 0, N));
    cpu(fd, b, false);
    for (unsigned i=0; i<N; i++) REQUIRE(b.map[i] == 0);
    for (unsigned i=0; i<N; i++) b.map[i] = (i*37U+11U) & 255;
    cpu(fd, b, true);
    counters_clean();
    pass("untouched-zero-page-read");

    /* 父子共享匿名页后，GPU写必须先由HMM WRITE fault打破COW。
     * 子进程保留旧mm到父COPY结束，并验证自己仍全零，防止写穿共享零/COW页。
     */
    memset(p, 0, N); /* 分配真实匿名页，再fork制造非零页之外的普通COW。 */
    int pipefd[2]; REQUIRE(!pipe(pipefd));
    pid_t pid = fork(); REQUIRE(pid >= 0);
    if (!pid) {
        close(pipefd[1]);
        REQUIRE(upcopy(fd, h, true, 0, N) < 0 && errno == EXDEV);
        struct drm_gpgpu_userptr_register a = {INIT(a), .cpu_va=(uintptr_t)p, .bytes=N, .perms=RW};
        REQUIRE(ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &a) < 0 && errno == EXDEV);
        char ready; REQUIRE(read(pipefd[0], &ready, 1) == 1);
        for (unsigned i=0; i<N; i++) REQUIRE(p[i] == 0);
        _exit(0);
    }
    close(pipefd[0]);
    REQUIRE(!upcopy(fd, h, true, 0, N));
    for (unsigned i=0; i<N; i++) REQUIRE(p[i] == ((i*37U+11U)&255));
    REQUIRE(write(pipefd[1], "x", 1) == 1); close(pipefd[1]);
    int status; REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    counters_clean();
    pass("write-COW-and-wrong-mm");

    /* 非对齐传输跨两个4KiB页，校验guard和双端权限，注册本身仍页对齐。 */
    memset(p, 0xa5, N);
    REQUIRE(!upcopy(fd, h, true, 3, N-7));
    for (unsigned i=0; i<N; i++)
        REQUIRE(p[i] == (i<3 || i>=N-4 ? 0xa5 : ((i*37U+11U)&255)));
    REQUIRE(upcopy(fd, h, false, N-1, 2) < 0 && errno == EINVAL);
    pass("cross-page-unaligned-and-bounds");

    /* 与普通GPUVA共享冲突域：注册拒绝BO区域，VM_BIND/REMAP拒绝注册区域。 */
    struct drm_gpgpu_userptr_register bad = {INIT(bad), .cpu_va=(uintptr_t)p, .bytes=N, .perms=RW};
    REQUIRE(ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &bad) < 0 && errno == EEXIST);
    op = mapping(b, (uintptr_t)p, RW);
    struct drm_gpgpu_vm_bind bind = {INIT(bind), .ops_ptr=(uintptr_t)&op, .op_count=1};
    REQUIRE(ioctl(fd, DRM_IOCTL_GPGPU_VM_BIND, &bind) < 0 && errno == EEXIST);
    bad.cpu_va=0x100000000ULL;
    REQUIRE(ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &bad) < 0 && errno == ERANGE);
    bad.cpu_va=(uintptr_t)p; bad.perms=RW|GPGPU_ACCEL_PERM_EXEC;
    REQUIRE(ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &bad) < 0 && errno == EINVAL);
    pass("overlap-high-VA-exec-rejected");

    long invalidations = stat_value("userptr_invalidations");
    REQUIRE(!mprotect(p, N, PROT_READ));
    REQUIRE(upcopy(fd, h, true, 0, N) < 0 && errno == EACCES);
    REQUIRE(!mprotect(p, N, PROT_READ|PROT_WRITE));
    REQUIRE(!madvise(p, N, MADV_DONTNEED));
    REQUIRE(!upcopy(fd, h, false, 0, N));
    cpu(fd, b, false);
    for (unsigned i=0; i<N; i++) REQUIRE(b.map[i] == 0);
    memset(b.map, 0x67, N);
    cpu(fd, b, true);
    REQUIRE(stat_value("userptr_invalidations") > invalidations);
    pass("mprotect-madvise-reprepare");

    /* root受控延迟只推迟doorbell100ms，pending是确定设备已接收该job的观察点。
     * 在pending+DMA映射同时成立后mprotect：回调必须等COPY撤销，不靠固定睡眠撞竞态。
     */
    control("inject 8");
    struct thread_args args = {.fd=fd, .h=h, .result=-1, .bytes=17};
    pthread_t thread; REQUIRE(!pthread_create(&thread, NULL, copy_thread, &args));
    unsigned tries;
    for (tries=0; tries<20000; tries++) {
        if (stat_value("userptr_dma_maps") && stat_value("pending")) break;
        usleep(50);
    }
    REQUIRE(tries < 20000);
    REQUIRE(stat_value("userptr_pins") == 1); /* 登记两页，17B操作只pin一页。 */
    REQUIRE(!mprotect(p, N, PROT_READ));
    REQUIRE(!pthread_join(thread, NULL) && !args.result);
    for (unsigned i=0; i<N; i++) REQUIRE(p[i] == (i<17 ? 0x67 : 0));
    counters_clean();
    REQUIRE(!mprotect(p, N, PROT_READ|PROT_WRITE));
    pass("partial-page-pin-invalidation-waits-revocation");

    /* 另一个context的未完成sync_file作为显式外部依赖；暂停scheduler固定状态，
     * 不让“刚好已经完成”掩盖无限等待。USERPTR_COPY必须在发布前EBUSY，随后
     * mprotect能够立刻完成，证明pin/lease没有遗留等待该外部fence。
     */
    int extfd = open(node, O_RDWR | O_CLOEXEC);
    REQUIRE(extfd >= 0);
    struct bo extbo = create(extfd, N);
    op = mapping(extbo, BO_VA, RW);
    bind_wait(extfd, &op, 1);
    control("sched_pause");
    uint32_t extpoint = copy_async(extfd, BO_VA, BO_VA+4096, 4096);
    struct drm_syncobj_handle exported = {.handle=extpoint,
        .flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(extfd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported));
    uint32_t imported = sync_new(fd), blocked = sync_new(fd);
    struct drm_syncobj_handle imported_fence = {.handle=imported, .fd=exported.fd,
        .flags=DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imported_fence));
    close(exported.fd);
    struct drm_gpgpu_copy blocked_copy = {INIT(blocked_copy), .src_gpuva=BO_VA,
        .dst_gpuva=BO_VA+4096, .bytes=4096, .in_syncobj=imported, .out_syncobj=blocked};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_COPY, &blocked_copy));
    REQUIRE(upcopy(fd, h, true, 0, N) < 0 && errno == EBUSY);
    REQUIRE(!mprotect(p, N, PROT_READ));
    counters_clean();
    control("sched_resume");
    REQUIRE(!wait_sync(extfd, extpoint));
    REQUIRE(!wait_sync(fd, blocked));
    struct drm_syncobj_destroy imported_destroy = {.handle=imported};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &imported_destroy));
    destroy(extfd, extbo);
    close(extfd);
    REQUIRE(!mprotect(p, N, PROT_READ|PROT_WRITE));
    pass("external-blocked-dependency-EBUSY-mprotect");

    unreg(fd, h);
    struct drm_gpgpu_userptr_unregister stale = {INIT(stale), .handle=h};
    REQUIRE(ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &stale) < 0 && errno == ENOENT);
    uint32_t fresh = reg(fd, p, GPGPU_ACCEL_PERM_READ);
    REQUIRE(fresh != h);
    REQUIRE(upcopy(fd, fresh, true, 0, N) < 0 && errno == EACCES);
    unreg(fd, fresh);
    REQUIRE(!munmap(p, N));
    counters_clean();
    REQUIRE(stat_value("userptr_ranges") == 0);
    pass("unregister-stale-id-readonly-reclaim");

    /* munmap后旧登记保留元数据但绝不能重新使用旧PFN，显式注销仍可成功。 */
    p=anon(); h=reg(fd, p, RW); REQUIRE(!munmap(p, N));
    REQUIRE(upcopy(fd, h, false, 0, N) < 0 && errno == EFAULT);
    unreg(fd, h);
    counters_clean();
    pass("munmap-no-stale-backing");
    /* 未安装的临时根也要能超时撤销：scheduler暂停而无前序依赖时，任务可
     * 被接受但不能run。2秒返回ETIMEDOUT后mprotect立即成功；恢复scheduler
     * 后排队job必须因image撤销位失败，不能重新安装已经unpin的旧DMA地址。
     */
    p=anon(); h=reg(fd, p, RW);
    control("sched_pause");
    struct timespec before, after;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &before));
    REQUIRE(upcopy(fd, h, true, 0, N) < 0 && errno == ETIMEDOUT);
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &after));
    double elapsed = after.tv_sec-before.tv_sec + (after.tv_nsec-before.tv_nsec)/1e9;
    REQUIRE(elapsed >= 1.5 && elapsed < 5.0);
    REQUIRE(!mprotect(p, N, PROT_READ));
    counters_clean();
    control("sched_resume");
    /* ctx的last_vm_fence会收到ECANCELED；用状态查询观察回收，不依赖固定sleep。 */
    struct drm_gpgpu_context_status cs;
    for (tries=0; tries<10000; tries++) {
        cs=(struct drm_gpgpu_context_status){INIT(cs)};
        REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_CONTEXT_STATUS, &cs));
        if (cs.state != GPGPU_ACCEL_CONTEXT_READY) break;
        usleep(100);
    }
    REQUIRE(tries < 10000);
    unreg(fd, h);
    REQUIRE(!munmap(p, N));
    counters_clean();
    pass("queued-timeout-bounded-no-stale-reinstall");
    destroy(fd, b);
    close(fd);
    printf("4A3_TOTAL=%u PASS\n", cases);
    return 0;
}

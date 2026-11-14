// SPDX-License-Identifier: MIT
/* 4A-5真实guest并发验收：所有数据经过正式DEMAND COPY，不向设备写裸DMA地址。
 * root的fault_gate仅把worker停在已知窗口；MM变化由真正的madvise/mprotect/
 * munmap/fork触发。不能用sleep猜测正好发生了竞争，必须看gate已命中且仍锁住。
 * 普通与KASAN/lockdep内核运行同一程序；无功能静默跳过，无伪造成功计数。
 */
#include "gpgpu-test.h"
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>

#define P 4096U
#define N (4U * P)
#define BO_VA 0x1000000ULL
static const char *node = "/dev/accel/accel0";
static const char *stats = "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats";
static const char *control = "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/control";
static unsigned cases;
struct fixture { int fd; struct bo bo; unsigned char *p; uint32_t handle; bool write; };
struct invocation { struct fixture *f; int result, error; };

static void pause_ms(unsigned ms)
{
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {}
}
static uint64_t now_ms(void)
{
    struct timespec t; REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* 调试文件是观测接口，未知字段可追加；目标字段缺失/重复/读失败均应失败。
 * 某些旧字段是hex，不把整份stats当成统一十进制格式解析。 */
static long long statval(const char *key)
{
    FILE *fp = fopen(stats, "r"); char line[256], field[80]; long long value = 0;
    unsigned found = 0;
    REQUIRE(fp);
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "%79s", field) != 1 || strcmp(field, key)) continue;
        REQUIRE(sscanf(line, "%79s %lld", field, &value) == 2); found++;
    }
    REQUIRE(!ferror(fp)); REQUIRE(!fclose(fp)); REQUIRE(found == 1);
    return value;
}
static void write_text(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC); REQUIRE(fd >= 0);
    size_t n = strlen(text); REQUIRE(write(fd, text, n) == (ssize_t)n); REQUIRE(!close(fd));
}
static void command(const char *text) { write_text(control, text); }
static void gate(unsigned stage)
{
    char text[32]; snprintf(text, sizeof(text), "fault_gate %u", stage); command(text);
}
/* 500ms门闩有自动退出上限。若在操作前已超时，测试必须失败，不能把后来的
 * 正常完成冒充一次确定性竞争；5号超时窗口另测，不在这里等待放行。 */
static void wait_gate(unsigned stage)
{
    uint64_t deadline = now_ms() + 2000;
    while (now_ms() < deadline) {
        if (statval("fault_gate_reached") == stage && statval("fault_gate") == -(long long)stage)
            return;
        pause_ms(1);
    }
    REQUIRE(!"后台worker没有命中指定竞态窗口");
}
static void wait_stat(const char *key, long long expected)
{
    uint64_t deadline = now_ms() + 2000;
    while (now_ms() < deadline) {
        if (statval(key) == expected) return;
        pause_ms(2);
    }
    fprintf(stderr, "%s 未归零/达到期望值 %lld\n", key, expected); REQUIRE(0);
}
static void pass(const char *name)
{
    printf("4A5 %02u PASS %s\n", ++cases, name); fflush(stdout);
}
static void clean_resources(void)
{
    wait_stat("userptr_pins", 0); wait_stat("userptr_dma_maps", 0);
    wait_stat("fault_workers", 0);
}
static struct fixture setup(bool write)
{
    struct fixture f = {.fd = open(node, O_RDWR | O_CLOEXEC), .write = write};
    REQUIRE(f.fd >= 0);
    f.bo = create(f.fd, N);
    struct drm_gpgpu_bind_op op = mapping(f.bo, BO_VA, RW);
    bind_wait(f.fd, &op, 1);
    f.p = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    REQUIRE(f.p != MAP_FAILED);
    /* THP关闭的配置可对NOHUGEPAGE返回EINVAL；实际compound页仍由KMD拒绝。 */
    if (madvise(f.p, N, MADV_NOHUGEPAGE)) REQUIRE(errno == EINVAL);
    memset(f.p, 0x31, N);
    cpu(f.fd, f.bo, false); memset(f.bo.map, write ? 0x6d : 0xcc, N); cpu(f.fd, f.bo, true);
    struct drm_gpgpu_userptr_register a = {INIT(a), .cpu_va = (uintptr_t)f.p, .bytes = N, .perms = RW};
    REQUIRE(!ioctl(f.fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &a)); f.handle = a.handle;
    return f;
}
static void teardown(struct fixture *f)
{
    /* 错误context允许关闭userptr/GEM名字；不再提交UNMAP掩盖LOST状态。
     * 页面已由同步COPY收尾，munmap只是回收测试CPU VMA，不用于帮驱动补漏。 */
    if (f->handle) {
        struct drm_gpgpu_userptr_unregister a = {INIT(a), .handle = f->handle};
        REQUIRE(!ioctl(f->fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &a));
    }
    if (f->p) REQUIRE(!munmap(f->p, N));
    munmap(f->bo.map, f->bo.bytes);
    REQUIRE(!close(f->fd));
    clean_resources();
}
static void *invoke(void *opaque)
{
    struct invocation *call = opaque; struct fixture *f = call->f;
    struct drm_gpgpu_userptr_copy a = {INIT(a), .flags = GPGPU_USERPTR_COPY_DEMAND,
        .handle = f->handle, .direction = f->write ? GPGPU_USERPTR_TO_USERPTR : GPGPU_USERPTR_TO_GPUVA,
        .gpuva = BO_VA, .bytes = N};
    errno = 0; call->result = ioctl(f->fd, DRM_IOCTL_GPGPU_USERPTR_COPY, &a); call->error = errno;
    return NULL;
}
static pthread_t start(struct invocation *call, struct fixture *f, unsigned stage)
{
    pthread_t thread; *call = (struct invocation){.f = f}; gate(stage);
    REQUIRE(!pthread_create(&thread, NULL, invoke, call)); wait_gate(stage); return thread;
}
static void finish(pthread_t thread, struct invocation *call, bool success)
{
    gate(0); REQUIRE(!pthread_join(thread, NULL));
    if (success && call->result) fprintf(stderr, "COPY失败 errno=%d\n", call->error);
    REQUIRE(success ? call->result == 0 : call->result == -1);
    if (!success) REQUIRE(call->error == EFAULT || call->error == EACCES || call->error == EIO ||
        call->error == ECANCELED || call->error == ENODEV || call->error == ETIMEDOUT || call->error == ESRCH);
    clean_resources();
}
static void check_bo(struct fixture f, unsigned char first, unsigned char rest)
{
    cpu(f.fd, f.bo, false);
    for (unsigned i = 0; i < N; i++) REQUIRE(f.bo.map[i] == (i < P ? first : rest));
    cpu(f.fd, f.bo, true);
}


/* SCM_RIGHTS保活file但不保活原mm_users。只有这种跨进程保留fd的构造，
 * 才能证明登记mm退出时notifier真的执行，而非最后close顺手销毁一切。 */
static void send_fd(int socket, int fd)
{
    char byte = 'x', ancillary[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec io = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &io, .msg_iovlen = 1,
        .msg_control = ancillary, .msg_controllen = sizeof(ancillary)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&message);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd)); REQUIRE(sendmsg(socket, &message, 0) == 1);
}
static int receive_fd(int socket)
{
    char byte, ancillary[CMSG_SPACE(sizeof(int))] = {0}; int fd;
    struct iovec io = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &io, .msg_iovlen = 1,
        .msg_control = ancillary, .msg_controllen = sizeof(ancillary)};
    REQUIRE(recvmsg(socket, &message, 0) == 1 && !(message.msg_flags & MSG_CTRUNC));
    struct cmsghdr *c = CMSG_FIRSTHDR(&message);
    REQUIRE(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len == CMSG_LEN(sizeof(int)));
    memcpy(&fd, CMSG_DATA(c), sizeof(fd)); return fd;
}

int main(int argc, char **argv)
{
    if (argc > 1) node = argv[1];
    if (argc > 2) stats = argv[2];
    if (argc > 3) control = argv[3];
    alarm(120);
    struct invocation call; pthread_t t; struct fixture f; long long before;
    /* queued根只有空叶。停scheduler后改变CPU backing，恢复调度应重基到新代次，
     * 不能把提交时PFN缓存复活。等ranges=1不能证明已发布，另等jobs=1。 */
    f = setup(false); wait_stat("jobs", 0);
    before = statval("userptr_rebased"); command("sched_pause");
    call = (struct invocation){.f = &f}; REQUIRE(!pthread_create(&t, NULL, invoke, &call));
    wait_stat("jobs", 1); REQUIRE(!madvise(f.p, N, MADV_DONTNEED));
    command("sched_resume"); finish(t, &call, true); check_bo(f, 0, 0);
    REQUIRE(statval("userptr_rebased") > before); teardown(&f);
    pass("queued-generation-empty-root-rebased");

    f = setup(false); before = statval("userptr_retries"); t = start(&call, &f, 2);
    REQUIRE(!madvise(f.p, N, MADV_DONTNEED)); finish(t, &call, true);
    check_bo(f, 0, 0); REQUIRE(statval("userptr_retries") > before); teardown(&f);
    pass("pinned-old-PFN-retried-before-install");

    f = setup(false); before = statval("userptr_resumed"); t = start(&call, &f, 3);
    REQUIRE(!madvise(f.p, N, MADV_DONTNEED));
    REQUIRE(statval("userptr_pins") == 0 && statval("userptr_dma_maps") == 0);
    finish(t, &call, true); check_bo(f, 0, 0);
    REQUIRE(statval("userptr_resumed") > before); teardown(&f);
    pass("installed-PTE-revoked-before-resume");

    /* 第一次RESUME后停worker，等待设备在第二页真实缺页，证明前缀已复制。
     * 再丢掉并重写第一页。如果恢复从头重跑，BO前缀会变0x99，必须断言仍0x31。
     */
    f = setup(false); t = start(&call, &f, 4); wait_stat("fault_records_pending", 1);
    REQUIRE(!madvise(f.p, P, MADV_DONTNEED)); memset(f.p, 0x99, P);
    finish(t, &call, true); check_bo(f, 0x31, 0x31); teardown(&f);
    pass("invalidation-keeps-completed-prefix-no-replay");

    f = setup(false); t = start(&call, &f, 3);
    REQUIRE(!mprotect(f.p, N, PROT_READ)); finish(t, &call, true);
    check_bo(f, 0x31, 0x31); REQUIRE(!mprotect(f.p, N, PROT_READ | PROT_WRITE)); teardown(&f);
    pass("mprotect-read-only-valid-reader-resumes");

    f = setup(true); t = start(&call, &f, 3);
    REQUIRE(!mprotect(f.p, N, PROT_READ)); finish(t, &call, false);
    REQUIRE(!mprotect(f.p, N, PROT_READ | PROT_WRITE)); teardown(&f);
    pass("mprotect-rejects-GPU-writer-error-terminal");

    f = setup(false); t = start(&call, &f, 1); REQUIRE(!munmap(f.p, N)); f.p = NULL;
    finish(t, &call, false); teardown(&f); pass("munmap-no-legal-VMA-error-terminal");

    /* fork要求原用户页形成COW快照。COPY尚未RESUME，子进程应始终看到0x31；
     * 父进程随后GPU写必须经过新的WRITE HMM/COW，不能污染子进程共享旧PFN。 */
    f = setup(true); t = start(&call, &f, 3);
    int barrier[2]; REQUIRE(!pipe(barrier)); pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        close(barrier[1]); char c; REQUIRE(read(barrier[0], &c, 1) == 1);
        for (unsigned i = 0; i < N; i++) REQUIRE(f.p[i] == 0x31);
        _exit(0);
    }
    close(barrier[0]); finish(t, &call, true);
    for (unsigned i = 0; i < N; i++) REQUIRE(f.p[i] == 0x6d);
    REQUIRE(write(barrier[1], "x", 1) == 1); close(barrier[1]); int status;
    REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    teardown(&f); pass("fork-COW-parent-GPU-write-child-isolated");

    f = setup(false); t = start(&call, &f, 2);
    struct drm_gpgpu_userptr_unregister unreg = {INIT(unreg), .handle = f.handle};
    REQUIRE(!ioctl(f.fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &unreg)); f.handle = 0;
    REQUIRE(!pthread_join(t, NULL) && call.result == -1); clean_resources(); teardown(&f);
    pass("unregister-cancels-worker-before-release");

    f = setup(false); before = statval("userptr_nonblock_retry"); command("fault_inject 3");
    call = (struct invocation){.f = &f}; invoke(&call); REQUIRE(!call.result);
    REQUIRE(statval("userptr_nonblock_retry") > before); check_bo(f, 0x31, 0x31); teardown(&f);
    pass("nonblock-callback-refuses-busy-lease");

    f = setup(false); before = statval("fault_stale"); command("fault_inject 1");
    call = (struct invocation){.f = &f}; invoke(&call); REQUIRE(!call.result);
    REQUIRE(statval("fault_stale") > before); check_bo(f, 0x31, 0x31); teardown(&f);
    pass("stale-token-does-not-install-or-complete");

    f = setup(true); command("fault_inject 2"); call = (struct invocation){.f = &f}; invoke(&call);
    REQUIRE(call.result == -1); clean_resources(); teardown(&f); pass("DMA-map-failure-error-and-zero-resources");

    f = setup(false); before = statval("userptr_ack_failures"); t = start(&call, &f, 3);
    command("fault_inject 4"); REQUIRE(!madvise(f.p, N, MADV_DONTNEED));
    finish(t, &call, false); REQUIRE(statval("userptr_ack_failures") > before); teardown(&f);
    pass("quiesce-ACK-failure-reset-before-unpin");

    for (unsigned full = 0; full < 2; full++) {
        f = setup(false); before = statval("fault_stale"); t = start(&call, &f, 2);
        command(full ? "full_reset" : "engine_reset"); finish(t, &call, false);
        REQUIRE(statval("fault_stale") > before); teardown(&f);
        /* 新context必须仍可完成实际COPY，不能只检查旧任务出错就算恢复。 */
        f = setup(false); call = (struct invocation){.f = &f}; invoke(&call);
        REQUIRE(!call.result); check_bo(f, 0x31, 0x31); teardown(&f);
        pass(full ? "full-reset-stale-worker-new-context-works" : "engine-reset-stale-worker-new-context-works");
    }
    f = setup(false); t = start(&call, &f, 5); uint64_t begin = now_ms();
    REQUIRE(!pthread_join(t, NULL) && call.result == -1 && now_ms() - begin < 7000);
    gate(0); clean_resources(); teardown(&f); pass("repair-timeout-terminates-without-extension");

    /* 生命周期/压力模式放在下方，单个进程的CPU VMA、file和注册对象不能串用。 */
    wait_stat("userptr_ranges", 0); before = statval("userptr_mm_released");
    int sockets[2]; REQUIRE(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
    child = fork(); REQUIRE(child >= 0);
    if (!child) {
        close(sockets[0]); struct fixture owner = setup(false);
        send_fd(sockets[1], owner.fd); _exit(0); /* 不手工unregister，真正退出原mm。 */
    }
    close(sockets[1]); int retained = receive_fd(sockets[0]); close(sockets[0]);
    REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    REQUIRE(statval("userptr_mm_released") > before);
    /* 不同mm连一个有效登记ID也不能用于传输；fd仍在，但原地址空间已死。 */
    struct drm_gpgpu_userptr_copy foreign = {INIT(foreign), .flags = GPGPU_USERPTR_COPY_DEMAND,
        .handle = 1, .gpuva = BO_VA, .bytes = P};
    errno = 0; REQUIRE(ioctl(retained, DRM_IOCTL_GPGPU_USERPTR_COPY, &foreign) == -1 && errno == EXDEV);
    REQUIRE(!close(retained)); wait_stat("userptr_ranges", 0); clean_resources();
    pass("mm-exit-retained-file-no-resurrection");

    /* SIGKILL不替驱动释放仍可DMA的页。父进程在缺页等待窗口发kill并reset，
     * waitpid确认原进程真正退出，随后再检查注册和pin已归还。 */
    gate(1); child = fork(); REQUIRE(child >= 0);
    if (!child) {
        struct fixture owner = setup(true); struct invocation job = {.f = &owner};
        invoke(&job); _exit(1); /* 预期被SIGKILL，不允许正常返回伪装成通过。 */
    }
    wait_gate(1); REQUIRE(!kill(child, SIGKILL)); command("engine_reset"); gate(0);
    REQUIRE(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    wait_stat("userptr_ranges", 0); clean_resources(); pass("SIGKILL-pending-task-stops-before-mm-release");

    /* 单engine/单租期仍允许多个进程竞争。EBUSY是背压，有限重试；每个进程
     * 验自己的真实数据，父进程在全部退出后统一检查资源，不能在并发中要求
     * 全局pin始终为0。工作轮数有限，不把无限busy重试当压力测试。 */
    pid_t workers[4];
    for (unsigned w = 0; w < 4; w++) {
        workers[w] = fork(); REQUIRE(workers[w] >= 0);
        if (!workers[w]) {
            struct fixture own = setup(false);
            for (unsigned round = 0; round < 8; round++) {
                unsigned char pattern = 0x40 + 8 * w + round;
                memset(own.p, pattern, N);
                struct invocation job = {.f = &own}; unsigned attempts;
                for (attempts = 0; attempts < 2000; attempts++) {
                    invoke(&job);
                    if (!job.result || job.error != EBUSY) break;
                    pause_ms(1);
                }
                REQUIRE(attempts < 2000 && !job.result);
                check_bo(own, pattern, pattern);
            }
            /* 不调用teardown的全局空闲断言；其他进程仍可能合法持pin。 */
            struct drm_gpgpu_userptr_unregister a = {INIT(a), .handle = own.handle};
            REQUIRE(!ioctl(own.fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &a));
            munmap(own.p, N); munmap(own.bo.map, N); close(own.fd); _exit(0);
        }
    }
    for (unsigned w = 0; w < 4; w++)
        REQUIRE(waitpid(workers[w], &status, 0) == workers[w] && WIFEXITED(status) && !WEXITSTATUS(status));
    wait_stat("userptr_ranges", 0); clean_resources(); pass("four-process-bounded-fault-storm-data-correct");

    /* unbind发生在worker已短pin、但未安装PTE时。ioctl等待已不持SRCU，remove
     * 必须能先停DMA并取消；若仍靠旧的6秒自然超时才能解绑，这项会失败。
     * unbind后不再读旧debugfs路径；重新bind后验证新上下文真实COPY仍能运行。 */
    f = setup(false); t = start(&call, &f, 2); begin = now_ms();
    write_text("/sys/bus/pci/drivers/gpgpu_accel/unbind", "0000:00:04.0");
    REQUIRE(now_ms() - begin < 2000);
    REQUIRE(!pthread_join(t, NULL) && call.result == -1);
    munmap(f.p, N); munmap(f.bo.map, N); close(f.fd);
    write_text("/sys/bus/pci/drivers/gpgpu_accel/bind", "0000:00:04.0");
    f = setup(false); call = (struct invocation){.f = &f}; invoke(&call);
    REQUIRE(!call.result); check_bo(f, 0x31, 0x31); teardown(&f);
    pass("unbind-pinned-worker-bounded-rebind-actual-COPY");
    wait_stat("userptr_ranges", 0); clean_resources();
    printf("4A5_TOTAL=%u PASS\n", cases);
    puts("阶段4A-5并发撤销验收通过");
    return 0;
}

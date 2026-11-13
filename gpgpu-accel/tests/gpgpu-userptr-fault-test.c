// SPDX-License-Identifier: MIT
/*
 * 4A-4 用户态真实验收。编译不需要改动 UAPI，运行必须有 ABI 1.2 设备和
 * USERPTR_REPLAY 驱动；缺能力、缺统计、缺 sysfs 写权限均失败，不静默跳过。
 *
 * 缺页传输入口仍是 USERPTR_COPY，flags=DEMAND；另测 flags=0 的兼容性。
 * REGISTER/UNREGISTER、
 * BO CREATE/CPU PREP/FINI、VM_BIND 都沿用已有接口。CPU 只初始化源/guard
 * 和在同步边界后核对结果，绝不用 CPU memcpy 模拟设备复制或手工修 PTE。
 * 每个成功操作同时要求真实数据正确、逐页 fault/repaired 递增、租期归零，
 * 防止把主动预填 PTE、空跑 ioctl 或仅增加软件计数误判成缺页续跑成功。
 *
 * 运行：gpgpu-userptr-fault-test [accel节点 [debugfs-stats [control [fault_poll_only]]]]
 * control 位置保留给既有 runner，本程序不打开它，也不依赖故障注入命令。
 * 须独占被测设备，无其他任务修改全局统计/参数；需要读 debugfs、写模块参数。
 * 默认先强制 N 测中断路径，再强制 Y 测轮询补偿，正常结束、REQUIRE 失败
 * 和常见终止信号均尝试恢复运行前的 Y/N。SIGKILL/断电无法执行用户态清理。
 * 本测试不注入 stale/fatal：它们被读取并报告，fatal 不得新增；stale 允许
 * 单调增加（过期记录可能被正常丢弃），不能要求它递增来伪造竞争覆盖。
 */
#include "gpgpu-test.h"
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>

/* 直接使用已落地的正式头，不另造 ioctl，不改变任何结构布局。
 * accel_caps 仍为原 QUERY 字段，bit 5 不需要把该字段扩成 64 位。
 */
_Static_assert(GPGPU_USERPTR_COPY_DEMAND == (1U << 0), "frozen demand flag");
_Static_assert(GPGPU_ACCEL_CAP_USERPTR_REPLAY == (1ULL << 5), "frozen replay cap");
_Static_assert(GPGPU_USERPTR_DEMAND_TIMEOUT_MS == 6000U, "demand timeout");
_Static_assert(GPGPU_USERPTR_MAX_BYTES == (1U << 20), "one MiB maximum");
_Static_assert(sizeof(struct drm_gpgpu_query) == 72, "unchanged query layout");
_Static_assert(sizeof(struct drm_gpgpu_userptr_register) == 40, "register layout");
_Static_assert(sizeof(struct drm_gpgpu_userptr_unregister) == 24, "unregister layout");
_Static_assert(sizeof(struct drm_gpgpu_userptr_copy) == 48, "copy layout");
_Static_assert(offsetof(struct drm_gpgpu_userptr_copy, offset) == 24, "copy alignment");

#define PAGE_BYTES 4096U
#define RANGE_BYTES (4U * PAGE_BYTES)
#define MAX_BYTES (1U << 20)
#define BO_VA 0x1000000ULL
/* DEMAND 同步预算是 6 秒，原 QUERY 保留主动路径的 2 秒语义；
 * 实测墙钟额外留 1 秒给唤醒/调度和清理。
 * 这不是放宽驱动的 timeout，也不把成功耗时用作“确实缺页”的证据。
 */
#define WALL_LIMIT_NS 7000000000ULL

static const char *stats_path = "/sys/kernel/debug/accel/0/gpgpu/stats";
static const char *poll_path = "/sys/module/gpgpu_accel/parameters/fault_poll_only";
static char original_poll;
static volatile sig_atomic_t restore_needed;
static unsigned cases;

enum stat_id { RECEIVED, REPAIRED, STALE, FATAL, PINS, DMA_MAPS, RANGES, STAT_COUNT };
static const char *const stat_names[STAT_COUNT] = {
    "fault_received", "fault_repaired", "fault_stale", "fault_fatal",
    "userptr_pins", "userptr_dma_maps", "userptr_ranges"
};
struct snapshot { uint64_t v[STAT_COUNT]; };
struct range { unsigned char *reservation, *p; size_t bytes; uint32_t handle; };

static void pass(const char *name)
{
    /* 只有本项的数据、计数、资源断言全部结束才输出 PASS。最终仍需 TOTAL
     * 和进程退出码，不能把某个中间 PASS 当成整套验收成功。
     */
    printf("4A4 %02u PASS %s\n", ++cases, name);
}

static struct snapshot read_stats(void)
{
    struct snapshot s = {0};
    bool seen[STAT_COUNT] = {false};
    FILE *f = fopen(stats_path, "r");
    char *line = NULL;
    size_t capacity = 0;
    REQUIRE(f);
    /* debugfs 同时含十六进制诊断字段，不能用全文件 fscanf(十进制) 遇到
     * 非目标行就提前停读。逐行只解析要求的键，缺失/重复/负数均明确失败。
     * 每次重新打开取得操作后的快照；这些字段本身并不承诺原子联合采样。
     */
    while (getline(&line, &capacity, f) >= 0) {
        char key[80], number[80], trailing;
        int columns = sscanf(line, "%79s %79s %c", key, number, &trailing);
        if (columns < 1) continue;
        for (unsigned i = 0; i < STAT_COUNT; i++) {
            if (strcmp(key, stat_names[i])) continue;
            REQUIRE(columns == 2 && !seen[i]);
            REQUIRE(number[0] >= '0' && number[0] <= '9');
            char *end;
            errno = 0;
            unsigned long long value = strtoull(number, &end, 10);
            REQUIRE(!errno && !*end && value <= UINT64_MAX);
            s.v[i] = (uint64_t)value;
            seen[i] = true;
        }
    }
    REQUIRE(!ferror(f));
    free(line);
    REQUIRE(!fclose(f));
    for (unsigned i = 0; i < STAT_COUNT; i++) {
        if (!seen[i]) fprintf(stderr, "缺少 debugfs 字段：%s\n", stat_names[i]);
        REQUIRE(seen[i]);
    }
    return s;
}

static void clean(struct snapshot s)
{
    /* pins/maps 是活跃量，不是历史累计量；同步 ioctl 返回时必须已撤根、
     * DMA unmap 和 unpin，不能等 UNREGISTER/close 掩盖任务结束时的泄漏。
     */
    REQUIRE(s.v[PINS] == 0 && s.v[DMA_MAPS] == 0);
}

static void fault_progress(struct snapshot before, struct snapshot after)
{
    for (unsigned i = RECEIVED; i <= FATAL; i++) REQUIRE(after.v[i] >= before.v[i]);
    REQUIRE(after.v[FATAL] == before.v[FATAL]);
    clean(after);
}

static void progress(struct snapshot before, struct snapshot after)
{
    fault_progress(before, after);
    REQUIRE(after.v[RANGES] == before.v[RANGES]);
}

/* 从真实 /proc/interrupts 汇总名为 gpgpu-accel-fault 的每 CPU 累计值。
 * 在线 CPU 数由表头读取，不能固定只取 CPU0，也不能误把 MSI 向量号算进去。
 * 多个同名 action 的计数相加；本验收要求被测设备独占，因此不应有旁路流量。
 * 未提供该文件/该名称或格式不可识别时，明确报告证据不可用，不把它当成 0。
 */
static bool fault_interrupts(uint64_t *total)
{
    FILE *f = fopen("/proc/interrupts", "r");
    if (!f) return false;
    char *line = NULL;
    size_t capacity = 0;
    unsigned cpus = 0, matches = 0;
    bool valid = getline(&line, &capacity, f) >= 0;
    char *save = NULL;
    if (valid) {
        for (char *token = strtok_r(line, " \t\r\n", &save); token;
             token = strtok_r(NULL, " \t\r\n", &save)) {
            if (strncmp(token, "CPU", 3) || !isdigit((unsigned char)token[3])) {
                valid = false;
                break;
            }
            char *end;
            (void)strtoul(token + 3, &end, 10);
            if (*end) { valid = false; break; }
            cpus++;
        }
    }
    *total = 0;
    while (valid && cpus && getline(&line, &capacity, f) >= 0) {
        const char *name = "gpgpu-accel-fault";
        char *action = strstr(line, name);
        if (!action) continue;
        char next = action[strlen(name)];
        if ((action != line && !isspace((unsigned char)action[-1]) && action[-1] != ',') ||
            (next && !isspace((unsigned char)next) && next != ',')) continue;
        char *p = strchr(line, ':');
        if (!p || p >= action) { valid = false; break; }
        p++;
        for (unsigned i = 0; i < cpus; i++) {
            while (isspace((unsigned char)*p)) p++;
            if (!isdigit((unsigned char)*p)) { valid = false; break; }
            char *end;
            errno = 0;
            unsigned long long value = strtoull(p, &end, 10);
            if (errno || !isspace((unsigned char)*end) || value > UINT64_MAX - *total) {
                valid = false;
                break;
            }
            *total += (uint64_t)value;
            p = end;
        }
        matches++;
    }
    if (ferror(f)) valid = false;
    free(line);
    if (fclose(f)) valid = false;
    return valid && cpus && matches;
}

/* sysfs 每次重新 open，从 offset 0 写入完整布尔值；失败时保留待恢复标记。
 * 此函数只使用异步信号安全的 open/write/close，也供终止信号清理调用。
 */
static bool write_poll_raw(char value)
{
    int fd = open(poll_path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char text[2] = {value, '\n'};
    ssize_t n;
    do { n = write(fd, text, sizeof(text)); } while (n < 0 && errno == EINTR);
    int ret = close(fd);
    return n == (ssize_t)sizeof(text) && !ret;
}

static char read_poll(void)
{
    FILE *f = fopen(poll_path, "r");
    char value = 0, extra;
    REQUIRE(f);
    REQUIRE(fscanf(f, " %c %c", &value, &extra) == 1);
    REQUIRE(!ferror(f) && !fclose(f));
    REQUIRE(value == 'Y' || value == 'N');
    return value;
}

static void restore_poll(void)
{
    if (!restore_needed) return;
    if (write_poll_raw(original_poll)) restore_needed = 0;
    else fprintf(stderr, "恢复 %s=%c 失败，请人工恢复\n", poll_path, original_poll);
}

static void interrupted(int signo)
{
    if (restore_needed && !write_poll_raw(original_poll)) {
        static const char message[] = "fault_poll_only 恢复失败，请人工恢复\n";
        ssize_t ignored = write(STDERR_FILENO, message, sizeof(message) - 1);
        (void)ignored;
    }
    _exit(128 + signo);
}

static void set_poll(char value)
{
    restore_needed = 1; /* 在尝试写之前登记；包括写成功但读回断言失败的路径。 */
    REQUIRE(write_poll_raw(value));
    REQUIRE(read_poll() == value);
}

static void check_residency(struct range r, size_t offset, size_t bytes)
{
    unsigned char resident[MAX_BYTES / PAGE_BYTES];
    REQUIRE(!mincore(r.p, r.bytes, resident));
    for (size_t i = 0; i < r.bytes / PAGE_BYTES; i++) {
        bool touched = bytes && i >= offset / PAGE_BYTES &&
                       i <= (offset + bytes - 1U) / PAGE_BYTES;
        REQUIRE(!!(resident[i] & 1U) == touched);
    }
}

static struct range new_range(int fd, size_t bytes, unsigned perms)
{
    REQUIRE(bytes && bytes <= MAX_BYTES && !(bytes % PAGE_BYTES));
    size_t total = bytes + 2U * PAGE_BYTES;
    unsigned char *base = mmap(NULL, total, PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    REQUIRE(base != MAP_FAILED);
    REQUIRE((uintptr_t)base + total <= 0x80000000ULL);
    unsigned char *p = base + PAGE_BYTES;
    REQUIRE(!mprotect(p, bytes, PROT_READ | PROT_WRITE));
    /* CPU/GPU 页粒度均为 4KiB。无 THP 的内核可返回 EINVAL，不能误报失败。
     * 左右 PROT_NONE 页不注册；它们拦住越界，页内 guard 则由逐字节比较验证。
     */
    int advice = madvise(p, bytes, MADV_NOHUGEPAGE);
    REQUIRE(!advice || errno == EINVAL);
    struct drm_gpgpu_userptr_register a = {
        INIT(a), .cpu_va = (uintptr_t)p, .bytes = bytes, .perms = perms
    };
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &a));
    REQUIRE(a.handle);
    clean(read_stats()); /* REGISTER 不得常驻 pin/DMA map，也不能 CPU 预触页。 */
    struct range r = {base, p, bytes, a.handle};
    check_residency(r, 0, 0);
    return r;
}

static void release_range(int fd, struct range r)
{
    struct drm_gpgpu_userptr_unregister a = {INIT(a), .handle = r.handle};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &a));
    REQUIRE(!munmap(r.reservation, r.bytes + 2U * PAGE_BYTES));
    clean(read_stats());
}

/* 页号参与模式，避免每页相同的 256 字节循环掩盖页序错误、旧页或错误 offset。
 * seed 只标识该轮数据，不是设备地址。所有比较都在 COPY 同步返回后进行。
 */
static unsigned char pattern(size_t i, unsigned seed)
{
    return (unsigned char)(i * 37U + (i >> 8) * 17U + (i >> 12) * 53U +
                           (i >> 16) * 11U + seed * 29U);
}

static void fill_user(struct range r, unsigned seed)
{
    for (size_t i = 0; i < r.bytes; i++) r.p[i] = pattern(i, seed);
}

static void mismatch(const char *where, size_t i, unsigned actual, unsigned expected)
{
    fprintf(stderr, "%s 数据不符：offset=%zu actual=%02x expected=%02x\n",
            where, i, actual, expected);
    exit(1);
}

static void check_user(struct range r, size_t offset, size_t bytes, size_t bo_offset,
                       unsigned bo_seed, unsigned guard_seed, bool zero_guard)
{
    for (size_t i = 0; i < r.bytes; i++) {
        unsigned char expected = i >= offset && i - offset < bytes ?
            pattern(bo_offset + i - offset, bo_seed) :
            (zero_guard ? 0 : pattern(i, guard_seed));
        if (r.p[i] != expected) mismatch("userptr/guard", i, r.p[i], expected);
    }
}

static void check_user_pattern(struct range r, unsigned seed)
{
    for (size_t i = 0; i < r.bytes; i++)
        if (r.p[i] != pattern(i, seed)) mismatch("userptr/source", i, r.p[i], pattern(i, seed));
}

static void fill_bo(int fd, struct bo b, unsigned seed)
{
    cpu(fd, b, false);
    for (size_t i = 0; i < b.bytes; i++) b.map[i] = pattern(i, seed);
    cpu(fd, b, true);
}

static void check_bo(int fd, struct bo b, size_t offset, size_t bytes,
                     size_t user_offset, unsigned user_seed, unsigned guard_seed)
{
    cpu(fd, b, false);
    for (size_t i = 0; i < b.bytes; i++) {
        unsigned char expected = i >= offset && i - offset < bytes ?
            pattern(user_offset + i - offset, user_seed) : pattern(i, guard_seed);
        if (b.map[i] != expected) mismatch("BO/guard", i, b.map[i], expected);
    }
    cpu(fd, b, true);
}

static void discard_user(struct range r)
{
    REQUIRE(!madvise(r.p, r.bytes, MADV_DONTNEED));
    check_residency(r, 0, 0);
    /* 这里之后直到 COPY 返回，CPU 不读也不写该范围。由设备写触发 worker
     * 取得真实可写页，不能先 memset 目标页使“真实写需求页”退化为已驻留写。
     */
}

struct invocation {
    int fd, result, error;
    struct drm_gpgpu_userptr_copy args;
    uint64_t elapsed_ns;
};

static void *invoke(void *opaque)
{
    struct invocation *v = opaque;
    struct timespec begin, end;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &begin));
    /* 不重试 EINTR：COPY 是否已发生不能靠用户态重新提交猜测。 */
    v->result = ioctl(v->fd, DRM_IOCTL_GPGPU_USERPTR_COPY, &v->args);
    v->error = errno; /* 线程本地 errno 必须在本线程保存。 */
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &end));
    int64_t elapsed = (int64_t)(end.tv_sec - begin.tv_sec) * 1000000000LL +
                      end.tv_nsec - begin.tv_nsec;
    REQUIRE(elapsed >= 0);
    v->elapsed_ns = (uint64_t)elapsed;
    return NULL;
}

static void demand(int fd, struct range r, unsigned direction, size_t offset,
                   size_t bo_offset, size_t bytes, bool in_thread)
{
    REQUIRE(bytes && offset <= r.bytes && bytes <= r.bytes - offset);
    REQUIRE(bo_offset <= MAX_BYTES && bytes <= MAX_BYTES - bo_offset);
    struct snapshot before = read_stats();
    clean(before);
    struct invocation v = {.fd = fd, .args = {
        INIT(v.args), .flags = GPGPU_USERPTR_COPY_DEMAND, .handle = r.handle,
        .direction = direction, .offset = offset, .gpuva = BO_VA + bo_offset, .bytes = bytes
    }};
    if (in_thread) {
        /* 新 pthread 与注册者共享 mm，但 current/task 不同；既验证下一 job
         * 必须重新补页，也验证 worker 绑定的是注册 mm 而非某个已退出任务。
         * 不使用 fork：旧 REGISTER 合同明确不允许跨 mm 复用 handle。
         */
        pthread_t thread;
        REQUIRE(!pthread_create(&thread, NULL, invoke, &v));
        REQUIRE(!pthread_join(thread, NULL));
    } else {
        invoke(&v);
    }
    if (v.result) fprintf(stderr, "DEMAND COPY 失败：direction=%u offset=%zu bytes=%zu errno=%d\n",
                          direction, offset, bytes, v.error);
    REQUIRE(v.result == 0 && v.elapsed_ns < WALL_LIMIT_NS);
    struct snapshot after = read_stats();
    progress(before, after);
    uint64_t pages = ((offset % PAGE_BYTES) + bytes + PAGE_BYTES - 1U) / PAGE_BYTES;
    /* 每次任务均以空 userptr PTE 开始，worker 按缺页补一页再 RESUME。
     * 因而跨 N 页至少应看到 N 次收到，且精确修复 N 页；允许额外过期记录，但不能只因
     * 计数增加一次就掩盖预先批量补全其余页。普通 BO 端始终已 VM_BIND。
     */
    REQUIRE(after.v[RECEIVED] - before.v[RECEIVED] >= pages);
    REQUIRE(after.v[REPAIRED] - before.v[REPAIRED] == pages);
    printf("4A4 COPY direction=%u pages=%" PRIu64 " received=+%" PRIu64
           " repaired=+%" PRIu64 " stale=+%" PRIu64 " fatal=+%" PRIu64
           " elapsed_ms=%.3f thread=%u\n", direction, pages,
           after.v[RECEIVED] - before.v[RECEIVED], after.v[REPAIRED] - before.v[REPAIRED],
           after.v[STALE] - before.v[STALE], after.v[FATAL] - before.v[FATAL],
           v.elapsed_ns / 1000000.0, (unsigned)in_thread);
}

static void to_bo(int fd, struct bo b, struct range r, size_t offset, size_t bo_offset,
                  size_t bytes, unsigned user_seed, unsigned guard_seed, bool in_thread)
{
    /* 调用方准备 userptr 源；这样连续两任务之间可以明确不触碰/失效源 VMA。 */
    fill_bo(fd, b, guard_seed);
    demand(fd, r, GPGPU_USERPTR_TO_GPUVA, offset, bo_offset, bytes, in_thread);
    check_bo(fd, b, bo_offset, bytes, offset, user_seed, guard_seed);
    check_user_pattern(r, user_seed);
}

static void to_user(int fd, struct bo b, struct range r, size_t offset, size_t bo_offset,
                    size_t bytes, unsigned bo_seed, unsigned guard_seed, bool untouched)
{
    fill_bo(fd, b, bo_seed);
    if (untouched) discard_user(r);
    else fill_user(r, guard_seed);
    demand(fd, r, GPGPU_USERPTR_TO_USERPTR, offset, bo_offset, bytes, false);
    /* 必须在 check_user 读取 guard 之前检查：否则 CPU 读零页会污染驻留证据。
     * 对部分复制，未触及页仍应不驻留，抓住 worker 顺手补全整个登记的错误。
     */
    if (untouched) check_residency(r, offset, bytes);
    check_user(r, offset, bytes, bo_offset, bo_seed, guard_seed, untouched);
    check_bo(fd, b, 0, 0, 0, 0, bo_seed); /* 源 BO 全部不变。 */
}

static void reject(int fd, struct bo b, struct range r, unsigned direction,
                   uint32_t flags, size_t bytes, int expected_error,
                   unsigned user_seed, unsigned bo_seed)
{
    struct snapshot before = read_stats();
    struct invocation v = {.fd = fd, .args = {
        INIT(v.args), .flags = flags, .handle = r.handle, .direction = direction,
        .gpuva = BO_VA, .bytes = bytes
    }};
    invoke(&v);
    if (v.result != -1 || v.error != expected_error)
        fprintf(stderr, "拒绝检查不符：flags=%#x direction=%u ret=%d errno=%d expected=%d\n",
                flags, direction, v.result, v.error, expected_error);
    REQUIRE(v.result == -1 && v.error == expected_error && v.elapsed_ns < WALL_LIMIT_NS);
    struct snapshot after = read_stats();
    progress(before, after);
    REQUIRE(after.v[RECEIVED] == before.v[RECEIVED]);
    REQUIRE(after.v[REPAIRED] == before.v[REPAIRED]);
    /* 参数/登记权限错误须在提交前拒绝；返回错误同时偷偷复制也算失败。 */
    check_user_pattern(r, user_seed);
    check_bo(fd, b, 0, 0, 0, 0, bo_seed);
}

int main(int argc, char **argv)
{
    if (argc > 5 || (argc > 1 && !strcmp(argv[1], "--help"))) {
        fprintf(argc > 5 ? stderr : stdout,
                "用法：%s [accel节点 [debugfs-stats [control [fault_poll_only]]]]\n"
                "control 是兼容 runner 的保留参数，实际只使用 sysfs 模块参数。\n"
                "需 ABI1.2/REPLAY、独占设备、debugfs 读权限和模块参数 Y/N 写权限。\n",
                argv[0]);
        return argc > 5 ? 1 : 0;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *node = argc > 1 ? argv[1] : "/dev/accel/accel0";
    if (argc > 2) stats_path = argv[2];
    if (argc > 4) poll_path = argv[4];
    REQUIRE(sysconf(_SC_PAGESIZE) == PAGE_BYTES);
    int fd = open(node, O_RDWR | O_CLOEXEC);
    REQUIRE(fd >= 0);
    struct drm_gpgpu_query q = {INIT(q)};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_QUERY, &q));
    REQUIRE((q.device_abi >> 16) == 1 && (q.device_abi & 0xffffU) >= 2);
    REQUIRE(q.accel_caps & GPGPU_ACCEL_CAP_USERPTR_COPY);
    REQUIRE(q.accel_caps & GPGPU_ACCEL_CAP_USERPTR_REPLAY);
    REQUIRE(q.page_size == PAGE_BYTES && q.gpuva_bits == 32);
    struct drm_gpgpu_userptr_query limits = {INIT(limits)};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_USERPTR_QUERY, &limits));
    REQUIRE(limits.max_range_bytes == MAX_BYTES);
    REQUIRE(limits.max_ranges == GPGPU_USERPTR_MAX_RANGES);
    REQUIRE(limits.copy_timeout_ms == GPGPU_USERPTR_COPY_TIMEOUT_MS);
    struct snapshot initial = read_stats();
    clean(initial);
    REQUIRE(initial.v[RANGES] == 0);
    original_poll = read_poll();
    REQUIRE(!atexit(restore_poll));
    struct sigaction action = {.sa_handler = interrupted};
    REQUIRE(!sigemptyset(&action.sa_mask));
    REQUIRE(!sigaction(SIGINT, &action, NULL));
    REQUIRE(!sigaction(SIGTERM, &action, NULL));
    REQUIRE(!sigaction(SIGHUP, &action, NULL));
    set_poll('N');
    printf("4A4 ABI=%u.%u max_bytes=%u active_timeout_ms=%u demand_timeout_ms=%u"
           " original_fault_poll_only=%c\n",
           q.device_abi >> 16, q.device_abi & 0xffffU, limits.max_range_bytes,
           limits.copy_timeout_ms, GPGPU_USERPTR_DEMAND_TIMEOUT_MS, original_poll);
    pass("query-replay-contract");

    struct bo b = create(fd, MAX_BYTES);
    struct drm_gpgpu_bind_op op = mapping(b, BO_VA, RW);
    bind_wait(fd, &op, 1);
    struct range a = new_range(fd, RANGE_BYTES, RW);
    struct range other = new_range(fd, RANGE_BYTES, RW);
    struct snapshot registered = read_stats();
    fault_progress(initial, registered);
    REQUIRE(registered.v[RANGES] == 2);
    REQUIRE(registered.v[RECEIVED] == initial.v[RECEIVED]);
    REQUIRE(registered.v[REPAIRED] == initial.v[REPAIRED]);
    pass("register-no-prefault-no-pin");

    /* 独立的一页全新匿名映射，从 mmap、REGISTER 到 GPU 写入前不进行任何
     * CPU load/store，也不用 MADV_DONTNEED 把旧页伪装为“首次触页”。
     */
    struct range virgin = new_range(fd, PAGE_BYTES, RW);
    fill_bo(fd, b, 31);
    check_residency(virgin, 0, 0);
    demand(fd, virgin, GPGPU_USERPTR_TO_USERPTR, 0, 37U, PAGE_BYTES, false);
    check_residency(virgin, 0, PAGE_BYTES);
    check_user(virgin, 0, PAGE_BYTES, 37U, 31, 0, true);
    check_bo(fd, b, 0, 0, 0, 0, 31);
    release_range(fd, virgin);
    pass("virgin-anonymous-one-page-GPU-write-CPU-fault-in");

    fill_user(a, 1);
    to_bo(fd, b, a, 0, PAGE_BYTES, a.bytes, 1, 2, false);
    pass("multi-page-user-to-BO");
    to_user(fd, b, a, 0, 2U * PAGE_BYTES, a.bytes, 3, 0, true);
    pass("BO-to-untouched-user-real-write-faults");

    /* user offset 和 BO offset 故意不同。user 端从页尾前 3 字节开始跨 4 页，
     * 两端复制区前后每个字节都检查，包括两端页内未复制的 guard。
     */
    size_t offset = PAGE_BYTES - 3U, bo_offset = PAGE_BYTES + 11U;
    size_t bytes = 2U * PAGE_BYTES + 17U;
    fill_user(a, 4);
    to_bo(fd, b, a, offset, bo_offset, bytes, 4, 5, false);
    pass("unaligned-user-to-BO-cross-page-guards");
    to_user(fd, b, a, offset, bo_offset, bytes, 6, 7, false);
    pass("unaligned-BO-to-user-cross-page-guards");

    /* 两个已存在的登记交替发起任务，每次均需空 PTE 补页，不能把上一个
     * handle 的 DMA/PFN/临时根用于另一个范围。分别校验活跃源和非活跃范围。
     */
    fill_user(a, 8);
    fill_user(other, 9);
    for (unsigned i = 0; i < 4; i++) {
        struct range active = i & 1U ? other : a;
        to_bo(fd, b, active, PAGE_BYTES - 5U, 29U, 2U * PAGE_BYTES + 13U,
              i & 1U ? 9 : 8, 10U + i, false);
        check_user_pattern(i & 1U ? a : other, i & 1U ? 8 : 9);
    }
    pass("alternating-ranges-consecutive-page-faults");

    /* 同 handle、同 VMA、不 madvise/mprotect/重注册；第二次换 pthread，
     * 唯一必要的重新缺页原因应是上一 job 结束撤销了临时 PTE/物理租期。
     */
    to_bo(fd, b, a, 0, 0, a.bytes, 8, 14, false);
    to_bo(fd, b, a, 0, 0, a.bytes, 8, 15, true);
    pass("same-range-next-task-refaults");

    struct range readonly = new_range(fd, 2U * PAGE_BYTES, GPGPU_ACCEL_PERM_READ);
    fill_user(readonly, 16);
    REQUIRE(!mprotect(readonly.p, readonly.bytes, PROT_READ));
    to_bo(fd, b, readonly, 0, 0, readonly.bytes, 16, 17, false);
    fill_bo(fd, b, 18);
    reject(fd, b, readonly, GPGPU_USERPTR_TO_USERPTR, GPGPU_USERPTR_COPY_DEMAND,
           readonly.bytes, EACCES, 16, 18);
    release_range(fd, readonly);
    pass("readonly-range-reads-but-rejects-write");

    /* BIT31 是冻结接口之外的未知位；分别测试单独置位和与 DEMAND 组合。
     * 不能把合法的 bit0 当成负例。正反两个方向均不得
     * 将未知位静默忽略，也不得在返回 EINVAL 前触发设备/改写任意数据。
     */
    const uint32_t bad_flags[] = {1U << 31, GPGPU_USERPTR_COPY_DEMAND | (1U << 31)};
    fill_bo(fd, b, 19);
    for (size_t i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); i++)
        for (unsigned direction = 0; direction < 2; direction++)
            reject(fd, b, a, direction, bad_flags[i], a.bytes, EINVAL, 8, 19);
    pass("illegal-flags-rejected-both-directions");

    struct range maximum = new_range(fd, MAX_BYTES, RW);
    /* 同一 1MiB 登记仅写跨页的 17 字节：只允许两页 CPU fault-in，其他页
     * mincore 必须仍不驻留，且 repaired 精确增加 2，而不是登记总页数 256。
     */
    to_user(fd, b, maximum, 3U * PAGE_BYTES - 5U, 53U, 17U, 32, 0, true);
    pass("one-MiB-range-only-touched-pages-repaired");
    struct timespec composite_begin, composite_end;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &composite_begin));
    fill_user(maximum, 20);
    to_bo(fd, b, maximum, 0, 0, MAX_BYTES, 20, 21, false);
    pass("one-MiB-user-to-BO");
    to_user(fd, b, maximum, 0, 0, MAX_BYTES, 22, 0, true);
    pass("one-MiB-BO-to-untouched-user");
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &composite_end));
    int64_t composite_ns = (int64_t)(composite_end.tv_sec - composite_begin.tv_sec) *
                           1000000000LL + composite_end.tv_nsec - composite_begin.tv_nsec;
    /* 两次完整 1MiB ioctl 顺序执行，不在用户态拆成 256 个独立预算的请求。
     * 每次 demand 已检查 6 秒预算加 1 秒调度容差；整段包括数据检查限制 14 秒，
     * 避免设备内部复合 COPY 错把每个分片都重新给予完整的同步超时。
     */
    REQUIRE(composite_ns >= 0 && (uint64_t)composite_ns < 2U * WALL_LIMIT_NS);
    printf("4A4 COMPOSITE bytes=%u copies=2 elapsed_ms=%.3f wall_limit_ms=14000\n",
           MAX_BYTES, composite_ns / 1000000.0);
    pass("one-MiB-sequential-composite-time-bounded");
    fill_user(maximum, 23);
    fill_bo(fd, b, 24);
    for (unsigned direction = 0; direction < 2; direction++)
        reject(fd, b, maximum, direction, GPGPU_USERPTR_COPY_DEMAND,
               (size_t)MAX_BYTES + 1U, EINVAL, 23, 24);
    release_range(fd, maximum);
    pass("over-one-MiB-rejected-without-transfer");

    /* 此参数合同只屏蔽 fault IRQ bit3，不屏蔽完成 IRQ。无需 debugfs inject
     * 或用户态补页：读回 Y 后仍必须完整传输、逐页修复并回收资源，方能证明
     * 在 fault 中断不可用时 worker 被轮询补偿唤起；仅看到 poll 计数不够。
     */
    set_poll('Y');
    uint64_t irq_before = 0, irq_after = 0;
    bool irq_available = fault_interrupts(&irq_before);
    fill_user(other, 25);
    to_bo(fd, b, other, offset, bo_offset, bytes, 25, 26, false);
    REQUIRE(read_poll() == 'Y');
    pass("fault-poll-only-user-to-BO-recovers");
    to_user(fd, b, other, offset, bo_offset, bytes, 27, 0, true);
    REQUIRE(read_poll() == 'Y');
    bool irq_after_available = fault_interrupts(&irq_after);
    if (irq_available) {
        REQUIRE(irq_after_available);
        REQUIRE(irq_after == irq_before);
        printf("4A4 POLL_IRQ gpgpu-accel-fault before=%" PRIu64 " after=%" PRIu64
               " delta=0\n", irq_before, irq_after);
    } else {
        printf("4A4 POLL_IRQ unavailable: /proc/interrupts 无可解析的 gpgpu-accel-fault\n");
    }
    pass("fault-poll-only-real-write-recovers");
    set_poll('N');
    to_user(fd, b, a, 0, 0, a.bytes, 28, 0, true);
    pass("fault-IRQ-mode-restored-and-recovers");

    /* ABI1.2 仍需接受原 flags=0 主动准备路径。它应正确复制、立即撤销租期，
     * 且不产生 DEMAND fault/repaired；不能因为新增 REPLAY 就强制所有 COPY 缺页。
     */
    fill_user(a, 29);
    fill_bo(fd, b, 30);
    struct snapshot active_before = read_stats();
    struct invocation active = {.fd = fd, .args = {
        INIT(active.args), .handle = a.handle, .direction = GPGPU_USERPTR_TO_GPUVA,
        .gpuva = BO_VA, .bytes = a.bytes
    }};
    invoke(&active);
    REQUIRE(!active.result && active.elapsed_ns < WALL_LIMIT_NS);
    struct snapshot active_after = read_stats();
    progress(active_before, active_after);
    REQUIRE(active_after.v[RECEIVED] == active_before.v[RECEIVED]);
    REQUIRE(active_after.v[REPAIRED] == active_before.v[REPAIRED]);
    check_bo(fd, b, 0, a.bytes, 0, 29, 30);
    check_user_pattern(a, 29);
    pass("ABI1.2-original-active-COPY-compatible");

    struct drm_gpgpu_context_status cs = {INIT(cs)};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_CONTEXT_STATUS, &cs));
    REQUIRE(cs.state == GPGPU_ACCEL_CONTEXT_READY);
    release_range(fd, a);
    release_range(fd, other);
    op = (struct drm_gpgpu_bind_op){.gpuva = BO_VA, .bytes = b.bytes,
                                   .op = GPGPU_ACCEL_BIND_UNMAP};
    bind_wait(fd, &op, 1);
    destroy(fd, b);
    REQUIRE(!close(fd));
    struct snapshot final = read_stats();
    progress(initial, final); /* 范围数回到初始 0，fatal 不增，pin/map 为 0。 */
    REQUIRE(final.v[RECEIVED] > initial.v[RECEIVED]);
    REQUIRE(final.v[REPAIRED] > initial.v[REPAIRED]);
    set_poll(original_poll);
    restore_needed = 0; /* 已写入且读回；失败则 atexit 继续尝试恢复。 */
    pass("context-ready-final-zero-pins-maps-ranges-and-parameter-restored");
    printf("4A4 STATS received=+%" PRIu64 " repaired=+%" PRIu64
           " stale=+%" PRIu64 " fatal=+%" PRIu64 " userptr_pins=0 userptr_dma_maps=0\n",
           final.v[RECEIVED] - initial.v[RECEIVED], final.v[REPAIRED] - initial.v[REPAIRED],
           final.v[STALE] - initial.v[STALE], final.v[FATAL] - initial.v[FATAL]);
    printf("4A4_TOTAL=%u PASS\n", cases);
    puts("阶段4A-4缺页验收通过");
    return 0;
}

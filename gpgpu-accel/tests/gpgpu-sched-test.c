// SPDX-License-Identifier: MIT
/* 3C 的 guest 行为验收：通过真实 ioctl/IRQ/PCI DMA，不用假 fence 冒充设备完成。 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/sync_file.h>
#include <drm/gpgpu_accel.h>

#define HEADER(t) .size = sizeof(t), .version = GPGPU_ACCEL_UAPI_VERSION
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d %s errno=%d\n", \
    __func__, __LINE__, #x, errno); exit(1); } } while (0)
/* 每个设备file一条测试timeline；point只代表用户进度，不是硬件transport序号。 */
struct device { int fd; uint32_t timeline; uint64_t point; };

static uint32_t sync_create(int fd)
{
    struct drm_syncobj_create s = { 0 };
    CHECK(ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &s) == 0);
    return s.handle;
}

/* 每次独立open有新entity；timeline只供本测试保存进度，不由内核自动创建。 */
static struct device device_open(const char *node)
{
    struct device d = { .fd = open(node, O_RDWR | O_CLOEXEC) };
    CHECK(d.fd >= 0);
    d.timeline = sync_create(d.fd);
    return d;
}

static void pause_ms(unsigned ms)
{
    struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static uint32_t bo_create(int fd, unsigned domain, uint64_t bytes)
{
    struct drm_gpgpu_bo_create b = {
        HEADER(struct drm_gpgpu_bo_create), .domain = domain, .bytes = bytes,
    };
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &b) == 0);
    return b.handle;
}

static void bo_close(int fd, uint32_t handle)
{
    struct drm_gem_close b = { .handle = handle };
    CHECK(ioctl(fd, DRM_IOCTL_GEM_CLOSE, &b) == 0);
}

static void *bo_map(int fd, uint32_t handle, size_t bytes)
{
    struct drm_gpgpu_bo_mmap_offset m = {
        HEADER(struct drm_gpgpu_bo_mmap_offset), .handle = handle,
    };
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_MMAP_OFFSET, &m) == 0);
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
    CHECK(p != MAP_FAILED);
    return p;
}

/* 对CPU mmap指针进行读写前后仍需PREP/FINI，mmap本身不承担DMA cache同步。 */
static void cpu(int fd, uint32_t handle, int begin, unsigned access)
{
    struct drm_gpgpu_cpu_access a = {
        HEADER(struct drm_gpgpu_cpu_access), .handle = handle, .access = access,
        .timeout_ns = begin ? 5000000000ULL : 0,
    };
    CHECK(ioctl(fd, begin ? DRM_IOCTL_GPGPU_CPU_PREP : DRM_IOCTL_GPGPU_CPU_FINI, &a) == 0);
}

static uint32_t import_bo(int fd, int prime)
{
    struct drm_prime_handle p = { .fd = prime };
    CHECK(ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p) == 0);
    return p.handle;
}

static int export_bo(int fd, uint32_t handle)
{
    struct drm_prime_handle p = { .handle = handle, .flags = DRM_CLOEXEC | DRM_RDWR };
    CHECK(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) == 0);
    return p.fd;
}

/* timeline wait 只检查完成进度。负错误要从 sync_file 状态观察，不能只看 wait 成功。 */
static void wait_point(struct device *d, uint64_t point)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct drm_syncobj_timeline_wait w = {
        .handles = (uintptr_t)&d->timeline, .points = (uintptr_t)&point,
        .count_handles = 1, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
        .timeout_nsec = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + 10000000000LL,
    };
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w) == 0);
}

/* 将某个timeline点转入临时binary再导出独立fd。导出必须足够早，
 * 若旧点已被chain GC，事后查询不能重建当初错误；临时handle可立即销毁。 */
static int point_fd(struct device *d, uint64_t point)
{
    uint32_t temporary = sync_create(d->fd);
    struct drm_syncobj_transfer t = {
        .src_handle = d->timeline, .dst_handle = temporary, .src_point = point,
    };
    struct drm_syncobj_handle h = {
        .handle = temporary, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
    };
    struct drm_syncobj_destroy destroy = { .handle = temporary };
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &t) == 0);
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h) == 0);
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy) == 0);
    return h.fd;
}

static int fence_status(int fd)
{
    struct sync_file_info info = { 0 };
    CHECK(ioctl(fd, SYNC_IOC_FILE_INFO, &info) == 0);
    /* 第一遍只得到 container 的完成状态；timeline chain 的错误在叶 fence 上。 */
    unsigned count = info.num_fences;
    struct sync_fence_info *leaves = calloc(count ? count : 1, sizeof(*leaves));
    CHECK(leaves != NULL);
    if (count) {
        info.sync_fence_info = (uintptr_t)leaves;
        CHECK(ioctl(fd, SYNC_IOC_FILE_INFO, &info) == 0);
    }
    free(leaves);
    return info.status;
}

static int point_status(struct device *d, uint64_t point)
{
    int fd = point_fd(d, point), status = fence_status(fd);
    CHECK(close(fd) == 0);
    return status;
}

/* 自动递增输出point，串起本device的测试进度；要求ioctl真接受才返回。
 * 负向测试不走此helper，因为失败时不能替用户推进本地预期point。 */
static uint64_t submit(struct device *d, struct drm_gpgpu_test_job *job)
{
    job->size = sizeof(*job);
    job->version = GPGPU_ACCEL_UAPI_VERSION;
    job->out_syncobj = d->timeline;
    job->out_point = ++d->point;
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, job) == 0);
    return d->point;
}

/* NOP没有数据搬运；附带BO访问集合后仍建立真实resv依赖，适合单独验证
 * 调度顺序而不把数据kernel正确性混进同一断言。flags可构造延迟/挂起等场景。 */
static uint64_t nop(struct device *d, uint32_t handle, unsigned access, unsigned flags)
{
    struct drm_gpgpu_bo_access bo = { .handle = handle, .access = access };
    struct drm_gpgpu_test_job job = {
        .access_count = handle ? 1 : 0,
        .accesses_ptr = handle ? (uintptr_t)&bo : 0, .test_flags = flags,
    };
    return submit(d, &job);
}

/* 输入/输出故意不对齐，长度超过64KiB且有尾巴，形成多descriptor COPY链。
 * SYSTEM->VRAM->VRAM->SYSTEM并只在末尾等待，验证数据依赖、分段和丢IRQ兜底。 */
static void copy_test(struct device *d)
{
    const size_t bytes = 131089, storage = 135168;
    uint32_t sys = bo_create(d->fd, GPGPU_ACCEL_DOMAIN_SYSTEM, storage);
    uint32_t vram = bo_create(d->fd, GPGPU_ACCEL_DOMAIN_VRAM, storage);
    uint32_t vram2 = bo_create(d->fd, GPGPU_ACCEL_DOMAIN_VRAM, storage);
    uint32_t dest = bo_create(d->fd, GPGPU_ACCEL_DOMAIN_SYSTEM, storage);
    unsigned char *src = bo_map(d->fd, sys, storage);
    unsigned char *dst = bo_map(d->fd, dest, storage);
    struct drm_gpgpu_test_job job = {
        .op = GPGPU_TEST_COPY, .src_handle = sys, .dst_handle = vram,
        .src_offset = 3, .dst_offset = 7, .bytes = bytes,
    };
    cpu(d->fd, sys, 1, GPGPU_ACCEL_CPU_WRITE);
    for (size_t i = 0; i < storage; i++) src[i] = (i * 13 + 7) & 255;
    cpu(d->fd, sys, 0, GPGPU_ACCEL_CPU_WRITE);
    uint64_t first = submit(d, &job);
    job.src_handle = vram; job.dst_handle = vram2;
    job.src_offset = 7; job.dst_offset = 9;
    submit(d, &job);
    job.src_handle = vram2; job.dst_handle = dest;
    job.src_offset = 9; job.dst_offset = 11;
    job.test_flags = GPGPU_TEST_DROP_IRQ;
    uint64_t last = submit(d, &job);
    /* 故意先等后一个点，不能要求用户按提交顺序逐个 WAIT。 */
    wait_point(d, last); wait_point(d, first);
    CHECK(point_status(d, last) == 1);
    cpu(d->fd, dest, 1, GPGPU_ACCEL_CPU_READ);
    CHECK(memcmp(src + 3, dst + 11, bytes) == 0);
    cpu(d->fd, dest, 0, GPGPU_ACCEL_CPU_READ);
    CHECK(munmap(src, storage) == 0); CHECK(munmap(dst, storage) == 0);
    bo_close(d->fd, sys); bo_close(d->fd, dest); bo_close(d->fd, vram);
    bo_close(d->fd, vram2);
    puts("3C COPY H2D/D2H/SG/尾部/丢IRQ/乱序wait 通过");
}

/* 三个真实设备共享一个SYSTEM backing/resv；延迟前序job后检查后序仍未完成。
 * mode0写后读，mode1读后写，mode2两个reader后写；不只验证fd能导入。 */
static void reservation_test(struct device d[3])
{
    uint32_t bo[3];
    bo[0] = bo_create(d[0].fd, GPGPU_ACCEL_DOMAIN_SYSTEM, 4096);
    int prime = export_bo(d[0].fd, bo[0]);
    bo[1] = import_bo(d[1].fd, prime); bo[2] = import_bo(d[2].fd, prime);
    for (unsigned mode = 0; mode < 3; mode++) {
        unsigned before = mode == 0 ? GPGPU_ACCEL_BO_WRITE : GPGPU_ACCEL_BO_READ;
        unsigned after = mode == 0 ? GPGPU_ACCEL_BO_READ : GPGPU_ACCEL_BO_WRITE;
        uint64_t a = nop(&d[0], bo[0], before, GPGPU_TEST_DELAY);
        uint64_t b = nop(&d[1], bo[1], mode == 2 ? before : after,
                          mode == 2 ? GPGPU_TEST_DELAY : 0);
        uint64_t c = nop(&d[2], bo[2], after, 0);
        pause_ms(10);
        CHECK(point_status(&d[2], c) == 0);
        if (mode < 2) CHECK(point_status(&d[1], b) == 0);
        wait_point(&d[2], c); wait_point(&d[1], b); wait_point(&d[0], a);
        CHECK(point_status(&d[2], c) == 1);
    }
    for (unsigned i = 0; i < 3; i++) bo_close(d[i].fd, bo[i]);
    close(prime);
    puts("3C 跨设备共享resv RAW/WAR/WAW/多个reader 通过");
}

/* 分别验证外部sync_file显式依赖、共享resv错误传播、hung job超时与旧epoch
 * 取消、新任务恢复。保存超时点fd后再推进timeline，避免历史GC掩盖errno。 */
static void external_and_error_test(struct device d[3])
{
    uint64_t first = nop(&d[0], 0, 0, GPGPU_TEST_DELAY);
    int fence = point_fd(&d[0], first);
    uint32_t imported = sync_create(d[1].fd);
    struct drm_syncobj_handle h = { .handle = imported, .fd = fence,
        .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE };
    CHECK(ioctl(d[1].fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h) == 0);
    struct drm_gpgpu_test_job job = { .in_syncobj = imported };
    uint64_t second = submit(&d[1], &job);
    pause_ms(10); CHECK(point_status(&d[1], second) == 0);
    wait_point(&d[1], second); CHECK(point_status(&d[1], second) == 1);
    close(fence);

    uint32_t bo = bo_create(d[0].fd, GPGPU_ACCEL_DOMAIN_SYSTEM, 4096);
    int prime = export_bo(d[0].fd, bo), other = import_bo(d[1].fd, prime);
    first = nop(&d[0], bo, GPGPU_ACCEL_BO_WRITE, GPGPU_TEST_BAD_DESC | GPGPU_TEST_DELAY);
    second = nop(&d[1], other, GPGPU_ACCEL_BO_READ, 0);
    wait_point(&d[1], second); wait_point(&d[0], first);
    CHECK(point_status(&d[0], first) == -EIO);
    CHECK(point_status(&d[1], second) == -EIO);
    uint64_t fresh = nop(&d[0], 0, 0, 0);
    wait_point(&d[0], fresh); CHECK(point_status(&d[0], fresh) == 1);
    bo_close(d[0].fd, bo); bo_close(d[1].fd, other); close(prime);

    /* 超时先停止 ring，再错误完成；VRAM 中已经存在的数据不应被清零。 */
    bo = bo_create(d[0].fd, GPGPU_ACCEL_DOMAIN_VRAM, 4096);
    uint32_t *vram = bo_map(d[0].fd, bo, 4096);
    vram[0] = 0x87654321;
    first = nop(&d[0], 0, 0, GPGPU_TEST_HANG);
    /* 在推进 timeline 之前导出本次 fence，防止旧点被标准 chain GC 折叠成 stub。 */
    int timeout_fence = point_fd(&d[0], first);
    uint64_t canceled = nop(&d[0], 0, 0, 0);
    wait_point(&d[0], canceled);
    CHECK(fence_status(timeout_fence) == -ETIMEDOUT);
    CHECK(close(timeout_fence) == 0);
    CHECK(point_status(&d[0], canceled) == -ECANCELED);
    CHECK(vram[0] == 0x87654321);
    fresh = nop(&d[0], 0, 0, 0);
    wait_point(&d[0], fresh); CHECK(point_status(&d[0], fresh) == 1);
    CHECK(munmap(vram, 4096) == 0); bo_close(d[0].fd, bo);
    struct drm_syncobj_destroy destroy = { .handle = imported };
    CHECK(ioctl(d[1].fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy) == 0);
    puts("3C sync_file/外部依赖/错误传播/超时/epoch取消/复位保留数据 通过");
}

/* 不只检查EINVAL/E2BIG，还查询LAST_SUBMITTED不变，证明失败没有发布半个输出点。
 * 大COPY必须容纳所有DMA加终态FENCE，不能删FENCE或分次发布来通过容量测试。 */
static void validation_test(struct device *d)
{
    uint32_t binary = sync_create(d->fd);
    struct drm_gpgpu_test_job binary_job = { HEADER(struct drm_gpgpu_test_job),
        .out_syncobj = binary };
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, &binary_job) == 0);
    struct drm_syncobj_wait binary_wait = { .handles = (uintptr_t)&binary,
        .count_handles = 1, .timeout_nsec = INT64_MAX,
        .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL };
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_WAIT, &binary_wait) == 0);
    struct drm_syncobj_destroy destroy = { .handle = binary };
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy) == 0);
    struct drm_gpgpu_test_job job = { HEADER(struct drm_gpgpu_test_job),
        .out_syncobj = d->timeline, .out_point = d->point };
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, &job) == -1 && errno == EINVAL);
    job.out_point = d->point + 1;
    job.in_syncobj = d->timeline; job.in_point = d->point + 100;
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, &job) == -1 && errno == EINVAL);
    job.in_syncobj = 0; job.in_point = 0; job.reserved = 1;
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, &job) == -1 && errno == EINVAL);
    job.reserved = 0;
    job.in_syncobj = sync_create(d->fd); job.in_point = 42;
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, &job) == -1 && errno == EINVAL);
    destroy.handle = job.in_syncobj;
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy) == 0);
    uint32_t a = bo_create(d->fd, GPGPU_ACCEL_DOMAIN_VRAM, 16U << 20);
    uint32_t b = bo_create(d->fd, GPGPU_ACCEL_DOMAIN_VRAM, 16U << 20);
    job = (struct drm_gpgpu_test_job) { HEADER(struct drm_gpgpu_test_job),
        .op = GPGPU_TEST_COPY, .src_handle = a, .dst_handle = b,
        .bytes = 16U << 20, .out_syncobj = d->timeline, .out_point = d->point + 1 };
    /* 256 条 DMA 加终态 FENCE 超过整个 ring，必须在发布任何 fence 前失败。 */
    CHECK(ioctl(d->fd, DRM_IOCTL_GPGPU_TEST_JOB, &job) == -1 && errno == E2BIG);
    struct drm_syncobj_timeline_array query = {
        .handles = (uintptr_t)&d->timeline, .points = (uintptr_t)&job.in_point,
        .count_handles = 1, .flags = DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED,
    };
    CHECK(ioctl(d->fd, DRM_IOCTL_SYNCOBJ_QUERY, &query) == 0);
    CHECK(job.in_point == d->point); /* 没有出现“ioctl失败，输出却发布了”的半事务。 */
    bo_close(d->fd, a); bo_close(d->fd, b);
    puts("3C 严格校验/重复point/未来依赖/整job容量/原子发布 通过");
}

/* RR下另一个file的短任务应早于整段backlog结束，但不承诺打断当前长job。
 * 后续160次NOP让head/tail多次绕ring，验证计数和数组槽号不是同一个量。 */
static void fairness_test(const char *node)
{
    struct device a = device_open(node), b = device_open(node);
    uint64_t last = 0;
    for (unsigned i = 0; i < 8; i++) last = nop(&a, 0, 0, GPGPU_TEST_DELAY);
    uint64_t short_job = nop(&b, 0, 0, 0);
    wait_point(&b, short_job);
    CHECK(point_status(&a, last) == 0); /* B 无须等 A 的整个 backlog，只有 job 边界公平。 */
    wait_point(&a, last);
    for (unsigned i = 0; i < 160; i++) {
        last = nop(&a, 0, 0, 0); wait_point(&a, last);
    }
    close(a.fd); close(b.fd);
    puts("3C 双file公平性/ring多次回绕 通过");
}

int main(int argc, char **argv)
{
    CHECK(argc == 4);
    CHECK(sizeof(struct drm_gpgpu_test_job) == 96);
    struct device d[3] = { device_open(argv[1]), device_open(argv[2]), device_open(argv[3]) };
    copy_test(&d[0]);
    reservation_test(d);
    external_and_error_test(d);
    validation_test(&d[0]);
    fairness_test(argv[1]);
    for (unsigned i = 0; i < 3; i++) close(d[i].fd);
    puts("阶段 3C scheduler/sync 验收通过");
    return 0;
}

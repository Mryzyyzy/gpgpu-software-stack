// SPDX-License-Identifier: MIT
/* 正式 accel transport；旧字符设备只有显式 TRANSPORT=legacy 才会编入。 */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/gpgpu_accel.h>
#include "gpgpu.h"

#define PAGE_BYTES 4096ULL
#define VA_BEGIN 0x10000ULL
#define VA_END 0x100000000ULL
#define JOB_LIMIT 1024U
#define INIT(a) .size = sizeof(a), .version = GPGPU_ACCEL_UAPI_VERSION

struct gpgpu_buffer {
    struct gpgpu_buffer *next;
    gpgpu_device *dev;
    uint32_t handle, domain;
    uint64_t va, rounded;
    size_t size;
    void *map;
};
struct pending {
    struct pending *next;
    uint64_t id;
    int fence;
    bool done;
    gpgpu_status status;
    gpgpu_buffer *temporary;
    void *destination;
    size_t bytes;
};
struct gpgpu_device {
    int fd;
    pthread_mutex_t lock;
    /* 已用 VA 区间排序，首适配 O(B)，删除即自然合并空洞，不另维护空闲表。 */
    gpgpu_buffer *buffers;
    struct pending *jobs, **tail;
    uint64_t next_job;
    unsigned njobs;
    bool lost;
    gpgpu_device_info info;
};

static gpgpu_status status_errno(int e)
{
    switch (e) {
    case EINVAL: case ENOENT: case EACCES: return GPGPU_STATUS_INVALID;
    case ENOMEM: case ENOSPC: return GPGPU_STATUS_NO_MEMORY;
    case ETIMEDOUT: return GPGPU_STATUS_TIMEOUT;
    case EAGAIN: case EBUSY: return GPGPU_STATUS_BUSY;
    case EIO: case ENODEV: case ECANCELED: return GPGPU_STATUS_DEVICE_LOST;
    default: return GPGPU_STATUS_IO;
    }
}

static bool range(gpgpu_buffer *b, size_t off, size_t n)
{ return b && off <= b->size && n <= b->size - off; }

static int sync_create(gpgpu_device *d, uint32_t *h)
{
    struct drm_syncobj_create a = {0};
    if (ioctl(d->fd, DRM_IOCTL_SYNCOBJ_CREATE, &a)) return -1;
    *h = a.handle;
    return 0;
}
static void sync_destroy(gpgpu_device *d, uint32_t h)
{
    struct drm_syncobj_destroy a = { .handle = h };
    (void)ioctl(d->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &a);
}
static int sync_export(gpgpu_device *d, uint32_t h)
{
    struct drm_syncobj_handle a = { .handle = h,
        .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE };
    if (ioctl(d->fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &a)) return -1;
    return a.fd;
}
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static gpgpu_status fence_wait(int fd, uint64_t timeout, bool *completed)
{
    uint64_t start = now_ns();
    struct pollfd p = { .fd = fd, .events = POLLIN };
    struct sync_file_info info = {0};
    int ret;
    if (completed) *completed = false;
    for (;;) {
        uint64_t elapsed = now_ns() - start;
        uint64_t left = timeout == UINT64_MAX ? UINT64_MAX : (elapsed < timeout ? timeout - elapsed : 0);
        int ms = left == UINT64_MAX ? -1 :
            (left / 1000000 >= INT_MAX ? INT_MAX : (int)((left + 999999) / 1000000));
        ret = poll(&p, 1, ms);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0) return status_errno(errno);
        if (!ret) return GPGPU_STATUS_TIMEOUT;
        break;
    }
    if (completed) *completed = true;
    /* timeline/容器进度不等于叶 fence 成功；两次查询取出准确的设备 errno。 */
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info)) return status_errno(errno);
    struct sync_fence_info *leaves = calloc(info.num_fences ? info.num_fences : 1, sizeof(*leaves));
    if (!leaves) return GPGPU_STATUS_NO_MEMORY;
    info.sync_fence_info = (uintptr_t)leaves;
    ret = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
    gpgpu_status s = ret ? status_errno(errno) : GPGPU_STATUS_OK;
    if (!ret)
        for (unsigned i = 0; i < info.num_fences; i++)
            if (leaves[i].status < 0) { s = status_errno(-leaves[i].status); break; }
    free(leaves);
    return s;
}

/* bind 同步用于分配/回收边界；compute 和数据 COPY 返回独立异步完成凭据。 */
static gpgpu_status bind_one(gpgpu_buffer *b, bool unmap)
{
    gpgpu_device *d = b->dev;
    uint32_t h;
    struct drm_gpgpu_bind_op op = { .gpuva = b->va, .bytes = b->rounded,
        .handle = unmap ? 0 : b->handle,
        .op = unmap ? GPGPU_ACCEL_BIND_UNMAP : GPGPU_ACCEL_BIND_MAP,
        .perms = unmap ? 0 : GPGPU_ACCEL_PERM_READ | GPGPU_ACCEL_PERM_WRITE |
                           (b->domain == GPGPU_ACCEL_DOMAIN_VRAM ? GPGPU_ACCEL_PERM_EXEC : 0) };
    struct drm_gpgpu_vm_bind a = { INIT(a), .ops_ptr = (uintptr_t)&op, .op_count = 1 };
    if (d->lost) return GPGPU_STATUS_DEVICE_LOST;
    if (sync_create(d, &h)) return status_errno(errno);
    a.out_syncobj = h;
    int ret = ioctl(d->fd, DRM_IOCTL_GPGPU_VM_BIND, &a);
    gpgpu_status s = ret ? status_errno(errno) : GPGPU_STATUS_OK;
    int fd = ret ? -1 : sync_export(d, h);
    if (!ret) s = fd < 0 ? status_errno(errno) : fence_wait(fd, UINT64_MAX, NULL);
    if (fd >= 0) close(fd);
    sync_destroy(d, h);
    if (s == GPGPU_STATUS_DEVICE_LOST) d->lost = true;
    return s;
}
static void bo_close(gpgpu_buffer *b)
{
    struct drm_gem_close a = { .handle = b->handle };
    if (b->map) munmap(b->map, b->rounded);
    (void)ioctl(b->dev->fd, DRM_IOCTL_GEM_CLOSE, &a);
}
static gpgpu_status buffer_new(gpgpu_device *d, size_t n, uint32_t domain, gpgpu_buffer **out)
{
    if (d->lost) return GPGPU_STATUS_DEVICE_LOST;
    if (!n || n > (64U << 20)) return GPGPU_STATUS_INVALID;
    gpgpu_buffer *b = calloc(1, sizeof(*b)), **link = &d->buffers;
    if (!b) return GPGPU_STATUS_NO_MEMORY;
    b->dev = d; b->size = n; b->rounded = (n + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1);
    b->domain = domain; b->va = VA_BEGIN;
    while (*link) {
        if ((*link)->va - b->va >= b->rounded) break;
        b->va = (*link)->va + (*link)->rounded;
        link = &(*link)->next;
    }
    if (b->va > VA_END - b->rounded) { free(b); return GPGPU_STATUS_NO_MEMORY; }
    struct drm_gpgpu_bo_create a = { INIT(a), .bytes = b->rounded, .domain = domain };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_BO_CREATE, &a)) { free(b); return status_errno(errno); }
    b->handle = a.handle;
    if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM) {
        struct drm_gpgpu_bo_mmap_offset m = { INIT(m), .handle = b->handle };
        if (ioctl(d->fd, DRM_IOCTL_GPGPU_BO_MMAP_OFFSET, &m)) goto fail;
        b->map = mmap(NULL, b->rounded, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, m.offset);
        if (b->map == MAP_FAILED) { b->map = NULL; goto fail; }
    }
    gpgpu_status s = bind_one(b, false);
    if (s != GPGPU_STATUS_OK) { bo_close(b); free(b); return s; }
    b->next = *link; *link = b; *out = b;
    return GPGPU_STATUS_OK;
fail: {
    int e = errno; bo_close(b); free(b); return status_errno(e);
    }
}
static void buffer_delete(gpgpu_buffer *b)
{
    gpgpu_device *d = b->dev;
    gpgpu_buffer **link = &d->buffers;
    while (*link && *link != b) link = &(*link)->next;
    /* 等 ACK 才复用 VA；失败则停止整个 device 的新分配，映射由 close 最终回收。 */
    if (bind_one(b, true) != GPGPU_STATUS_OK) d->lost = true;
    if (*link) *link = b->next;
    bo_close(b); free(b);
}
static gpgpu_status cpu_access(gpgpu_buffer *b, unsigned access, bool fini)
{
    struct drm_gpgpu_cpu_access a = { INIT(a), .handle = b->handle,
        .access = access, .timeout_ns = fini ? 0 : 5000000000ULL };
    return ioctl(b->dev->fd, fini ? DRM_IOCTL_GPGPU_CPU_FINI : DRM_IOCTL_GPGPU_CPU_PREP, &a)
        ? status_errno(errno) : GPGPU_STATUS_OK;
}
static gpgpu_status copy_fence(gpgpu_device *d, uint64_t src, uint64_t dst, size_t n, int *fence)
{
    uint32_t h;
    struct drm_gpgpu_copy a = { INIT(a), .src_gpuva = src, .dst_gpuva = dst, .bytes = n };
    if (sync_create(d, &h)) return status_errno(errno);
    a.out_syncobj = h;
    int ret = ioctl(d->fd, DRM_IOCTL_GPGPU_COPY, &a);
    gpgpu_status s = ret ? status_errno(errno) : GPGPU_STATUS_OK;
    if (!ret) {
        *fence = sync_export(d, h);
        if (*fence < 0) s = status_errno(errno);
    }
    sync_destroy(d, h);
    return s;
}
static gpgpu_status finish_job(gpgpu_device *d, struct pending *j, uint64_t timeout)
{
    if (j->done) return j->status;
    bool completed;
    gpgpu_status s = fence_wait(j->fence, timeout, &completed);
    /* 由同一次等待报告完成事实，不能二次poll后把刚成功的任务误认成超时错误。 */
    if (!completed) return s;
    close(j->fence); j->fence = -1;
    if (s == GPGPU_STATUS_OK && j->destination) {
        s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_READ, false);
        if (s == GPGPU_STATUS_OK) {
            memcpy(j->destination, j->temporary->map, j->bytes);
            s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_READ, true);
        }
    }
    if (s != GPGPU_STATUS_OK) d->lost = true;
    if (j->temporary) buffer_delete(j->temporary);
    j->temporary = NULL; j->done = true; j->status = s;
    return s;
}
static gpgpu_status synchronize_locked(gpgpu_device *d)
{
    gpgpu_status result = GPGPU_STATUS_OK;
    /* 等最后一个 GPU fence 不会替前面的 D2H 执行 CPU memcpy，必须逐个收尾。 */
    for (struct pending *j = d->jobs; j; j = j->next) {
        gpgpu_status s = finish_job(d, j, UINT64_MAX);
        if (result == GPGPU_STATUS_OK) result = s;
    }
    return result;
}
static struct pending *job_new(gpgpu_device *d)
{
    if (d->njobs >= JOB_LIMIT) return NULL;
    struct pending *j = calloc(1, sizeof(*j));
    if (j) { j->fence = -1; j->id = ++d->next_job; }
    return j;
}
static void job_publish(gpgpu_device *d, struct pending *j, gpgpu_job *out)
{ *d->tail = j; d->tail = &j->next; d->njobs++; out->id = j->id; }

gpgpu_status gpgpuOpen(gpgpu_device **out)
{
    if (!out) return GPGPU_STATUS_INVALID;
    *out = NULL;
    gpgpu_device *d = calloc(1, sizeof(*d));
    if (!d) return GPGPU_STATUS_NO_MEMORY;
    const char *path = getenv("GPGPU_DEVICE");
    d->fd = open(path ? path : "/dev/accel/accel0", O_RDWR | O_CLOEXEC);
    if (d->fd < 0) { free(d); return status_errno(errno); }
    struct drm_gpgpu_query a = { INIT(a) };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_QUERY, &a) ||
        (a.accel_caps & 15) != 15 || a.gpuva_bits != 32 || a.page_size != PAGE_BYTES) {
        close(d->fd); free(d); return GPGPU_STATUS_DEVICE_LOST;
    }
    int e = pthread_mutex_init(&d->lock, NULL);
    if (e) { close(d->fd); free(d); return status_errno(e); }
    d->tail = &d->jobs;
    d->info = (gpgpu_device_info) { .uapi_version = a.version, .device_abi = a.device_abi,
        .caps = a.device_caps, .kernel_args_bytes = 64, .vram_bytes = a.vram_bytes };
    *out = d;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuGetInfo(gpgpu_device *d, gpgpu_device_info *out)
{
    if (!d || !out) return GPGPU_STATUS_INVALID;
    *out = d->info; return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuMalloc(gpgpu_device *d, size_t n, gpgpu_buffer **out)
{
    if (!d || !out) return GPGPU_STATUS_INVALID;
    *out = NULL;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = buffer_new(d, n, GPGPU_ACCEL_DOMAIN_VRAM, out);
    pthread_mutex_unlock(&d->lock); return s;
}
void gpgpuFree(gpgpu_buffer *b)
{
    if (!b) return;
    gpgpu_device *d = b->dev;
    pthread_mutex_lock(&d->lock);
    /* void Free 采用同步释放；异步 free 需要另行设计带错误返回值的 API。 */
    (void)synchronize_locked(d);
    buffer_delete(b);
    pthread_mutex_unlock(&d->lock);
}
static gpgpu_status transfer(gpgpu_buffer *b, size_t off, void *ptr, size_t n, bool read, gpgpu_job *out)
{
    if (!ptr || !out || !n || !range(b, off, n)) return GPGPU_STATUS_INVALID;
    gpgpu_device *d = b->dev;
    pthread_mutex_lock(&d->lock);
    struct pending *j = job_new(d);
    gpgpu_status s = j ? buffer_new(d, n, GPGPU_ACCEL_DOMAIN_SYSTEM, &j->temporary) : GPGPU_STATUS_BUSY;
    if (s != GPGPU_STATUS_OK) goto out;
    if (!read) {
        s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_WRITE, false);
        if (s != GPGPU_STATUS_OK) goto out;
        memcpy(j->temporary->map, ptr, n); /* 返回前快照输入，应用随后可改原数组。 */
        s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_WRITE, true);
        if (s != GPGPU_STATUS_OK) goto out;
    }
    s = copy_fence(d, read ? b->va + off : j->temporary->va,
                    read ? j->temporary->va : b->va + off, n, &j->fence);
    if (s == GPGPU_STATUS_OK) {
        j->destination = read ? ptr : NULL; j->bytes = n;
        job_publish(d, j, out); j = NULL;
    }
out:
    if (j) {
        if (j->temporary) buffer_delete(j->temporary);
        free(j);
    }
    pthread_mutex_unlock(&d->lock); return s;
}
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *b, size_t off, const void *p, size_t n, gpgpu_job *out)
{ return transfer(b, off, (void *)p, n, false, out); }
gpgpu_status gpgpuMemcpyD2H(void *p, gpgpu_buffer *b, size_t off, size_t n, gpgpu_job *out)
{ return transfer(b, off, p, n, true, out); }

gpgpu_status gpgpuLaunchKernel(gpgpu_device *d, const gpgpu_launch_info *a, gpgpu_job *out)
{
    if (!d || !a || !out || !a->kernel || a->kernel->dev != d || !a->args ||
        a->args->dev != d || a->args_size != 64 || (a->kernel_offset & 3) ||
        !range(a->kernel, a->kernel_offset, 4) || !range(a->args, a->args_offset, 64))
        return GPGPU_STATUS_INVALID;
    for (unsigned i = 0; i < 8; i++)
        if ((a->address_arg_mask & (1U << i)) &&
            (!a->arg_bindings[i].buffer || a->arg_bindings[i].buffer->dev != d ||
             !range(a->arg_bindings[i].buffer, a->arg_bindings[i].offset, 1)))
            return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    struct pending *j = job_new(d);
    gpgpu_status s = j ? buffer_new(d, 64, GPGPU_ACCEL_DOMAIN_SYSTEM, &j->temporary) : GPGPU_STATUS_BUSY;
    uint32_t sync = 0;
    int fd = -1;
    if (s != GPGPU_STATUS_OK) goto out;
    /* 不假设原参数的 CPU shadow 有效：先 COPY 最新参数，再在独立槽内重定位。 */
    s = copy_fence(d, a->args->va + a->args_offset, j->temporary->va, 64, &fd);
    if (s == GPGPU_STATUS_OK) s = fence_wait(fd, UINT64_MAX, NULL);
    if (fd >= 0) close(fd);
    if (s != GPGPU_STATUS_OK) goto out;
    s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE, false);
    if (s != GPGPU_STATUS_OK) goto out;
    uint64_t *slots = j->temporary->map;
    for (unsigned i = 0; i < 8; i++)
        if (a->address_arg_mask & (1U << i))
            slots[i] = htole64(a->arg_bindings[i].buffer->va + a->arg_bindings[i].offset);
    s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE, true);
    if (s != GPGPU_STATUS_OK) goto out;
    struct drm_gpgpu_submit submit = { INIT(submit),
        .kernel_gpuva = a->kernel->va + a->kernel_offset, .args_gpuva = j->temporary->va,
        .args_bytes = 64, .max_cycles = a->max_cycles,
        .grid = {a->grid[0], a->grid[1], a->grid[2]},
        .block = {a->block[0], a->block[1], a->block[2]} };
    if (sync_create(d, &sync)) { s = status_errno(errno); goto out; }
    submit.out_syncobj = sync;
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_SUBMIT, &submit)) s = status_errno(errno);
    else {
        j->fence = sync_export(d, sync);
        s = j->fence < 0 ? status_errno(errno) : GPGPU_STATUS_OK;
    }
    sync_destroy(d, sync);
    if (s == GPGPU_STATUS_OK) { job_publish(d, j, out); j = NULL; }
out:
    if (j) {
        if (s == GPGPU_STATUS_DEVICE_LOST) d->lost = true;
        if (j->temporary) buffer_delete(j->temporary);
        free(j);
    }
    pthread_mutex_unlock(&d->lock); return s;
}
gpgpu_status gpgpuWait(gpgpu_device *d, gpgpu_job job, uint64_t timeout)
{
    if (!d || !job.id) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    struct pending **link = &d->jobs, *j;
    gpgpu_status s = GPGPU_STATUS_INVALID;
    uint64_t start = now_ns();
    for (j = d->jobs; j && j->id != job.id; j = j->next) {}
    if (!j) goto out;
    for (j = d->jobs; j; j = j->next) {
        uint64_t elapsed = now_ns() - start;
        uint64_t left = timeout == UINT64_MAX ? UINT64_MAX : (elapsed < timeout ? timeout - elapsed : 0);
        s = finish_job(d, j, left);
        if (!j->done) goto out;
        if (j->id == job.id) break;
    }
    while (*link != j) link = &(*link)->next;
    *link = j->next;
    if (!j->next) d->tail = link;
    d->njobs--; free(j); /* 前序完成缓存保留，允许应用以后逆序 Wait。 */
out:
    pthread_mutex_unlock(&d->lock); return s;
}
gpgpu_status gpgpuDeviceSynchronize(gpgpu_device *d)
{
    if (!d) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = synchronize_locked(d);
    pthread_mutex_unlock(&d->lock); return s;
}
void gpgpuClose(gpgpu_device *d)
{
    if (!d) return;
    pthread_mutex_lock(&d->lock);
    (void)synchronize_locked(d);
    while (d->jobs) { struct pending *j = d->jobs; d->jobs = j->next; free(j); }
    while (d->buffers) buffer_delete(d->buffers);
    close(d->fd);
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_destroy(&d->lock); free(d);
}
gpgpu_status gpgpuReset(gpgpu_device *d)
{
    /* 冻结的 accel UAPI 没有用户 RESET；fault 后必须 Close/Open，不伪造恢复。 */
    return d ? GPGPU_STATUS_DEVICE_LOST : GPGPU_STATUS_INVALID;
}
const char *gpgpuStatusString(gpgpu_status s)
{
    static const char *names[] = {"OK", "INVALID", "NO_MEMORY", "TIMEOUT", "DEVICE_LOST", "BUSY", "IO"};
    return (unsigned)s < sizeof(names) / sizeof(names[0]) ? names[s] : "IO";
}

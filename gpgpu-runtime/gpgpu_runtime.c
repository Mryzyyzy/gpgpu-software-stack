// SPDX-License-Identifier: MIT
/* 正式accel transport；旧字符设备只有显式TRANSPORT=legacy才会编入。
 * 设备mutex串行化VA/BO/job链表及同步收尾；同一device的Wait会阻塞并发API，
 * 不承诺主机端无锁并行。普通Memcpy指针经staging复制；Managed API才使用HMM同址SYSTEM镜像。 */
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
#define VA_BEGIN 0x80000000ULL /* 普通BO使用高半GPUVA，低半完整留给同址managed CPU VA。 */
#define VA_END 0x100000000ULL
#define JOB_LIMIT 1024U
/* 只缓存已经完成的64字节参数快照，最多占8个SYSTEM页。
 * 在途任务始终独占自己的槽；缓存不是允许覆盖在途参数的环形数组。 */
#define LAUNCH_CACHE_MAX 8U
#define REQUIRED_CAPS (GPGPU_ACCEL_CAP_BO | GPGPU_ACCEL_CAP_GPUVM | \
                       GPGPU_ACCEL_CAP_SCHED | GPGPU_ACCEL_CAP_PRIME)
#define INIT(a) .size = sizeof(a), .version = GPGPU_ACCEL_UAPI_VERSION

/* 用户看到的是不透明buffer；handle属于当前设备file，va属于本file的GPUVM。
 * map只给SYSTEM临时BO建立CPU映射，普通VRAM buffer不靠CPU mmap做上传。 */
struct gpgpu_storage {
    struct gpgpu_storage *next;
    gpgpu_device *dev;
    uint64_t bytes;
    uint32_t handle;
    unsigned views;
};
struct gpgpu_buffer {
    struct gpgpu_buffer *next;
    gpgpu_device *dev;
    uint32_t handle, domain;
    gpgpu_storage *storage; /* view借用handle并持storage逻辑引用。 */
    uint64_t storage_offset;
    uint64_t va, rounded; /* 分配/VM_BIND按页管理的区间。 */
    size_t size; /* 应用请求字节数，范围校验不能放宽到向上取整后的尾部。 */
    void *map;
    bool accounted; /* CREATE成功到最终handle关闭，只计物理对象一次。 */
};
/* runtime job包含GPU完成和CPU收尾两部分。done只在全部收尾后设置，
 * completed缓存保留到Wait消费，因此逆序Wait不会丢掉之前任务的错误。 */
struct pending {
    struct pending *next;
    uint64_t id;
    int fence; /* 独立sync_file fd；不借用设备fd或timeline旧点作完成凭据。 */
    bool done;
    gpgpu_status status;
    gpgpu_buffer *temporary; /* 本job独占的staging或args，终态前不得释放/复用。 */
    bool cache_args; /* 仅LaunchValues的参数页允许在成功终态后归还缓存。 */
    void *destination; /* D2H应用目标指针，借用而不拥有；应用负责保活。 */
    size_t bytes;
};
/* arena只记录范围，不缓存内核pin；空洞来自有序块链，删除自然合并。 */
struct managed_block { struct managed_block *next; size_t offset, bytes; };
struct gpgpu_device {
    int fd;
    pthread_mutex_t lock;
    /* 已用 VA 区间排序，首适配 O(B)，删除即自然合并空洞，不另维护空闲表。 */
    gpgpu_buffer *buffers;
    gpgpu_storage *storages;
    struct pending *jobs, **tail;
    uint64_t next_job;
    unsigned njobs;
    bool lost;
    unsigned launch_cache_limit, launch_cache_count;
    gpgpu_buffer *launch_cache[LAUNCH_CACHE_MAX]; /* 空闲页仍在buffers中，Close统一释放。 */
    gpgpu_device_info info;
    gpgpu_memory_stats memory;
    gpgpu_runtime_profile profile; /* device锁保护，失败提交不冒充完成工作量。 */
    uint64_t accel_caps; /* 驱动能力与设备caps不同，不能拿replay设备位冒充runtime支持。 */
    void *managed;
    size_t managed_bytes;
    uint32_t managed_handle;
    bool managed_owned;
    struct managed_block *managed_blocks;
};

/* 内核errno压缩成公开runtime状态；TIMEOUT本身不说明是否已经终态，
 * 释放决策必须同时看fence_wait返回的completed，而不能只看这个枚举。 */
static gpgpu_status status_errno(int e)
{
    switch (e) {
    case EINVAL: case ENOENT: case EACCES: case EPERM:
    case EXDEV: case ERANGE: case EOPNOTSUPP: return GPGPU_STATUS_INVALID;
    case ENOMEM: case ENOSPC: return GPGPU_STATUS_NO_MEMORY;
    case ETIMEDOUT: return GPGPU_STATUS_TIMEOUT;
    case EAGAIN: case EBUSY: return GPGPU_STATUS_BUSY;
    case EIO: case ENODEV: case ECANCELED: return GPGPU_STATUS_DEVICE_LOST;
    default: return GPGPU_STATUS_IO;
    }
}

/* 先验证off再做size-off，避免使用off+n时的无符号溢出绕过范围检查。 */
static bool range(gpgpu_buffer *b, size_t off, size_t n)
{ return b && off <= b->size && n <= b->size - off; }

/* 每任务使用独立binary syncobj，提交后立即导出sync_file快照保存精确错误；
 * 不依赖timeline旧点永远存在，内核可能GC已完成的历史链节点。 */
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
    if (ioctl(d->fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &a)) {
        /* 调用者已经成功提交job/bind；导出失败不能撤销内核已接受的映射。
         * 尤其EMFILE不等于“没有执行”，禁止继续分配并复用这段未记录的VA。 */
        d->lost = true;
        return -1;
    }
    return a.fd;
}
/* 单调时钟只计算经过时间，不受用户校时/时区改变影响。 */
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static gpgpu_status fence_status(int fd)
{
    struct sync_fence_info single = {0};
    struct sync_file_info info = { .num_fences = 1,
        .sync_fence_info = (uintptr_t)&single };

    /* 本runtime导出的job通常只有一个叶fence，直接一次查询，避免每个Wait
     * 都先问数量再calloc。较大容器返回EINVAL时保留通用两阶段查询退路。 */
    if (!ioctl(fd, SYNC_IOC_FILE_INFO, &info))
        return single.status < 0 ? status_errno(-single.status) : GPGPU_STATUS_OK;
    if (errno != EINVAL) return status_errno(errno);
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info)) return status_errno(errno);
    struct sync_fence_info *leaves = calloc(info.num_fences ? info.num_fences : 1, sizeof(*leaves));
    if (!leaves) return GPGPU_STATUS_NO_MEMORY;
    info.sync_fence_info = (uintptr_t)leaves;
    int ret = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
    gpgpu_status s = ret ? status_errno(errno) : GPGPU_STATUS_OK;
    if (!ret)
        for (unsigned i = 0; i < info.num_fences; i++)
            if (leaves[i].status < 0) { s = status_errno(-leaves[i].status); break; }
    free(leaves);
    return s;
}

/* completed与状态分离：等待到期仍在途时必须保留fd/临时BO；设备以
 * -ETIMEDOUT终止时则已完成，可以错误收尾。EINTR也扣同一总时间预算。 */
static gpgpu_status fence_wait(int fd, uint64_t timeout, bool *completed)
{
    uint64_t start = now_ns();
    struct pollfd p = { .fd = fd, .events = POLLIN };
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
        /* poll的毫秒参数上限只有INT_MAX；一次分段等待到期不等于调用者
         * 的整个u64超时到期。EINTR重试与长等待都以同一个绝对预算扣减。 */
        if (!ret) {
            if (timeout != UINT64_MAX && now_ns() - start >= timeout)
                return GPGPU_STATUS_TIMEOUT;
            continue;
        }
        break;
    }
    if (completed) *completed = true;
    /* 终态与成功分开：poll被唤醒后仍要检查叶fence的负errno。 */
    return fence_status(fd);
}

/* bind 同步用于分配/回收边界；compute 和数据 COPY 返回独立异步完成凭据。 */
static gpgpu_status bind_one(gpgpu_buffer *b, bool unmap)
{
    gpgpu_device *d = b->dev;
    uint32_t h;
    struct drm_gpgpu_bind_op op = { .gpuva = b->va, .bytes = b->rounded,
        .handle = unmap ? 0 : b->handle, .bo_offset = unmap ? 0 : b->storage_offset,
        .op = unmap ? GPGPU_ACCEL_BIND_UNMAP : GPGPU_ACCEL_BIND_MAP,
        .perms = unmap ? 0 : GPGPU_ACCEL_PERM_READ | GPGPU_ACCEL_PERM_WRITE |
                           (b->domain == GPGPU_ACCEL_DOMAIN_VRAM ? GPGPU_ACCEL_PERM_EXEC : 0) };
    struct drm_gpgpu_vm_bind a = { INIT(a), .ops_ptr = (uintptr_t)&op, .op_count = 1 };
    if (d->lost) return GPGPU_STATUS_DEVICE_LOST;
    if (sync_create(d, &h)) return status_errno(errno);
    a.out_syncobj = h;
    int ret = ioctl(d->fd, DRM_IOCTL_GPGPU_VM_BIND, &a);
    if (!ret) d->profile.vm_binds++;
    gpgpu_status s = ret ? status_errno(errno) : GPGPU_STATUS_OK;
    int fd = ret ? -1 : sync_export(d, h);
    if (!ret) s = fd < 0 ? status_errno(errno) : fence_wait(fd, UINT64_MAX, NULL);
    if (fd >= 0) close(fd);
    sync_destroy(d, h);
    /* 同步MAP也可能先被接受、再由scheduler/fence报告IO或超时。
     * 这与准入前ENOMEM不同：不能仅按DEVICE_LOST这一errno分类判断
     * 是否可复用VA。接受后的失败一律停止此runtime，映射由Close收回；
     * 原始IO/TIMEOUT仍返回给本次调用，下一次API才报告DEVICE_LOST。 */
    if ((!ret && s != GPGPU_STATUS_OK) || s == GPGPU_STATUS_DEVICE_LOST)
        d->lost = true;
    return s;
}
/* 调用方持device锁；这里只统计已拥有的物理BO，不统计GPUVA view。 */
static void account(gpgpu_device *d,uint32_t domain,uint64_t bytes,bool add)
{
    uint64_t *now=domain==GPGPU_ACCEL_DOMAIN_VRAM?&d->memory.vram:&d->memory.system;
    uint64_t *peak=domain==GPGPU_ACCEL_DOMAIN_VRAM?&d->memory.peak_vram:&d->memory.peak_system;
    if(add){*now+=bytes;if(*now>*peak)*peak=*now;d->memory.allocations++;}
    else *now-=bytes;
}
/* 只清理CPU映射和handle，不代替UNMAP；正常路径先等解除GPUVA映射完成。 */
static void bo_close(gpgpu_buffer *b)
{
    struct drm_gem_close a = { .handle = b->handle };
    if(b->accounted)account(b->dev,b->domain,b->rounded,false);
    if (b->map) munmap(b->map, b->rounded);
    if (b->storage) {
        b->storage->views--; /* 共享BO名字只在storage最终释放时关闭。 */
    } else {
        (void)ioctl(b->dev->fd, DRM_IOCTL_GEM_CLOSE, &a);
    }
}
/* device锁内执行：找VA空洞 -> CREATE -> SYSTEM可选mmap -> 等VM_BIND -> 链接。
 * 直到bind成功都不把buffer交给应用；已经接受bind却无法导出fd则标记LOST，
 * 不能像未提交一样复用VA。rounded用于页表，size仍保留原请求范围。 */
static gpgpu_status buffer_new(gpgpu_device *d, size_t n, uint32_t domain, gpgpu_buffer **out)
{
    if (d->lost) return GPGPU_STATUS_DEVICE_LOST;
    if (!n || n > (64U << 20)) return GPGPU_STATUS_INVALID;
    gpgpu_buffer *b = calloc(1, sizeof(*b)), **link = &d->buffers;
    if (!b) return GPGPU_STATUS_NO_MEMORY;
    b->dev = d; b->size = n; b->rounded = (n + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1);
    b->domain = domain; b->va = VA_BEGIN;
    /* 已分配区间保持按VA排序；只在bind完成后链接，失败不留下半初始化BO。 */
    while (*link) {
        if ((*link)->va - b->va >= b->rounded) break;
        b->va = (*link)->va + (*link)->rounded;
        link = &(*link)->next;
    }
    if (b->va > VA_END - b->rounded) { free(b); return GPGPU_STATUS_NO_MEMORY; }
    struct drm_gpgpu_bo_create a = { INIT(a), .bytes = b->rounded, .domain = domain };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_BO_CREATE, &a)) { free(b); return status_errno(errno); }
    b->handle = a.handle;
    b->accounted=true;account(d,domain,b->rounded,true);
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
/* 正常UNMAP完成后才从有序VA表移除；失败时整个device禁止新分配，
 * 避免应用拿到同一VA而旧页表仍指向先前对象。最终close由内核回收残留VM。 */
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
/* mmap建立CPU地址并不自动完成DMA cache ownership转换，每次读写临时BO
 * 都要PREP/FINI配对。CPU访问协议和GPU任务依赖是两件事，不能互相代替。 */
static gpgpu_status cpu_access(gpgpu_buffer *b, unsigned access, bool fini)
{
    struct drm_gpgpu_cpu_access a = { INIT(a), .handle = b->handle,
        .access = access, .timeout_ns = fini ? 0 : 5000000000ULL };
    return ioctl(b->dev->fd, fini ? DRM_IOCTL_GPGPU_CPU_FINI : DRM_IOCTL_GPGPU_CPU_PREP, &a)
        ? status_errno(errno) : GPGPU_STATUS_OK;
}
/* device锁保护取得/归还。借出的页从空闲栈移除，因此多个异步提交不共享
 * 参数。复用仅省CREATE/mmap/VM_BIND/UNMAP，CPU_PREP/FINI、SUBMIT及
 * 每任务独立fence仍完整执行，GPUVM权限与错误传播也不变。 */
static gpgpu_status launch_args_acquire(gpgpu_device *d, gpgpu_buffer **out)
{
    if (d->lost) return GPGPU_STATUS_DEVICE_LOST;
    if (d->launch_cache_count) {
        *out = d->launch_cache[--d->launch_cache_count];
        d->launch_cache[d->launch_cache_count] = NULL;
        return GPGPU_STATUS_OK;
    }
    return buffer_new(d, 64, GPGPU_ACCEL_DOMAIN_SYSTEM, out);
}
static void launch_args_release(gpgpu_device *d, gpgpu_buffer *b, bool reusable)
{
    if (!b) return;
    if (reusable && !d->lost && d->launch_cache_count < d->launch_cache_limit)
        d->launch_cache[d->launch_cache_count++] = b;
    else buffer_delete(b);
}
/* 提交后导出独立fd，随即销毁临时syncobj名字；fd已经持有fence引用，
 * 后续等待无需保留syncobj handle，也不依赖某个timeline最新点。 */
static gpgpu_status copy_fence(gpgpu_device *d, uint64_t src, uint64_t dst, size_t n, int *fence)
{
    uint32_t h;
    struct drm_gpgpu_copy a = { INIT(a), .src_gpuva = src, .dst_gpuva = dst, .bytes = n };
    if (sync_create(d, &h)) return status_errno(errno);
    a.out_syncobj = h;
    int ret = ioctl(d->fd, DRM_IOCTL_GPGPU_COPY, &a);
    if (!ret) { d->profile.copies++; d->profile.copy_bytes += n; }
    gpgpu_status s = ret ? status_errno(errno) : GPGPU_STATUS_OK;
    if (!ret) {
        *fence = sync_export(d, h);
        if (*fence < 0) s = status_errno(errno);
    }
    sync_destroy(d, h);
    return s;
}
/* 可重入等待同一job但收尾只做一次。真正完成才关闭fd，成功D2H还需
 * CPU_PREP -> memcpy到应用 -> FINI；错误终态也要回收临时BO并缓存错误。 */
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
    launch_args_release(d, j->temporary, j->cache_args && s == GPGPU_STATUS_OK);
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
    /* 导出完成fd失败时，内核可能已接受job，但用户态尚未链接jobs。
     * 空链表不能证明设备空闲。仍逐个收尾已有任务并保留其精确错误；只有
     * 全部记录都OK时，才用LOST覆盖“没有可观察的待办”这一假成功。 */
    return result == GPGPU_STATUS_OK && d->lost ? GPGPU_STATUS_DEVICE_LOST : result;
}
/* 用户态完成缓存有自己的1024项限制，与内核128个未回收job不是同一额度。
 * 先分配记录再提交，避免内核已接受后用户态连保存完成fd的位置都没有。 */
static struct pending *job_new(gpgpu_device *d)
{
    if (d->njobs >= JOB_LIMIT) return NULL;
    struct pending *j = calloc(1, sizeof(*j));
    if (j) { j->fence = -1; j->id = ++d->next_job; }
    return j;
}
static void job_publish(gpgpu_device *d, struct pending *j, gpgpu_job *out)
{ *d->tail = j; d->tail = &j->next; d->njobs++; out->id = j->id; }

/* QUERY验证正式GPUVA能力与32位/4KiB契约；版本不匹配就明确拒绝，
 * 不静默回退旧cdev，因为两者的地址、恢复和内存策略并不相同。 */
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
        (a.accel_caps & REQUIRED_CAPS) != REQUIRED_CAPS ||
        a.gpuva_bits != 32 || a.page_size != PAGE_BYTES) {
        close(d->fd); free(d); return GPGPU_STATUS_DEVICE_LOST;
    }
    int e = pthread_mutex_init(&d->lock, NULL);
    if (e) { close(d->fd); free(d); return status_errno(e); }
    d->accel_caps = a.accel_caps;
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
/* 公开分配目前选择VRAM；SYSTEM staging由runtime内部按任务创建。 */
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
/* read=false为H2D：返回前快照应用输入，之后GPU异步COPY；read=true为D2H：
 * GPU先写staging，Wait/Synchronize才写应用数组。不能把提交成功理解为数组已可读。 */
static gpgpu_status transfer(gpgpu_buffer *b, size_t off, void *ptr, size_t n, bool read, gpgpu_job *out)
{
    if (!ptr || !out || !n || !range(b, off, n)) return GPGPU_STATUS_INVALID;
    gpgpu_device *d = b->dev;
    pthread_mutex_lock(&d->lock);
    /* 一个在途传输一个staging；完成前不得重用。D2H目标指针仍由应用
     * 保活到Wait/Synchronize，runtime只拥有中间BO，不拥有应用内存。 */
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
        if(read)d->memory.d2h_bytes+=n;else d->memory.h2d_bytes+=n;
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

/* caller持device锁，temporary已独占且CPU_FINISH。两个参数策略在此汇合，
 * 导出sync_file失败由既有sync_export置LOST，Close隔离未记录的在途对象。
 * 不直接敲doorbell，不跳过dma_resv，也不把提交成功当作计算完成。 */
static gpgpu_status launch_submit_locked(gpgpu_device *d, const gpgpu_launch_info *a,
                                         struct pending *j)
{
    uint32_t sync = 0;
    gpgpu_status s;
    struct drm_gpgpu_submit submit = { INIT(submit),
        .kernel_gpuva = a->kernel->va + a->kernel_offset, .args_gpuva = j->temporary->va,
        .args_bytes = 64, .max_cycles = a->max_cycles,
        .grid = {a->grid[0], a->grid[1], a->grid[2]},
        .block = {a->block[0], a->block[1], a->block[2]} };
    if (sync_create(d, &sync)) { s = status_errno(errno); return s; }
    submit.out_syncobj = sync;
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_SUBMIT, &submit)) s = status_errno(errno);
    else {
        d->profile.computes++;
        j->fence = sync_export(d, sync);
        s = j->fence < 0 ? status_errno(errno) : GPGPU_STATUS_OK;
    }
    sync_destroy(d, sync);
    return s;
}

/* kernel/args/binding必须属于同一device；不接受裸用户指针作为GPU参数。
 * 原参数可能被前序GPU写过，因此COPY最新64B到独占SYSTEM BO，再按mask
 * 重定位GPUVA。参数快照COPY同步完成，真正compute异步执行，临时args保留至终态。 */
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
    s = launch_submit_locked(d, a, j);
    if (s == GPGPU_STATUS_OK) { job_publish(d, j, out); j = NULL; }
out:
    if (j) {
        if (s == GPGPU_STATUS_DEVICE_LOST) d->lost = true;
        if (j->temporary) buffer_delete(j->temporary);
        free(j);
    }
    pthread_mutex_unlock(&d->lock); return s;
}
/* 无可变args BO时，直接快照可省一次H2D和一次参数COPY及其临时映射。
 * 每job仍独占64B SYSTEM BO并保留到真实完成，因此异步修改values不会串写。
 * 默认算子仍可选择旧路径；调用方不能用它读取GPU生成的参数。 */
gpgpu_status gpgpuLaunchValues(gpgpu_device *d, const gpgpu_launch_info *a,
                                const uint64_t values[8], gpgpu_job *out)
{
    if (!d || !a || !values || !out || !a->kernel || a->kernel->dev != d ||
        a->args || a->args_size || a->args_offset || (a->kernel_offset & 3) ||
        !range(a->kernel, a->kernel_offset, 4)) return GPGPU_STATUS_INVALID;
    for (unsigned i = 0; i < 8; i++)
        if ((a->address_arg_mask & (1U << i)) &&
            (!a->arg_bindings[i].buffer || a->arg_bindings[i].buffer->dev != d ||
             !range(a->arg_bindings[i].buffer, a->arg_bindings[i].offset, 1)))
            return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    struct pending *j = job_new(d);
    gpgpu_status s = j ? launch_args_acquire(d, &j->temporary) : GPGPU_STATUS_BUSY;
    if (s != GPGPU_STATUS_OK) goto done;
    j->cache_args = true;
    s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_WRITE, false);
    if (s != GPGPU_STATUS_OK) goto done;
    for (unsigned i = 0; i < 8; i++) {
        uint64_t value = (a->address_arg_mask & (1U << i)) ?
            a->arg_bindings[i].buffer->va + a->arg_bindings[i].offset : values[i];
        ((uint64_t *)j->temporary->map)[i] = htole64(value);
    }
    s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_WRITE, true);
    if (s == GPGPU_STATUS_OK) s = launch_submit_locked(d, a, j);
    if (s == GPGPU_STATUS_OK) { job_publish(d, j, out); j = NULL; }
done:
    if (j) {
        if (s == GPGPU_STATUS_DEVICE_LOST) d->lost = true;
        if (j->temporary) buffer_delete(j->temporary);
        free(j);
    }
    pthread_mutex_unlock(&d->lock);
    return s;
}
/* 策略修改不等待或吞掉应用job；有任何未消费记录时返回BUSY。关闭缓存
 * 会同步解除空闲页映射，便于精确资源验收。默认0保留原分配行为供A/B。
 * 失败后不缓存、不复用不确定的GPUVA，沿用runtime的LOST隔离。 */
gpgpu_status gpgpuSetLaunchCache(gpgpu_device *d, unsigned capacity)
{
    if (!d || capacity > LAUNCH_CACHE_MAX) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = GPGPU_STATUS_OK;
    if (d->lost) s = GPGPU_STATUS_DEVICE_LOST;
    else if (d->jobs) s = GPGPU_STATUS_BUSY;
    else {
        d->launch_cache_limit = capacity;
        while (d->launch_cache_count > capacity)
            buffer_delete(d->launch_cache[--d->launch_cache_count]);
        if (d->lost) s = GPGPU_STATUS_DEVICE_LOST;
    }
    pthread_mutex_unlock(&d->lock);
    return s;
}
gpgpu_status gpgpuGetRuntimeProfile(gpgpu_device *d, gpgpu_runtime_profile *out)
{
    if (!d || !out) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock); *out = d->profile; pthread_mutex_unlock(&d->lock);
    return GPGPU_STATUS_OK;
}

/* 先收尾队列中到目标为止的任务，保证先前D2H也已写回CPU目标；
 * 仅消费目标记录，其他完成状态仍缓存供以后乱序Wait。所有前序等待共享总预算。 */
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
/* 关闭前完成所有CPU收尾，再解除buffer映射，最后关闭设备file。
 * 调用者必须已结束其他使用device/buffer的线程；内部锁不赋予悬空指针安全性。 */
static gpgpu_status managed_unregister_locked(gpgpu_device *d);
void gpgpuClose(gpgpu_device *d)
{
    if (!d) return;
    pthread_mutex_lock(&d->lock);
    (void)synchronize_locked(d);
    while (d->jobs) { struct pending *j = d->jobs; d->jobs = j->next; free(j); }
    (void)managed_unregister_locked(d);
    while (d->buffers) buffer_delete(d->buffers);
    while (d->storages) {
        gpgpu_storage *p = d->storages;
        struct drm_gem_close a = { .handle = p->handle };
        (void)ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &a);
        d->storages = p->next;
        free(p);
    }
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

/* device锁内登记。内核再次验证CPU VMA、mm、GPUVA冲突及权限；runtime的检查
 * 只是早报错，不是安全边界。外部Register不申请新地址、不替用户munmap。 */
static gpgpu_status managed_register_locked(gpgpu_device *d, void *p, size_t n, bool owned)
{
    if (d->lost) return GPGPU_STATUS_DEVICE_LOST;
    if (!(d->accel_caps & GPGPU_ACCEL_CAP_USERPTR_COMPUTE) || !p || !n ||
        n > GPGPU_USERPTR_MAX_BYTES || ((uintptr_t)p & (PAGE_BYTES - 1)) ||
        (n & (PAGE_BYTES - 1)) || (uintptr_t)p >= VA_BEGIN || n > VA_BEGIN - (uintptr_t)p)
        return GPGPU_STATUS_INVALID;
    if (d->managed) return GPGPU_STATUS_BUSY;
    struct drm_gpgpu_userptr_register a = { INIT(a), .cpu_va = (uintptr_t)p,
        .bytes = n, .perms = GPGPU_ACCEL_PERM_READ | GPGPU_ACCEL_PERM_WRITE };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_USERPTR_REGISTER, &a)) return status_errno(errno);
    d->managed = p; d->managed_bytes = n; d->managed_handle = a.handle; d->managed_owned = owned;
    return GPGPU_STATUS_OK;
}

/* 即使任务出错也必须注销授权后才munmap；CPU地址的归还不能等于忘掉内核句柄。
 * 先Synchronize使本runtime的临时args与CPU收尾完成，再撤销内核登记。 */
static gpgpu_status managed_unregister_locked(gpgpu_device *d)
{
    if (!d->managed) return GPGPU_STATUS_OK;
    gpgpu_status s = synchronize_locked(d);
    struct drm_gpgpu_userptr_unregister a = { INIT(a), .handle = d->managed_handle };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_USERPTR_UNREGISTER, &a)) return status_errno(errno);
    if (d->managed_owned) munmap(d->managed, d->managed_bytes);
    while (d->managed_blocks) {
        struct managed_block *b = d->managed_blocks;
        d->managed_blocks = b->next; free(b);
    }
    d->managed = NULL; d->managed_bytes = 0; d->managed_handle = 0; d->managed_owned = false;
    return s;
}

gpgpu_status gpgpuManagedRegister(gpgpu_device *d, void *p, size_t n)
{
    if (!d) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = managed_register_locked(d, p, n, false);
    pthread_mutex_unlock(&d->lock); return s;
}
gpgpu_status gpgpuManagedUnregister(gpgpu_device *d)
{
    if (!d) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = managed_unregister_locked(d);
    pthread_mutex_unlock(&d->lock); return s;
}

/* 首次分配只建立最多1MiB的CPU VA/notifier；页由CPU访问或GPU真实fault触达。
 * MAP_32BIT只在x86_64有意义，本实现不伪装可移植的全64位SVA/PASID。
 * 每个子块页对齐，首适配O(N)，无需另建伙伴分配器或常驻pin页缓存。 */
gpgpu_status gpgpuManagedAlloc(gpgpu_device *d, size_t n, void **out)
{
    if (!d || !out || !n || n > GPGPU_USERPTR_MAX_BYTES) return GPGPU_STATUS_INVALID;
    *out = NULL;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = GPGPU_STATUS_OK;
    /* arena还在不代表GPU已停止；LOST后只允许注销/关闭清理，不继续出借新块。 */
    if (d->lost) { s = GPGPU_STATUS_DEVICE_LOST; goto done; }
    if (!d->managed) {
        void *p = mmap(NULL, GPGPU_USERPTR_MAX_BYTES, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        if (p == MAP_FAILED) { s = status_errno(errno); goto done; }
        /* 未启用THP的内核对NOHUGEPAGE返回EINVAL，此时本来就没有THP。
         * 其他错误必须回滚；KMD仍逐页拒绝compound，建议不能替代最终检查。 */
        if (madvise(p, GPGPU_USERPTR_MAX_BYTES, MADV_NOHUGEPAGE) && errno != EINVAL) {
            int saved = errno; munmap(p, GPGPU_USERPTR_MAX_BYTES); s = status_errno(saved); goto done;
        }
        s = managed_register_locked(d, p, GPGPU_USERPTR_MAX_BYTES, true);
        if (s != GPGPU_STATUS_OK) { munmap(p, GPGPU_USERPTR_MAX_BYTES); goto done; }
    }
    if (!d->managed_owned) { s = GPGPU_STATUS_BUSY; goto done; }
    size_t bytes = (n + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1), off = 0;
    struct managed_block **link = &d->managed_blocks;
    while (*link) {
        if ((*link)->offset - off >= bytes) break;
        off = (*link)->offset + (*link)->bytes; link = &(*link)->next;
    }
    if (bytes > d->managed_bytes - off) { s = GPGPU_STATUS_NO_MEMORY; goto done; }
    struct managed_block *b = calloc(1, sizeof(*b));
    if (!b) { s = GPGPU_STATUS_NO_MEMORY; goto done; }
    b->offset = off; b->bytes = bytes; b->next = *link; *link = b;
    *out = (char *)d->managed + off;
done:
    pthread_mutex_unlock(&d->lock); return s;
}

gpgpu_status gpgpuManagedFree(gpgpu_device *d, void *p)
{
    if (!d || !p) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = GPGPU_STATUS_INVALID;
    struct managed_block **link = &d->managed_blocks;
    while (*link && (char *)d->managed + (*link)->offset != p) link = &(*link)->next;
    if (!*link) goto done;
    s = synchronize_locked(d);
    if (s != GPGPU_STATUS_OK) goto done;
    struct managed_block *b = *link;
    *link = b->next; free(b);
    if (!d->managed_blocks) s = managed_unregister_locked(d);
done:
    pthread_mutex_unlock(&d->lock); return s;
}

/* 与普通Launch共用pending/sync_file/Wait，只改变数据地址的授权来源。
 * 参数使用独占SYSTEM BO，返回之前已拍快照，调用者栈上的args可以立即复用。
 * 设备仍逐次GPUVM检查任意计算得到的地址；不信任应用声称“只访问某个数组”。 */
static gpgpu_status launch_managed(gpgpu_device *d, const gpgpu_launch_info *a,
        const uint64_t args[8], unsigned prefetch_pages, bool private, bool prepare, gpgpu_job *out)
{
    if (!d || !a || !args || !out || !a->kernel || a->kernel->dev != d ||
        a->args || a->address_arg_mask || (a->kernel_offset & 3) ||
        !range(a->kernel, a->kernel_offset, 4) ||
        (prefetch_pages != 1 && prefetch_pages != 4 && prefetch_pages != 16))
        return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    struct pending *j = NULL;
    gpgpu_status s = GPGPU_STATUS_INVALID;
    uint32_t sync = 0;
    if (d->lost) { s = GPGPU_STATUS_DEVICE_LOST; goto done; }
    if (!d->managed || (private && !(d->accel_caps & GPGPU_ACCEL_CAP_PRIVATE_COMPUTE))) goto done;
    if (prepare && (!(d->accel_caps & GPGPU_ACCEL_CAP_PREFETCH_ON_START) ||
        d->managed_bytes > GPGPU_PREFETCH_START_MAX_PAGES * PAGE_BYTES)) goto done;
    j = job_new(d);
    if (!j) { s = GPGPU_STATUS_BUSY; goto done; }
    s = buffer_new(d, 64, GPGPU_ACCEL_DOMAIN_SYSTEM, &j->temporary);
    if (s != GPGPU_STATUS_OK) goto done;
    s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_WRITE, false);
    if (s != GPGPU_STATUS_OK) goto done;
    for (unsigned i = 0; i < 8; i++) ((uint64_t *)j->temporary->map)[i] = htole64(args[i]);
    s = cpu_access(j->temporary, GPGPU_ACCEL_CPU_WRITE, true);
    if (s != GPGPU_STATUS_OK) goto done;
    struct drm_gpgpu_submit submit = { INIT(submit), .flags = GPGPU_SUBMIT_MANAGED | (private ? GPGPU_SUBMIT_PRIVATE : 0) |
        (prepare ? GPGPU_SUBMIT_PREFETCH_ON_START : 0) |
        (prefetch_pages == 4 ? GPGPU_SUBMIT_PREFETCH_4 : prefetch_pages == 16 ? GPGPU_SUBMIT_PREFETCH_16 : 0),
        .userptr_handle = d->managed_handle, .kernel_gpuva = a->kernel->va + a->kernel_offset,
        .args_gpuva = j->temporary->va, .args_bytes = 64, .max_cycles = a->max_cycles,
        .grid = {a->grid[0], a->grid[1], a->grid[2]}, .block = {a->block[0], a->block[1], a->block[2]} };
    if (sync_create(d, &sync)) { s = status_errno(errno); goto done; }
    submit.out_syncobj = sync;
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_SUBMIT, &submit)) s = status_errno(errno);
    else {
        d->profile.computes++;
        j->fence = sync_export(d, sync);
        s = j->fence < 0 ? status_errno(errno) : GPGPU_STATUS_OK;
    }
    sync_destroy(d, sync);
    if (s == GPGPU_STATUS_OK) { job_publish(d, j, out); j = NULL; }
done:
    if (j) {
        if (s == GPGPU_STATUS_DEVICE_LOST) d->lost = true;
        if (j->temporary) buffer_delete(j->temporary);
        free(j);
    }
    pthread_mutex_unlock(&d->lock); return s;
}

/* 两个入口共用锁/参数快照/完成fd与错误收尾，避免两套调度路径逐渐分叉。 */
gpgpu_status gpgpuLaunchManaged(gpgpu_device *d, const gpgpu_launch_info *a,
        const uint64_t args[8], unsigned window, gpgpu_job *job)
{ return launch_managed(d, a, args, window, false, false, job); }
gpgpu_status gpgpuLaunchManagedPrivate(gpgpu_device *d, const gpgpu_launch_info *a,
        const uint64_t args[8], unsigned window, gpgpu_job *job)
{ return launch_managed(d, a, args, window, true, false, job); }

/* 累计DMA字节与当前驻留量是不同维度；页级结果只描述各窗口提交时状态，
 * 后面的窗口或CPU访问都可能改变驻留，不能拿private_pages当最终resident。 */
static void migration_snapshot(gpgpu_managed_stats *out, const struct drm_gpgpu_migrate *a)
{
    out->resident_pages = a->resident; out->quota_bytes = a->quota_bytes;
    out->emergency_bytes = a->emergency_bytes;
    out->h2d_bytes = a->h2d_bytes; out->d2h_bytes = a->d2h_bytes;
}
gpgpu_status gpgpuManagedQuery(gpgpu_device *d, gpgpu_managed_stats *out)
{
    if (!d || !out) return GPGPU_STATUS_INVALID;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&d->lock);
    struct drm_gpgpu_migrate a = { INIT(a), .op = GPGPU_MIGRATE_QUERY };
    gpgpu_status s = d->lost ? GPGPU_STATUS_DEVICE_LOST :
        !(d->accel_caps & GPGPU_ACCEL_CAP_PRIVATE_MIGRATE) ? GPGPU_STATUS_INVALID :
        ioctl(d->fd, DRM_IOCTL_GPGPU_MIGRATE, &a) ? status_errno(errno) : GPGPU_STATUS_OK;
    if (s == GPGPU_STATUS_OK) migration_snapshot(out, &a);
    pthread_mutex_unlock(&d->lock); return s;
}

gpgpu_status gpgpuManagedPrefetch(gpgpu_device *d, void *ptr, size_t n,
        gpgpu_managed_target target, unsigned window, gpgpu_managed_stats *out)
{
    if (!d || !ptr || !out || !n || ((uintptr_t)ptr & (PAGE_BYTES-1)) ||
        (n & (PAGE_BYTES-1)) || (window != 1 && window != 4 && window != 16) ||
        (target != GPGPU_MANAGED_SYSTEM && target != GPGPU_MANAGED_PRIVATE)) return GPGPU_STATUS_INVALID;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&d->lock);
    gpgpu_status s = GPGPU_STATUS_INVALID;
    uintptr_t start = (uintptr_t)ptr, base = (uintptr_t)d->managed;
    /* synchronize_locked不能找回未成功导出的完成凭据，迁移前先检查LOST。
     * 保留Unregister/Close的清理入口；这里绝不借“查询/预取”偷偷恢复设备。 */
    if (d->lost) { s = GPGPU_STATUS_DEVICE_LOST; goto done; }
    if (!base || start < base || n > d->managed_bytes || start-base > d->managed_bytes-n ||
        !(d->accel_caps & GPGPU_ACCEL_CAP_PRIVATE_POLICY)) goto done;
    if (d->managed_owned) {
        struct managed_block *b;
        for (b = d->managed_blocks; b; b = b->next)
            if (start-base >= b->offset && start-base-b->offset <= b->bytes &&
                n <= b->bytes-(start-base-b->offset)) break;
        if (!b) goto done; /* arena中的空洞不是已分配的授权子块。 */
    }
    s = synchronize_locked(d);
    if (s != GPGPU_STATUS_OK) goto done;
    for (size_t off = 0; off < n; ) {
        struct drm_gpgpu_migrate_page result[16] = {{0}};
        unsigned count = (n-off)/PAGE_BYTES < window ? (n-off)/PAGE_BYTES : window;
        struct drm_gpgpu_migrate a = { INIT(a),
            .flags = target == GPGPU_MANAGED_PRIVATE ? GPGPU_MIGRATE_ALLOW_SYSTEM : 0,
            .op = target == GPGPU_MANAGED_PRIVATE ? GPGPU_MIGRATE_TO_VRAM : GPGPU_MIGRATE_TO_RAM,
            .cpu_va = start+off, .count = count, .results_ptr = (uintptr_t)result };
        if (ioctl(d->fd, DRM_IOCTL_GPGPU_MIGRATE, &a)) { s = status_errno(errno); break; }
        migration_snapshot(out, &a);
        for (unsigned i = 0; i < count; i++) {
            out->processed_pages++;
            if (result[i].status) { out->failed_pages++; if (s == GPGPU_STATUS_OK) s = status_errno(-result[i].status); }
            else if (result[i].state == GPGPU_PAGE_GPU) out->private_pages++;
            else if (result[i].state == GPGPU_PAGE_CPU) out->system_pages++;
        }
        off += count*PAGE_BYTES;
        if (s != GPGPU_STATUS_OK) break; /* 已完成窗口不可回滚；out显式保留部分结果。 */
    }
done:
    pthread_mutex_unlock(&d->lock); return s;
}

/* storage分配不安装PTE；几GiB对象的初始化由KMD稀疏清零完成，不CPU填零。 */
gpgpu_status gpgpuStorageAlloc(gpgpu_device *d, uint64_t bytes, gpgpu_storage **out)
{
    if (!d || !out) return GPGPU_STATUS_INVALID;
    *out = NULL;
    if (!bytes || (bytes & (PAGE_BYTES - 1))) return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status result = GPGPU_STATUS_INVALID;
    if (d->lost) { result = GPGPU_STATUS_DEVICE_LOST; goto done; }
    if (!(d->accel_caps & GPGPU_ACCEL_CAP_VRAM_STORAGE)) goto done;
    struct drm_gpgpu_memory_info info = { INIT(info) };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_MEMORY_INFO, &info)) {
        result = status_errno(errno); goto done;
    }
    if (bytes > info.max_vram_bo) goto done;
    gpgpu_storage *p = calloc(1, sizeof(*p));
    if (!p) { result = GPGPU_STATUS_NO_MEMORY; goto done; }
    struct drm_gpgpu_bo_create a = { INIT(a), .bytes = bytes,
        .domain = GPGPU_ACCEL_DOMAIN_VRAM };
    if (ioctl(d->fd, DRM_IOCTL_GPGPU_BO_CREATE, &a)) {
        result = status_errno(errno);
        if (result == GPGPU_STATUS_DEVICE_LOST) d->lost = true;
        free(p); goto done;
    }
    p->dev = d; p->bytes = bytes; p->handle = a.handle;
    account(d,GPGPU_ACCEL_DOMAIN_VRAM,bytes,true);
    p->next = d->storages; d->storages = p; *out = p;
    result = GPGPU_STATUS_OK;
done:
    pthread_mutex_unlock(&d->lock); return result;
}

gpgpu_status gpgpuStorageFree(gpgpu_storage *p)
{
    if (!p) return GPGPU_STATUS_INVALID;
    gpgpu_device *d = p->dev;
    pthread_mutex_lock(&d->lock);
    gpgpu_status result = GPGPU_STATUS_BUSY;
    if (!p->views) {
        struct drm_gem_close a = { .handle = p->handle };
        if (ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &a)) result = status_errno(errno);
        else {
            gpgpu_storage **link = &d->storages;
            while (*link && *link != p) link = &(*link)->next;
            if (*link) *link = p->next;
            account(d,GPGPU_ACCEL_DOMAIN_VRAM,p->bytes,false);
            free(p); result = GPGPU_STATUS_OK;
        }
    }
    pthread_mutex_unlock(&d->lock); return result;
}

/* view只映射小片段，高位bo_offset保留64位；VA仍来自原高半2GiB窗口。 */
gpgpu_status gpgpuStorageMap(gpgpu_storage *p, uint64_t offset, size_t bytes,
                             gpgpu_buffer **out)
{
    if (!p || !out) return GPGPU_STATUS_INVALID;
    *out = NULL;
    if (!bytes || ((offset | bytes) & (PAGE_BYTES - 1)) ||
        offset > p->bytes || bytes > p->bytes - offset || bytes >= VA_END - VA_BEGIN)
        return GPGPU_STATUS_INVALID;
    gpgpu_device *d = p->dev;
    pthread_mutex_lock(&d->lock);
    gpgpu_status result = GPGPU_STATUS_DEVICE_LOST;
    if (d->lost) goto done;
    gpgpu_buffer *b = calloc(1, sizeof(*b)), **link = &d->buffers;
    result = GPGPU_STATUS_NO_MEMORY;
    if (!b) goto done;
    b->dev = d; b->size = b->rounded = bytes; b->va = VA_BEGIN;
    b->handle = p->handle; b->domain = GPGPU_ACCEL_DOMAIN_VRAM;
    b->storage = p; b->storage_offset = offset;
    while (*link) {
        if ((*link)->va - b->va >= b->rounded) break;
        b->va = (*link)->va + (*link)->rounded; link = &(*link)->next;
    }
    if (b->va > VA_END - b->rounded) { free(b); goto done; }
    result = bind_one(b, false);
    if (result != GPGPU_STATUS_OK) { free(b); goto done; }
    p->views++; b->next = *link; *link = b; *out = b;
done:
    pthread_mutex_unlock(&d->lock); return result;
}

gpgpu_status gpgpuStorageUnmap(gpgpu_buffer *b)
{
    if (!b || !b->storage) return GPGPU_STATUS_INVALID;
    gpgpu_device *d = b->dev;
    pthread_mutex_lock(&d->lock);
    /* 同步包括D2H的CPU收尾，不能只观察设备COPY完成便回收view。 */
    gpgpu_status result = synchronize_locked(d);
    if (result == GPGPU_STATUS_OK) {
        buffer_delete(b);
        if (d->lost) result = GPGPU_STATUS_DEVICE_LOST;
    }
    pthread_mutex_unlock(&d->lock); return result;
}

/* 5A-4算子库的元数据入口；没有新增ioctl或暴露内部GPUVA/host映射。
 * 每次查询沿用同一file，设备丢失仍维持runtime原来的LOST终态。 */
gpgpu_status gpgpuGetComputeInfo(gpgpu_device *d,gpgpu_compute_info *out)
{
    if(!d||!out)return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    struct drm_gpgpu_compute_info a={INIT(a)};
    gpgpu_status result=d->lost?GPGPU_STATUS_DEVICE_LOST:GPGPU_STATUS_OK;
    if(result==GPGPU_STATUS_OK&&ioctl(d->fd,DRM_IOCTL_GPGPU_COMPUTE_INFO,&a))result=status_errno(errno);
    if(result==GPGPU_STATUS_OK)*out=(gpgpu_compute_info){a.kernel_abi,a.backend,
        a.builtin_mask,a.fast_mask,a.package_limit,a.scratch_limit,a.step_bytes,a.step_macs};
    if(result==GPGPU_STATUS_DEVICE_LOST)d->lost=true;
    pthread_mutex_unlock(&d->lock);return result;
}
gpgpu_status gpgpuCheckBufferRange(gpgpu_device *d,gpgpu_buffer *b,size_t off,size_t bytes)
{
    if(!d||!b||b->dev!=d||!bytes)return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status result=d->lost?GPGPU_STATUS_DEVICE_LOST:
        (range(b,off,bytes)?GPGPU_STATUS_OK:GPGPU_STATUS_INVALID);
    pthread_mutex_unlock(&d->lock);return result;
}
gpgpu_status gpgpuCheckBufferDisjoint(gpgpu_device *d,gpgpu_buffer *a,size_t ao,size_t an,
                                     gpgpu_buffer *b,size_t bo,size_t bn)
{
    if(!d||!a||!b||a->dev!=d||b->dev!=d||!an||!bn)return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status result=d->lost?GPGPU_STATUS_DEVICE_LOST:GPGPU_STATUS_OK;
    if(result==GPGPU_STATUS_OK&&(!range(a,ao,an)||!range(b,bo,bn)))result=GPGPU_STATUS_INVALID;
    /* handle按当前device file唯一。storage view借用同一个handle，
     * storage_offset已经由Map检查，下面两个范围不会溢出。 */
    if(result==GPGPU_STATUS_OK&&a->handle==b->handle) {
        uint64_t left=a->storage_offset+ao,right=b->storage_offset+bo;
        if(left<right+bn&&right<left+an)result=GPGPU_STATUS_INVALID;
    }
    pthread_mutex_unlock(&d->lock);return result;
}

/* 元数据来自现有MEMORY_INFO，不增加内核协议，不借另一个fd猜配额。 */
gpgpu_status gpgpuGetMemoryLimits(gpgpu_device *d,gpgpu_memory_limits *out)
{
    if(!d||!out)return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    struct drm_gpgpu_memory_info a={INIT(a)};
    gpgpu_status r=d->lost?GPGPU_STATUS_DEVICE_LOST:GPGPU_STATUS_OK;
    if(r==GPGPU_STATUS_OK&&ioctl(d->fd,DRM_IOCTL_GPGPU_MEMORY_INFO,&a))r=status_errno(errno);
    if(r==GPGPU_STATUS_OK)*out=(gpgpu_memory_limits){a.vram_bytes,a.max_vram_bo,a.file_bytes,a.system_bytes};
    if(r==GPGPU_STATUS_DEVICE_LOST)d->lost=true;
    pthread_mutex_unlock(&d->lock);return r;
}
gpgpu_status gpgpuGetMemoryStats(gpgpu_device *d,gpgpu_memory_stats *out,int reset)
{
    if(!d||!out||(reset!=0&&reset!=1))return GPGPU_STATUS_INVALID;
    pthread_mutex_lock(&d->lock);
    gpgpu_status r=d->lost?GPGPU_STATUS_DEVICE_LOST:reset&&d->jobs?GPGPU_STATUS_BUSY:GPGPU_STATUS_OK;
    if(r==GPGPU_STATUS_OK){
        if(reset){d->memory.peak_vram=d->memory.vram;d->memory.peak_system=d->memory.system;
            d->memory.h2d_bytes=d->memory.d2h_bytes=d->memory.allocations=0;}
        *out=d->memory;
    }
    pthread_mutex_unlock(&d->lock);return r;
}

/* 准备上限由已登记范围限定，target非法时在发任何ioctl前拒绝。 */
gpgpu_status gpgpuLaunchManagedStart(gpgpu_device *d, const gpgpu_launch_info *a,
    const uint64_t args[8], gpgpu_managed_target target, gpgpu_job *out)
{
    if (target != GPGPU_MANAGED_SYSTEM && target != GPGPU_MANAGED_PRIVATE) return GPGPU_STATUS_INVALID;
    return launch_managed(d, a, args, 1, target == GPGPU_MANAGED_PRIVATE, true, out);
}

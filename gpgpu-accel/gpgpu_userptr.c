// SPDX-License-Identifier: GPL-2.0-only
/* 4A-3主动准备路径：范围不是GEM，不缓存可复活的PFN，不承担4A-4缺页修复。
 * 锁序：userptr_lock -> (短暂mmap_lock，释放后) lease_lock -> submit_lock。
 * notifier已可能持有mmap_lock，只获取lease_lock；GPU执行/回收不需要mmap_lock，
 * 因而可以等待一次COPY终态和撤销ACK，不会形成mmap_lock的自等待。
 */
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/hmm.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <drm/drm_drv.h>
#include "gpgpu_userptr.h"

/* capability和四个新ioctl共用门禁。仅启用HMM不能证明非一致性/大页架构
 * 已具备本驱动需要的CPU/GPU可见性与4KiB PTE契约，不在首版范围就明确拒绝。
 */
bool gpgpu_userptr_supported(struct gpgpu_accel *gpu)
{
    return IS_ENABLED(CONFIG_X86_64) && PAGE_SIZE == GPGPU_ACCEL_PAGE_SIZE &&
           IS_ENABLED(CONFIG_HMM_MIRROR) && gpu->gpuvm &&
           dev_is_dma_coherent(&gpu->pdev->dev);
}

static bool invalidate(struct mmu_interval_notifier *ni,
                       const struct mmu_notifier_range *range, unsigned long seq)
{
    struct gpgpu_userptr *up = container_of(ni, struct gpgpu_userptr, notifier);

    /* 非阻塞通知不允许等待睡眠锁：返回false由MM重试，不能先ACK再异步清理。
     * 每次成功回调都在与read_retry相同的锁下set_seq，包括没有活跃租期时。
     * COPY释放锁前已经停止旧根访问并unmap/unpin；回调返回即满足撤销契约。
     */
    if (!mmu_notifier_range_blockable(range)) {
        if (!mutex_trylock(&up->lease_lock))
            return false;
    } else {
        mutex_lock(&up->lease_lock);
    }
    mmu_interval_set_seq(ni, seq);
    gpgpu_count(up->gpu, GS_UP_INVALIDATIONS, 1);
    mutex_unlock(&up->lease_lock);
    return true;
}

static const struct mmu_interval_notifier_ops notifier_ops = {
    .invalidate = invalidate,
};

/* 调用方持mmap读锁。只接匿名私有的普通CPU内存，禁止文件、共享、IO、hugetlb。
 * THP不能只看VMA建议：真正快照后还检查compound，明确拒绝而非错映射。
 * 注册与每次准备均检查当前VMA，注销后在同VA重建文件映射不会绕过限制。
 */
static int validate_vmas(struct gpgpu_userptr *up)
{
    unsigned long addr = up->start, end = addr + up->bytes;

    while (addr < end) {
        struct vm_area_struct *vma = find_vma(up->mm, addr);

        if (!vma || vma->vm_start > addr)
            return -EFAULT;
        if (!vma_is_anonymous(vma) ||
            (vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_MIXEDMAP |
                              VM_HUGETLB | VM_HUGEPAGE)))
            return -EOPNOTSUPP;
        if (!(vma->vm_flags & VM_READ) ||
            ((up->perms & GPGPU_ACCEL_PERM_WRITE) && !(vma->vm_flags & VM_WRITE)))
            return -EACCES;
        addr = min(end, vma->vm_end);
    }
    return 0;
}

/* submit_lock使REGISTER的CPU范围保留与普通VM_BIND共享一个冲突域。 */
bool gpgpu_userptr_overlap(struct gpgpu_file *ctx, u64 start, u64 bytes)
{
    struct gpgpu_userptr *up;

    list_for_each_entry(up, &ctx->userptrs, link)
        if (start < up->start + up->bytes && up->start < start + bytes)
            return true;
    return false;
}

/* 调用方持userptr_lock。返回借用指针，不增加引用；该锁覆盖整个COPY，
 * 所以UNREGISTER不能在HMM/短pin/设备等待中途释放这个范围。 */
static struct gpgpu_userptr *lookup(struct gpgpu_file *ctx, u32 id)
{
    struct gpgpu_userptr *up;

    list_for_each_entry(up, &ctx->userptrs, link)
        if (up->id == id)
            return up;
    return NULL;
}

static void release_range(struct gpgpu_userptr *up)
{
    /* 不持lease_lock移除：remove等待在途callback，不能让回调等待自己的锁。 */
    mmu_interval_notifier_remove(&up->notifier);
    mmdrop(up->mm);
    gpgpu_count(up->gpu, GS_UP_RANGES, -1);
    kfree(up);
}

/* 先验证CPU VMA，再注册notifier，最后在submit_lock下保留GPUVA并发布ID。
 * 后两步之间即使VMA改变也没有设备访问；每次COPY仍重新验证当前VMA/PFN。
 * 发布前失败移除notifier并归还mm引用，不能把半注册对象留进file的范围表。 */
int gpgpu_userptr_register(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_userptr_register *a = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_userptr *up, *walk;
    unsigned count = 0;
    int ret;

    if (!gpgpu_userptr_supported(ctx->gpu))
        return -EOPNOTSUPP;
    if (current->mm != ctx->owner_mm)
        return -EXDEV;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->handle || !a->bytes ||
        a->bytes > GPGPU_USERPTR_MAX_BYTES ||
        !IS_ALIGNED(a->cpu_va | a->bytes, PAGE_SIZE) ||
        !(a->perms & GPGPU_ACCEL_PERM_READ) ||
        (a->perms & ~(GPGPU_ACCEL_PERM_READ | GPGPU_ACCEL_PERM_WRITE)))
        return -EINVAL;
    /* 先检查完整u64范围，不能截断成unsigned long/RV32后才检验。 */
    if (a->cpu_va < GPGPU_V2_GPUVA_MIN || a->cpu_va >= 0x80000000ULL ||
        a->bytes > 0x80000000ULL - a->cpu_va)
        return -ERANGE;
    up = kzalloc(sizeof(*up), GFP_KERNEL);
    if (!up)
        return -ENOMEM;
    up->gpu = ctx->gpu;
    up->mm = current->mm;
    up->start = a->cpu_va;
    up->bytes = a->bytes;
    up->perms = a->perms;
    mutex_init(&up->lease_lock);
    mmap_read_lock(up->mm);
    ret = validate_vmas(up);
    mmap_read_unlock(up->mm);
    if (ret)
        goto free;
    mmgrab(up->mm);
    ret = mmu_interval_notifier_insert(&up->notifier, up->mm, up->start,
                                       up->bytes, &notifier_ops);
    if (ret) {
        mmdrop(up->mm);
        goto free;
    }
    gpgpu_count(ctx->gpu, GS_UP_RANGES, 1);
    mutex_lock(&ctx->userptr_lock);
    mutex_lock(&ctx->gpu->submit_lock);
    list_for_each_entry(walk, &ctx->userptrs, link)
        count++;
    ret = -ENOSPC;
    if (count >= GPGPU_USERPTR_MAX_RANGES || ctx->next_userptr == U32_MAX)
        goto unlock;
    ret = -EEXIST;
    if (gpgpu_userptr_overlap(ctx, up->start, up->bytes) ||
        !drm_gpuvm_interval_empty(&ctx->planned->vm, up->start, up->bytes))
        goto unlock;
    up->id = ++ctx->next_userptr;
    list_add_tail(&up->link, &ctx->userptrs);
    a->handle = up->id;
    ret = 0;
unlock:
    mutex_unlock(&ctx->gpu->submit_lock);
    mutex_unlock(&ctx->userptr_lock);
    if (ret)
        release_range(up);
    return ret;
free:
    kfree(up);
    return ret;
}

/* 同步注销名字和范围保留。userptr_lock使在途COPY先完成，移除notifier时
 * 不持lease_lock，允许MM的已开始回调先取得锁并结束，避免互相等待。 */
int gpgpu_userptr_unregister(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_userptr_unregister *a = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_userptr *up;
    int ret = 0;

    if (!gpgpu_userptr_supported(ctx->gpu))
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->reserved2 || !a->handle)
        return -EINVAL;
    mutex_lock(&ctx->userptr_lock);
    up = lookup(ctx, a->handle);
    if (!up) {
        ret = -ENOENT;
    } else if (current->mm != up->mm) {
        ret = -EXDEV;
    } else {
        mutex_lock(&ctx->gpu->submit_lock);
        list_del(&up->link);
        mutex_unlock(&ctx->gpu->submit_lock);
        release_range(up);
    }
    mutex_unlock(&ctx->userptr_lock);
    return ret;
}

void gpgpu_userptr_fini(struct gpgpu_file *ctx)
{
    struct gpgpu_userptr *up, *next;

    /* postclose没有并发ioctl；仍需submit_lock和其他file的VM_BIND串行化。 */
    list_for_each_entry_safe(up, next, &ctx->userptrs, link) {
        mutex_lock(&ctx->gpu->submit_lock);
        list_del(&up->link);
        mutex_unlock(&ctx->gpu->submit_lock);
        release_range(up);
    }
}

/* 主动准备的最小数据路径；调用线程本身拥有被登记的mm，因此使用fast GUP，
 * 不借用内核worker的current->mm。pfns是HMM快照，pages是短pin所有权，dma是
 * 设备地址，三组数组不可互换。mapped/pinned分别记录已成功取得的资源数，
 * 每条goto错误路径只释放自己真正取得的部分，避免部分GUP成功时漏页或多put。
 *
 * 此处没有GPU缺页worker，也不永久缓存PFN。注册范围仍可留到下一次COPY，
 * 但本次物理映射/临时根在返回前全部撤销，后续调用必须重新证明页面有效。 */
int gpgpu_userptr_copy(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_userptr_copy *a = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_userptr *up;
    struct gpgpu_vm_image *image;
    struct page **pages = NULL;
    unsigned long *pfns = NULL;
    dma_addr_t *dma = NULL;
    unsigned n, i, mapped = 0;
    u64 first, span;
    long pinned = 0;
    int ret, idx, retries = 0;
    bool write = a->direction == GPGPU_USERPTR_TO_USERPTR;
    struct hmm_range range = {0};

    if (!gpgpu_userptr_supported(ctx->gpu))
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->direction > GPGPU_USERPTR_TO_USERPTR || !a->bytes)
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    mutex_lock(&ctx->userptr_lock);
    up = lookup(ctx, a->handle);
    ret = -ENOENT;
    if (!up)
        goto out;
    ret = -EXDEV;
    if (up->mm != current->mm)
        goto out;
    ret = -EINVAL;
    if (a->offset > up->bytes || a->bytes > up->bytes - a->offset)
        goto out;
    ret = -EACCES;
    if (write && !(up->perms & GPGPU_ACCEL_PERM_WRITE))
        goto out;
    first = round_down(up->start + a->offset, PAGE_SIZE);
    span = round_up(up->start + a->offset + a->bytes, PAGE_SIZE) - first;
    n = span / PAGE_SIZE;
    pages = kcalloc(n, sizeof(*pages), GFP_KERNEL);
    pfns = kcalloc(n, sizeof(*pfns), GFP_KERNEL);
    dma = kcalloc(n, sizeof(*dma), GFP_KERNEL);
    ret = -ENOMEM;
    if (!pages || !pfns || !dma)
        goto out;
    range = (struct hmm_range) { .notifier = &up->notifier,
        .start = first, .end = first + span, .hmm_pfns = pfns,
        .default_flags = HMM_PFN_REQ_FAULT | (write ? HMM_PFN_REQ_WRITE : 0) };
retry:
    /* read_begin可能等待先前invalidate结束，绝不能持lease_lock调用。
     * HMM在mmap读锁下主动fault；其间允许MM回调。随后GUP短pin稳定backing，
     * 最后在lease_lock内read_retry并逐PFN比对，拒绝HMM和GUP之间的COW竞争。
     */
    memset(pfns, 0, n * sizeof(*pfns));
    range.notifier_seq = mmu_interval_read_begin(&up->notifier);
    mmap_read_lock(up->mm);
    ret = validate_vmas(up);
#if IS_ENABLED(CONFIG_HMM_MIRROR)
    if (!ret)
        ret = hmm_range_fault(&range);
#endif
    mmap_read_unlock(up->mm);
    gpgpu_count(ctx->gpu, GS_UP_HMM, 1);
    if (ret == -EBUSY && ++retries < 16) {
        gpgpu_count(ctx->gpu, GS_UP_RETRIES, 1);
        goto retry;
    }
    if (ret)
        goto out;
    pinned = pin_user_pages_fast(first, n, write ? FOLL_WRITE : 0, pages);
    if (pinned < 0) {
        ret = pinned;
        pinned = 0;
        goto out;
    }
    gpgpu_count(ctx->gpu, GS_UP_PINS, pinned);
    if (pinned != n) {
        ret = -EFAULT;
        goto unpin;
    }
    mutex_lock(&up->lease_lock);
    if (mmu_interval_read_retry(&up->notifier, range.notifier_seq)) {
        mutex_unlock(&up->lease_lock);
        unpin_user_pages(pages, pinned);
        gpgpu_count(ctx->gpu, GS_UP_PINS, -pinned);
        pinned = 0;
        gpgpu_count(ctx->gpu, GS_UP_RETRIES, 1);
        if (++retries < 16)
            goto retry;
        ret = -EAGAIN;
        goto out;
    }
    ret = -EAGAIN;
    for (i = 0; i < n; i++) {
        if (!(pfns[i] & HMM_PFN_VALID) ||
            (pfns[i] & (HMM_PFN_ERROR | HMM_PFN_P2PDMA)) ||
            (write && !(pfns[i] & HMM_PFN_WRITE)) ||
            hmm_pfn_to_page(pfns[i]) != pages[i])
            goto unlock;
        if (PageCompound(pages[i])) {
            ret = -EOPNOTSUPP;
            goto unlock;
        }
        dma[i] = dma_map_page(&ctx->gpu->pdev->dev, pages[i], 0, PAGE_SIZE,
                              DMA_BIDIRECTIONAL);
        if (dma_mapping_error(&ctx->gpu->pdev->dev, dma[i])) {
            ret = -EIO;
            goto unlock;
        }
        mapped++;
        gpgpu_count(ctx->gpu, GS_UP_DMA, 1);
    }
    /* 已持lease时不等待其他发布者，避免其锁链间接依赖mmap造成死锁。 */
    if (!mutex_trylock(&ctx->gpu->submit_lock)) {
        ret = -EBUSY;
        goto unlock;
    }
    image = gpgpu_vm_userptr(ctx, file, first, span,
                GPGPU_ACCEL_PERM_READ | (write ? GPGPU_ACCEL_PERM_WRITE : 0), dma);
    if (IS_ERR(image)) {
        ret = PTR_ERR(image);
        mutex_unlock(&ctx->gpu->submit_lock);
    } else {
        ret = gpgpu_userptr_copy_job(ctx, file, image,
            write ? a->gpuva : up->start + a->offset,
            write ? up->start + a->offset : a->gpuva, a->bytes);
        /* 任务失败/reset与成功都必须先确认临时根不可达，不能只等fence就unpin。 */
        gpgpu_vm_revoke_userptr(ctx, image);
        gpgpu_vm_put(image);
    }
unlock:
    while (mapped) {
        --mapped;
        dma_unmap_page(&ctx->gpu->pdev->dev, dma[mapped], PAGE_SIZE, DMA_BIDIRECTIONAL);
        gpgpu_count(ctx->gpu, GS_UP_DMA, -1);
    }
    /* notifier等待者在锁放开时必须看到pin也已归还。写页无论任务成败都标脏，
     * 因为不可恢复错误可能已经完成部分COPY，不能把真实设备写静默丢弃。
     */
    unpin_user_pages_dirty_lock(pages, pinned, write);
    gpgpu_count(ctx->gpu, GS_UP_PINS, -pinned);
    pinned = 0;
    mutex_unlock(&up->lease_lock);
unpin:
    if (pinned) {
        unpin_user_pages(pages, pinned);
        gpgpu_count(ctx->gpu, GS_UP_PINS, -pinned);
    }
out:
    kfree(dma);
    kfree(pfns);
    kfree(pages);
    mutex_unlock(&ctx->userptr_lock);
    drm_dev_exit(idx);
    return ret;
}

/* 独立QUERY扩展避免修改原72B QUERY布局。输出字段要求输入0，防止旧进程
 * 把上次输出原封传回来而误用未来增加的输入标志；不暴露PFN/IOVA/内核指针。 */
int gpgpu_userptr_query(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_userptr_query *a = data;
    struct gpgpu_file *ctx = file->driver_priv;

    if (!gpgpu_userptr_supported(ctx->gpu))
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->max_range_bytes || a->max_ranges ||
        a->copy_timeout_ms || a->reserved2)
        return -EINVAL;
    a->max_range_bytes = GPGPU_USERPTR_MAX_BYTES;
    a->max_ranges = GPGPU_USERPTR_MAX_RANGES;
    a->copy_timeout_ms = GPGPU_USERPTR_COPY_TIMEOUT_MS;
    return 0;
}

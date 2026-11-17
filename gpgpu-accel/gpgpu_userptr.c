// SPDX-License-Identifier: GPL-2.0-only
/* flags=0主动准备，DEMAND真实缺页。两者不把PFN缓存进planned。
 * 主动路径先在lease锁外完成分配/发布，再借start gate在锁下复查HMM，
 * 保持旧同步访问窗口；DEMAND等待不持lease，worker先离开mmap锁再提交PTE。
 * notifier持MM锁进入，只做暂停/空根失效ACK与回收；后台复查新VMA后恢复。
 * 禁止lease锁内GFP_KERNEL分配、HMM或等待需mmap锁的job，否则可与回收自锁。
 */
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/hmm.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/userfaultfd_k.h>
#include <drm/drm_drv.h>
#include "gpgpu_userptr.h"
#include "gpgpu_fault.h"
#include "gpgpu_migrate.h"
#include <linux/memremap.h>
#include <linux/module.h>
#include <linux/capability.h>
#include <linux/unaligned.h>
#include "gpgpu_trace.h"

/* root可切换的性能基线：关闭时仍先验证HMM，再对已PRIVATE页执行幂等迁入。
 * 两边权限/代次/ACK规则完全相同；测试只在任务边界切换，默认走热页直接映射。
 * 不是“省掉notifier”的开关，更不允许把上一租期的PFN缓存直接复用。 */
static bool private_resident_fastpath = true;
module_param(private_resident_fastpath, bool, 0600);
MODULE_PARM_DESC(private_resident_fastpath, "PRIVATE热页跳过幂等迁移准备；关闭仅作受控A/B");

/* worker持生命周期保护，或者caller持lease_lock。trace只观察身份，不分配
 * HMM对象、不发MMIO、不反取gate；关闭时不解析记录。NULL表示使用最近装页身份。
 * seq/token与reset epoch来自设备记录，不能用用户传入的VA猜测属于哪个任务。 */
void gpgpu_userptr_trace(struct gpgpu_fault_lease *lease,const u8 *record,
                        unsigned phase,u64 va,int status)
{
    if (!trace_gpgpu_accel_memory_enabled()) return;
    trace_gpgpu_accel_memory(lease->ctx->gpu->pdev->devfn,phase,lease->ctx->logical_context_id,
        record ? get_unaligned_le64(record+GPGPU_V3_F_RESET_EPOCH) : lease->trace_epoch,
        record ? get_unaligned_le64(record+GPGPU_V3_F_SEQNO) : lease->trace_seq,
        record ? get_unaligned_le64(record+GPGPU_V3_F_TOKEN) : lease->trace_token,
        atomic64_read(&lease->up->generation),va,status);
}
static void remember_trace(struct gpgpu_fault_lease *lease,const u8 *record)
{
    lease->trace_seq=get_unaligned_le64(record+GPGPU_V3_F_SEQNO);
    lease->trace_token=get_unaligned_le64(record+GPGPU_V3_F_TOKEN);
    lease->trace_epoch=get_unaligned_le64(record+GPGPU_V3_F_RESET_EPOCH);
}

/* 本驱动只接匿名普通页，GPU写页在map前额外确认PageAnon。pin稳定该folio，
 * 不涉及文件截断的mapping/inode寿命，故可直接set_page_dirty再归还pin。
 * 不能在lease_lock内使用dirty_lock helper：迁移可能持folio_lock调用
 * notifier，再取lease_lock，反过来dirty_lock会等待同一folio而形成死锁。
 * 这个例外依赖匿名页约束，未来支持文件页时必须重新设计标脏/回收协议。
 */
static void gpgpu_userptr_unpin(struct page **pages, unsigned n, bool write)
{
    unsigned i;

    if (write)
        for (i = 0; i < n; i++)
            set_page_dirty(pages[i]);
    unpin_user_pages(pages, n);
}

/* 仅在lease_lock下、且硬件已停止/根不可达后调用。先DMA unmap再dirty unpin；
 * pages[]是所有权账本，清NULL后ioctl最终清理不会重复释放notifier归还的页。 */
static void gpgpu_userptr_release_pages(struct gpgpu_fault_lease *lease)
{
    unsigned i;
    bool revoked = false;

    for (i = 0; i < lease->n; i++) {
        if (!lease->pages[i])
            continue;
        /* 调用契约已确认撤根/换槽或reset停止。先记确认，再记实际资源归还，
         * 验收可从trace验证顺序，而不是只检查最后一个计数为0。 */
        if (!revoked) {
            gpgpu_userptr_trace(lease,NULL,GPGPU_TRACE_MEM_REVOKE,lease->first,0);
            revoked = true;
        }
        /* PRIVATE只有页引用，没有FOLL_PIN/DMA map。未发布根不可达，或已有停止ACK，
         * 已禁止SIMT再访问该槽，put才允许MM迁移/回收；此处绝不取pool gate。 */
        if (is_device_private_page(lease->pages[i])) {
            put_page(lease->pages[i]);
            lease->pages[i] = NULL;
            gpgpu_count(lease->ctx->gpu, GS_UP_PRIVATE, -1);
            gpgpu_userptr_trace(lease,NULL,GPGPU_TRACE_MEM_RELEASE,lease->first+(u64)i*PAGE_SIZE,0);
            continue;
        }
        dma_unmap_page(&lease->ctx->gpu->pdev->dev, lease->dma[i], PAGE_SIZE,
                         DMA_BIDIRECTIONAL);
        gpgpu_userptr_trace(lease,NULL,GPGPU_TRACE_MEM_UNMAP,lease->first+(u64)i*PAGE_SIZE,0);
        gpgpu_userptr_unpin(&lease->pages[i], 1,
            lease->writable ? lease->writable[i] : lease->write);
        lease->pages[i] = NULL;
        gpgpu_count(lease->ctx->gpu, GS_UP_DMA, -1);
        gpgpu_count(lease->ctx->gpu, GS_UP_PINS, -1);
        gpgpu_userptr_trace(lease,NULL,GPGPU_TRACE_MEM_RELEASE,lease->first+(u64)i*PAGE_SIZE,0);
    }
}

/* capability和四个新ioctl共用门禁。仅启用HMM不能证明非一致性/大页架构
 * 已具备本驱动需要的CPU/GPU可见性与4KiB PTE契约，不在首版范围就明确拒绝。
 */
bool gpgpu_userptr_supported(struct gpgpu_accel *gpu)
{
    return IS_ENABLED(CONFIG_X86_64) && PAGE_SIZE == GPGPU_ACCEL_PAGE_SIZE &&
           IS_ENABLED(CONFIG_HMM_MIRROR) && gpu->gpuvm &&
           dev_is_dma_coherent(&gpu->pdev->dev);
}

/* MM进入回调时可能已经持mmap/folio锁。这里只做有界硬件维护与回收，
 * 不HMM、不申请mmap锁、不等原job fence。与read_retry共用lease_lock：
 * 成功返回之前，旧PTE/TLB不可达且旧DMA pin已经归还。
 */
static bool invalidate(struct mmu_interval_notifier *ni,
                       const struct mmu_notifier_range *range, unsigned long seq)
{
    struct gpgpu_userptr *up = container_of(ni, struct gpgpu_userptr, notifier);
    struct gpgpu_fault_lease *lease;
    bool resident = false, wake = false;
    unsigned i;
    int ret;

    if (!mmu_notifier_range_blockable(range)) {
        if (!mutex_trylock(&up->lease_lock)) {
            gpgpu_count(up->gpu, GS_UP_NONBLOCK, 1);
            return false;
        }
        if (up->active) {
            mutex_unlock(&up->lease_lock);
            gpgpu_count(up->gpu, GS_UP_NONBLOCK, 1);
            return false;
        }
    } else {
        mutex_lock(&up->lease_lock);
    }
    mmu_interval_set_seq(ni, seq);
    /* pgmap_owner只识别这一次迁移通知，不能据此跳过失效处理。SYSTEM与
     * PRIVATE租期均须暂停/撤根；前者归还pin，后者归还普通页引用。
     * 不借用migration指针、不取其gate，避免remove寿命和setup自通知锁循环。 */
    if (range->event == MMU_NOTIFY_MIGRATE && range->owner == up->gpu)
        atomic64_inc(&up->gpu->migration_owner_notifications);
    atomic64_inc(&up->generation);
    gpgpu_count(up->gpu, GS_UP_INVALIDATIONS, 1);
    if (range->event == MMU_NOTIFY_RELEASE) {
        WRITE_ONCE(up->dying, true);
        gpgpu_count(up->gpu, GS_UP_MM_RELEASE, 1);
    }
    lease = up->active;
    if (lease) {
        for (i = 0; i < lease->n; i++) {
            u64 va = lease->first + (u64)i * PAGE_SIZE;

            if (lease->pages[i] && va < range->end && va + PAGE_SIZE > range->start) {
                resident = true;
                break;
            }
        }
        if (up->dying) {
            WRITE_ONCE(lease->cancelled, true);
            lease->resume_pending = false;
            gpgpu_fault_abort(up->gpu, lease->image, -ESRCH);
            gpgpu_userptr_release_pages(lease);
        } else if (resident) {
            unsigned long irqflags;
            bool unpublished;

            /* 准备页尚未发布：与run_job的started转换共用ring锁。此时无DMA
             * 可达，直接取消私有根并归还pin；不能拿另一个pending的token暂停。
             * 已启动任务仍走旧QUIESCE/INSTALL_ROOT ACK路径。 */
            spin_lock_irqsave(&up->gpu->ring_lock, irqflags);
            unpublished = !lease->started;
            if (unpublished) {
                lease->cancelled = true;
                lease->image->userptr_revoked = true;
                gpgpu_vm_userptr_clear(lease->image, lease->first, lease->bytes);
            }
            spin_unlock_irqrestore(&up->gpu->ring_lock, irqflags);
            if (unpublished) {
                gpgpu_userptr_release_pages(lease);
                gpgpu_count(up->gpu, GS_UP_REVOKED, 1);
                goto invalidate_done;
            }
            ret = gpgpu_fault_quiesce(lease);
            if (ret < 0) {
                /* 无ACK不释放仍可达页；reset统一路径确认停止后才能回收。 */
                WRITE_ONCE(lease->cancelled, true);
                lease->resume_pending = false;
                gpgpu_count(up->gpu, GS_UP_ACK_FAILURES, 1);
                gpgpu_fault_abort(up->gpu, lease->image, ret);
            } else if (ret > 0) {
                /* 已换context/停止，旧根不再驻留；不得借此恢复别人的任务。 */
                WRITE_ONCE(lease->cancelled, true);
                lease->resume_pending = false;
            } else {
                lease->generation = atomic64_read(&up->generation);
                lease->resume_pending = wake = true;
            }
            gpgpu_userptr_release_pages(lease);
            gpgpu_count(up->gpu, GS_UP_REVOKED, 1);
        }
    }
invalidate_done:
    mutex_unlock(&up->lease_lock);
    if (wake)
        gpgpu_fault_kick(up->gpu);
    return true;
}

/* root验收探针：调用同一个真实callback，并故意持lease制造trylock失败。
 * 不调用MM core、不修改PTE/seq，不冒称一次真实rmap迁移；真实MM竞争另由
 * mprotect/munmap/madvise/fork用例触发。此处验证非阻塞契约没有偷偷睡眠。
 */
bool gpgpu_userptr_probe_nonblock(struct gpgpu_fault_lease *lease)
{
    struct mmu_notifier_range range = { .start = lease->first,
        .end = lease->first + lease->bytes, .mm = lease->up->mm };
    bool accepted;

    mutex_lock(&lease->up->lease_lock);
    accepted = invalidate(&lease->up->notifier, &range, 0);
    mutex_unlock(&lease->up->lease_lock);
    return !accepted;
}

static const struct mmu_interval_notifier_ops notifier_ops = {
    .invalidate = invalidate,
};

/* 调用方持mmap读锁。只接匿名私有的普通CPU内存，禁止文件、共享、IO、hugetlb。
 * THP不能只看VMA建议：真正快照后还检查compound，明确拒绝而非错映射。
 * 注册与每次准备均检查当前VMA，注销后在同VA重建文件映射不会绕过限制。
 */
static int validate_span(struct gpgpu_userptr *up, u64 start, u64 bytes, bool write)
{
    unsigned long addr = start, end = addr + bytes;

    while (addr < end) {
        struct vm_area_struct *vma = find_vma(up->mm, addr);

        if (!vma || vma->vm_start > addr)
            return -EFAULT;
        if (!vma_is_anonymous(vma) ||
            userfaultfd_armed(vma) ||
            (vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_MIXEDMAP |
                              VM_HUGETLB | VM_HUGEPAGE)))
            return -EOPNOTSUPP;
        if (!(vma->vm_flags & VM_READ) ||
            (write && !(vma->vm_flags & VM_WRITE)))
            return -EACCES;
        addr = min(end, vma->vm_end);
    }
    return 0;
}

static int validate_vmas(struct gpgpu_userptr *up, bool write)
{
    return validate_span(up, up->start, up->bytes, write);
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

/* 调用方持userptr_lock或submit_lock，范围表写入需同时持两锁。
 * COPY借用由userptr锁稳定；注销预取消需先kref_get，再放submit锁去停止硬件。 */
static struct gpgpu_userptr *lookup(struct gpgpu_file *ctx, u32 id)
{
    struct gpgpu_userptr *up;

    list_for_each_entry(up, &ctx->userptrs, link)
        if (up->id == id)
            return up;
    return NULL;
}

static void range_free(struct kref *ref)
{
    struct gpgpu_userptr *up = container_of(ref, struct gpgpu_userptr, ref);

    mmdrop(up->mm);
    kfree(up);
}

static void release_range(struct gpgpu_userptr *up)
{
    /* 异步SUBMIT可能比file/注册名活得久。先取消、停止并归还所有pin；
     * 排空worker后才移除notifier，job的kref只保留已取消的元数据。 */
    mutex_lock(&up->lease_lock);
    WRITE_ONCE(up->dying, true);
    if (up->active) {
        up->active->cancelled = true;
        up->active->resume_pending = false;
        gpgpu_fault_abort(up->gpu, up->active->image, -ECANCELED);
        gpgpu_userptr_release_pages(up->active);
    }
    mutex_unlock(&up->lease_lock);
    cancel_work_sync(&up->gpu->fault_work);
    /* 不持lease_lock移除：remove等待在途callback，不能让回调等待自己的锁。 */
    mmu_interval_notifier_remove(&up->notifier);
    gpgpu_count(up->gpu, GS_UP_RANGES, -1);
    kref_put(&up->ref, range_free);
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
    if (a->cpu_va < GPGPU_V2_GPUVA_MIN || a->cpu_va >= GPGPU_V3_USERVA_LIMIT ||
        a->bytes > GPGPU_V3_USERVA_LIMIT - a->cpu_va)
        return -ERANGE;
    up = kzalloc(sizeof(*up), GFP_KERNEL);
    if (!up)
        return -ENOMEM;
    up->gpu = ctx->gpu;
    kref_init(&up->ref);
    up->mm = current->mm;
    up->start = a->cpu_va;
    up->bytes = a->bytes;
    up->perms = a->perms;
    mutex_init(&up->lease_lock);
    atomic64_set(&up->generation, 1);
    mmap_read_lock(up->mm);
    ret = validate_vmas(up, up->perms & GPGPU_ACCEL_PERM_WRITE);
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

/* 先标dying主动取消DEMAND，再等userptr锁回收名字。移除notifier不持lease，
 * 让已开始的MM回调先结束；临时kref保证等待期间没有UAF或重复释放。 */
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
    /* 范围表的写入同时持userptr_lock/submit_lock。先在submit_lock下取引用，
     * 放锁后标dying和取消，再等userptr_lock回收；
     * 否则同步COPY正持userptr_lock等GPU，注销只能等超时，无法主动撤销。
     * 停止可能等待remove的DMA ACK，绝不能持submit_lock等待，否则会与
     * 已进入SRCU、正等submit锁的reset读者相互等待。第二次lookup处理重复注销。
     */
    mutex_lock(&ctx->gpu->submit_lock);
    up = lookup(ctx, a->handle);
    if (up && current->mm == up->mm)
        kref_get(&up->ref);
    else
        up = NULL;
    mutex_unlock(&ctx->gpu->submit_lock);
    if (up) {
        mutex_lock(&up->lease_lock);
        WRITE_ONCE(up->dying, true);
        atomic64_inc(&up->generation);
        if (up->active) {
            WRITE_ONCE(up->active->cancelled, true);
            up->active->resume_pending = false;
            gpgpu_fault_abort(ctx->gpu, up->active->image, -ECANCELED);
            gpgpu_userptr_release_pages(up->active);
        }
        mutex_unlock(&up->lease_lock);
        kref_put(&up->ref, range_free);
    }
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
    struct gpgpu_vm_image *image = NULL;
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
        (a->flags & ~GPGPU_USERPTR_COPY_DEMAND) || a->reserved ||
        a->direction > GPGPU_USERPTR_TO_USERPTR || !a->bytes)
        return -EINVAL;
    mutex_lock(&ctx->userptr_lock);
    /* 排队等范围锁时不能钉住SRCU，否则remove会等待一个尚未执行的COPY，
     * 而该COPY又等待正在被remove取消的租期，形成用户锁/SRCU等待环。 */
    if (!drm_dev_enter(drm, &idx)) {
        mutex_unlock(&ctx->userptr_lock);
        return -ENODEV;
    }
    up = lookup(ctx, a->handle);
    ret = -ENOENT;
    if (!up)
        goto out;
    ret = -EXDEV;
    if (up->mm != current->mm)
        goto out;
    /* 异步managed已借用此范围时，主动COPY不能持同一lease锁排在它后面等待，
     * 否则前序fault worker需要该锁，形成应用可触发的等待环。显式背压。 */
    ret = -EBUSY;
    if (READ_ONCE(up->active))
        goto out;
    ret = -ESRCH;
    if (READ_ONCE(up->dying))
        goto out;
    ret = -EINVAL;
    if (a->offset > up->bytes || a->bytes > up->bytes - a->offset)
        goto out;
    ret = -EACCES;
    if (write && !(up->perms & GPGPU_ACCEL_PERM_WRITE))
        goto out;
    if (a->flags & GPGPU_USERPTR_COPY_DEMAND) {
        drm_dev_exit(idx);
        ret = gpgpu_userptr_demand(ctx, file, up, a);
        mutex_unlock(&ctx->userptr_lock);
        return ret;
    }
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
    ret = validate_vmas(up, write);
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
    mutex_unlock(&up->lease_lock);
    /* 未发布阶段，pin保活页，HMM序号最终在start gate放行前再检查。
     * DMA/页表/job/resv分配均不持lease锁，避免回收重入同一notifier。 */
    ret = -EAGAIN;
    for (i = 0; i < n; i++) {
        if (!(pfns[i] & HMM_PFN_VALID) ||
            (pfns[i] & (HMM_PFN_ERROR | HMM_PFN_P2PDMA)) ||
            (write && !(pfns[i] & HMM_PFN_WRITE)) ||
            hmm_pfn_to_page(pfns[i]) != pages[i])
            goto lock_cleanup;
        if (PageCompound(pages[i]) || (write && !PageAnon(pages[i]))) {
            ret = -EOPNOTSUPP;
            goto lock_cleanup;
        }
        dma[i] = dma_map_page(&ctx->gpu->pdev->dev, pages[i], 0, PAGE_SIZE,
                              DMA_BIDIRECTIONAL);
        if (dma_mapping_error(&ctx->gpu->pdev->dev, dma[i])) {
            ret = -EIO;
            goto lock_cleanup;
        }
        mapped++;
        gpgpu_count(ctx->gpu, GS_UP_DMA, 1);
    }
    /* 保持旧短租期的背压语义；此时尚未持lease，所有可回收分配都在锁外。 */
    if (!mutex_trylock(&ctx->gpu->submit_lock)) {
        ret = -EBUSY;
        goto lock_cleanup;
    }
    image = gpgpu_vm_userptr(ctx, file, first, span,
                GPGPU_ACCEL_PERM_READ | (write ? GPGPU_ACCEL_PERM_WRITE : 0), dma);
    if (IS_ERR(image)) {
        ret = PTR_ERR(image);
        image = NULL;
        mutex_unlock(&ctx->gpu->submit_lock);
        goto lock_cleanup;
    } else {
        ret = gpgpu_userptr_copy_job(ctx, file, image,
            write ? a->gpuva : up->start + a->offset,
            write ? up->start + a->offset : a->gpuva, a->bytes,
            GPGPU_USERPTR_COPY_TIMEOUT_MS, -1, up, range.notifier_seq);
        /* 任务失败/reset与成功都必须先确认临时根不可达，不能只等fence就unpin。 */
        gpgpu_vm_revoke_userptr(ctx, image, true);
    }
    goto unlock;
lock_cleanup:
    mutex_lock(&up->lease_lock);
unlock:
    /* 主动COPY没有可恢复fault token，故seq/token为0。无论准备失败未发布，
     * 还是任务结束后撤根，这里都已在硬件不可达条件下，才允许记UNMAP/释放。 */
    if (pinned)
        trace_gpgpu_accel_memory(ctx->gpu->pdev->devfn,GPGPU_TRACE_MEM_REVOKE,
            ctx->logical_context_id,READ_ONCE(ctx->gpu->reset_epoch),0,0,
            atomic64_read(&up->generation),first,0);
    while (mapped) {
        --mapped;
        dma_unmap_page(&ctx->gpu->pdev->dev, dma[mapped], PAGE_SIZE, DMA_BIDIRECTIONAL);
        gpgpu_count(ctx->gpu, GS_UP_DMA, -1);
        trace_gpgpu_accel_memory(ctx->gpu->pdev->devfn,GPGPU_TRACE_MEM_UNMAP,
            ctx->logical_context_id,READ_ONCE(ctx->gpu->reset_epoch),0,0,
            atomic64_read(&up->generation),first+(u64)mapped*PAGE_SIZE,0);
    }
    /* notifier等待者在锁放开时必须看到pin也已归还。写页无论任务成败都标脏，
     * 因为不可恢复错误可能已经完成部分COPY，不能把真实设备写静默丢弃。
     */
    gpgpu_userptr_unpin(pages, pinned, write);
    gpgpu_count(ctx->gpu, GS_UP_PINS, -pinned);
    for (i=0;i<pinned;i++)
        trace_gpgpu_accel_memory(ctx->gpu->pdev->devfn,GPGPU_TRACE_MEM_RELEASE,
            ctx->logical_context_id,READ_ONCE(ctx->gpu->reset_epoch),0,0,
            atomic64_read(&up->generation),first+(u64)i*PAGE_SIZE,0);
    pinned = 0;
    mutex_unlock(&up->lease_lock);
    gpgpu_vm_put(image);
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

/* 写mailbox参数时不能遗漏高32位；CONTROL_CMD最后写，是锁存/执行提交点。
 * caller持ring_lock，整个参数组不能与reset或另一恢复请求交叉。
 */
static void control64(struct gpgpu_accel *gpu, unsigned reg, u64 value)
{
    writel(lower_32_bits(value), gpu->bar0 + reg);
    writel(upper_32_bits(value), gpu->bar0 + reg + sizeof(u32));
}

/* 维护身份只来源于驱动保存的真实hw fence/设备token。caller持ring_lock，
 * 参数成组写入，最后CONTROL_CMD才提交，不能让两个暂停事务交叉半写。 */
static void control_identity(struct gpgpu_accel *gpu, const u8 *r)
{
    writel(get_unaligned_le32(r + GPGPU_V3_F_CONTEXT),
           gpu->bar0 + GPGPU_V3_REG_CONTROL_CONTEXT);
    control64(gpu, GPGPU_V3_REG_CONTROL_EPOCH_LO,
              get_unaligned_le64(r + GPGPU_V3_F_CONTEXT_EPOCH));
    control64(gpu, GPGPU_V3_REG_CONTROL_SEQ_LO,
              get_unaligned_le64(r + GPGPU_V3_F_SEQNO));
    control64(gpu, GPGPU_V3_REG_CONTROL_TOKEN_LO,
              get_unaligned_le64(r + GPGPU_V3_F_TOKEN));
}

static int control_command(struct gpgpu_accel *gpu, unsigned command)
{
    writel(command, gpu->bar0 + GPGPU_V3_REG_CONTROL_CMD);
    return readl(gpu->bar0 + GPGPU_V3_REG_CONTROL_STATUS) ==
           GPGPU_V3_CONTROL_DONE ? 0 : -EIO;
}

/* MM回调持lease_lock，不能申请mmap锁或等job fence。QUIESCE保留精确COPY
 * 游标；清本租期全部PTE并INSTALL_ROOT取得全TLB失效ACK，再允许回调unmap。
 * 返回0：已暂停并换成空根，需后台续跑；1：已换槽/结束，不再访问旧根。
 */
int gpgpu_fault_quiesce(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    unsigned long flags;
    int ret, idx;

    if (!drm_dev_enter(&gpu->drm, &idx)) {
        wait_for_completion(&gpu->dma_stopped);
        return 1;
    }
    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (!gpgpu_fault_snapshot(gpu, lease, lease->resume_record) ||
        !(readl(gpu->bar0 + GPGPU_V3_REG_EXEC_STATUS) & GPGPU_V3_EXEC_ACTIVE)) {
        lease->image->userptr_revoked = true;
        ret = 1;
        goto out;
    }
    control_identity(gpu, lease->resume_record);
    ret = control_command(gpu, GPGPU_V3_CONTROL_QUIESCE);
    /* root一次性模拟“没有可信ACK”，真实设备其实仍保持暂停；driver必须
     * 走reset确认停止后才能unmap，不能凭这次注入直接归还仍可达的页。 */
    if (gpgpu_fault_take_injection(gpu, 4)) ret = -EIO;
    if (ret) goto out;
    control64(gpu, GPGPU_V3_REG_CONTROL_TOKEN_LO,
        (u64)readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_HI) << 32 |
             readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_LO));
    put_unaligned_le64((u64)readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_HI) << 32 |
                           readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_LO),
                      lease->resume_record + GPGPU_V3_F_TOKEN);
    remember_trace(lease,lease->resume_record);
    gpgpu_userptr_trace(lease,lease->resume_record,GPGPU_TRACE_MEM_STOP,lease->first,0);
    gpgpu_vm_userptr_clear(lease->image, lease->first, lease->bytes);
    control64(gpu, GPGPU_V3_REG_CONTROL_ROOT_LO, lease->image->root.dma);
    control64(gpu, GPGPU_V3_REG_CONTROL_GEN_LO, ++gpu->hw_generation);
    dma_wmb();
    ret = control_command(gpu, GPGPU_V3_CONTROL_INSTALL_ROOT);
out:
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    drm_dev_exit(idx);
    return ret;
}

/* 回调返回后的后台续跑。read_begin必须放在lease之外，它可能等MM结束
 * invalidation；mmap锁下确认新VMA/实际访问权限，放锁后再复查seq和代次。
 * 空根已在回调中取得撤销ACK；恢复后只会访问普通BO，或再次真实fault并HMM，
 * 不会把旧PFN重新装回。旧token/reset失败只丢弃，不能唤醒别的任务。
 */
int gpgpu_fault_resume(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_userptr *up = lease->up;
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    unsigned long seq, flags;
    u64 generation;
    int ret, idx;

    mutex_lock(&up->lease_lock);
    if (!lease->resume_pending || lease->cancelled) {
        mutex_unlock(&up->lease_lock);
        return 0;
    }
    mutex_unlock(&up->lease_lock);
    seq = mmu_interval_read_begin(&up->notifier);
    generation = atomic64_read(&up->generation);
    if (!mmget_not_zero(up->mm)) return -ESRCH;
    mmap_read_lock(up->mm);
    ret = validate_vmas(up, lease->compute ? false : lease->write);
    mmap_read_unlock(up->mm);
    mmput(up->mm);
    if (ret) return ret;
    mutex_lock(&up->lease_lock);
    if (lease->cancelled || READ_ONCE(up->dying) || !lease->resume_pending) {
        ret = -ESTALE;
        goto unlock;
    }
    if (mmu_interval_read_retry(&up->notifier, seq) ||
        generation != atomic64_read(&up->generation)) {
        gpgpu_count(gpu, GS_UP_RETRIES, 1);
        ret = -EAGAIN;
        goto unlock;
    }
    /* 先lease后enter，不能让SRCU读者等一个正在等remove停止ACK的notifier。 */
    if (!drm_dev_enter(&gpu->drm, &idx)) {
        ret = -ESTALE;
        goto unlock;
    }
    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (!gpgpu_fault_matches(gpu, lease, lease->resume_record)) {
        ret = -ESTALE;
        lease->resume_pending = false;
    } else {
        control_identity(gpu, lease->resume_record);
        ret = control_command(gpu, GPGPU_V3_CONTROL_RESUME);
        gpgpu_userptr_trace(lease,lease->resume_record,GPGPU_TRACE_MEM_RESUME,lease->first,ret);
        if (!ret) {
            lease->resume_pending = false;
            lease->generation = generation;
            gpgpu_count(gpu, GS_UP_RESUMED, 1);
        }
    }
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    drm_dev_exit(idx);
unlock:
    mutex_unlock(&up->lease_lock);
    return ret;
}

/* 真正的后台补页：不能用pin_user_pages_fast借用worker的current->mm。
 * mmgrab只稳定mm结构；mmget_not_zero临时保活页表，remote GUP可能解开mmap锁，
 * locked必须参与收尾。HMM/remote GUP均在lease_lock之外，避免notifier死锁。
 * 每次只修复必需的一页，最多16轮序号竞争；成功后pin保留到本任务结束。
 */
static int repair_page(struct gpgpu_fault_lease *lease, const u8 *record, u64 va, bool optional)
{
    struct gpgpu_userptr *up = lease->up;
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    bool preparing = !record; /* NULL明确表示未发布准备，不制造假fault记录。 */
    u64 token = record ? get_unaligned_le64(record + GPGPU_V3_F_TOKEN) : 0;
    u32 info = record ? get_unaligned_le32(record + GPGPU_V3_F_INFO) : GPGPU_V2_FAULT_ACCESS_R;
    u32 access = info & (GPGPU_V2_FAULT_ACCESS_R | GPGPU_V2_FAULT_ACCESS_W);
    u32 engine = lease->compute ? GPGPU_V2_FAULT_ENGINE_COMPUTE : GPGPU_V2_FAULT_ENGINE_COPY;
    unsigned slot, retries;
    bool migration_attempted = false; /* 每个必要/可选页只尝试迁移一次，防止无进展往返。 */
    unsigned long flags;
    int ret = -ESTALE, idx;

    /* 在碰CPU页表前丢弃旧token/reset身份。先lease后SRCU，整段只做短MMIO，
     * 不把HMM/GUP或诊断窗口放进SRCU，从而允许remove真正取消正在补页的任务。 */
    mutex_lock(&up->lease_lock);
    if (!lease->cancelled && !READ_ONCE(up->dying) && drm_dev_enter(&gpu->drm, &idx)) {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        if (preparing ? (!lease->started && lease->prepare_on_start &&
                         !gpu->stopping && lease->ctx->vm_epoch == gpu->reset_epoch) :
                         gpgpu_fault_matches(gpu, lease, record)) ret = 0;
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    mutex_unlock(&up->lease_lock);
    if (ret) return ret;
    if (!preparing && (get_unaligned_le16(record + GPGPU_V3_F_VERSION) != GPGPU_V3_FAULT_VERSION ||
        get_unaligned_le16(record + GPGPU_V3_F_SIZE) != GPGPU_V3_FAULT_BYTES || record[63] ||
        info != ((engine << GPGPU_V2_FAULT_ENGINE_SHIFT) |
                 (GPGPU_V2_FAULT_UNMAPPED << GPGPU_V2_FAULT_REASON_SHIFT) |
                 (lease->compute ? access : (lease->write ? GPGPU_V2_FAULT_ACCESS_W : GPGPU_V2_FAULT_ACCESS_R))) ||
        (lease->compute && (access != GPGPU_V2_FAULT_ACCESS_R && access != GPGPU_V2_FAULT_ACCESS_W)) ||
        (lease->compute && access == GPGPU_V2_FAULT_ACCESS_W && !lease->write) ||
        va < lease->first || va - lease->first >= lease->bytes))
        return -EFAULT;
    if (va < lease->first || va - lease->first >= lease->bytes) return -EFAULT;
    slot = (va - lease->first) / PAGE_SIZE;
    /* 可选邻页可能已由同租期的前次fault补过，不重复pin/map。 */
    mutex_lock(&up->lease_lock);
    ret = (optional || preparing) && lease->pages[slot] ? 1 : 0;
    mutex_unlock(&up->lease_lock);
    if (ret) return 0;
    if (!mmget_not_zero(up->mm)) return -ESRCH;
    for (retries = 0; retries < 16; retries++) {
        unsigned long pfn = 0;
        struct page *page = NULL;
        dma_addr_t dma = 0;
        u64 generation, private_offset = 0;
        bool private_page = false;
        struct hmm_range range = {
            .notifier = &up->notifier, .start = va, .end = va + PAGE_SIZE,
            .dev_private_owner = lease->compute && gpgpu_migrate_enabled(gpu) ? gpu : NULL,
            .hmm_pfns = &pfn, .default_flags = HMM_PFN_REQ_FAULT |
                (lease->write ? HMM_PFN_REQ_WRITE : 0),
        };
        int locked = 1, commit_idx = -1;
        long pinned = 0;
        bool page_write = lease->write;

        if (preparing && ktime_get_ns() >= lease->prepare_deadline_ns) {
            ret = -ETIMEDOUT;
            break;
        }
        range.notifier_seq = mmu_interval_read_begin(&up->notifier);
        generation = atomic64_read(&up->generation);
        if (preparing) {
            /* 预备阶段不无限等待竞争者的mmap写锁；原demand路径语义保持。 */
            if (!mmap_read_trylock(up->mm)) {
                ret = -EAGAIN;
                gpgpu_count(gpu, GS_UP_RETRIES, 1);
                cond_resched();
                continue;
            }
        } else mmap_read_lock(up->mm);
        if (lease->compute) {
            struct vm_area_struct *vma = find_vma(up->mm, va);

            /* WRITE是登记授权上限，不代表当前指令或当前VMA一定可写。
             * 可写VMA保守取得写pin（提前完成COW）；只读VMA上的读只建R叶。
             * 若真实指令要求W，下面validate仍严格拒绝只读VMA。 */
            page_write = lease->write && vma && vma->vm_start <= va &&
                         (vma->vm_flags & VM_WRITE);
            range.default_flags = HMM_PFN_REQ_FAULT | (page_write ? HMM_PFN_REQ_WRITE : 0);
        }
        ret = validate_span(up, va, PAGE_SIZE, page_write ||
            (lease->compute && access == GPGPU_V2_FAULT_ACCESS_W));
        if (!ret && !optional) {
            struct vm_area_struct *vma = find_vma(up->mm, va);

            /* 同一VMA边界内才可邻页预取，权限变化的另一个VMA留给真实fault。 */
            lease->prefetch_end = min_t(u64, vma->vm_end, lease->first + lease->bytes);
        }
#if IS_ENABLED(CONFIG_HMM_MIRROR)
        if (!ret) ret = hmm_range_fault(&range);
#endif
        /* HMM已fault-in；remote GUP只短pin，NOWAIT避免用户可控制的缺页等待。 */
        /* 自有PRIVATE由HMM直接返回元数据PFN，不能GUP：GUP会触发CPU回迁。
         * 此刻只保存分类；真正get_page在lease锁与read_retry之后完成。 */
        if (!ret && (pfn & HMM_PFN_VALID) && !(pfn & HMM_PFN_ERROR))
            private_page = is_device_private_page(hmm_pfn_to_page(pfn));
        /* 先HMM确认当前VMA/权限/backing。热PRIVATE页直接走下面的序号复查，
         * 不为每次TLB/新租期缺页再分配migration_batch、扫描应急池或拿gate。
         * 冷SYSTEM页最多尝试迁入一次：必须先放mmap锁，也不能先GUP pin源页。
         * 迁移会改变CPU PTE并发送notifier，因此成功后重新HMM，而非复用旧PFN。 */
        if (!ret && lease->private && !migration_attempted &&
            (!private_page || !READ_ONCE(private_resident_fastpath))) {
            mmap_read_unlock(up->mm);
            gpgpu_count(gpu, GS_UP_HMM, 1);
            migration_attempted = true;
            gpgpu_count(gpu, GS_PRIVATE_ATTEMPTS, 1);
            ret = gpgpu_migrate_fault_page(gpu, up->mm, va,
                                          access == GPGPU_V2_FAULT_ACCESS_W);
            if (ret) break;
            /* 即使最后一轮预算被迁移消耗，也不能返回0假装已安装PTE。 */
            ret = -EAGAIN;
            gpgpu_count(gpu, GS_UP_RETRIES, 1);
            continue;
        }
        if (private_page) {
            page = hmm_pfn_to_page(pfn);
            pinned = 1;
        } else if (!ret)
            pinned = pin_user_pages_remote(up->mm, va, 1, FOLL_NOWAIT |
                        (page_write ? FOLL_WRITE : 0), &page, &locked);
        if (locked) mmap_read_unlock(up->mm);
        gpgpu_count(gpu, GS_UP_HMM, 1);
        if (ret == -EBUSY) {
            gpgpu_count(gpu, GS_UP_RETRIES, 1);
            continue;
        }
        if (ret) break;
        if (pinned != 1) {
            if (!pinned || pinned == -EAGAIN) {
                ret = -EAGAIN;
                gpgpu_count(gpu, GS_UP_RETRIES, 1);
                continue;
            }
            ret = pinned;
            break;
        }
        if (!private_page) gpgpu_count(gpu, GS_UP_PINS, 1);
        if (!optional) gpgpu_fault_gate(gpu, 2); /* 已pin但尚未安装：MM可改变PFN，必须read_retry。 */
        mutex_lock(&up->lease_lock);
        if (lease->cancelled || READ_ONCE(up->dying) || lease->resume_pending ||
            (preparing && ktime_get_ns() >= lease->prepare_deadline_ns)) {
            ret = -ESTALE;
            goto unpin;
        }
        if (mmu_interval_read_retry(&up->notifier, range.notifier_seq) ||
            generation != atomic64_read(&up->generation) || !(pfn & HMM_PFN_VALID) ||
            (pfn & (HMM_PFN_ERROR | HMM_PFN_P2PDMA)) ||
            (page_write && !(pfn & HMM_PFN_WRITE)) || hmm_pfn_to_page(pfn) != page) {
            ret = -EAGAIN;
            goto unpin;
        }
        if (PageCompound(page) || (page_write && !PageAnon(page))) {
            ret = -EOPNOTSUPP;
            goto unpin;
        }
        if (lease->pages[slot]) { ret = -EIO; goto unpin; }
        if (!drm_dev_enter(&gpu->drm, &commit_idx)) {
            commit_idx = -1;
            ret = -ESTALE;
            goto unpin;
        }
        if (gpgpu_fault_take_injection(gpu, 2) ||
            (optional && gpgpu_fault_take_injection(gpu, 5))) { ret = -EIO; goto unpin; }
        if (private_page) {
            ret = gpgpu_migrate_page_offset(gpu, page, &private_offset);
            if (ret) goto unpin;
        } else {
            dma = dma_map_page(&gpu->pdev->dev, page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
            if (dma_mapping_error(&gpu->pdev->dev, dma)) { ret = -EIO; goto unpin; }
        }
        spin_lock_irqsave(&gpu->ring_lock, flags);
        if (preparing ? (lease->started || lease->cancelled || gpu->stopping ||
                         lease->ctx->vm_epoch != gpu->reset_epoch) :
            (!gpgpu_fault_matches(gpu, lease, record) || token < lease->last_token ||
             (!optional && token == lease->last_token))) {
            ret = -ESTALE;
            spin_unlock_irqrestore(&gpu->ring_lock, flags);
            if (!private_page) dma_unmap_page(&gpu->pdev->dev, dma, PAGE_SIZE, DMA_BIDIRECTIONAL);
            goto unpin;
        }
        if (private_page) {
            /* 一般引用稳定PRIVATE页身份，CPU迁移notifier撤根后归还。
             * 不能使用FOLL_PIN，也不能在持lease时获取迁移gate或folio锁。 */
            get_page(page);
            gpgpu_vm_userptr_private(lease->image, va, private_offset, page_write);
            gpgpu_count(gpu, GS_UP_PRIVATE, 1);
            gpgpu_count(gpu, GS_PRIVATE_PTES, 1);
        } else gpgpu_vm_userptr_page(lease->image, va, dma, page_write);
        if (!preparing) {
            control_identity(gpu, record);
            control64(gpu, GPGPU_V3_REG_CONTROL_ROOT_LO, lease->image->root.dma);
            control64(gpu, GPGPU_V3_REG_CONTROL_GEN_LO, ++gpu->hw_generation);
            dma_wmb();
            ret = optional && gpgpu_fault_take_injection(gpu, 6) ? -EIO :
                  control_command(gpu, GPGPU_V3_CONTROL_INSTALL_ROOT);
            if (ret) {
                gpgpu_count(gpu, GS_UP_ACK_FAILURES, 1);
                ret = -EREMOTEIO; /* 根/PTE已改变但ACK不可信，绝不能按可选页失败忽略。 */
            }
        } else {
            /* 根仍由job独占、尚未被硬件安装；不发维护命令、不消耗fault token。
             * run_job的首次根安装及dma_wmb承担发布，notifier可在此前撤销。 */
            ret = 0;
            gpgpu_count(gpu, GS_START_PREP_PAGES, 1);
        }
        /* 从写PTE起就把页所有权转给租期；即使ACK失败也由abort确认停止后归还，
         * 不能在不知道设备是否已读取PTE时立即unmap一个仍可能可达的页。 */
        if (!preparing) lease->last_token = token;
        lease->generation = generation;
        lease->pages[slot] = page;
        lease->dma[slot] = dma;
        if (lease->writable) lease->writable[slot] = page_write;
        if (!private_page) gpgpu_count(gpu, GS_UP_DMA, 1);
        if (!preparing) {
            remember_trace(lease,record);
            gpgpu_userptr_trace(lease,record,GPGPU_TRACE_MEM_INSTALL,va,ret);
        }
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(commit_idx);
        mutex_unlock(&up->lease_lock);
        if (ret) break;
        break;
unpin:
        if (commit_idx >= 0) drm_dev_exit(commit_idx);
        mutex_unlock(&up->lease_lock);
        if (!private_page) {
            unpin_user_pages(&page, 1);
            gpgpu_count(gpu, GS_UP_PINS, -1);
        }
        if (ret != -EAGAIN) break;
        gpgpu_count(gpu, GS_UP_RETRIES, 1);
    }
    mmput(up->mm);
    return ret;
}

/* scheduler在原依赖之后调用，整个登记区段就是显式准备集合。范围在准入时
 * 限为64页，每页复用同一HMM/read_retry/GUP/DMA或PRIVATE引用提交点。
 * 无硬件根时失败无需伪造停止ACK；free_job仍先排空租期再发外部done。
 * 页只活到这一任务终态，下一任务必须重新证明，不能把驻留当作PTE warm。 */
int gpgpu_userptr_prefetch_start(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    u64 start;
    unsigned i;
    int ret = 0;

    if (!lease->prepare_on_start) return 0;
    start = ktime_get_ns();
    lease->prepare_deadline_ns = start + (u64)GPGPU_PREFETCH_START_TIMEOUT_MS * NSEC_PER_MSEC;
    gpgpu_count(gpu, GS_START_PREP_JOBS, 1);
    for (i = 0; i < lease->n; i++) {
        ret = repair_page(lease, NULL, lease->first + (u64)i * PAGE_SIZE, false);
        if (ret) break;
        /* 专用于准备路径的单次诊断门闩：首张叶表已存在，但硬件根尚未
         * 发布。MM失效必须能撤销这张表并归还页；不能等待尚不存在的fault。 */
        if (!i) gpgpu_fault_gate(gpu, 6);
    }
    /* 即使仅登记一页，最后一次提交/诊断停顿后也必须再检查预算。
     * 否则没有“下一页”触发deadline检查，超时准备可能误报成功。 */
    if (!ret && ktime_get_ns() >= lease->prepare_deadline_ns) ret = -ETIMEDOUT;
    gpgpu_count(gpu, GS_START_PREP_NS, ktime_get_ns() - start);
    if (ret) gpgpu_count(gpu, GS_START_PREP_ERRORS, 1);
    return ret;
}

/* 一个fault对应一个精确暂停点。先保证必需页，再尝试最多15个相邻页；
 * 可选页只提高覆盖率，任何失败都停止预取，不把原本合法的访问变成任务错误。
 * 每页重新HMM/代次复查，整个窗口不超过64KiB且不越注册范围；最后只RESUME一次。
 */
int gpgpu_userptr_repair(struct gpgpu_fault_lease *lease, const u8 *record)
{
    struct gpgpu_userptr *range = lease->up;
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    u64 va = get_unaligned_le64(record + GPGPU_V3_F_GPUVA) & PAGE_MASK;
    unsigned window = lease->prefetch ?: 1, i;
    unsigned long flags;
    int ret, idx;

    ret = repair_page(lease, record, va, false);
    if (ret) return ret == -EREMOTEIO ? -EIO : ret;
    for (i = 1; i < window && va + (u64)i * PAGE_SIZE < lease->prefetch_end; i++) {
        ret = repair_page(lease, record, va + (u64)i * PAGE_SIZE, true);
        if (ret == -EREMOTEIO) return -EIO; /* ACK失败必须走停止/reset后unpin。 */
        if (ret) break; /* HMM/GUP/DMA准备失败尚未发布该页，保留必需页成功。 */
    }
    gpgpu_fault_gate(gpu, 3);
    mutex_lock(&range->lease_lock);
    if (lease->cancelled || READ_ONCE(range->dying) || lease->resume_pending ||
        lease->generation != atomic64_read(&range->generation)) {
        ret = -ESTALE;
    } else if (!drm_dev_enter(&gpu->drm, &idx)) {
        ret = -ESTALE;
    } else {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        if (!gpgpu_fault_matches(gpu, lease, record)) {
            ret = -ESTALE;
        } else {
            control_identity(gpu, record);
            ret = control_command(gpu, GPGPU_V3_CONTROL_RESUME);
            gpgpu_userptr_trace(lease,record,GPGPU_TRACE_MEM_RESUME,va,ret);
        }
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    mutex_unlock(&range->lease_lock);
    if (!ret) gpgpu_fault_gate(gpu, 4);
    return ret;
}

/* 调用方只持userptr_lock，file/ctx引用保活软件对象；发布与MMIO各自短取enter，
 * fence等待不持SRCU或lease锁，允许remove/notifier在补页中途主动停止访问。
 * 新任务根只有普通BO映射和空userptr叶，没有CPU PFN在提交前被偷填进PTE。
 */
int gpgpu_userptr_demand(struct gpgpu_file *ctx, struct drm_file *file,
                         struct gpgpu_userptr *up, struct drm_gpgpu_userptr_copy *a)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    struct gpgpu_fault_lease lease = { .up = up, .ctx = ctx,
        .write = a->direction == GPGPU_USERPTR_TO_USERPTR };
    unsigned long flags;
    int ret, idx;

    if (!gpu->replay)
        return -EOPNOTSUPP;
    if (down_trylock(&gpu->fault_slot))
        return -EBUSY;
    lease.first = round_down(up->start + a->offset, PAGE_SIZE);
    lease.bytes = round_up(up->start + a->offset + a->bytes, PAGE_SIZE) - lease.first;
    lease.n = lease.bytes / PAGE_SIZE;
    lease.pages = kcalloc(lease.n, sizeof(*lease.pages), GFP_KERNEL);
    lease.dma = kcalloc(lease.n, sizeof(*lease.dma), GFP_KERNEL);
    ret = -ENOMEM;
    if (!lease.pages || !lease.dma)
        goto free;
    if (!drm_dev_enter(&gpu->drm, &idx)) {
        ret = -ENODEV;
        goto free;
    }
    mutex_lock(&gpu->submit_lock);
    lease.image = gpgpu_vm_userptr(ctx, file, lease.first, lease.bytes,
        GPGPU_ACCEL_PERM_READ | (lease.write ? GPGPU_ACCEL_PERM_WRITE : 0), NULL);
    if (IS_ERR(lease.image)) {
        ret = PTR_ERR(lease.image);
        mutex_unlock(&gpu->submit_lock);
        drm_dev_exit(idx);
        goto free;
    }
    lease.image->userptr_demand = true;
    lease.start_generation = atomic64_read(&up->generation);
    mutex_lock(&up->lease_lock);
    up->active = &lease;
    spin_lock_irqsave(&gpu->ring_lock, flags);
    gpu->fault_lease = &lease;
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    mutex_unlock(&up->lease_lock);
    /* helper接管submit_lock，发布后解锁再等待统一done fence。 */
    ret = gpgpu_userptr_copy_job(ctx, file, lease.image,
        lease.write ? a->gpuva : up->start + a->offset,
        lease.write ? up->start + a->offset : a->gpuva, a->bytes,
        GPGPU_USERPTR_DEMAND_TIMEOUT_MS, idx, NULL, 0);
    mutex_lock(&gpu->fault_lifetime_lock);
    gpgpu_fault_detach(&lease); /* 清指针、排空HMM，再允许释放页/栈上lease。 */
    mutex_lock(&up->lease_lock);
    lease.cancelled = true;
    gpgpu_vm_revoke_userptr(ctx, lease.image, false);
    up->active = NULL;
    gpgpu_userptr_release_pages(&lease);
    mutex_unlock(&up->lease_lock);
    gpgpu_vm_put(lease.image);
    mutex_unlock(&gpu->fault_lifetime_lock);
free:
    kfree(lease.dma);
    kfree(lease.pages);
    gpgpu_fault_slot_put(gpu);
    return ret;
}

/* submit_lock与userptr_lock共同稳定范围表；本函数不持lease_lock分配内存，
 * 避免GFP_KERNEL回收反调notifier造成锁循环。临时根不进入planned，空叶可安全排队。
 * 单租期名额包含queued时间，选择显式EBUSY背压以保持简单、可证明的所有权。 */
struct gpgpu_fault_lease *gpgpu_userptr_prepare(struct gpgpu_file *ctx,
        struct drm_file *file, u32 id, u32 flags)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    struct gpgpu_userptr *range;
    struct gpgpu_fault_lease *lease;
    unsigned long irqflags;
    int ret = -ENOMEM;

    if (!gpu->replay || !gpgpu_userptr_supported(gpu)) return ERR_PTR(-EOPNOTSUPP);
    if (current->mm != ctx->owner_mm) return ERR_PTR(-EXDEV);
    if ((flags & GPGPU_SUBMIT_PRIVATE) && !capable(CAP_SYS_ADMIN)) return ERR_PTR(-EPERM);
    if ((flags & GPGPU_SUBMIT_PRIVATE) && !gpgpu_migrate_policy_enabled(gpu)) return ERR_PTR(-EOPNOTSUPP);
    range = lookup(ctx, id);
    if (!range || READ_ONCE(range->dying)) return ERR_PTR(-ENOENT);
    if ((flags & GPGPU_SUBMIT_PREFETCH_ON_START) &&
        range->bytes / PAGE_SIZE > GPGPU_PREFETCH_START_MAX_PAGES) return ERR_PTR(-E2BIG);
    if (down_trylock(&gpu->fault_slot)) return ERR_PTR(-EBUSY);
    lease = kzalloc(sizeof(*lease), GFP_KERNEL);
    if (!lease) goto slot;
    lease->up = range;
    lease->ctx = ctx;
    lease->compute = true;
    lease->prepare_on_start = flags & GPGPU_SUBMIT_PREFETCH_ON_START;
    lease->private = flags & GPGPU_SUBMIT_PRIVATE;
    lease->prefetch = flags & GPGPU_SUBMIT_PREFETCH_16 ? 16 :
                      flags & GPGPU_SUBMIT_PREFETCH_4 ? 4 : 1;
    lease->write = range->perms & GPGPU_ACCEL_PERM_WRITE;
    lease->first = range->start;
    lease->bytes = range->bytes;
    lease->n = range->bytes / PAGE_SIZE;
    lease->pages = kcalloc(lease->n, sizeof(*lease->pages), GFP_KERNEL);
    lease->dma = kcalloc(lease->n, sizeof(*lease->dma), GFP_KERNEL);
    lease->writable = kcalloc(lease->n, sizeof(*lease->writable), GFP_KERNEL);
    if (!lease->pages || !lease->dma || !lease->writable) goto arrays;
    lease->image = gpgpu_vm_userptr(ctx, file, range->start, range->bytes, range->perms, NULL);
    if (IS_ERR(lease->image)) { ret = PTR_ERR(lease->image); goto arrays; }
    lease->image->userptr_demand = true;
    lease->start_generation = atomic64_read(&range->generation);
    kref_get(&range->ref);
    mutex_lock(&range->lease_lock);
    range->active = lease;
    spin_lock_irqsave(&gpu->ring_lock, irqflags);
    gpu->fault_lease = lease;
    spin_unlock_irqrestore(&gpu->ring_lock, irqflags);
    mutex_unlock(&range->lease_lock);
    return lease;
arrays:
    kfree(lease->writable);
    kfree(lease->dma);
    kfree(lease->pages);
    kfree(lease);
slot:
    gpgpu_fault_slot_put(gpu);
    return ERR_PTR(ret);
}

/* 仅未发布回滚或scheduler free_job调用；硬件fence已终态，不持submit/ring锁。
 * 摘指针→排空HMM→撤根ACK→unmap/unpin→归还范围引用/名额；外部done在之后signal。
 * 普通任务可能已切换context，revoke只销毁仍属于本image的根，不停止后续任务。 */
void gpgpu_userptr_finish(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_userptr *range;
    struct gpgpu_accel *gpu;

    if (!lease) return;
    range = lease->up;
    gpu = lease->ctx->gpu;
    mutex_lock(&gpu->fault_lifetime_lock);
    gpgpu_fault_detach(lease);
    mutex_lock(&range->lease_lock);
    lease->cancelled = true;
    lease->resume_pending = false;
    if (lease->started)
        gpgpu_vm_revoke_userptr(lease->ctx, lease->image, false);
    range->active = NULL;
    gpgpu_userptr_release_pages(lease);
    mutex_unlock(&range->lease_lock);
    gpgpu_vm_put(lease->image);
    kref_put(&range->ref, range_free);
    kfree(lease->writable);
    kfree(lease->dma);
    kfree(lease->pages);
    kfree(lease);
    mutex_unlock(&gpu->fault_lifetime_lock);
    gpgpu_fault_slot_put(gpu);
}

/* remove已停止设备并排空fault_work，caller持lifetime锁防job同时free。
 * 只剥离异步任务的硬件租期，job/范围kref留给scheduler。即使外部依赖永不
 * signal，也不妨碍解绑归还pin/map/FQ；job以后run只会得到ENODEV终态。
 */
bool gpgpu_userptr_stop_async(struct gpgpu_accel *gpu)
{
    struct gpgpu_fault_lease *lease;
    unsigned long flags;

    spin_lock_irqsave(&gpu->ring_lock, flags);
    lease = gpu->fault_lease;
    if (!lease || !lease->compute) {
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        return false;
    }
    gpu->fault_lease = NULL;
    lease->image->userptr_revoked = true;
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    mutex_lock(&lease->up->lease_lock);
    lease->cancelled = true;
    lease->resume_pending = false;
    lease->up->active = NULL;
    gpgpu_userptr_release_pages(lease);
    mutex_unlock(&lease->up->lease_lock);
    return true;
}

// SPDX-License-Identifier: GPL-2.0-only
/* 用户指针范围：HMM 注册、主动准备与 DEMAND 故障重放；flags=0 主动准备，DEMAND 真实缺页。
 * 两者都不把 PFN 缓存进 planned。主动路径先在 lease 锁外分配/发布，再借 start gate 在锁下
 * 复查 HMM，保持旧同步访问窗口；DEMAND 等待不持 lease，worker 先离开 mmap 锁再提交 PTE。
 * notifier 持 MM 锁进入，只做暂停/空根失效 ACK 与回收；后台复查新 VMA 后恢复。
 * 禁止 lease 锁内 GFP_KERNEL 分配、HMM 或等待需 mmap 锁的 job，否则可与回收自锁。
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

/* root 可切换的性能基线：关闭时仍先验证 HMM，再对已 PRIVATE 页执行幂等迁入。
 * 两边权限/代次/ACK 规则完全相同；测试只在任务边界切换，默认走热页直接映射。
 * 不是“省掉 notifier”的开关，更不允许把上一租期的 PFN 缓存直接复用。 */
static bool private_resident_fastpath = true;
module_param(private_resident_fastpath, bool, 0600);
MODULE_PARM_DESC(private_resident_fastpath, "PRIVATE热页跳过幂等迁移准备；关闭仅作受控A/B");

/* worker 持生命周期保护，或者 caller 持 lease_lock。trace 只观察身份，不分配
 * HMM 对象、不发 MMIO、不反取 gate；关闭时不解析记录。NULL 表示使用最近装页身份。
 * seq/token 与 reset epoch 来自设备记录，不能用用户传入的 VA 猜测属于哪个任务。 */
void gpgpu_userptr_trace(struct gpgpu_fault_lease *lease, const u8 *record,
                         unsigned phase, u64 va, int status)
{
    if (!trace_gpgpu_accel_memory_enabled())
        return;
    trace_gpgpu_accel_memory(lease->ctx->gpu->pdev->devfn, phase,
                             lease->ctx->logical_context_id,
                             record ? get_unaligned_le64(record + GPGPU_V3_F_RESET_EPOCH) :
                                      lease->trace_epoch,
                             record ? get_unaligned_le64(record + GPGPU_V3_F_SEQNO) :
                                      lease->trace_seq,
                             record ? get_unaligned_le64(record + GPGPU_V3_F_TOKEN) :
                                      lease->trace_token,
                             atomic64_read(&lease->up->generation), va, status);
}

/* 从设备记录快照 trace 身份；仅在记录已确认属于本租期后调用。 */
static void remember_trace(struct gpgpu_fault_lease *lease, const u8 *record)
{
    lease->trace_seq = get_unaligned_le64(record + GPGPU_V3_F_SEQNO);
    lease->trace_token = get_unaligned_le64(record + GPGPU_V3_F_TOKEN);
    lease->trace_epoch = get_unaligned_le64(record + GPGPU_V3_F_RESET_EPOCH);
}

/* 本驱动只接匿名普通页，GPU 写页在 map 前额外确认 PageAnon。pin 稳定该 folio，
 * 不涉及文件截断的 mapping/inode 寿命，故可直接 set_page_dirty 再归还 pin。
 * 不能在 lease_lock 内使用 dirty_lock helper：迁移可能持 folio_lock 调用
 * notifier，再取 lease_lock，反过来 dirty_lock 会等待同一 folio 而形成死锁。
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

/* 仅在 lease_lock 下、且硬件已停止/根不可达后调用。先 DMA unmap 再 dirty unpin；
 * pages[] 是所有权账本，清 NULL 后 ioctl 最终清理不会重复释放 notifier 归还的页。 */
static void gpgpu_userptr_release_pages(struct gpgpu_fault_lease *lease)
{
    unsigned i;
    bool revoked = false;

    for (i = 0; i < lease->n; i++) {
        if (!lease->pages[i])
            continue;
        /* 调用契约已确认撤根/换槽或 reset 停止。先记确认，再记实际资源归还，
         * 验收可从 trace 验证顺序，而不是只检查最后一个计数为 0。 */
        if (!revoked) {
            gpgpu_userptr_trace(lease, NULL, GPGPU_TRACE_MEM_REVOKE, lease->first, 0);
            revoked = true;
        }
        /* PRIVATE 只有页引用，没有 FOLL_PIN/DMA map。未发布根不可达，或已有停止 ACK，
         * 已禁止 SIMT 再访问该槽，put 才允许 MM 迁移/回收；此处绝不取 pool gate。 */
        if (is_device_private_page(lease->pages[i])) {
            put_page(lease->pages[i]);
            lease->pages[i] = NULL;
            gpgpu_count(lease->ctx->gpu, GS_UP_PRIVATE, -1);
            gpgpu_userptr_trace(lease, NULL, GPGPU_TRACE_MEM_RELEASE,
                                lease->first + (u64)i * PAGE_SIZE, 0);
            continue;
        }
        dma_unmap_page(&lease->ctx->gpu->pdev->dev, lease->dma[i], PAGE_SIZE,
                       DMA_BIDIRECTIONAL);
        gpgpu_userptr_trace(lease, NULL, GPGPU_TRACE_MEM_UNMAP,
                            lease->first + (u64)i * PAGE_SIZE, 0);
        gpgpu_userptr_unpin(&lease->pages[i], 1,
                            lease->writable ? lease->writable[i] : lease->write);
        lease->pages[i] = NULL;
        gpgpu_count(lease->ctx->gpu, GS_UP_DMA, -1);
        gpgpu_count(lease->ctx->gpu, GS_UP_PINS, -1);
        gpgpu_userptr_trace(lease, NULL, GPGPU_TRACE_MEM_RELEASE,
                            lease->first + (u64)i * PAGE_SIZE, 0);
    }
}

/* capability 和四个新 ioctl 共用门禁。仅启用 HMM 不能证明非一致性/大页架构
 * 已具备本驱动需要的 CPU/GPU 可见性与 4KiB PTE 契约，不在首版范围就明确拒绝。
 */
bool gpgpu_userptr_supported(struct gpgpu_accel *gpu)
{
    return IS_ENABLED(CONFIG_X86_64) && PAGE_SIZE == GPGPU_ACCEL_PAGE_SIZE &&
           IS_ENABLED(CONFIG_HMM_MIRROR) && gpu->gpuvm &&
           dev_is_dma_coherent(&gpu->pdev->dev);
}

/* MM 进入回调时可能已经持 mmap/folio 锁。这里只做有界硬件维护与回收，
 * 不 HMM、不申请 mmap 锁、不等原 job fence。与 read_retry 共用 lease_lock：
 * 成功返回之前，旧 PTE/TLB 不可达且旧 DMA pin 已经归还。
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
    /* pgmap_owner 只识别这一次迁移通知，不能据此跳过失效处理。SYSTEM 与
     * PRIVATE 租期均须暂停/撤根；前者归还 pin，后者归还普通页引用。
     * 不借用 migration 指针、不取其 gate，避免 remove 寿命和 setup 自通知锁循环。 */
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

            /* 准备页尚未发布：与 run_job 的 started 转换共用 ring 锁。此时无 DMA
             * 可达，直接取消私有根并归还 pin；不能拿另一个 pending 的 token 暂停。
             * 已启动任务仍走旧 QUIESCE/INSTALL_ROOT ACK 路径。 */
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
                /* 无 ACK 不释放仍可达页；reset 统一路径确认停止后才能回收。 */
                WRITE_ONCE(lease->cancelled, true);
                lease->resume_pending = false;
                gpgpu_count(up->gpu, GS_UP_ACK_FAILURES, 1);
                gpgpu_fault_abort(up->gpu, lease->image, ret);
            } else if (ret > 0) {
                /* 已换 context/停止，旧根不再驻留；不得借此恢复别人的任务。 */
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

/* root 验收探针：调用同一个真实 callback，并故意持 lease 制造 trylock 失败。
 * 不调用 MM core、不修改 PTE/seq，不冒称一次真实 rmap 迁移；真实 MM 竞争另由
 * mprotect/munmap/madvise/fork 用例触发。此处验证非阻塞契约没有偷偷睡眠。
 */
bool gpgpu_userptr_probe_nonblock(struct gpgpu_fault_lease *lease)
{
    struct mmu_notifier_range range = {
        .start = lease->first,
        .end = lease->first + lease->bytes,
        .mm = lease->up->mm };
    bool accepted;

    mutex_lock(&lease->up->lease_lock);
    accepted = invalidate(&lease->up->notifier, &range, 0);
    mutex_unlock(&lease->up->lease_lock);
    return !accepted;
}

static const struct mmu_interval_notifier_ops notifier_ops = {
    .invalidate = invalidate,
};

/* 调用方持 mmap 读锁。只接受匿名私有的普通 CPU 内存，禁止文件、共享、IO、hugetlb。
 * THP 不能只看 VMA 建议：真正快照后还检查 compound，明确拒绝而非错映射。
 * 注册与每次准备均检查当前 VMA，注销后在同 VA 重建文件映射不会绕过限制。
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

/* validate_span 的整段包装；调用方持 mmap 读锁。 */
static int validate_vmas(struct gpgpu_userptr *up, bool write)
{
    return validate_span(up, up->start, up->bytes, write);
}

/* submit_lock 使 REGISTER 的 CPU 范围保留与普通 VM_BIND 共享一个冲突域。 */
bool gpgpu_userptr_overlap(struct gpgpu_file *ctx, u64 start, u64 bytes)
{
    struct gpgpu_userptr *up;

    list_for_each_entry(up, &ctx->userptrs, link)
        if (start < up->start + up->bytes && up->start < start + bytes)
            return true;
    return false;
}

/* 调用方持 userptr_lock 或 submit_lock，范围表写入需同时持两锁。
 * COPY 借用由 userptr 锁稳定；注销预取消需先 kref_get，再放 submit 锁去停止硬件。 */
static struct gpgpu_userptr *lookup(struct gpgpu_file *ctx, u32 id)
{
    struct gpgpu_userptr *up;

    list_for_each_entry(up, &ctx->userptrs, link)
        if (up->id == id)
            return up;
    return NULL;
}

/* kref 释放回调：已无 job/范围引用，先归还 mm 再释放对象。 */
static void range_free(struct kref *ref)
{
    struct gpgpu_userptr *up = container_of(ref, struct gpgpu_userptr, ref);

    mmdrop(up->mm);
    kfree(up);
}

/* 异步 SUBMIT 可能比 file/注册名活得久。先取消、停止并归还所有 pin；
 * 排空 worker 后才移除 notifier，job 的 kref 只保留已取消的元数据。 */
static void release_range(struct gpgpu_userptr *up)
{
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
    /* 不持 lease_lock 移除：remove 等待在途 callback，不能让回调等待自己的锁。 */
    mmu_interval_notifier_remove(&up->notifier);
    gpgpu_count(up->gpu, GS_UP_RANGES, -1);
    kref_put(&up->ref, range_free);
}

/* 先验证 CPU VMA，再注册 notifier，最后在 submit_lock 下保留 GPUVA 并发布 ID。
 * 后两步之间即使 VMA 改变也没有设备访问；每次 COPY 仍重新验证当前 VMA/PFN。
 * 发布前失败移除 notifier 并归还 mm 引用，不能把半注册对象留进 file 的范围表。
 */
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
    /* 先检查完整 u64 范围，不能截断成 unsigned long/RV32 后才检验。 */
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

/* 先标 dying 主动取消 DEMAND，再等 userptr 锁回收名字。移除 notifier 不持 lease，
 * 让已开始的 MM 回调先结束；临时 kref 保证等待期间没有 UAF 或重复释放。 */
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
    /* 范围表的写入同时持 userptr_lock/submit_lock。先在 submit_lock 下取引用，
     * 放锁后标 dying 和取消，再等 userptr_lock 回收；否则同步 COPY 正持
     * userptr_lock 等 GPU，注销只能等超时，无法主动撤销。停止可能等待 remove 的
     * DMA ACK，绝不能持 submit_lock 等待，否则会与已进入 SRCU、正等 submit 锁的
     * reset 读者相互等待。第二次 lookup 处理重复注销。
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

/* file 关闭时摘除全部范围并归还；postclose 无并发 ioctl，但仍需 submit_lock
 * 与其他 file 的 VM_BIND 串行化。 */
void gpgpu_userptr_fini(struct gpgpu_file *ctx)
{
    struct gpgpu_userptr *up, *next;

    list_for_each_entry_safe(up, next, &ctx->userptrs, link) {
        mutex_lock(&ctx->gpu->submit_lock);
        list_del(&up->link);
        mutex_unlock(&ctx->gpu->submit_lock);
        release_range(up);
    }
}

/* 主动准备的最小数据路径；调用线程本身拥有被登记的 mm，因此使用 fast GUP，
 * 不借用内核 worker 的 current->mm。pfns 是 HMM 快照，pages 是短 pin 所有权，
 * dma 是设备地址，三组数组不可互换。mapped/pinned 分别记录已成功取得的资源数，
 * 每条 goto 错误路径只释放自己真正取得的部分，避免部分 GUP 成功时漏页或多 put。
 *
 * 此处没有 GPU 缺页 worker，也不永久缓存 PFN。注册范围仍可留到下一次 COPY，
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
    struct hmm_range range = { 0 };

    if (!gpgpu_userptr_supported(ctx->gpu))
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        (a->flags & ~GPGPU_USERPTR_COPY_DEMAND) || a->reserved ||
        a->direction > GPGPU_USERPTR_TO_USERPTR || !a->bytes)
        return -EINVAL;
    mutex_lock(&ctx->userptr_lock);
    /* 排队等范围锁时不能钉住 SRCU，否则 remove 会等待一个尚未执行的 COPY，
     * 而该 COPY 又等待正在被 remove 取消的租期，形成用户锁/SRCU 等待环。 */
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
    /* 异步 managed 已借用此范围时，主动 COPY 不能持同一 lease 锁排在它后面等待，
     * 否则前序 fault worker 需要该锁，形成应用可触发的等待环。显式背压。 */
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
    range = (struct hmm_range) {
        .notifier = &up->notifier,
        .start = first,
        .end = first + span,
        .hmm_pfns = pfns,
        .default_flags = HMM_PFN_REQ_FAULT | (write ? HMM_PFN_REQ_WRITE : 0) };
retry:
    /* read_begin 可能等待先前 invalidate 结束，绝不能持 lease_lock 调用。
     * HMM 在 mmap 读锁下主动 fault；其间允许 MM 回调。随后 GUP 短 pin 稳定 backing，
     * 最后在 lease_lock 内 read_retry 并逐 PFN 比对，拒绝 HMM 和 GUP 之间的 COW 竞争。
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
    /* 未发布阶段，pin 保活页，HMM 序号最终在 start gate 放行前再检查。
     * DMA/页表/job/resv 分配均不持 lease 锁，避免回收重入同一 notifier。 */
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
    /* 保持旧短租期的背压语义；此时尚未持 lease，所有可回收分配都在锁外。 */
    if (!mutex_trylock(&ctx->gpu->submit_lock)) {
        ret = -EBUSY;
        goto lock_cleanup;
    }
    image = gpgpu_vm_userptr(ctx, file, first, span,
                             GPGPU_ACCEL_PERM_READ | (write ? GPGPU_ACCEL_PERM_WRITE : 0),
                             dma);
    if (IS_ERR(image)) {
        ret = PTR_ERR(image);
        image = NULL;
        mutex_unlock(&ctx->gpu->submit_lock);
        goto lock_cleanup;
    } else {
        ret = gpgpu_userptr_copy_job(ctx, file, image,
                                     write ? a->gpuva : up->start + a->offset,
                                     write ? up->start + a->offset : a->gpuva, a->bytes,
                                     GPGPU_USERPTR_COPY_TIMEOUT_MS, -1, up,
                                     range.notifier_seq);
        /* 任务失败/reset 与成功都必须先确认临时根不可达，不能只等 fence 就 unpin。 */
        gpgpu_vm_revoke_userptr(ctx, image, true);
    }
    goto unlock;
lock_cleanup:
    mutex_lock(&up->lease_lock);
unlock:
    /* 主动 COPY 没有可恢复 fault token，故 seq/token 为 0。无论准备失败未发布，
     * 还是任务结束后撤根，这里都已在硬件不可达条件下，才允许记 UNMAP/释放。 */
    if (pinned)
        trace_gpgpu_accel_memory(ctx->gpu->pdev->devfn, GPGPU_TRACE_MEM_REVOKE,
                                 ctx->logical_context_id,
                                 READ_ONCE(ctx->gpu->reset_epoch), 0, 0,
                                 atomic64_read(&up->generation), first, 0);
    while (mapped) {
        --mapped;
        dma_unmap_page(&ctx->gpu->pdev->dev, dma[mapped], PAGE_SIZE, DMA_BIDIRECTIONAL);
        gpgpu_count(ctx->gpu, GS_UP_DMA, -1);
        trace_gpgpu_accel_memory(ctx->gpu->pdev->devfn, GPGPU_TRACE_MEM_UNMAP,
                                 ctx->logical_context_id,
                                 READ_ONCE(ctx->gpu->reset_epoch), 0, 0,
                                 atomic64_read(&up->generation),
                                 first + (u64)mapped * PAGE_SIZE, 0);
    }
    /* notifier 等待者在锁放开时必须看到 pin 也已归还。写页无论任务成败都标脏，
     * 因为不可恢复错误可能已经完成部分 COPY，不能把真实设备写静默丢弃。 */
    gpgpu_userptr_unpin(pages, pinned, write);
    gpgpu_count(ctx->gpu, GS_UP_PINS, -pinned);
    for (i = 0; i < pinned; i++)
        trace_gpgpu_accel_memory(ctx->gpu->pdev->devfn, GPGPU_TRACE_MEM_RELEASE,
                                 ctx->logical_context_id,
                                 READ_ONCE(ctx->gpu->reset_epoch), 0, 0,
                                 atomic64_read(&up->generation),
                                 first + (u64)i * PAGE_SIZE, 0);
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

/* 独立 QUERY 扩展避免修改原 72B QUERY 布局。输出字段要求输入 0，防止旧进程
 * 把上次输出原封传回来而误用未来增加的输入标志；不暴露 PFN/IOVA/内核指针。 */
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

/* 写 mailbox 参数时不能遗漏高 32 位；CONTROL_CMD 最后写，是锁存/执行提交点。
 * caller 持 ring_lock，整个参数组不能与 reset 或另一恢复请求交叉。
 */
static void control64(struct gpgpu_accel *gpu, unsigned reg, u64 value)
{
    writel(lower_32_bits(value), gpu->bar0 + reg);
    writel(upper_32_bits(value), gpu->bar0 + reg + sizeof(u32));
}

/* 维护身份只来源于驱动保存的真实 hw fence/设备 token。caller 持 ring_lock，
 * 参数成组写入，最后 CONTROL_CMD 才提交，不能让两个暂停事务交叉半写。
 */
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

/* 写 CONTROL_CMD 并立即读回状态；caller 持 ring_lock，-EIO 表示 ACK 不可信。 */
static int control_command(struct gpgpu_accel *gpu, unsigned command)
{
    writel(command, gpu->bar0 + GPGPU_V3_REG_CONTROL_CMD);
    return readl(gpu->bar0 + GPGPU_V3_REG_CONTROL_STATUS) ==
           GPGPU_V3_CONTROL_DONE ? 0 : -EIO;
}

/* MM 回调持 lease_lock，不能申请 mmap 锁或等 job fence。QUIESCE 保留精确 COPY
 * 游标；清本租期全部 PTE 并 INSTALL_ROOT 取得全 TLB 失效 ACK，再允许回调 unmap。
 * 返回 0：已暂停并换成空根，需后台续跑；1：已换槽/结束，不再访问旧根。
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
    /* root 一次性模拟“没有可信 ACK”，真实设备其实仍保持暂停；driver 必须
     * 走 reset 确认停止后才能 unmap，不能凭这次注入直接归还仍可达的页。 */
    if (gpgpu_fault_take_injection(gpu, 4))
        ret = -EIO;
    if (ret)
        goto out;
    control64(gpu, GPGPU_V3_REG_CONTROL_TOKEN_LO,
              (u64)readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_HI) << 32 |
                  readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_LO));
    put_unaligned_le64((u64)readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_HI) << 32 |
                           readl(gpu->bar0 + GPGPU_V3_REG_TOKEN_LO),
                       lease->resume_record + GPGPU_V3_F_TOKEN);
    remember_trace(lease, lease->resume_record);
    gpgpu_userptr_trace(lease, lease->resume_record, GPGPU_TRACE_MEM_STOP, lease->first, 0);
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

/* 回调返回后的后台续跑。read_begin 必须放在 lease 之外，它可能等 MM 结束
 * invalidation；mmap 锁下确认新 VMA/实际访问权限，放锁后再复查 seq 和代次。
 * 空根已在回调中取得撤销 ACK；恢复后只会访问普通 BO，或再次真实 fault 并 HMM，
 * 不会把旧 PFN 重新装回。旧 token/reset 失败只丢弃，不能唤醒别的任务。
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
    if (!mmget_not_zero(up->mm))
        return -ESRCH;
    mmap_read_lock(up->mm);
    ret = validate_vmas(up, lease->compute ? false : lease->write);
    mmap_read_unlock(up->mm);
    mmput(up->mm);
    if (ret)
        return ret;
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
    /* 先 lease 后 enter，不能让 SRCU 读者等一个正在等 remove 停止 ACK 的 notifier。 */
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
        gpgpu_userptr_trace(lease, lease->resume_record, GPGPU_TRACE_MEM_RESUME,
                            lease->first, ret);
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

/* 真正的后台补页：不能用 pin_user_pages_fast 借用 worker 的 current->mm。
 * mmgrab 只稳定 mm 结构；mmget_not_zero 临时保活页表，remote GUP 可能解开 mmap 锁，
 * locked 必须参与收尾。HMM/remote GUP 均在 lease_lock 之外，避免 notifier 死锁。
 * 每次只修复必需的一页，最多 16 轮序号竞争；成功后 pin 保留到本任务结束。
 */
static int repair_page(struct gpgpu_fault_lease *lease, const u8 *record, u64 va, bool optional)
{
    struct gpgpu_userptr *up = lease->up;
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    bool preparing = !record;   /* NULL 明确表示未发布准备，不制造假 fault 记录。 */
    u64 token = record ? get_unaligned_le64(record + GPGPU_V3_F_TOKEN) : 0;
    u32 info = record ? get_unaligned_le32(record + GPGPU_V3_F_INFO) : GPGPU_V2_FAULT_ACCESS_R;
    u32 access = info & (GPGPU_V2_FAULT_ACCESS_R | GPGPU_V2_FAULT_ACCESS_W);
    u32 engine = lease->compute ? GPGPU_V2_FAULT_ENGINE_COMPUTE : GPGPU_V2_FAULT_ENGINE_COPY;
    unsigned slot, retries;
    /* 每个必要/可选页只尝试迁移一次，防止无进展往返。 */
    bool migration_attempted = false;
    unsigned long flags;
    int ret = -ESTALE, idx;

    /* 在碰 CPU 页表前丢弃旧 token/reset 身份。先 lease 后 SRCU，整段只做短 MMIO，
     * 不把 HMM/GUP 或诊断窗口放进 SRCU，从而允许 remove 真正取消正在补页的任务。 */
    mutex_lock(&up->lease_lock);
    if (!lease->cancelled && !READ_ONCE(up->dying) && drm_dev_enter(&gpu->drm, &idx)) {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        if (preparing ? (!lease->started && lease->prepare_on_start &&
                         !gpu->stopping && lease->ctx->vm_epoch == gpu->reset_epoch) :
                        gpgpu_fault_matches(gpu, lease, record))
            ret = 0;
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    mutex_unlock(&up->lease_lock);
    if (ret)
        return ret;
    if (!preparing &&
        (get_unaligned_le16(record + GPGPU_V3_F_VERSION) != GPGPU_V3_FAULT_VERSION ||
         get_unaligned_le16(record + GPGPU_V3_F_SIZE) != GPGPU_V3_FAULT_BYTES ||
         record[63] ||
         info != ((engine << GPGPU_V2_FAULT_ENGINE_SHIFT) |
                  (GPGPU_V2_FAULT_UNMAPPED << GPGPU_V2_FAULT_REASON_SHIFT) |
                  (lease->compute ? access :
                   (lease->write ? GPGPU_V2_FAULT_ACCESS_W :
                                   GPGPU_V2_FAULT_ACCESS_R))) ||
         (lease->compute &&
          (access != GPGPU_V2_FAULT_ACCESS_R && access != GPGPU_V2_FAULT_ACCESS_W)) ||
         (lease->compute && access == GPGPU_V2_FAULT_ACCESS_W && !lease->write) ||
         va < lease->first || va - lease->first >= lease->bytes))
        return -EFAULT;
    if (va < lease->first || va - lease->first >= lease->bytes)
        return -EFAULT;
    slot = (va - lease->first) / PAGE_SIZE;
    /* 可选邻页可能已由同租期的前次 fault 补过，不重复 pin/map。 */
    mutex_lock(&up->lease_lock);
    ret = (optional || preparing) && lease->pages[slot] ? 1 : 0;
    mutex_unlock(&up->lease_lock);
    if (ret)
        return 0;
    if (!mmget_not_zero(up->mm))
        return -ESRCH;
    for (retries = 0; retries < 16; retries++) {
        unsigned long pfn = 0;
        struct page *page = NULL;
        dma_addr_t dma = 0;
        u64 generation, private_offset = 0;
        bool private_page = false;
        struct hmm_range range = {
            .notifier = &up->notifier,
            .start = va,
            .end = va + PAGE_SIZE,
            .dev_private_owner = lease->compute && gpgpu_migrate_enabled(gpu) ? gpu : NULL,
            .hmm_pfns = &pfn,
            .default_flags = HMM_PFN_REQ_FAULT |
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
            /* 预备阶段不无限等待竞争者的 mmap 写锁；原 demand 路径语义保持。 */
            if (!mmap_read_trylock(up->mm)) {
                ret = -EAGAIN;
                gpgpu_count(gpu, GS_UP_RETRIES, 1);
                cond_resched();
                continue;
            }
        } else
            mmap_read_lock(up->mm);
        if (lease->compute) {
            struct vm_area_struct *vma = find_vma(up->mm, va);

            /* WRITE 是登记授权上限，不代表当前指令或当前 VMA 一定可写。
             * 可写 VMA 保守取得写 pin（提前完成 COW）；只读 VMA 上的读只建 R 叶。
             * 若真实指令要求 W，下面 validate 仍严格拒绝只读 VMA。 */
            page_write = lease->write && vma && vma->vm_start <= va &&
                         (vma->vm_flags & VM_WRITE);
            range.default_flags = HMM_PFN_REQ_FAULT | (page_write ? HMM_PFN_REQ_WRITE : 0);
        }
        ret = validate_span(up, va, PAGE_SIZE,
                            page_write ||
                            (lease->compute && access == GPGPU_V2_FAULT_ACCESS_W));
        if (!ret && !optional) {
            struct vm_area_struct *vma = find_vma(up->mm, va);

            /* 同一 VMA 边界内才可邻页预取，权限变化的另一个 VMA 留给真实 fault。 */
            lease->prefetch_end = min_t(u64, vma->vm_end, lease->first + lease->bytes);
        }
#if IS_ENABLED(CONFIG_HMM_MIRROR)
        if (!ret)
            ret = hmm_range_fault(&range);
#endif
        /* HMM 已 fault-in；remote GUP 只短 pin，NOWAIT 避免用户可控制的缺页等待。 */
        /* 自有 PRIVATE 由 HMM 直接返回元数据 PFN，不能 GUP：GUP 会触发 CPU 回迁。
         * 此刻只保存分类；真正 get_page 在 lease 锁与 read_retry 之后完成。 */
        if (!ret && (pfn & HMM_PFN_VALID) && !(pfn & HMM_PFN_ERROR))
            private_page = is_device_private_page(hmm_pfn_to_page(pfn));
        /* 先 HMM 确认当前 VMA/权限/backing。热 PRIVATE 页直接走下面的序号复查，
         * 不为每次 TLB/新租期缺页再分配 migration_batch、扫描应急池或拿 gate。
         * 冷 SYSTEM 页最多尝试迁入一次：必须先放 mmap 锁，也不能先 GUP pin 源页。
         * 迁移会改变 CPU PTE 并发送 notifier，因此成功后重新 HMM，而非复用旧 PFN。 */
        if (!ret && lease->private && !migration_attempted &&
            (!private_page || !READ_ONCE(private_resident_fastpath))) {
            mmap_read_unlock(up->mm);
            gpgpu_count(gpu, GS_UP_HMM, 1);
            migration_attempted = true;
            gpgpu_count(gpu, GS_PRIVATE_ATTEMPTS, 1);
            ret = gpgpu_migrate_fault_page(gpu, up->mm, va,
                                           access == GPGPU_V2_FAULT_ACCESS_W);
            if (ret)
                break;
            /* 即使最后一轮预算被迁移消耗，也不能返回 0 假装已安装 PTE。 */
            ret = -EAGAIN;
            gpgpu_count(gpu, GS_UP_RETRIES, 1);
            continue;
        }
        if (private_page) {
            page = hmm_pfn_to_page(pfn);
            pinned = 1;
        } else if (!ret)
            pinned = pin_user_pages_remote(up->mm, va, 1,
                                           FOLL_NOWAIT | (page_write ? FOLL_WRITE : 0),
                                           &page, &locked);
        if (locked)
            mmap_read_unlock(up->mm);
        gpgpu_count(gpu, GS_UP_HMM, 1);
        if (ret == -EBUSY) {
            gpgpu_count(gpu, GS_UP_RETRIES, 1);
            continue;
        }
        if (ret)
            break;
        if (pinned != 1) {
            if (!pinned || pinned == -EAGAIN) {
                ret = -EAGAIN;
                gpgpu_count(gpu, GS_UP_RETRIES, 1);
                continue;
            }
            ret = pinned;
            break;
        }
        if (!private_page)
            gpgpu_count(gpu, GS_UP_PINS, 1);
        /* 已 pin 但尚未安装：MM 可改变 PFN，必须 read_retry。 */
        if (!optional)
            gpgpu_fault_gate(gpu, 2);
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
        if (lease->pages[slot]) {
            ret = -EIO;
            goto unpin;
        }
        if (!drm_dev_enter(&gpu->drm, &commit_idx)) {
            commit_idx = -1;
            ret = -ESTALE;
            goto unpin;
        }
        if (gpgpu_fault_take_injection(gpu, 2) ||
            (optional && gpgpu_fault_take_injection(gpu, 5))) {
            ret = -EIO;
            goto unpin;
        }
        if (private_page) {
            ret = gpgpu_migrate_page_offset(gpu, page, &private_offset);
            if (ret)
                goto unpin;
        } else {
            dma = dma_map_page(&gpu->pdev->dev, page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
            if (dma_mapping_error(&gpu->pdev->dev, dma)) {
                ret = -EIO;
                goto unpin;
            }
        }
        spin_lock_irqsave(&gpu->ring_lock, flags);
        if (preparing ? (lease->started || lease->cancelled || gpu->stopping ||
                         lease->ctx->vm_epoch != gpu->reset_epoch) :
                        (!gpgpu_fault_matches(gpu, lease, record) ||
                         token < lease->last_token ||
                         (!optional && token == lease->last_token))) {
            ret = -ESTALE;
            spin_unlock_irqrestore(&gpu->ring_lock, flags);
            if (!private_page)
                dma_unmap_page(&gpu->pdev->dev, dma, PAGE_SIZE, DMA_BIDIRECTIONAL);
            goto unpin;
        }
        if (private_page) {
            /* 一般引用稳定 PRIVATE 页身份，CPU 迁移 notifier 撤根后归还。
             * 不能使用 FOLL_PIN，也不能在持 lease 时获取迁移 gate 或 folio 锁。 */
            get_page(page);
            gpgpu_vm_userptr_private(lease->image, va, private_offset, page_write);
            gpgpu_count(gpu, GS_UP_PRIVATE, 1);
            gpgpu_count(gpu, GS_PRIVATE_PTES, 1);
        } else
            gpgpu_vm_userptr_page(lease->image, va, dma, page_write);
        if (!preparing) {
            control_identity(gpu, record);
            control64(gpu, GPGPU_V3_REG_CONTROL_ROOT_LO, lease->image->root.dma);
            control64(gpu, GPGPU_V3_REG_CONTROL_GEN_LO, ++gpu->hw_generation);
            dma_wmb();
            ret = optional && gpgpu_fault_take_injection(gpu, 6) ? -EIO :
                  control_command(gpu, GPGPU_V3_CONTROL_INSTALL_ROOT);
            if (ret) {
                gpgpu_count(gpu, GS_UP_ACK_FAILURES, 1);
                ret = -EREMOTEIO;   /* 根/PTE 已改变但 ACK 不可信，绝不能按可选页失败忽略。 */
            }
        } else {
            /* 根仍由 job 独占、尚未被硬件安装；不发维护命令、不消耗 fault token。
             * run_job 的首次根安装及 dma_wmb 承担发布，notifier 可在此前撤销。 */
            ret = 0;
            gpgpu_count(gpu, GS_START_PREP_PAGES, 1);
        }
        /* 从写 PTE 起就把页所有权转给租期；即使 ACK 失败也由 abort 确认停止后归还，
         * 不能在不知道设备是否已读取 PTE 时立即 unmap 一个仍可能可达的页。 */
        if (!preparing)
            lease->last_token = token;
        lease->generation = generation;
        lease->pages[slot] = page;
        lease->dma[slot] = dma;
        if (lease->writable)
            lease->writable[slot] = page_write;
        if (!private_page)
            gpgpu_count(gpu, GS_UP_DMA, 1);
        if (!preparing) {
            remember_trace(lease, record);
            gpgpu_userptr_trace(lease, record, GPGPU_TRACE_MEM_INSTALL, va, ret);
        }
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(commit_idx);
        mutex_unlock(&up->lease_lock);
        if (ret)
            break;
        break;
unpin:
        if (commit_idx >= 0)
            drm_dev_exit(commit_idx);
        mutex_unlock(&up->lease_lock);
        if (!private_page) {
            unpin_user_pages(&page, 1);
            gpgpu_count(gpu, GS_UP_PINS, -1);
        }
        if (ret != -EAGAIN)
            break;
        gpgpu_count(gpu, GS_UP_RETRIES, 1);
    }
    mmput(up->mm);
    return ret;
}

/* scheduler 在原依赖之后调用，整个登记区段就是显式准备集合。范围在准入时
 * 限为 64 页，每页复用同一 HMM/read_retry/GUP/DMA 或 PRIVATE 引用提交点。
 * 无硬件根时失败无需伪造停止 ACK；free_job 仍先排空租期再发外部 done。
 * 页只活到这一任务终态，下一任务必须重新证明，不能把驻留当作 PTE warm。
 */
int gpgpu_userptr_prefetch_start(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    u64 start;
    unsigned i;
    int ret = 0;

    if (!lease->prepare_on_start)
        return 0;
    start = ktime_get_ns();
    lease->prepare_deadline_ns = start + (u64)GPGPU_PREFETCH_START_TIMEOUT_MS * NSEC_PER_MSEC;
    gpgpu_count(gpu, GS_START_PREP_JOBS, 1);
    for (i = 0; i < lease->n; i++) {
        ret = repair_page(lease, NULL, lease->first + (u64)i * PAGE_SIZE, false);
        if (ret)
            break;
        /* 专用于准备路径的单次诊断门闩：首张叶表已存在，但硬件根尚未
         * 发布。MM 失效必须能撤销这张表并归还页；不能等待尚不存在的 fault。 */
        if (!i)
            gpgpu_fault_gate(gpu, 6);
    }
    /* 即使仅登记一页，最后一次提交/诊断停顿后也必须再检查预算。
     * 否则没有“下一页”触发 deadline 检查，超时准备可能误报成功。 */
    if (!ret && ktime_get_ns() >= lease->prepare_deadline_ns)
        ret = -ETIMEDOUT;
    gpgpu_count(gpu, GS_START_PREP_NS, ktime_get_ns() - start);
    if (ret)
        gpgpu_count(gpu, GS_START_PREP_ERRORS, 1);
    return ret;
}

/* 一个 fault 对应一个精确暂停点。先保证必需页，再尝试最多 15 个相邻页；
 * 可选页只提高覆盖率，任何失败都停止预取，不把原本合法的访问变成任务错误。
 * 每页重新 HMM/代次复查，整个窗口不超过 64KiB 且不越注册范围；最后只 RESUME 一次。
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
    if (ret)
        return ret == -EREMOTEIO ? -EIO : ret;
    for (i = 1; i < window && va + (u64)i * PAGE_SIZE < lease->prefetch_end; i++) {
        ret = repair_page(lease, record, va + (u64)i * PAGE_SIZE, true);
        if (ret == -EREMOTEIO)
            return -EIO;   /* ACK 失败必须走停止/reset 后 unpin。 */
        if (ret)
            break;   /* HMM/GUP/DMA 准备失败尚未发布该页，保留必需页成功。 */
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
            gpgpu_userptr_trace(lease, record, GPGPU_TRACE_MEM_RESUME, va, ret);
        }
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    mutex_unlock(&range->lease_lock);
    if (!ret)
        gpgpu_fault_gate(gpu, 4);
    return ret;
}

/* 调用方只持 userptr_lock，file/ctx 引用保活软件对象；发布与 MMIO 各自短取 enter，
 * fence 等待不持 SRCU 或 lease 锁，允许 remove/notifier 在补页中途主动停止访问。
 * 新任务根只有普通 BO 映射和空 userptr 叶，没有 CPU PFN 在提交前被偷填进 PTE。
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
    /* helper 接管 submit_lock，发布后解锁再等待统一 done fence。 */
    ret = gpgpu_userptr_copy_job(ctx, file, lease.image,
                                 lease.write ? a->gpuva : up->start + a->offset,
                                 lease.write ? up->start + a->offset : a->gpuva, a->bytes,
                                 GPGPU_USERPTR_DEMAND_TIMEOUT_MS, idx, NULL, 0);
    mutex_lock(&gpu->fault_lifetime_lock);
    gpgpu_fault_detach(&lease);   /* 清指针、排空 HMM，再允许释放页/栈上 lease。 */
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

/* submit_lock 与 userptr_lock 共同稳定范围表；本函数不持 lease_lock 分配内存，
 * 避免 GFP_KERNEL 回收反调 notifier 造成锁循环。临时根不进入 planned，空叶可安全排队。
 * 单租期名额包含 queued 时间，选择显式 EBUSY 背压以保持简单、可证明的所有权。
 */
struct gpgpu_fault_lease *gpgpu_userptr_prepare(struct gpgpu_file *ctx,
                                               struct drm_file *file, u32 id, u32 flags)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    struct gpgpu_userptr *range;
    struct gpgpu_fault_lease *lease;
    unsigned long irqflags;
    int ret = -ENOMEM;

    if (!gpu->replay || !gpgpu_userptr_supported(gpu))
        return ERR_PTR(-EOPNOTSUPP);
    if (current->mm != ctx->owner_mm)
        return ERR_PTR(-EXDEV);
    if ((flags & GPGPU_SUBMIT_PRIVATE) && !capable(CAP_SYS_ADMIN))
        return ERR_PTR(-EPERM);
    if ((flags & GPGPU_SUBMIT_PRIVATE) && !gpgpu_migrate_policy_enabled(gpu))
        return ERR_PTR(-EOPNOTSUPP);
    range = lookup(ctx, id);
    if (!range || READ_ONCE(range->dying))
        return ERR_PTR(-ENOENT);
    if ((flags & GPGPU_SUBMIT_PREFETCH_ON_START) &&
        range->bytes / PAGE_SIZE > GPGPU_PREFETCH_START_MAX_PAGES)
        return ERR_PTR(-E2BIG);
    if (down_trylock(&gpu->fault_slot))
        return ERR_PTR(-EBUSY);
    lease = kzalloc(sizeof(*lease), GFP_KERNEL);
    if (!lease)
        goto slot;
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
    if (!lease->pages || !lease->dma || !lease->writable)
        goto arrays;
    lease->image = gpgpu_vm_userptr(ctx, file, range->start, range->bytes, range->perms, NULL);
    if (IS_ERR(lease->image)) {
        ret = PTR_ERR(lease->image);
        goto arrays;
    }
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

/* 仅未发布回滚或 scheduler free_job 调用；硬件 fence 已终态，不持 submit/ring 锁。
 * 摘指针→排空 HMM→撤根 ACK→unmap/unpin→归还范围引用/名额；外部 done 在之后 signal。
 * 普通任务可能已切换 context，revoke 只销毁仍属于本 image 的根，不停止后续任务。
 */
void gpgpu_userptr_finish(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_userptr *range;
    struct gpgpu_accel *gpu;

    if (!lease)
        return;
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

/* remove 已停止设备并排空 fault_work，caller 持 lifetime 锁防 job 同时 free。
 * 只剥离异步任务的硬件租期，job/范围 kref 留给 scheduler。即使外部依赖永不
 * signal，也不妨碍解绑归还 pin/map/FQ；job 以后 run 只会得到 ENODEV 终态。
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

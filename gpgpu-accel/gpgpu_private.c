// SPDX-License-Identifier: GPL-2.0-only
/* 4B-0单页真实PRIVATE迁移实验：
 *   PRIVATE PFN仅用于CPU页表身份，数据唯一权威副本在共用drm_mm分配的VRAM槽。
 *   预留RAM页是回迁应急容量，不持有有效shadow；D2H完整覆盖后才交给CPU页表。
 *   CPU fault只用预分配资源和独立维护DMA，绝不等待被暂停job的完成fence。
 * 所有试验入口默认关闭且要求CAP_SYS_ADMIN，已有4A/BO接口语义保持不变。
 */
#include <linux/capability.h>
#include <linux/dma-mapping.h>
#include <linux/ioport.h>
#include <linux/memremap.h>
#include <linux/highmem.h>
#include "../gpgpu-kmd/gpgpu_hw.h"
#include "../include/hw/gpgpu_abi_v2.h"
#include <linux/migrate.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/module.h>
#include <linux/sched/mm.h>
#include <linux/delay.h>
#include <linux/userfaultfd_k.h>
#include <drm/drm_drv.h>
#include "gpgpu_private.h"
#include "../include/hw/gpgpu_abi_v4.h"
#include "../include/uapi/drm/gpgpu_accel.h"

static bool private_spike;
module_param(private_spike, bool, 0400);
MODULE_PARM_DESC(private_spike,
                 "4B-0单页PRIVATE真实迁移实验，须显式维护设备与DEVICE_PRIVATE内核；默认关闭");

#if IS_ENABLED(CONFIG_DEVICE_PRIVATE)
/* 请求 2 MiB；resource 分配器会按 SECTION 扩展，须记录实际值。 */
#define PRIVATE_METADATA_BYTES (2UL << 20)
#define PRIVATE_DRAIN_RETRIES 256U
struct gpgpu_private {
    struct gpgpu_accel *gpu;   /* 额外DRM引用保留allocator；不把BAR映射当作同寿命资源。 */
    struct dev_pagemap pgmap;
    struct resource *resource;   /* 独立元数据PFN区域，绝不是BAR2物理范围。 */
    struct drm_mm_node slot;   /* 与普通VRAM BO同一分配器，整个spike只保留4KiB。 */
    struct mutex txn;   /* 锁序mmap读锁→txn；持txn绝不重新申请mmap锁。 */
    struct page *page;   /* 唯一可分配PRIVATE页；其余pgmap PFN只作元数据费用。 */
    struct page *emergency;   /* 未交给MM的回迁目标，初始拥有一份alloc_page引用。 */
    struct mm_struct *owner;   /* 仅mmgrab保地址空间身份，不保活mm_users。 */
    u64 address;
    atomic_t resident;
    atomic64_t cpu_faults, h2d, d2h;
    unsigned inject;   /* 一次性诊断：1 map失败，2复制失败，3应急页分配失败。 */
    bool stopping, online, quarantine;
    atomic_t cleanup_once;   /* pending位不覆盖running状态，双路径排回收须额外幂等仲裁。 */
    struct work_struct cleanup;
};

/* 同一txn串行化所有维护寄存器。回调只传DMA API地址/VRAM offset，PRIVATE
 * PFN不会进入设备；同步4KiB命令读回DONE就是停止/可见性事实，不依赖IRQ或ring。 */
static int maintenance(struct gpgpu_private *p, struct page *page, bool to_device)
{
    struct gpgpu_accel *gpu = p->gpu;
    enum dma_data_direction direction = to_device ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
    dma_addr_t dma;
    u32 status;

    if (p->inject == 1) {
        p->inject = 0;
        return -ENOMEM;
    }
    dma = dma_map_page(&gpu->pdev->dev, page, 0, PAGE_SIZE, direction);
    if (dma_mapping_error(&gpu->pdev->dev, dma))
        return -EIO;
    writel(lower_32_bits(dma), gpu->bar0 + GPGPU_V4_REG_MAINT_DMA_LO);
    writel(upper_32_bits(dma), gpu->bar0 + GPGPU_V4_REG_MAINT_DMA_HI);
    writel(lower_32_bits(p->slot.start), gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_LO);
    writel(upper_32_bits(p->slot.start), gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_HI);
    writel(PAGE_SIZE, gpu->bar0 + GPGPU_V4_REG_MAINT_LENGTH);
    dma_wmb();
    if (p->inject == 2) {
        p->inject = 0;
        status = GPGPU_V4_MAINT_DMA_ERROR;
    } else {
        writel(to_device ? GPGPU_V4_MAINT_H2D : GPGPU_V4_MAINT_D2H,
               gpu->bar0 + GPGPU_V4_REG_MAINT_COMMAND);
        status = readl(gpu->bar0 + GPGPU_V4_REG_MAINT_STATUS);
    }
    /* streaming unmap先于提交CPU PTE：非一致性cache所有权也需遵守DMA API。 */
    dma_unmap_page(&gpu->pdev->dev, dma, PAGE_SIZE, direction);
    if (status != GPGPU_V4_MAINT_DONE)
        return -EIO;
    atomic64_add(PAGE_SIZE, to_device ? &p->h2d : &p->d2h);
    return 0;
}

/* MM持folio/页表锁时调用，不能取txn、不能释放pgmap或mmdrop，也不能睡眠。
 * 核心会在本回调返回之后put pgmap引用；最终memunmap_pages会等待它们归零。 */
static void private_folio_free(struct folio *folio)
{
    struct gpgpu_private *p = folio_zone_device_data(folio);

    atomic_set(&p->resident, 0);
    if (READ_ONCE(p->quarantine) && !atomic_cmpxchg(&p->cleanup_once, 0, 1))
        gpgpu_release_queue(&p->cleanup);
    module_put(THIS_MODULE);   /* 仅驻留页持有的module引用；quarantine另有保活。 */
}

/* txn已持有。成功时把应急页的alloc引用交给migration核心；失败时保留/取回
 * 一份引用，不能让仍驻留的VRAM页失去回迁保底。finalize始终由caller执行。 */
static int back_copy(struct gpgpu_private *p, unsigned long *src, unsigned long *dst)
{
    struct page *target;
    int ret;

    if (!(*src & MIGRATE_PFN_MIGRATE))
        return -EAGAIN;
    if (!p->emergency)
        return -ENOMEM;
    target = p->emergency;
    lock_page(target);
    ret = maintenance(p, target, false);
    if (ret) {
        unlock_page(target);
        return ret;
    }
    p->emergency = NULL;
    *dst = migrate_pfn(page_to_pfn(target)) | (*src & MIGRATE_PFN_WRITE);
    return 0;
}

/* 真正CPU普通load/store缺页入口：MM已持mmap锁，栈上单页数组无需GFP分配。
 * 不碰原用户VA，复制目标为预留系统页，避免递归触发自己正在处理的CPU fault。 */
static vm_fault_t private_to_ram(struct vm_fault *vmf)
{
    struct gpgpu_private *p = vmf->page->zone_device_data;
    unsigned long src = 0, dst = 0;
    struct migrate_vma args = { .vma = vmf->vma,
        .start = vmf->address & PAGE_MASK, .end = (vmf->address & PAGE_MASK) + PAGE_SIZE,
        .src = &src, .dst = &dst, .pgmap_owner = p,
        .flags = MIGRATE_VMA_SELECT_DEVICE_PRIVATE, .fault_page = vmf->page };
    struct page *returned = NULL;
    int ret;

    mutex_lock(&p->txn);
    if (!p->online) {
        mutex_unlock(&p->txn);
        return VM_FAULT_SIGBUS;
    }
    ret = migrate_vma_setup(&args);
    if (ret) {
        mutex_unlock(&p->txn);
        return VM_FAULT_SIGBUS;
    }
    if (!args.cpages) {   /* 另一CPU已回迁该PTE，返回重试，不把合法竞争变成SIGBUS。 */
        migrate_vma_finalize(&args);
        mutex_unlock(&p->txn);
        return 0;
    }
    ret = back_copy(p, &src, &dst);
    if (!ret) {
        migrate_vma_pages(&args);
        if (!(src & MIGRATE_PFN_MIGRATE)) {
            /* finalize会丢掉失败目标的分配引用，提前get才能归还应急池。 */
            returned = migrate_pfn_to_page(dst);
            get_page(returned);
            ret = -EAGAIN;
        } else {
            atomic64_inc(&p->cpu_faults);
        }
    }
    migrate_vma_finalize(&args);
    if (returned)
        p->emergency = returned;
    mutex_unlock(&p->txn);
    return ret ? VM_FAULT_SIGBUS : 0;
}

static const struct dev_pagemap_ops private_ops = {
    .folio_free = private_folio_free,
    .migrate_to_ram = private_to_ram,
};

/* 不通过用户VA回迁，因此可处理已close的file、fork别名和只剩CPU VMA的页。
 * migrate_device_range对锁竞争返回未选中；caller必须放txn让CPU fault推进后重试。 */
static int drain_locked(struct gpgpu_private *p)
{
    unsigned long src = 0, dst = 0;
    struct page *returned = NULL;
    int ret;

    if (!atomic_read(&p->resident))
        return 0;
    migrate_device_range(&src, page_to_pfn(p->page), 1);
    ret = back_copy(p, &src, &dst);
    if (!ret) {
        migrate_device_pages(&src, &dst, 1);
        if (!(src & MIGRATE_PFN_MIGRATE)) {
            returned = migrate_pfn_to_page(dst);
            get_page(returned);
            ret = -EAGAIN;
        }
    }
    migrate_device_finalize(&src, &dst, 1);
    if (returned)
        p->emergency = returned;
    return ret;
}

/* 只在无驻留页且已停止新操作后调用。memunmap_pages等待核心pgmap引用，
 * 顺序不能颠倒：先撤CPU PRIVATE PTE，再拆元数据，最后归还VRAM与DRM。 */
static void destroy_private(struct gpgpu_private *p)
{
    struct gpgpu_accel *gpu = p->gpu;

    memunmap_pages(&p->pgmap);
    release_mem_region(p->resource->start, resource_size(p->resource));
    mutex_lock(&gpu->memory_lock);
    drm_mm_remove_node(&p->slot);
    mutex_unlock(&gpu->memory_lock);
    if (p->emergency)
        __free_page(p->emergency);
    if (p->owner)
        mmdrop(p->owner);
    kfree(p);
    drm_dev_put(&gpu->drm);
}

/* 仅不可恢复的真实设备故障需要隔离：BAR已不可靠时CPU fault返回SIGBUS，
 * 保留pgmap/槽/模块到最后VMA引用消失；绝不提前free造成MM回调UAF。
 * 这是错误安全路径，不宣称故障硬件仍能无损回迁。正常解绑须完成真实D2H。 */
static void quarantine_cleanup(struct work_struct *work)
{
    struct gpgpu_private *p = container_of(work, struct gpgpu_private, cleanup);

    destroy_private(p);
    module_put(THIS_MODULE);   /* 私有页自身的引用已由folio_free放掉。 */
}

/* probe阶段调用：仅private_spike开启且设备具备MAINT能力时建立单页池，
 * 一次性预留VRAM槽/元数据PFN/应急页；失败按逆序释放，成功由fini回收。 */
int gpgpu_private_init(struct gpgpu_accel *gpu)
{
    struct gpgpu_private *p;
    void *mapped;
    int ret;

    if (!private_spike)
        return 0;
    if (!gpu->replay || PAGE_SIZE != GPGPU_V4_MAINT_MAX_BYTES ||
        !(readl(gpu->bar0 + GPGPU_REG_DEVICE_CAPS) & GPGPU_V4_CAP_MAINT))
        return -EOPNOTSUPP;
    p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p)
        return -ENOMEM;
    p->gpu = gpu;
    mutex_init(&p->txn);
    INIT_WORK(&p->cleanup, quarantine_cleanup);
    p->emergency = alloc_page(GFP_HIGHUSER_MOVABLE | __GFP_ZERO);
    if (!p->emergency) {
        ret = -ENOMEM;
        goto free;
    }
    mutex_lock(&gpu->memory_lock);
    ret = drm_mm_insert_node_generic(&gpu->vram_mm, &p->slot, PAGE_SIZE, PAGE_SIZE, 0,
                                     DRM_MM_INSERT_BEST);
    mutex_unlock(&gpu->memory_lock);
    if (ret)
        goto emergency;
    p->resource = request_free_mem_region(&iomem_resource, PRIVATE_METADATA_BYTES,
                                          "gpgpu-private-spike");
    if (IS_ERR(p->resource)) {
        ret = PTR_ERR(p->resource);
        goto slot;
    }
    p->pgmap.type = MEMORY_DEVICE_PRIVATE;
    p->pgmap.range.start = p->resource->start;
    p->pgmap.range.end = p->resource->end;
    p->pgmap.nr_range = 1;
    p->pgmap.ops = &private_ops;
    p->pgmap.owner = p;
    mapped = memremap_pages(&p->pgmap, NUMA_NO_NODE);
    if (IS_ERR(mapped)) {
        ret = PTR_ERR(mapped);
        goto resource;
    }
    p->page = pfn_to_page(p->resource->start >> PAGE_SHIFT);
    p->online = true;
    drm_dev_get(&gpu->drm);
    gpu->private = p;
    dev_info(&gpu->pdev->dev,
             "4B0: PRIVATE元数据=%llu KiB，struct page估算=%lu KiB，VRAM/应急RAM各4KiB\n",
             (u64)resource_size(p->resource) >> 10,
             (unsigned long)(resource_size(p->resource) / PAGE_SIZE) * sizeof(struct page) >> 10);
    return 0;
resource:
    release_mem_region(p->resource->start, resource_size(p->resource));
slot:
    mutex_lock(&gpu->memory_lock);
    drm_mm_remove_node(&p->slot);
    mutex_unlock(&gpu->memory_lock);
emergency:
    __free_page(p->emergency);
free:
    kfree(p);
    return ret;
}

/* 其他子系统查询用；online由init置true、stop/fini清false，READ_ONCE与之配对。 */
bool gpgpu_private_enabled(struct gpgpu_accel *gpu)
{
    return gpu->private && READ_ONCE(gpu->private->online);
}

/* full reset保护覆盖检查到实际清VRAM的整个区间，避免检查后又迁入的TOCTOU。 */
int gpgpu_private_reset_lock(struct gpgpu_accel *gpu)
{
    struct gpgpu_private *p = gpu->private;

    if (!p)
        return 0;
    mutex_lock(&p->txn);
    if (atomic_read(&p->resident) || p->stopping) {
        mutex_unlock(&p->txn);
        return -EBUSY;
    }
    return 0;
}

/* 与reset_lock配对；gpu->private可能已被fini清空。 */
void gpgpu_private_reset_unlock(struct gpgpu_accel *gpu)
{
    if (gpu->private)
        mutex_unlock(&gpu->private->txn);
}

/* unplug前调用：置stopping并D2H回迁所有驻留页，最多重试PRIVATE_DRAIN_RETRIES次；
 * 仍失败则关闭online并隔离，之后CPU fault只能得到SIGBUS。 */
void gpgpu_private_stop(struct gpgpu_accel *gpu)
{
    struct gpgpu_private *p = gpu->private;
    unsigned tries;

    if (!p)
        return;
    for (tries = 0; tries < PRIVATE_DRAIN_RETRIES; tries++) {
        mutex_lock(&p->txn);
        p->stopping = true;
        drain_locked(p);
        if (!atomic_read(&p->resident)) {
            p->online = false;
            mutex_unlock(&p->txn);
            return;
        }
        mutex_unlock(&p->txn);
        msleep(1);   /* 不持txn等CPU回调，mmap/folio锁竞争可继续推进。 */
    }
    mutex_lock(&p->txn);
    p->online = false;
    mutex_unlock(&p->txn);
    dev_err(&gpu->pdev->dev, "4B0: 正常回迁未完成，隔离PRIVATE元数据，后续CPU fault报告SIGBUS\n");
}

/* 设备remove后调用。无驻留页直接同步销毁；还有驻留页时挂独立work，由本函数
 * 或最后一个folio_free排入一次，确保MM回调返回、pgmap引用归零后才拆元数据。 */
void gpgpu_private_fini(struct gpgpu_accel *gpu)
{
    struct gpgpu_private *p = gpu->private;

    if (!p)
        return;
    gpu->private = NULL;   /* caller已unplug，新的ioctl/reset不会借用这个指针。 */
    if (atomic_read(&p->resident)) {
        __module_get(THIS_MODULE);
        WRITE_ONCE(p->quarantine, true);
        /* 与最后一个folio_free竞争，只允许一个路径排队，running时也不能再次排。 */
        if (!atomic_read(&p->resident) && !atomic_cmpxchg(&p->cleanup_once, 0, 1))
            gpgpu_release_queue(&p->cleanup);
        return;
    }
    destroy_private(p);
}

/* 只检查本次单页，拒绝UFFD/共享/文件/大页等未验证模式。CPU映射拥有读写
 * 权限才允许迁入，不能在实验入口悄悄改变应用的mprotect策略。 */
static int migrate_one(struct gpgpu_private *p, u64 address)
{
    struct vm_area_struct *vma;
    unsigned long src = 0, dst = 0;
    struct migrate_vma args = { .start = address, .end = address + PAGE_SIZE,
        .src = &src, .dst = &dst, .pgmap_owner = p, .flags = MIGRATE_VMA_SELECT_SYSTEM };
    struct page *source;
    int ret;

    vma = find_vma(current->mm, address);
    if (!vma || vma->vm_start > address || address + PAGE_SIZE > vma->vm_end)
        return -EFAULT;
    if (!vma_is_anonymous(vma) || userfaultfd_armed(vma) ||
        (vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_MIXEDMAP |
                          VM_HUGEPAGE | VM_HUGETLB)))
        return -EOPNOTSUPP;
    if ((vma->vm_flags & (VM_READ | VM_WRITE)) != (VM_READ | VM_WRITE))
        return -EACCES;
    args.vma = vma;
    ret = migrate_vma_setup(&args);
    if (ret)
        return ret;
    ret = -EBUSY;
    if (!(src & MIGRATE_PFN_MIGRATE))
        goto finalize;
    source = migrate_pfn_to_page(src);
    if (source && (PageCompound(source) || is_zone_device_page(source))) {
        ret = -EOPNOTSUPP;
        goto finalize;
    }
    if (!source) {
        clear_highpage(p->emergency);
        source = p->emergency;
    }
    ret = maintenance(p, source, true);
    if (ret)
        goto finalize;
    /* 从此处起目标页交给migration核心，失败也由finalize触发folio_free。
     * 新页初始locked，MM发布PRIVATE PTE后源系统页按内核规则释放，驱动不保留shadow。 */
    zone_device_page_init(p->page, &p->pgmap, 0);
    p->page->zone_device_data = p;
    __module_get(THIS_MODULE);
    atomic_set(&p->resident, 1);
    dst = migrate_pfn(page_to_pfn(p->page)) | (src & MIGRATE_PFN_WRITE);
    migrate_vma_pages(&args);
    ret = src & MIGRATE_PFN_MIGRATE ? 0 : -EBUSY;
    if (!ret) {
        /* 目标仍由migration核心锁住。保守dirty保证后续设备写入在回迁时
         * 通过folio_migrate_flags传给系统页，不能只依赖原CPU页曾写脏。
         * 尤其初始零页/未分配页也可能先在VRAM被设备改写。 */
        folio_mark_dirty(page_folio(p->page));
        if (p->owner)
            mmdrop(p->owner);
        p->owner = current->mm;
        mmgrab(p->owner);
        p->address = address;
    }
finalize:
    migrate_vma_finalize(&args);
    return ret;
}

/* 实验ioctl入口：要求CAP_SYS_ADMIN；MIGRATE/XOR32还须本file的owner_mm。
 * 五个op共用txn串行，MIGRATE在mmap/txn锁外预分配应急页，失败由unlock路径归还。 */
int gpgpu_private_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_private_spike *a = data;
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct gpgpu_private *p;
    struct page *reserve = NULL;
    int ret = 0, idx;
    bool mmap_locked = false;

    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;
    if ((a->op == GPGPU_PRIVATE_MIGRATE || a->op == GPGPU_PRIVATE_XOR32) &&
        current->mm != ((struct gpgpu_file *)file->driver_priv)->owner_mm)
        return -EXDEV;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->resident || a->cpu_faults || a->metadata_bytes ||
        a->op > GPGPU_PRIVATE_INJECT)
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    p = gpu->private;
    if (!p) {
        ret = -EOPNOTSUPP;
        goto exit;
    }
    if (a->op == GPGPU_PRIVATE_MIGRATE) {
        if (a->cpu_va < GPGPU_V2_GPUVA_MIN || a->cpu_va >= 0x80000000ULL ||
            !IS_ALIGNED(a->cpu_va, PAGE_SIZE) || a->word_offset || a->value) {
            ret = -EINVAL;
            goto exit;
        }
        /* 可回收分配在mmap/txn锁之外。已消费过应急页时，下一次迁入前必须补足。 */
        reserve = alloc_page(GFP_HIGHUSER_MOVABLE | __GFP_ZERO);
        if (!reserve) {
            ret = -ENOMEM;
            goto exit;
        }
        mmap_read_lock(current->mm);
        mmap_locked = true;
    }
    mutex_lock(&p->txn);
    if (p->stopping || !p->online) {
        ret = -ENODEV;
        goto unlock;
    }
    switch (a->op) {
    case GPGPU_PRIVATE_QUERY:
        if (a->cpu_va || a->value || a->word_offset)
            ret = -EINVAL;
        break;
    case GPGPU_PRIVATE_MIGRATE:
        if (atomic_read(&p->resident)) {
            ret = -EBUSY;
            break;
        }
        if (p->inject == 3) {
            p->inject = 0;
            ret = -ENOMEM;
            break;
        }
        if (!p->emergency) {
            p->emergency = reserve;
            reserve = NULL;
        }
        ret = migrate_one(p, a->cpu_va);
        break;
    case GPGPU_PRIVATE_XOR32:
        if (!atomic_read(&p->resident) || p->owner != current->mm || a->cpu_va != p->address) {
            ret = -EXDEV;
            break;
        }
        if (a->word_offset >= PAGE_SIZE || !IS_ALIGNED(a->word_offset, 4) || a->value > U32_MAX) {
            ret = -EINVAL;
            break;
        }
        writel(lower_32_bits(p->slot.start + a->word_offset),
               gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_LO);
        writel(upper_32_bits(p->slot.start + a->word_offset),
               gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_HI);
        writel(4, gpu->bar0 + GPGPU_V4_REG_MAINT_LENGTH);
        writel(a->value, gpu->bar0 + GPGPU_V4_REG_MAINT_VALUE);
        writel(GPGPU_V4_MAINT_XOR32, gpu->bar0 + GPGPU_V4_REG_MAINT_COMMAND);
        if (readl(gpu->bar0 + GPGPU_V4_REG_MAINT_STATUS) != GPGPU_V4_MAINT_DONE)
            ret = -EIO;
        break;
    case GPGPU_PRIVATE_RETURN:
        if (a->cpu_va || a->value || a->word_offset)
            ret = -EINVAL;
        else
            ret = drain_locked(p);
        break;
    case GPGPU_PRIVATE_INJECT:
        if (a->cpu_va || a->word_offset || a->value > 3)
            ret = -EINVAL;
        else
            p->inject = a->value;
        break;
    }
    a->resident = atomic_read(&p->resident);
    a->cpu_faults = atomic64_read(&p->cpu_faults);
    a->metadata_bytes = resource_size(p->resource);
unlock:
    mutex_unlock(&p->txn);
    if (mmap_locked)
        mmap_read_unlock(current->mm);
    if (reserve)
        __free_page(reserve);
exit:
    drm_dev_exit(idx);
    return ret;
}
#else
/* 未启用DEVICE_PRIVATE的旧内核照常构建；显式请求spike必须失败，不能伪装能力。 */
int gpgpu_private_init(struct gpgpu_accel *gpu)
{
    return private_spike ? -EOPNOTSUPP : 0;
}

void gpgpu_private_stop(struct gpgpu_accel *gpu)
{
}

void gpgpu_private_fini(struct gpgpu_accel *gpu)
{
}

bool gpgpu_private_enabled(struct gpgpu_accel *gpu)
{
    return false;
}

int gpgpu_private_reset_lock(struct gpgpu_accel *gpu)
{
    return 0;
}

void gpgpu_private_reset_unlock(struct gpgpu_accel *gpu)
{
}

int gpgpu_private_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    return -EOPNOTSUPP;
}
#endif

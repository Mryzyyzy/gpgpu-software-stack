// SPDX-License-Identifier: GPL-2.0-only
/*
 * 4B-1/2：有界、多页、真正DEVICE_PRIVATE迁移。
 *
 * 三个身份必须分开：CPU VA授权、PRIVATE PFN的MM身份、VRAM槽的数据地址。
 * PFN不交给设备；页的唯一权威数据在迁移提交点前后分别属于RAM和VRAM。
 * 不保留有效RAM shadow。应急RAM仅保证每个接纳页有一个回迁目标。
 *
 * 简单策略：默认8MiB配额，一次64页，预留同量VRAM/应急RAM，单迁移事务锁。
 * 这是容量保留而非LRU：普通BO与本池从同一drm_mm取空间，不能重复分配。
 * 池内bitmap分配槽，PFN直接索引页记录，哈希按(mm,VA)查授权/代次。
 * 4B-0保持独立；本轮不把诊断XOR称为SIMT直接访问PRIVATE GPU PTE。
 */
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/hashtable.h>
#include <linux/highmem.h>
#include <linux/ioport.h>
#include <linux/memremap.h>
#include <linux/migrate.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/sched/mm.h>
#include <linux/userfaultfd_k.h>
#include <drm/drm_drv.h>
#include "gpgpu_migrate.h"
#include "gpgpu_private.h"
#include "../gpgpu-kmd/gpgpu_hw.h"
#include "../include/hw/gpgpu_abi_v2.h"
#include "../include/hw/gpgpu_abi_v4.h"
#include "../include/uapi/drm/gpgpu_accel.h"

static bool private_migrate;
module_param(private_migrate, bool, 0400);
MODULE_PARM_DESC(private_migrate, "4B-1/2真实批量迁移，默认关闭，与private_spike互斥");
static unsigned migration_pages = 2048;
module_param(migration_pages, uint, 0400);
MODULE_PARM_DESC(migration_pages, "PRIVATE池页数，1..2048；同量VRAM与回迁RAM保底");

#if IS_ENABLED(CONFIG_DEVICE_PRIVATE)
#define MIGRATION_MAX_SLOTS 2048U
#define MIGRATION_METADATA_BYTES (2UL << 20)
#define MIGRATION_DRAIN_RETRIES 256U

struct gpgpu_migration;
struct migration_page {
    struct gpgpu_migration *pool;
    struct page *page;              /* PRIVATE页，无CPU可访问数据。 */
    struct page *emergency;         /* NULL表示上次已交给MM，重用前必须补足。 */
    struct mm_struct *mm;           /* 仅mmgrab保身份，不能阻止进程退出。 */
    unsigned long va;
    struct hlist_node hash;
    u64 generation;                 /* 每次接纳分配新代次，旧XOR不能碰复用槽。 */
    unsigned index;
    atomic_t state;                 /* MM最后归还不取mutex，发布CPU状态后释放bitmap。 */
};

struct gpgpu_migration {
    struct gpgpu_accel *gpu;        /* 持额外DRM引用，allocator比file活得久。 */
    struct dev_pagemap pgmap;
    struct resource *resource;
    struct drm_mm_node vram;        /* 一次保留配额，所有BO共用同一allocator。 */
    struct mutex gate;             /* mmap读锁→gate→memory_lock；gate内不分配RAM。 */
    struct migration_page *slots;
    DECLARE_BITMAP(busy, MIGRATION_MAX_SLOTS);
    DECLARE_HASHTABLE(owners, 8);
    unsigned n;
    atomic_t resident;
    atomic64_t generation, h2d, d2h;
    unsigned inject, inject_index;
    struct page *test_pin;         /* root真实FOLL_PIN诊断，stop必须先归还。 */
    bool stopping, online, quarantine;
    atomic_t cleanup_once;
    struct work_struct cleanup;
};

/* 只有ioctl准备阶段动态分配，MM回调仅栈上一页数组；每批最多64页。
 * old_mm在释放mmap/gate之后mmdrop，避免在迁移/folio上下文销毁旧mm。 */
struct migration_batch {
    unsigned long src[GPGPU_MIGRATE_MAX_PAGES], dst[GPGPU_MIGRATE_MAX_PAGES];
    struct migration_page *target[GPGPU_MIGRATE_MAX_PAGES];
    struct migration_page *identity[GPGPU_MIGRATE_MAX_PAGES]; /* 实际PTE隔离结果，不信缓存VA。 */
    struct mm_struct *old_mm[GPGPU_MIGRATE_MAX_PAGES];
    struct page *returned[GPGPU_MIGRATE_MAX_PAGES];
    struct drm_gpgpu_migrate_page result[GPGPU_MIGRATE_MAX_PAGES];
};

static unsigned long owner_key(struct mm_struct *mm, unsigned long va)
{
    return (unsigned long)mm ^ (va >> PAGE_SHIFT);
}

/* gate保护哈希；folio_free只改状态/bitmap，不删节点，不睡眠。CPU态旧记录可供
 * INSPECT报告最后代次，直到这个槽被下一次接纳覆盖；不泄露其他mm的记录。 */
static struct migration_page *lookup(struct gpgpu_migration *p, unsigned long va)
{
    struct migration_page *r;

    hash_for_each_possible(p->owners, r, hash, owner_key(current->mm, va))
        if (r->mm == current->mm && r->va == va)
            return r;
    return NULL;
}

static struct migration_page *from_page(struct gpgpu_migration *p, struct page *page)
{
    unsigned long index;

    if (!page || !is_device_private_page(page) || page_pgmap(page) != &p->pgmap)
        return NULL;
    index = page_to_pfn(page) - (p->resource->start >> PAGE_SHIFT);
    return index < p->n ? &p->slots[index] : NULL;
}

/* gate内串行化维护寄存器；direction是SYSTEM端的DMA方向，与VRAM端offset不同。
 * 同步命令读回成功才unmap/提交PTE。BAD_DMA确实发到设备，普通COPY注入则不发。
 */
static int migration_copy_page(struct migration_page *r, struct page *ram, bool to_vram,
                     unsigned injection)
{
    struct gpgpu_migration *p = r->pool;
    struct gpgpu_accel *gpu = p->gpu;
    enum dma_data_direction dir = to_vram ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
    dma_addr_t dma, bus;
    u64 offset = p->vram.start + (u64)r->index * PAGE_SIZE;
    u32 status;

    if (injection == GPGPU_MIGRATE_FAIL_MAP)
        return -ENOMEM;
    dma = dma_map_page(&gpu->pdev->dev, ram, 0, PAGE_SIZE, dir);
    if (dma_mapping_error(&gpu->pdev->dev, dma))
        return -EIO;
    bus = injection == GPGPU_MIGRATE_BAD_DMA ? DMA_BIT_MASK(64) - PAGE_SIZE + 1 : dma;
    writel(lower_32_bits(bus), gpu->bar0 + GPGPU_V4_REG_MAINT_DMA_LO);
    writel(upper_32_bits(bus), gpu->bar0 + GPGPU_V4_REG_MAINT_DMA_HI);
    writel(lower_32_bits(offset), gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_LO);
    writel(upper_32_bits(offset), gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_HI);
    writel(PAGE_SIZE, gpu->bar0 + GPGPU_V4_REG_MAINT_LENGTH);
    dma_wmb();
    if (injection == GPGPU_MIGRATE_FAIL_COPY) {
        status = GPGPU_V4_MAINT_DMA_ERROR;
    } else {
        writel(to_vram ? GPGPU_V4_MAINT_H2D : GPGPU_V4_MAINT_D2H,
               gpu->bar0 + GPGPU_V4_REG_MAINT_COMMAND);
        status = readl(gpu->bar0 + GPGPU_V4_REG_MAINT_STATUS);
    }
    dma_unmap_page(&gpu->pdev->dev, dma, PAGE_SIZE, dir);
    if (status != GPGPU_V4_MAINT_DONE)
        return -EIO;
    /* 这里统计真实成功复制字节；后续MM提交失败也不把已发生DMA抹掉。 */
    atomic64_add(PAGE_SIZE, to_vram ? &p->h2d : &p->d2h);
    return 0;
}

static void page_free(struct folio *folio)
{
    struct migration_page *r = folio_zone_device_data(folio);
    struct gpgpu_migration *p = r->pool;

    /* MM已经清mapping，回调后只put pgmap引用，不再改folio。先写最终状态、
     * 计数，再release bitmap；新接纳看到空槽时旧回调不再访问这个record。
     * 不在MM/folio锁内取gate、释放mm、归还drm_mm或拆pgmap。 */
    atomic_set(&r->state, GPGPU_PAGE_CPU);
    atomic_dec(&p->resident);
    clear_bit_unlock(r->index, p->busy);
    if (READ_ONCE(p->quarantine) && !atomic_read(&p->resident) &&
        !atomic_cmpxchg(&p->cleanup_once, 0, 1))
        gpgpu_release_queue(&p->cleanup);
    module_put(THIS_MODULE);
}

/* gate与源folio锁已持有。只有D2H成功才把应急页交给MM；失败保持VRAM权威。
 * 失败的目标提交由finish_return在finalize前get，防止丢掉保底引用。 */
static int prepare_return(struct gpgpu_migration *p, unsigned long src,
                          unsigned long *dst, unsigned injection)
{
    struct migration_page *r = from_page(p, migrate_pfn_to_page(src));
    int ret;

    if (!(src & MIGRATE_PFN_MIGRATE) || !r)
        return -EBUSY;
    if (!r->emergency)
        return -ENOMEM;
    atomic_set(&r->state, GPGPU_PAGE_TO_CPU);
    lock_page(r->emergency);
    ret = migration_copy_page(r, r->emergency, false, injection);
    if (ret) {
        unlock_page(r->emergency);
        atomic_set(&r->state, GPGPU_PAGE_GPU);
        return ret;
    }
    *dst = migrate_pfn(page_to_pfn(r->emergency)) | (src & MIGRATE_PFN_WRITE);
    r->emergency = NULL;
    return 0;
}

static vm_fault_t to_ram(struct vm_fault *vmf)
{
    struct migration_page *r = vmf->page->zone_device_data;
    struct gpgpu_migration *p = r->pool;
    unsigned long src = 0, dst = 0;
    struct page *returned = NULL;
    struct migrate_vma args = {
        .vma = vmf->vma, .start = vmf->address & PAGE_MASK,
        .end = (vmf->address & PAGE_MASK) + PAGE_SIZE, .src = &src, .dst = &dst,
        .flags = MIGRATE_VMA_SELECT_DEVICE_PRIVATE, .pgmap_owner = p->gpu,
        .fault_page = vmf->page,
    };
    int ret;

    /* MM持mmap/源folio约束；只用栈数组、专属应急目标和独立维护通道。
     * 不解引用用户VA、不GFP分配、不等待原GPU任务fence。 */
    mutex_lock(&p->gate);
    if (!p->online) { ret = -ENODEV; goto unlock; }
    ret = migrate_vma_setup(&args);
    if (ret)
        goto unlock;
    if (!args.cpages) { ret = 0; goto finalize; } /* 另一CPU已经回迁，允许重试。 */
    ret = prepare_return(p, src, &dst, 0);
    if (!ret) {
        migrate_vma_pages(&args);
        if (!(src & MIGRATE_PFN_MIGRATE)) {
            returned = migrate_pfn_to_page(dst);
            get_page(returned);
            atomic_set(&r->state, GPGPU_PAGE_GPU);
            ret = -EBUSY;
        }
    }
finalize:
    migrate_vma_finalize(&args);
    if (returned)
        r->emergency = returned;
unlock:
    mutex_unlock(&p->gate);
    return ret ? VM_FAULT_SIGBUS : 0;
}

static const struct dev_pagemap_ops migration_ops = {
    .folio_free = page_free,
    .migrate_to_ram = to_ram,
};

/* 下次接纳前补足已消费的应急容量。分配必须在mmap/gate之外，否则内存回收
 * 触发notifier或CPU回迁可能重新进入gate。并发补充的多余候选直接归还。 */
static void replenish(struct gpgpu_migration *p)
{
    unsigned i;

    for (i = 0; i < p->n; i++) {
        struct page *candidate;
        if (READ_ONCE(p->slots[i].emergency))
            continue;
        candidate = alloc_page(GFP_HIGHUSER_MOVABLE | __GFP_ZERO);
        if (!candidate)
            break;
        mutex_lock(&p->gate);
        if (!p->slots[i].emergency) {
            p->slots[i].emergency = candidate;
            candidate = NULL;
        }
        mutex_unlock(&p->gate);
        if (candidate)
            __free_page(candidate);
    }
}

static unsigned injection_for(struct gpgpu_migration *p, unsigned index)
{
    unsigned result = 0;
    if (p->inject && p->inject_index == index) {
        result = p->inject;
        p->inject = 0;
    }
    return result;
}

/* gate内选择有回迁保证的空槽；不依赖用户提供的地址分配VRAM。不完整池可以
 * 部分成功，找不到容量就留下SYSTEM；不能占了槽却透支回迁保障。 */
static struct migration_page *allocate_slot(struct gpgpu_migration *p)
{
    unsigned i;
    for_each_clear_bit(i, p->busy, p->n)
        if (p->slots[i].emergency)
            return &p->slots[i];
    return NULL;
}

static bool supported_vma(struct vm_area_struct *vma)
{
    return vma && vma_is_anonymous(vma) && !userfaultfd_armed(vma) &&
        !(vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_MIXEDMAP |
                           VM_HUGEPAGE | VM_HUGETLB));
}

/* 哈希只是身份索引，不是CPU PTE的事实。mremap可移动PRIVATE PTE、旧VA可被
 * 新匿名页复用而原folio仍驻留。诊断写也要用MM隔离窗口核对实际源PFN；
 * 不能仅凭缓存(mm,VA,generation)去修改另一个地址下的数据。
 * caller持mmap读锁与gate；setup通知其他SYSTEM别名照常撤销，本函数不分配目标。
 */
static int xor_owned(struct gpgpu_migration *p, struct migration_page *r,
                     struct vm_area_struct *vma, unsigned long va,
                     struct drm_gpgpu_migrate *request)
{
    unsigned long src = 0, dst = 0;
    struct migrate_vma args = {
        .vma = vma, .start = va, .end = va + PAGE_SIZE,
        .src = &src, .dst = &dst, .flags = MIGRATE_VMA_SELECT_DEVICE_PRIVATE,
        .pgmap_owner = p->gpu,
    };
    u64 offset;
    int ret;

    if (!r || request->generation != r->generation) return -ESTALE;
    if (atomic_read(&r->state) != GPGPU_PAGE_GPU) return -EBUSY;
    /* VMA可写不等于已经完成COW。隔离后mapcount会暂时降为0，因此先检查
     * 独占事实；mmap读锁阻止本mm并发fork，再由MM隔离源页和核对源PTE。 */
    if (!(vma->vm_flags & VM_WRITE) || !PageAnonExclusive(r->page) ||
        folio_mapcount(page_folio(r->page)) != 1) return -EACCES;
    ret = migrate_vma_setup(&args);
    if (ret) return ret;
    if (migrate_pfn_to_page(src) != r->page) ret = -ESTALE;
    else if (!(src & MIGRATE_PFN_MIGRATE)) ret = -EBUSY;
    else if (!(src & MIGRATE_PFN_WRITE)) ret = -EACCES;
    else {
        offset = p->vram.start + (u64)r->index * PAGE_SIZE + request->word_offset;
        writel(lower_32_bits(offset), p->gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_LO);
        writel(upper_32_bits(offset), p->gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_HI);
        writel(4, p->gpu->bar0 + GPGPU_V4_REG_MAINT_LENGTH);
        writel(request->value, p->gpu->bar0 + GPGPU_V4_REG_MAINT_VALUE);
        writel(GPGPU_V4_MAINT_XOR32, p->gpu->bar0 + GPGPU_V4_REG_MAINT_COMMAND);
        if (readl(p->gpu->bar0 + GPGPU_V4_REG_MAINT_STATUS) != GPGPU_V4_MAINT_DONE) ret = -EIO;
    }
    /* dst为空，三阶段只隔离/核验/还原原PRIVATE页，不改域、槽或generation。 */
    migrate_vma_pages(&args);
    migrate_vma_finalize(&args);
    return ret;
}

/* 每个连续VMA片段是真正的migrate_vma三阶段批次，而非循环单页ioctl。
 * MM按逐页标志决定部分成功，驱动也逐页记录，最后无条件finalize。
 * gate不是4A notifier的lease_lock；setup可以调用notifier，回调照常撤销所有
 * 重叠SYSTEM租期。没有“owner是自己就跳过整个mm”的危险捷径。 */
static void migrate_chunk(struct gpgpu_migration *p, struct migration_batch *b,
                          struct vm_area_struct *vma, unsigned long va,
                          unsigned first, unsigned n, unsigned op)
{
    bool to_vram = op == GPGPU_MIGRATE_TO_VRAM;
    bool inspect = op == GPGPU_MIGRATE_INSPECT;
    struct migrate_vma args = {
        .vma = vma, .start = va, .end = va + (u64)n * PAGE_SIZE,
        .src = b->src, .dst = b->dst, .pgmap_owner = p->gpu,
        /* 同时选两种backing才能判断幂等成功。只查缓存VA会在mremap后误把
         * 新RAM（甚至被pin而无法隔离的RAM）当作原来的PRIVATE驻留页。 */
        .flags = MIGRATE_VMA_SELECT_SYSTEM | MIGRATE_VMA_SELECT_DEVICE_PRIVATE,
    };
    unsigned i;
    int ret;

    memset(b->dst, 0, sizeof(b->dst));
    memset(b->target, 0, sizeof(b->target));
    memset(b->returned, 0, sizeof(b->returned));
    ret = migrate_vma_setup(&args);
    if (ret) {
        for (i = 0; i < n; i++) b->result[first+i].status = ret;
        return;
    }
    for (i = 0; i < n; i++) {
        struct drm_gpgpu_migrate_page *out = &b->result[first+i];
        struct migration_page *r;
        struct page *source = migrate_pfn_to_page(b->src[i]);
        unsigned injection = injection_for(p, first+i);
        unsigned long address = va + (u64)i * PAGE_SIZE;

        out->status = -EBUSY;
        if (!(b->src[i] & MIGRATE_PFN_MIGRATE))
            continue;
        r = from_page(p, source);
        b->identity[first+i] = r;
        out->state = r ? GPGPU_PAGE_GPU : GPGPU_PAGE_CPU;
        /* INSPECT也根据真实隔离结果；没有目标页，finalize原样还原CPU PTE。
         * 到目标域的幂等操作不复制、不改代次，也不分配第二个槽。 */
        if (inspect || (to_vram && r) || (!to_vram && !r)) {
            out->status = 0;
            continue;
        }
        if (!to_vram) {
            b->target[i] = r;
            out->status = prepare_return(p, b->src[i], &b->dst[i], injection);
            continue;
        }
        if (source && (PageCompound(source) || is_zone_device_page(source))) {
            out->status = -EOPNOTSUPP;
            continue;
        }
        r = allocate_slot(p);
        if (!r || injection == GPGPU_MIGRATE_FAIL_RESERVE) {
            out->status = -ENOSPC;
            continue;
        }
        atomic_set(&r->state, GPGPU_PAGE_TO_GPU);
        if (!source) { clear_highpage(r->emergency); source = r->emergency; }
        out->status = migration_copy_page(r, source, true, injection);
        if (out->status) { atomic_set(&r->state, GPGPU_PAGE_CPU); continue; }
        /* 复制完整页成功才初始化PRIVATE目标，并把释放责任交给MM核心。
         * 先记录身份/引用，再zone_device_page_init；失败finalize也会调用page_free。 */
        if (!hlist_unhashed(&r->hash)) hash_del(&r->hash);
        b->old_mm[first+i] = r->mm;
        r->mm = current->mm; mmgrab(r->mm);
        r->va = address;
        r->generation = atomic64_inc_return(&p->generation);
        hash_add(p->owners, &r->hash, owner_key(r->mm, address));
        set_bit(r->index, p->busy);
        atomic_inc(&p->resident);
        __module_get(THIS_MODULE);
        zone_device_page_init(r->page, &p->pgmap, 0);
        r->page->zone_device_data = r;
        b->dst[i] = migrate_pfn(page_to_pfn(r->page)) | (b->src[i] & MIGRATE_PFN_WRITE);
        b->target[i] = r;
        b->identity[first+i] = r;
        /* 只制造元数据提交拒绝，不丢目标引用；finalize将释放未提交目标。 */
        if (injection == GPGPU_MIGRATE_FAIL_COMMIT) b->src[i] &= ~MIGRATE_PFN_MIGRATE;
    }
    migrate_vma_pages(&args);
    for (i = 0; i < n; i++) {
        struct migration_page *r = b->target[i];
        struct drm_gpgpu_migrate_page *out = &b->result[first+i];
        if (!b->dst[i])
            continue;
        if (!(b->src[i] & MIGRATE_PFN_MIGRATE)) {
            out->status = -EBUSY;
            if (!to_vram) {
                b->returned[i] = migrate_pfn_to_page(b->dst[i]);
                get_page(b->returned[i]);
                atomic_set(&r->state, GPGPU_PAGE_GPU);
            }
        } else if (to_vram) {
            /* 不依赖原页是否被CPU写脏；设备将来可写，回迁必须保留dirty事实。 */
            folio_mark_dirty(page_folio(r->page));
            atomic_set(&r->state, GPGPU_PAGE_GPU);
        }
    }
    migrate_vma_finalize(&args);
    for (i = 0; i < n; i++)
        if (b->returned[i]) b->target[i]->emergency = b->returned[i];
}

/* stop按PRIVATE PFN而不是file枚举，能处理close、fork别名以及mm已退出的页。
 * 预留目标无需GFP；源folio锁竞争时跳过，caller释放gate后有界重试。 */
static void drain(struct gpgpu_migration *p)
{
    unsigned i;
    for (i = 0; i < p->n; i++) {
        unsigned long src = 0, dst = 0;
        struct page *returned = NULL;
        if (!test_bit(i, p->busy)) continue;
        migrate_device_range(&src, page_to_pfn(p->slots[i].page), 1);
        if (!prepare_return(p, src, &dst, 0)) {
            migrate_device_pages(&src, &dst, 1);
            if (!(src & MIGRATE_PFN_MIGRATE)) {
                returned = migrate_pfn_to_page(dst); get_page(returned);
                atomic_set(&p->slots[i].state, GPGPU_PAGE_GPU);
            }
        }
        migrate_device_finalize(&src, &dst, 1);
        if (returned) p->slots[i].emergency = returned;
    }
}

static void destroy(struct gpgpu_migration *p)
{
    struct gpgpu_accel *gpu = p->gpu;
    unsigned i;

    /* 先等MM核心在folio_free之后归还pgmap引用，再释放回调使用的slots。 */
    memunmap_pages(&p->pgmap);
    release_mem_region(p->resource->start, resource_size(p->resource));
    mutex_lock(&gpu->memory_lock);
    drm_mm_remove_node(&p->vram);
    mutex_unlock(&gpu->memory_lock);
    for (i = 0; i < p->n; i++) {
        if (p->slots[i].emergency) __free_page(p->slots[i].emergency);
        if (p->slots[i].mm) mmdrop(p->slots[i].mm);
    }
    kvfree(p->slots);
    kfree(p);
    drm_dev_put(&gpu->drm);
}

static void cleanup(struct work_struct *work)
{
    struct gpgpu_migration *p = container_of(work, struct gpgpu_migration, cleanup);
    destroy(p);
    module_put(THIS_MODULE); /* quarantine额外持有，与驻留folio引用分开。 */
}

int gpgpu_migrate_init(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p;
    unsigned i;
    void *mapped;
    int ret;

    if (!private_migrate) return 0;
    if (!migration_pages || migration_pages > MIGRATION_MAX_SLOTS) return -EINVAL;
    if (gpgpu_private_enabled(gpu)) return -EINVAL;
    if (!gpu->replay || PAGE_SIZE != GPGPU_V4_MAINT_MAX_BYTES ||
        !(readl(gpu->bar0 + GPGPU_REG_DEVICE_CAPS) & GPGPU_V4_CAP_MAINT)) return -EOPNOTSUPP;
    p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p) return -ENOMEM;
    p->gpu = gpu; p->n = migration_pages;
    mutex_init(&p->gate);
    hash_init(p->owners);
    INIT_WORK(&p->cleanup, cleanup);
    p->slots = kvcalloc(p->n, sizeof(*p->slots), GFP_KERNEL);
    if (!p->slots) { ret = -ENOMEM; goto free; }
    for (i = 0; i < p->n; i++) {
        p->slots[i].pool = p; p->slots[i].index = i;
        p->slots[i].emergency = alloc_page(GFP_HIGHUSER_MOVABLE | __GFP_ZERO);
        if (!p->slots[i].emergency) { ret = -ENOMEM; goto slots; }
    }
    mutex_lock(&gpu->memory_lock);
    ret = drm_mm_insert_node_generic(&gpu->vram_mm, &p->vram, (u64)p->n * PAGE_SIZE,
                                     PAGE_SIZE, 0, DRM_MM_INSERT_BEST);
    mutex_unlock(&gpu->memory_lock);
    if (ret) goto slots;
    p->resource = request_free_mem_region(&iomem_resource, MIGRATION_METADATA_BYTES, "gpgpu-migration");
    if (IS_ERR(p->resource)) { ret = PTR_ERR(p->resource); goto vram; }
    p->pgmap.type = MEMORY_DEVICE_PRIVATE;
    p->pgmap.range.start = p->resource->start; p->pgmap.range.end = p->resource->end;
    p->pgmap.nr_range = 1; p->pgmap.ops = &migration_ops; p->pgmap.owner = gpu;
    mapped = memremap_pages(&p->pgmap, NUMA_NO_NODE);
    if (IS_ERR(mapped)) { ret = PTR_ERR(mapped); goto resource; }
    for (i = 0; i < p->n; i++) p->slots[i].page = pfn_to_page((p->resource->start >> PAGE_SHIFT) + i);
    drm_dev_get(&gpu->drm);
    p->online = true; gpu->migration = p;
    dev_info(&gpu->pdev->dev, "4B12: quota=%u KiB，回迁RAM=%u KiB，PFN身份=%llu KiB\n",
             p->n * 4, p->n * 4, (u64)resource_size(p->resource) >> 10);
    return 0;
resource:
    release_mem_region(p->resource->start, resource_size(p->resource));
vram:
    mutex_lock(&gpu->memory_lock); drm_mm_remove_node(&p->vram); mutex_unlock(&gpu->memory_lock);
slots:
    for (i = 0; i < p->n; i++) if (p->slots[i].emergency) __free_page(p->slots[i].emergency);
    kvfree(p->slots);
free:
    kfree(p);
    return ret;
}

bool gpgpu_migrate_enabled(struct gpgpu_accel *gpu)
{
    return gpu->migration && READ_ONCE(gpu->migration->online);
}

int gpgpu_migrate_reset_lock(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p = gpu->migration;
    if (!p) return 0;
    mutex_lock(&p->gate);
    if (atomic_read(&p->resident) || p->stopping) { mutex_unlock(&p->gate); return -EBUSY; }
    return 0;
}

void gpgpu_migrate_reset_unlock(struct gpgpu_accel *gpu)
{
    if (gpu->migration) mutex_unlock(&gpu->migration->gate);
}

void gpgpu_migrate_stop(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p = gpu->migration;
    unsigned retry;
    if (!p) return;
    for (retry = 0; retry < MIGRATION_DRAIN_RETRIES; retry++) {
        mutex_lock(&p->gate);
        p->stopping = true;
        if (p->test_pin) { unpin_user_page(p->test_pin); p->test_pin = NULL; }
        drain(p);
        if (!atomic_read(&p->resident)) {
            p->online = false; mutex_unlock(&p->gate); return;
        }
        mutex_unlock(&p->gate);
        msleep(1);
    }
    mutex_lock(&p->gate); p->online = false; mutex_unlock(&p->gate);
    dev_err(&gpu->pdev->dev, "4B12: 回迁失败，隔离PRIVATE资源，CPU访问报告SIGBUS\n");
}

void gpgpu_migrate_fini(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p = gpu->migration;
    if (!p) return;
    gpu->migration = NULL;
    if (atomic_read(&p->resident)) {
        __module_get(THIS_MODULE);
        WRITE_ONCE(p->quarantine, true);
        if (!atomic_read(&p->resident) && !atomic_cmpxchg(&p->cleanup_once, 0, 1))
            gpgpu_release_queue(&p->cleanup);
        return;
    }
    destroy(p);
}

/* 固定结构先完整预检，页级错误另在result返回。results不能覆盖被迁移的源区间；
 * copyout失败可能已有迁移副作用，调用者应INSPECT或普通CPU访问恢复，不能重放XOR。 */
int gpgpu_migrate_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_migrate *a = data;
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct gpgpu_migration *p;
    struct migration_batch *b = NULL;
    struct page *pin = NULL;
    unsigned i;
    int ret = 0, idx;
    bool range_op, mm_locked = false;

    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION || a->flags || a->reserved ||
        a->op > GPGPU_MIGRATE_UNPIN || a->migrated || a->resident || a->quota_bytes ||
        a->emergency_bytes || a->h2d_bytes || a->d2h_bytes || a->owner_notifications) return -EINVAL;
    if (current->mm != ((struct gpgpu_file *)file->driver_priv)->owner_mm) return -EXDEV;
    range_op = a->op >= GPGPU_MIGRATE_TO_VRAM && a->op <= GPGPU_MIGRATE_XOR32;
    if (range_op || a->op == GPGPU_MIGRATE_PIN) {
        if (!a->count || a->count > GPGPU_MIGRATE_MAX_PAGES || !IS_ALIGNED(a->cpu_va, PAGE_SIZE) ||
            a->cpu_va < GPGPU_V2_GPUVA_MIN || a->cpu_va >= 0x80000000ULL ||
            a->cpu_va + (u64)a->count * PAGE_SIZE > 0x80000000ULL) return -EINVAL;
    } else if (a->cpu_va || a->count) return -EINVAL;
    if (a->op != GPGPU_MIGRATE_XOR32 && a->generation) return -EINVAL;
    if (a->op == GPGPU_MIGRATE_XOR32) {
        if (a->count != 1 || !a->generation || !IS_ALIGNED(a->word_offset, 4) || a->word_offset >= PAGE_SIZE)
            return -EINVAL;
    } else if (a->op == GPGPU_MIGRATE_INJECT) {
        if (a->word_offset >= GPGPU_MIGRATE_MAX_PAGES || a->value > GPGPU_MIGRATE_FAIL_COMMIT) return -EINVAL;
    } else if (a->word_offset || a->value) return -EINVAL;
    if (range_op) {
        u64 end = a->results_ptr + (u64)a->count * sizeof(b->result[0]);
        if (!a->results_ptr || end < a->results_ptr ||
            (a->results_ptr < a->cpu_va + (u64)a->count * PAGE_SIZE && end > a->cpu_va)) return -EINVAL;
        if (fault_in_writeable(u64_to_user_ptr(a->results_ptr), end - a->results_ptr)) return -EFAULT;
        b = kzalloc(sizeof(*b), GFP_KERNEL);
        if (!b) return -ENOMEM;
    } else if (a->results_ptr) return -EINVAL;
    if (a->op == GPGPU_MIGRATE_PIN) {
        if (a->count != 1) { ret = -EINVAL; goto free; }
        ret = pin_user_pages_fast(a->cpu_va, 1, FOLL_WRITE, &pin);
        if (ret != 1) { ret = ret < 0 ? ret : -EFAULT; pin = NULL; goto free; }
        ret = 0;
    }
    if (!drm_dev_enter(drm, &idx)) { ret = -ENODEV; goto free; }
    p = gpu->migration;
    if (!p) { ret = -EOPNOTSUPP; goto exit; }
    if (a->op == GPGPU_MIGRATE_TO_VRAM) replenish(p);
    if (range_op) { mmap_read_lock(current->mm); mm_locked = true; }
    mutex_lock(&p->gate);
    if (p->stopping || !p->online) { ret = -ENODEV; goto unlock; }
    if (a->op == GPGPU_MIGRATE_INJECT) {
        p->inject = a->value; p->inject_index = a->word_offset;
    } else if (a->op == GPGPU_MIGRATE_PIN) {
        if (p->test_pin) ret = -EBUSY;
        else { p->test_pin = pin; pin = NULL; }
    } else if (a->op == GPGPU_MIGRATE_UNPIN) {
        pin = p->test_pin; p->test_pin = NULL;
    } else if (range_op) {
        for (i = 0; i < a->count; i++) b->result[i].state = GPGPU_PAGE_UNRESOLVED;
        for (i = 0; i < a->count; ) {
            unsigned long va = a->cpu_va + (u64)i * PAGE_SIZE;
            struct vm_area_struct *vma = find_vma(current->mm, va);
            struct migration_page *r = lookup(p, va);
            unsigned n;
            if (!vma || va < vma->vm_start) { b->result[i++].status = -EFAULT; continue; }
            if (!supported_vma(vma)) { b->result[i++].status = -EOPNOTSUPP; continue; }
            if (!(vma->vm_flags & VM_READ)) { b->result[i++].status = -EACCES; continue; }
            if (a->op == GPGPU_MIGRATE_XOR32) {
                b->result[i].status = xor_owned(p, r, vma, va, a);
                if (!b->result[i].status) {
                    b->result[i].state = GPGPU_PAGE_GPU;
                    b->result[i].generation = r->generation;
                }
                i++;
            } else {
                n = min_t(unsigned long, a->count-i, (vma->vm_end-va) >> PAGE_SHIFT);
                migrate_chunk(p, b, vma, va, i, n, a->op);
                i += n;
            }
        }
        for (i = 0; i < a->count; i++) {
            struct migration_page *r = b->identity[i];
            if (r) {
                b->result[i].state = atomic_read(&r->state);
                b->result[i].generation = r->generation;
            }
            /* migrated是该次达到目标域的成功页数（含幂等已驻留），非DMA次数。 */
            if (!b->result[i].status &&
                (a->op == GPGPU_MIGRATE_TO_VRAM || a->op == GPGPU_MIGRATE_TO_RAM))
                a->migrated++;
        }
    }
    a->resident = atomic_read(&p->resident);
    a->quota_bytes = (u64)p->n * PAGE_SIZE;
    for (i = 0; i < p->n; i++) if (p->slots[i].emergency) a->emergency_bytes += PAGE_SIZE;
    a->h2d_bytes = atomic64_read(&p->h2d); a->d2h_bytes = atomic64_read(&p->d2h);
    a->owner_notifications = atomic64_read(&gpu->migration_owner_notifications);
unlock:
    mutex_unlock(&p->gate);
    if (mm_locked) mmap_read_unlock(current->mm);
    if (!ret && range_op && copy_to_user(u64_to_user_ptr(a->results_ptr), b->result,
                                         a->count * sizeof(b->result[0]))) ret = -EFAULT;
exit:
    drm_dev_exit(idx);
free:
    if (pin) unpin_user_page(pin);
    if (b) {
        for (i = 0; i < GPGPU_MIGRATE_MAX_PAGES; i++) if (b->old_mm[i]) mmdrop(b->old_mm[i]);
        kfree(b);
    }
    return ret;
}
#else
/* 缺DEVICE_PRIVATE时旧设备/旧内核仍可构建使用；显式开启迁移必须拒绝。 */
int gpgpu_migrate_init(struct gpgpu_accel *gpu) { return private_migrate ? -EOPNOTSUPP : 0; }
void gpgpu_migrate_stop(struct gpgpu_accel *gpu) { }
void gpgpu_migrate_fini(struct gpgpu_accel *gpu) { }
bool gpgpu_migrate_enabled(struct gpgpu_accel *gpu) { return false; }
int gpgpu_migrate_reset_lock(struct gpgpu_accel *gpu) { return 0; }
void gpgpu_migrate_reset_unlock(struct gpgpu_accel *gpu) { }
int gpgpu_migrate_ioctl(struct drm_device *drm, void *data, struct drm_file *file) { return -EOPNOTSUPP; }
#endif

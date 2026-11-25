// SPDX-License-Identifier: GPL-2.0-only
/*
 * 4B-1/2：有界、多页、真正DEVICE_PRIVATE迁移。
 *
 * 三个身份必须分开：CPU VA授权、PRIVATE PFN的MM身份、VRAM槽的数据地址。
 * PFN不交给设备；页的唯一权威数据在迁移提交点前后分别属于RAM和VRAM。
 * 不保留有效RAM shadow。应急RAM仅保证每个接纳页有一个回迁目标。
 *
 * 简单策略：默认8MiB配额，一次64页，预留同量VRAM/应急RAM，单迁移事务锁。
 * 池预算固定，显式策略在池内采样LRU：普通BO与本池共用drm_mm，不能重复分配。
 * 池内bitmap分配槽，PFN直接索引页记录，哈希按(mm,VA)查授权/代次。
 * 4B-0保持独立；4B-5通过HMM自有PFN→VRAM PTE连接SIMT，诊断XOR仍单独标识。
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
#include <linux/seq_file.h>
#include <drm/drm_drv.h>
#include "gpgpu_migrate.h"
#include "gpgpu_private.h"
#include "gpgpu_trace.h"
#include "../gpgpu-kmd/gpgpu_hw.h"
#include "../include/hw/gpgpu_abi_v2.h"
#include "../include/hw/gpgpu_abi_v4.h"
#include "../include/hw/gpgpu_abi_v5.h"
#include "../include/uapi/drm/gpgpu_accel.h"

static bool private_migrate;
module_param(private_migrate, bool, 0400);
MODULE_PARM_DESC(private_migrate, "4B-1/2真实批量迁移，默认关闭，与private_spike互斥");
/* root诊断：把迁移池放到最高可用VRAM，实际验证高位页的采样和CPU回迁。
 * 默认仍best-fit；不增大池，也不增加应急RAM预算。 */
static bool migration_high;
module_param(migration_high, bool, 0400);
MODULE_PARM_DESC(migration_high, "诊断：PRIVATE池从显存高端分配，默认关闭");
static unsigned migration_pages = 2048;
module_param(migration_pages, uint, 0400);
MODULE_PARM_DESC(migration_pages, "PRIVATE池页数，1..2048；同量VRAM与回迁RAM保底");
static bool migration_lru;
module_param(migration_lru, bool, 0400);
MODULE_PARM_DESC(migration_lru, "4B-3采样LRU/水位/有限预取，须显式设备访问采样，默认关闭");
/* root诊断门闩只暂停CPU回调、且不持gate。sysfs写入不借设备/BAR，remove中
 * 仍可释放；等待有2秒上限，绝不能把故障注入变成不可终止的MM线程。 */
static unsigned migration_fault_gate, migration_fault_reached, migration_stop_reached;
module_param(migration_fault_gate, uint, 0600);
module_param(migration_fault_reached, uint, 0400);
module_param(migration_stop_reached, uint, 0400);

#if IS_ENABLED(CONFIG_DEVICE_PRIVATE)
#define MIGRATION_MAX_SLOTS 2048U
#define MIGRATION_METADATA_BYTES (2UL << 20)
#define MIGRATION_DRAIN_RETRIES 256U

struct gpgpu_migration;
struct migration_page {
    struct gpgpu_migration *pool;
    struct page *page;   /* PRIVATE页，无CPU可访问数据。 */
    struct page *emergency;   /* NULL表示上次已交给MM，重用前必须补足。 */
    struct mm_struct *mm;   /* 仅mmgrab保身份，不能阻止进程退出。 */
    unsigned long va;
    struct hlist_node hash;
    u64 generation;   /* 每次接纳分配新代次，旧XOR不能碰复用槽。 */
    unsigned index;
    atomic_t state;   /* MM最后归还不取mutex，发布CPU状态后释放bitmap。 */
    struct list_head lru;   /* gate下维护；folio_free只置CPU，扫描时惰性摘除。 */
    u64 last_cpu_ns;   /* 最近CPU回迁，识别有界历史内的快速往返。 */
};

struct gpgpu_migration {
    struct gpgpu_accel *gpu;   /* 持额外DRM引用，allocator比file活得久。 */
    struct dev_pagemap pgmap;
    struct resource *resource;
    struct drm_mm_node vram;   /* 一次保留配额，所有BO共用同一allocator。 */
    struct mutex gate;   /* mmap读锁→gate→memory_lock；gate内不分配RAM。 */
    struct migration_page *slots;
    DECLARE_BITMAP(busy, MIGRATION_MAX_SLOTS);
    DECLARE_HASHTABLE(owners, 8);
    unsigned n;   /* 实际池页数，来自migration_pages。 */
    atomic_t resident;   /* 当前驻留PRIVATE页数，MM回调原子递减。 */
    atomic64_t generation, h2d, d2h;   /* 代次单调递增；h2d/d2h统计成功复制字节。 */
    struct list_head lru;   /* gate下维护的候选链，链尾最冷。 */
    /* 4B-3 策略与故障注入开关。 */
    bool policy, replenish_oom, d2h_once, d2h_sticky;
    /* LRU 高/低水位、扫描/预取上限、冷却。 */
    unsigned high, low, scan_limit, prefetch, cooldown_ms;
    /* 诊断计数。 */
    u64 sampled, scanned, evicted, fallback, cpu_faults, bounce_skips, copy_errors;
    unsigned inject, inject_index;
    struct page *test_pin;   /* root真实FOLL_PIN诊断，stop必须先归还。 */
    bool stopping, online, quarantine;
    atomic_t cleanup_once;
    struct work_struct cleanup;
};

/* 独立于file/设备当前pool的可观测计数：旧pgmap隔离后即使新设备已reprobe，
 * 仍能核对旧资源是否真正回收。它们不是硬件吞吐计数。 */
static atomic_t live_pools = ATOMIC_INIT(0);
static atomic_t quarantined_pools = ATOMIC_INIT(0);

/* 只有ioctl准备阶段动态分配，MM回调仅栈上一页数组；每批最多64页。
 * old_mm在释放mmap/gate之后mmdrop，避免在迁移/folio上下文销毁旧mm。 */
struct migration_batch {
    unsigned long src[GPGPU_MIGRATE_MAX_PAGES], dst[GPGPU_MIGRATE_MAX_PAGES];
    struct migration_page *target[GPGPU_MIGRATE_MAX_PAGES];
    struct migration_page *identity[GPGPU_MIGRATE_MAX_PAGES];   /* 实际PTE隔离结果，不信缓存VA。 */
    struct mm_struct *old_mm[GPGPU_MIGRATE_MAX_PAGES];
    struct page *returned[GPGPU_MIGRATE_MAX_PAGES];
    struct drm_gpgpu_migrate_page result[GPGPU_MIGRATE_MAX_PAGES];
};

/* 哈希键只帮助定位有界历史，不证明该VA当前仍映射同一页。
 * 线程地址空间必须显式传入，worker的current->mm不是应用mm。 */
static unsigned long owner_key(struct mm_struct *mm, unsigned long va)
{
    return (unsigned long)mm ^ (va >> PAGE_SHIFT);
}

/* gate保护哈希；folio_free只改状态/bitmap，不删节点，不睡眠。CPU态旧记录可供
 * INSPECT报告最后代次，直到这个槽被下一次接纳覆盖；不泄露其他mm的记录。 */
static struct migration_page *lookup_mm(struct gpgpu_migration *p, struct mm_struct *mm,
                                        unsigned long va)
{
    struct migration_page *r;

    hash_for_each_possible(p->owners, r, hash, owner_key(mm, va))
        if (r->mm == mm && r->va == va)
            return r;
    return NULL;
}

/* PFN直索引只对本pgmap生效；即使别的设备页落在相近地址也不得认领。
 * slot偏移和元数据区间在整个pool寿命内固定，不读取/解引用PRIVATE数据。 */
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
    if (!to_vram && (p->d2h_once || p->d2h_sticky)) {
        p->d2h_once = false;
        injection = GPGPU_MIGRATE_BAD_DMA;
    }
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
    if (status != GPGPU_V4_MAINT_DONE) {
        p->copy_errors++;
        return -EIO;
    }
    /* 这里统计真实成功复制字节；后续MM提交失败也不把已发生DMA抹掉。 */
    atomic64_add(PAGE_SIZE, to_vram ? &p->h2d : &p->d2h);
    return 0;
}

/* MM回调：发布CPU态、归还bitmap槽并放module引用；不取gate、不睡眠。 */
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

/* dev_pagemap的migrate_to_ram回调：MM已持mmap/源folio约束，本函数再取gate。
 * 只用栈数组与预置应急页，不解引用用户VA、不GFP分配、不等GPU fence。 */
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
    if (READ_ONCE(migration_fault_gate)) {
        unsigned long deadline = jiffies + msecs_to_jiffies(2000);

        WRITE_ONCE(migration_fault_reached, 1);
        while (READ_ONCE(migration_fault_gate) && time_before(jiffies, deadline))
            msleep(1);
        WRITE_ONCE(migration_fault_reached, 0);
    }
    mutex_lock(&p->gate);
    if (!p->online) {
        ret = -ENODEV;
        goto unlock;
    }
    ret = migrate_vma_setup(&args);
    if (ret)
        goto unlock;
    if (!args.cpages) {   /* 另一CPU已经回迁，允许重试。 */
        ret = 0;
        goto finalize;
    }
    ret = prepare_return(p, src, &dst, 0);
    if (!ret) {
        migrate_vma_pages(&args);
        if (!(src & MIGRATE_PFN_MIGRATE)) {
            returned = migrate_pfn_to_page(dst);
            get_page(returned);
            atomic_set(&r->state, GPGPU_PAGE_GPU);
            ret = -EBUSY;
        } else {
            r->last_cpu_ns = ktime_get_ns();
            p->cpu_faults++;
        }
    }
finalize:
    migrate_vma_finalize(&args);
    if (returned)
        r->emergency = returned;
unlock:
    trace_gpgpu_accel_memory(p->gpu->pdev->devfn, GPGPU_TRACE_MEM_MIGRATE, 0,
                             READ_ONCE(p->gpu->reset_epoch), 0, 0, r->generation,
                             args.start, ret);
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

        if (READ_ONCE(p->replenish_oom))
            break;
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

/* 一次性故障按请求内的页号消费；不会把上一批可选页的失败无限传给后续请求。 */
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

/* VMA检查与逐页PFN检查互补：普通匿名VMA也可能已有compound/private页。
 * 不接受用户缺页处理器，避免GPU修复等待同一应用线程造成无限依赖。 */
static bool supported_vma(struct vm_area_struct *vma)
{
    return vma && vma_is_anonymous(vma) && !userfaultfd_armed(vma) &&
        !(vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP | VM_MIXEDMAP |
                           VM_HUGEPAGE | VM_HUGETLB));
}

/* gate稳定槽代次/复用，DATA原子取走设备访问集合。遍历顺序只是采样批次，
 * 不伪称同批页的硬件访问全序；迁移H2D/D2H不置位，所以不会自造热页。 */
static void sample_access(struct gpgpu_migration *p)
{
    unsigned first, last, word, i;

    if (!p->policy)
        return;
    first = (p->vram.start >> PAGE_SHIFT) / 32;
    last = ((p->vram.start >> PAGE_SHIFT) + p->n - 1) / 32;
    for (word = first; word <= last; word++) {
        u32 bits;

        writel(word, p->gpu->bar0 + GPGPU_V5_REG_ACCESS_INDEX);
        bits = readl(p->gpu->bar0 + GPGPU_V5_REG_ACCESS_DATA);
        while (bits) {
            unsigned bit = __ffs(bits);
            long slot = (long)word * 32 + bit - (long)(p->vram.start >> PAGE_SHIFT);

            bits &= bits - 1;
            if (slot >= 0 && slot < p->n &&
                atomic_read(&p->slots[slot].state) == GPGPU_PAGE_GPU) {
                list_move(&p->slots[slot].lru, &p->lru);
                p->sampled++;
            }
        }
    }
    /* MM最后归还不能取gate，所以在这里清理已CPU驻留的旧链节点。 */
    for (i = 0; i < p->n; i++)
        if (atomic_read(&p->slots[i].state) == GPGPU_PAGE_CPU)
            list_del_init(&p->slots[i].lru);
}

/* 按PFN回迁单个候选，不需要源用户VA/mmap锁。trylock竞争返回EBUSY，
 * 失败目标的引用按MM契约取回，不能丢保底或偷偷把旧shadow交给CPU。 */
static int return_slot(struct gpgpu_migration *p, struct migration_page *r)
{
    unsigned long src = 0, dst = 0;
    struct page *returned = NULL;
    int ret;

    migrate_device_range(&src, page_to_pfn(r->page), 1);
    ret = prepare_return(p, src, &dst, 0);
    if (!ret) {
        migrate_device_pages(&src, &dst, 1);
        if (!(src & MIGRATE_PFN_MIGRATE)) {
            returned = migrate_pfn_to_page(dst);
            get_page(returned);
            atomic_set(&r->state, GPGPU_PAGE_GPU);
            ret = -EBUSY;
        }
    }
    migrate_device_finalize(&src, &dst, 1);
    if (returned)
        r->emergency = returned;
    return ret;
}

/* 必须在本次migrate_vma_setup之前运行，否则新batch的folio已锁住，淘汰会
 * 反复扫描自己。达到高水位后回到低水位；每次至多scan_limit个候选。
 * 链尾最冷，忙页移到头后跳过；无进展由调用者留SYSTEM，绝不无限重试。 */
static void reclaim_pressure(struct gpgpu_migration *p, unsigned incoming)
{
    unsigned budget = p->scan_limit;
    unsigned high = max(1U, p->n * p->high / 100);
    unsigned low = p->n * p->low / 100;

    sample_access(p);
    if (atomic_read(&p->resident) + incoming < high)
        return;
    while (budget-- && atomic_read(&p->resident) > low && !list_empty(&p->lru)) {
        struct migration_page *r = list_last_entry(&p->lru, struct migration_page, lru);
        int ret;

        p->scanned++;
        if (atomic_read(&r->state) != GPGPU_PAGE_GPU) {
            list_del_init(&r->lru);
            continue;
        }
        ret = return_slot(p, r);
        if (!ret) {
            p->evicted++;
            list_del_init(&r->lru);
        } else
            list_move(&r->lru, &p->lru);
    }
}

/* 可选页降级为SYSTEM：result标记成功、状态CPU并计fallback，不占用迁移槽。 */
static void fallback_page(struct gpgpu_migration *p, struct drm_gpgpu_migrate_page *out)
{
    out->status = 0;
    out->state = GPGPU_PAGE_CPU;
    p->fallback++;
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

    if (!r || request->generation != r->generation)
        return -ESTALE;
    if (atomic_read(&r->state) != GPGPU_PAGE_GPU)
        return -EBUSY;
    /* VMA可写不等于已经完成COW。隔离后mapcount会暂时降为0，因此先检查
     * 独占事实；mmap读锁阻止本mm并发fork，再由MM隔离源页和核对源PTE。 */
    if (!(vma->vm_flags & VM_WRITE) || !PageAnonExclusive(r->page) ||
        folio_mapcount(page_folio(r->page)) != 1)
        return -EACCES;
    ret = migrate_vma_setup(&args);
    if (ret)
        return ret;
    if (migrate_pfn_to_page(src) != r->page)
        ret = -ESTALE;
    else if (!(src & MIGRATE_PFN_MIGRATE))
        ret = -EBUSY;
    else if (!(src & MIGRATE_PFN_WRITE))
        ret = -EACCES;
    else {
        offset = p->vram.start + (u64)r->index * PAGE_SIZE + request->word_offset;
        writel(lower_32_bits(offset), p->gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_LO);
        writel(upper_32_bits(offset), p->gpu->bar0 + GPGPU_V4_REG_MAINT_VRAM_HI);
        writel(4, p->gpu->bar0 + GPGPU_V4_REG_MAINT_LENGTH);
        writel(request->value, p->gpu->bar0 + GPGPU_V4_REG_MAINT_VALUE);
        writel(GPGPU_V4_MAINT_XOR32, p->gpu->bar0 + GPGPU_V4_REG_MAINT_COMMAND);
        if (readl(p->gpu->bar0 + GPGPU_V4_REG_MAINT_STATUS) != GPGPU_V4_MAINT_DONE)
            ret = -EIO;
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
/* gate与vma->vm_mm的mmap读锁均已持有。src/dst只覆盖本窗口，result/old_mm
 * 按整个请求的first+i索引。setup隔离源，DMA后pages提交，所有分支finalize；
 * 失败目标仍由MM规则释放，不能根据“复制过数据”就认定迁移已经成功。 */
static void migrate_chunk(struct gpgpu_migration *p, struct migration_batch *b,
                          struct vm_area_struct *vma, unsigned long va,
                          unsigned first, unsigned n, unsigned op, bool soft)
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
        for (i = 0; i < n; i++)
            b->result[first + i].status = ret;
        return;
    }
    for (i = 0; i < n; i++) {
        struct drm_gpgpu_migrate_page *out = &b->result[first + i];
        struct migration_page *r;
        struct page *source = migrate_pfn_to_page(b->src[i]);
        unsigned injection = inspect ? 0 : injection_for(p, first + i);
        unsigned long address = va + (u64)i * PAGE_SIZE;

        out->status = -EBUSY;
        if (!(b->src[i] & MIGRATE_PFN_MIGRATE))
            continue;
        r = from_page(p, source);
        b->identity[first + i] = r;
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
        if (soft) {
            struct migration_page *history = lookup_mm(p, vma->vm_mm, address);

            if (history && atomic_read(&history->state) == GPGPU_PAGE_CPU &&
                history->last_cpu_ns &&
                ktime_get_ns() - history->last_cpu_ns < (u64)p->cooldown_ms * NSEC_PER_MSEC) {
                p->bounce_skips++;
                fallback_page(p, out);
                continue;
            }
            if (atomic_read(&p->resident) >= max(1U, p->n * p->high / 100)) {
                fallback_page(p, out);
                continue;
            }
        }
        r = allocate_slot(p);
        if (!r || injection == GPGPU_MIGRATE_FAIL_RESERVE) {
            out->status = -ENOSPC;
            if (soft)
                fallback_page(p, out);
            continue;
        }
        atomic_set(&r->state, GPGPU_PAGE_TO_GPU);
        if (!source) {
            clear_highpage(r->emergency);
            source = r->emergency;
        }
        out->status = migration_copy_page(r, source, true, injection);
        if (out->status) {
            atomic_set(&r->state, GPGPU_PAGE_CPU);
            if (soft && first + i)
                fallback_page(p, out);   /* 可选邻页失败不破坏必需页。 */
            continue;
        }
        /* 复制完整页成功才初始化PRIVATE目标，并把释放责任交给MM核心。
         * 先记录身份/引用，再zone_device_page_init；失败finalize也会调用page_free。 */
        if (r->mm != vma->vm_mm || r->va != address)
            r->last_cpu_ns = 0;
        if (!hlist_unhashed(&r->hash))
            hash_del(&r->hash);
        b->old_mm[first + i] = r->mm;
        r->mm = vma->vm_mm;
        mmgrab(r->mm);
        r->va = address;
        r->generation = atomic64_inc_return(&p->generation);
        hash_add(p->owners, &r->hash, owner_key(r->mm, address));
        set_bit(r->index, p->busy);
        if (p->policy) {
            /* 复用前只清本槽旧访问位，保留邻槽同时发生的真实热访问。 */
            unsigned page = (p->vram.start >> PAGE_SHIFT) + r->index;

            writel(page / 32, p->gpu->bar0 + GPGPU_V5_REG_ACCESS_INDEX);
            writel(BIT(page % 32), p->gpu->bar0 + GPGPU_V5_REG_ACCESS_CLEAR);
        }
        atomic_inc(&p->resident);
        __module_get(THIS_MODULE);
        zone_device_page_init(r->page, &p->pgmap, 0);
        r->page->zone_device_data = r;
        b->dst[i] = migrate_pfn(page_to_pfn(r->page)) | (b->src[i] & MIGRATE_PFN_WRITE);
        b->target[i] = r;
        b->identity[first + i] = r;
        /* 只制造元数据提交拒绝，不丢目标引用；finalize将释放未提交目标。 */
        if (injection == GPGPU_MIGRATE_FAIL_COMMIT)
            b->src[i] &= ~MIGRATE_PFN_MIGRATE;
    }
    migrate_vma_pages(&args);
    for (i = 0; i < n; i++) {
        struct migration_page *r = b->target[i];
        struct drm_gpgpu_migrate_page *out = &b->result[first + i];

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
            if (p->policy)
                list_move(&r->lru, &p->lru);
        }
    }
    migrate_vma_finalize(&args);
    for (i = 0; i < n; i++) {
        if (b->returned[i])
            b->target[i]->emergency = b->returned[i];
        /* 小窗口结束后空槽可立刻被后续窗口复用。结果必须在此刻按值拍下，
         * 不能把record指针留到整个ioctl末尾，否则失败页会串成新页的GPU状态。 */
        if (b->identity[first + i]) {
            b->result[first + i].state = atomic_read(&b->identity[first + i]->state);
            b->result[first + i].generation = b->identity[first + i]->generation;
            b->identity[first + i] = NULL;
        }
        /* 可选页的MM提交也可能被拒绝。finalize已确立CPU权威后才能降级，
         * 不能在仍有migration entry/设备权威时提前谎报SYSTEM成功。 */
        if (soft && first + i && b->result[first + i].status && b->target[i] &&
            atomic_read(&b->target[i]->state) == GPGPU_PAGE_CPU)
            fallback_page(p, &b->result[first + i]);
        /* 记录finalize后的逐页结果；DMA成功而MM未提交时status仍可能失败。
         * 独立CPU迁移没有GPU job/token，用0明确表示，不能伪造任务归属。 */
        trace_gpgpu_accel_memory(p->gpu->pdev->devfn, GPGPU_TRACE_MEM_MIGRATE, 0,
                                 READ_ONCE(p->gpu->reset_epoch), 0, 0,
                                 b->result[first + i].generation,
                                 va + (u64)i * PAGE_SIZE, b->result[first + i].status);
    }
}

/* 4B-5桥接：HMM序号复查和lease_lock保证该PFN仍属于此次CPU映射。
 * 不取gate：CPU迁移持gate进入notifier，后者需要lease_lock；反向取锁会自锁。
 * page引用在安装前取得，撤根ACK后put；元数据范围/槽偏移在池寿命内不变。
 */
int gpgpu_migrate_page_offset(struct gpgpu_accel *gpu, struct page *page, u64 *offset)
{
    struct gpgpu_migration *p = gpu->migration;
    struct migration_page *r = p ? from_page(p, page) : NULL;

    if (!r || !READ_ONCE(p->online) || atomic_read(&r->state) != GPGPU_PAGE_GPU)
        return -ESTALE;
    *offset = p->vram.start + (u64)r->index * PAGE_SIZE;
    return 0;
}

/* GPU真实fault触发的单页尝试，与显式prefetch共用唯一的迁移提交实现。
 * worker没有current->mm，身份必须取注册mm/vma。先备应急页，再mmap→gate；
 * 不持lease锁，不等待原COMPUTE fence。只填空余配额，不在fault中反复淘汰
 * 同一工作集；无法隔离或容量不足时保留SYSTEM，由后续HMM正常授权。
 */
int gpgpu_migrate_fault_page(struct gpgpu_accel *gpu, struct mm_struct *mm,
                             unsigned long va, bool write)
{
    struct migration_batch *b;
    struct gpgpu_migration *p;
    struct vm_area_struct *vma;
    unsigned i;
    int ret = 0, idx;

    b = kzalloc(sizeof(*b), GFP_KERNEL);
    if (!b)
        return -ENOMEM;
    if (!drm_dev_enter(&gpu->drm, &idx)) {
        kfree(b);
        return -ENODEV;
    }
    p = gpu->migration;
    if (!p || !p->policy) {
        ret = -EOPNOTSUPP;
        goto exit;
    }
    replenish(p);
    mmap_read_lock(mm);
    mutex_lock(&p->gate);
    vma = find_vma(mm, va);
    if (p->stopping || !p->online)
        ret = -ENODEV;
    else if (!vma || va < vma->vm_start || !supported_vma(vma) || !(vma->vm_flags & VM_READ))
        ret = -EFAULT;
    else if (write && !(vma->vm_flags & VM_WRITE))
        ret = -EACCES;
    else {
        migrate_chunk(p, b, vma, va, 0, 1, GPGPU_MIGRATE_TO_VRAM, true);
        ret = b->result[0].status;
        if (ret == -EBUSY || ret == -ENOSPC)
            ret = 0;
    }
    mutex_unlock(&p->gate);
    mmap_read_unlock(mm);
exit:
    drm_dev_exit(idx);
    for (i = 0; i < GPGPU_MIGRATE_MAX_PAGES; i++)
        if (b->old_mm[i])
            mmdrop(b->old_mm[i]);
    kfree(b);
    return ret;
}

/* stop按PRIVATE PFN而不是file枚举，能处理close、fork别名以及mm已退出的页。
 * 预留目标无需GFP；源folio锁竞争时跳过，caller释放gate后有界重试。 */
static int drain(struct gpgpu_migration *p)
{
    unsigned i;
    int error = 0;

    for (i = 0; i < p->n; i++) {
        int ret;

        if (!test_bit(i, p->busy))
            continue;
        ret = return_slot(p, &p->slots[i]);
        if (ret == -EIO)
            error = ret;
    }
    return error;
}

/* 池的唯一销毁路径：先memunmap_pages等MM回调归还pgmap引用，再拆元数据/槽、
 * 归还VRAM与DRM引用；调用时池已无驻留页。 */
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
        if (p->slots[i].emergency)
            __free_page(p->slots[i].emergency);
        if (p->slots[i].mm)
            mmdrop(p->slots[i].mm);
    }
    kvfree(p->slots);
    if (p->quarantine)
        atomic_dec(&quarantined_pools);
    atomic_dec(&live_pools);
    kfree(p);
    drm_dev_put(&gpu->drm);
}

/* 最后一个PRIVATE引用消失后才排入独立release队列；memunmap_pages还会等
 * MM核心从folio_free返回并归还pgmap引用，故回调和槽元数据不会先于MM销毁。 */
static void cleanup(struct work_struct *work)
{
    struct gpgpu_migration *p = container_of(work, struct gpgpu_migration, cleanup);

    destroy(p);
    module_put(THIS_MODULE);   /* quarantine额外持有，与驻留folio引用分开。 */
}

/* probe阶段建池：按migration_pages预留VRAM、元数据PFN和等量应急页，
 * 任一步失败按逆序释放；成功后池保持online直到stop/fini。 */
int gpgpu_migrate_init(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p;
    unsigned i;
    void *mapped;
    int ret;

    if (!private_migrate)
        return 0;
    if (!migration_pages || migration_pages > MIGRATION_MAX_SLOTS)
        return -EINVAL;
    if (gpgpu_private_enabled(gpu))
        return -EINVAL;
    if (!gpu->replay || PAGE_SIZE != GPGPU_V4_MAINT_MAX_BYTES ||
        !(readl(gpu->bar0 + GPGPU_REG_DEVICE_CAPS) & GPGPU_V4_CAP_MAINT))
        return -EOPNOTSUPP;
    if (migration_lru && !(readl(gpu->bar0 + GPGPU_REG_DEVICE_CAPS) & GPGPU_V5_CAP_ACCESS))
        return -EOPNOTSUPP;
    p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p)
        return -ENOMEM;
    /* 访问位图随容量变化，不能只相信CAP就访问高位索引。 */
    if (migration_lru && readl(gpu->bar0 + GPGPU_V5_REG_ACCESS_WORDS) !=
        (gpu->vram_bytes >> PAGE_SHIFT) / 32)
        return -ENODEV;
    p->gpu = gpu;
    p->n = migration_pages;
    mutex_init(&p->gate);
    INIT_LIST_HEAD(&p->lru);
    p->policy = migration_lru;
    p->high = 90;
    p->low = 75;
    p->scan_limit = 128;
    p->prefetch = 4;
    p->cooldown_ms = 100;
    hash_init(p->owners);
    INIT_WORK(&p->cleanup, cleanup);
    p->slots = kvcalloc(p->n, sizeof(*p->slots), GFP_KERNEL);
    if (!p->slots) {
        ret = -ENOMEM;
        goto free;
    }
    for (i = 0; i < p->n; i++) {
        p->slots[i].pool = p;
        p->slots[i].index = i;
        INIT_LIST_HEAD(&p->slots[i].lru);
        p->slots[i].emergency = alloc_page(GFP_HIGHUSER_MOVABLE | __GFP_ZERO);
        if (!p->slots[i].emergency) {
            ret = -ENOMEM;
            goto slots;
        }
    }
    mutex_lock(&gpu->memory_lock);
    ret = drm_mm_insert_node_generic(&gpu->vram_mm, &p->vram, (u64)p->n * PAGE_SIZE,
                                     PAGE_SIZE, 0,
                                     migration_high ? DRM_MM_INSERT_HIGH : DRM_MM_INSERT_BEST);
    mutex_unlock(&gpu->memory_lock);
    if (ret)
        goto slots;
    p->resource = request_free_mem_region(&iomem_resource, MIGRATION_METADATA_BYTES,
                                          "gpgpu-migration");
    if (IS_ERR(p->resource)) {
        ret = PTR_ERR(p->resource);
        goto vram;
    }
    p->pgmap.type = MEMORY_DEVICE_PRIVATE;
    p->pgmap.range.start = p->resource->start;
    p->pgmap.range.end = p->resource->end;
    p->pgmap.nr_range = 1;
    p->pgmap.ops = &migration_ops;
    p->pgmap.owner = gpu;
    mapped = memremap_pages(&p->pgmap, NUMA_NO_NODE);
    if (IS_ERR(mapped)) {
        ret = PTR_ERR(mapped);
        goto resource;
    }
    for (i = 0; i < p->n; i++)
        p->slots[i].page = pfn_to_page((p->resource->start >> PAGE_SHIFT) + i);
    drm_dev_get(&gpu->drm);
    atomic_inc(&live_pools);
    p->online = true;
    gpu->migration = p;
    dev_info(&gpu->pdev->dev, "PRIVATE VRAM offset=%#llx high=%u\n", p->vram.start, migration_high);
    dev_info(&gpu->pdev->dev, "4B12: quota=%u KiB，回迁RAM=%u KiB，PFN身份=%llu KiB\n",
             p->n * 4, p->n * 4, (u64)resource_size(p->resource) >> 10);
    return 0;
resource:
    release_mem_region(p->resource->start, resource_size(p->resource));
vram:
    mutex_lock(&gpu->memory_lock);
    drm_mm_remove_node(&p->vram);
    mutex_unlock(&gpu->memory_lock);
slots:
    for (i = 0; i < p->n; i++)
        if (p->slots[i].emergency)
            __free_page(p->slots[i].emergency);
    kvfree(p->slots);
free:
    kfree(p);
    return ret;
}

/* 其他子系统查询用；online由init置true、stop/fini清false，READ_ONCE与之配对。 */
bool gpgpu_migrate_enabled(struct gpgpu_accel *gpu)
{
    return gpu->migration && READ_ONCE(gpu->migration->online);
}

/* full reset保护：检查无驻留页且未stopping后持gate直到reset_unlock。 */
int gpgpu_migrate_reset_lock(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p = gpu->migration;

    if (!p)
        return 0;
    mutex_lock(&p->gate);
    if (atomic_read(&p->resident) || p->stopping) {
        mutex_unlock(&p->gate);
        return -EBUSY;
    }
    return 0;
}

/* 与reset_lock配对；gpu->migration可能已被fini清空。 */
void gpgpu_migrate_reset_unlock(struct gpgpu_accel *gpu)
{
    if (gpu->migration)
        mutex_unlock(&gpu->migration->gate);
}

/* unplug前调用：置stopping并D2H回迁所有busy槽，最多重试MIGRATION_DRAIN_RETRIES次；
 * 真复制错误累计3次即放弃，仍失败则关闭online并隔离，CPU fault只能SIGBUS。 */
void gpgpu_migrate_stop(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p = gpu->migration;
    unsigned retry, errors = 0;

    if (!p)
        return;
    for (retry = 0; retry < MIGRATION_DRAIN_RETRIES; retry++) {
        mutex_lock(&p->gate);
        p->stopping = true;
        WRITE_ONCE(migration_stop_reached, READ_ONCE(migration_stop_reached) + 1);
        if (p->test_pin) {
            unpin_user_page(p->test_pin);
            p->test_pin = NULL;
        }
        if (drain(p) == -EIO)
            errors++;
        if (!atomic_read(&p->resident)) {
            p->online = false;
            mutex_unlock(&p->gate);
            return;
        }
        mutex_unlock(&p->gate);
        if (errors >= 3)
            break;   /* 真复制错误只重试有界次数，不对所有槽做无穷DMA。 */
        msleep(1);
    }
    mutex_lock(&p->gate);
    p->online = false;
    mutex_unlock(&p->gate);
    dev_err(&gpu->pdev->dev, "4B12: 回迁失败，隔离PRIVATE资源，CPU访问报告SIGBUS\n");
}

/* 设备remove后调用。无驻留页同步销毁；还有驻留页时置quarantine并挂独立work，
 * 由本函数或最后一个page_free排入一次，保证MM回调返回后才拆pgmap。 */
void gpgpu_migrate_fini(struct gpgpu_accel *gpu)
{
    struct gpgpu_migration *p = gpu->migration;

    if (!p)
        return;
    gpu->migration = NULL;
    if (atomic_read(&p->resident)) {
        __module_get(THIS_MODULE);
        atomic_inc(&quarantined_pools);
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
    bool range_op, mm_locked = false, soft = a->flags & GPGPU_MIGRATE_ALLOW_SYSTEM;

    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        (a->flags & ~GPGPU_MIGRATE_ALLOW_SYSTEM) ||
        (a->flags && a->op != GPGPU_MIGRATE_TO_VRAM) || a->reserved ||
        a->op > GPGPU_MIGRATE_UNPIN || a->migrated || a->resident || a->quota_bytes ||
        a->emergency_bytes || a->h2d_bytes || a->d2h_bytes || a->owner_notifications)
        return -EINVAL;
    if (current->mm != ((struct gpgpu_file *)file->driver_priv)->owner_mm)
        return -EXDEV;
    range_op = a->op >= GPGPU_MIGRATE_TO_VRAM && a->op <= GPGPU_MIGRATE_XOR32;
    if (range_op || a->op == GPGPU_MIGRATE_PIN) {
        if (!a->count || a->count > GPGPU_MIGRATE_MAX_PAGES ||
            !IS_ALIGNED(a->cpu_va, PAGE_SIZE) ||
            a->cpu_va < GPGPU_V2_GPUVA_MIN || a->cpu_va >= 0x80000000ULL ||
            a->cpu_va + (u64)a->count * PAGE_SIZE > 0x80000000ULL)
            return -EINVAL;
    } else if (a->cpu_va || a->count)
        return -EINVAL;
    if (a->op != GPGPU_MIGRATE_XOR32 && a->generation)
        return -EINVAL;
    if (a->op == GPGPU_MIGRATE_XOR32) {
        if (a->count != 1 || !a->generation || !IS_ALIGNED(a->word_offset, 4) ||
            a->word_offset >= PAGE_SIZE)
            return -EINVAL;
    } else if (a->op == GPGPU_MIGRATE_INJECT) {
        if (a->word_offset >= GPGPU_MIGRATE_MAX_PAGES || a->value > GPGPU_MIGRATE_FAIL_COMMIT)
            return -EINVAL;
    } else if (a->word_offset || a->value)
        return -EINVAL;
    if (range_op) {
        u64 end = a->results_ptr + (u64)a->count * sizeof(b->result[0]);

        if (!a->results_ptr || end < a->results_ptr ||
            (a->results_ptr < a->cpu_va + (u64)a->count * PAGE_SIZE && end > a->cpu_va))
            return -EINVAL;
        if (fault_in_writeable(u64_to_user_ptr(a->results_ptr), end - a->results_ptr))
            return -EFAULT;
        b = kzalloc(sizeof(*b), GFP_KERNEL);
        if (!b)
            return -ENOMEM;
    } else if (a->results_ptr)
        return -EINVAL;
    if (a->op == GPGPU_MIGRATE_PIN) {
        if (a->count != 1) {
            ret = -EINVAL;
            goto free;
        }
        ret = pin_user_pages_fast(a->cpu_va, 1, FOLL_WRITE, &pin);
        if (ret != 1) {
            ret = ret < 0 ? ret : -EFAULT;
            pin = NULL;
            goto free;
        }
        ret = 0;
    }
    if (!drm_dev_enter(drm, &idx)) {
        ret = -ENODEV;
        goto free;
    }
    p = gpu->migration;
    if (!p) {
        ret = -EOPNOTSUPP;
        goto exit;
    }
    if (soft && !p->policy) {
        ret = -EOPNOTSUPP;
        goto exit;
    }
    if (a->op == GPGPU_MIGRATE_TO_VRAM)
        replenish(p);
    if (range_op) {
        mmap_read_lock(current->mm);
        mm_locked = true;
    }
    mutex_lock(&p->gate);
    if (p->stopping || !p->online) {
        ret = -ENODEV;
        goto unlock;
    }
    if (a->op == GPGPU_MIGRATE_INJECT) {
        p->inject = a->value;
        p->inject_index = a->word_offset;
    } else if (a->op == GPGPU_MIGRATE_PIN) {
        if (p->test_pin)
            ret = -EBUSY;
        else {
            p->test_pin = pin;
            pin = NULL;
        }
    } else if (a->op == GPGPU_MIGRATE_UNPIN) {
        pin = p->test_pin;
        p->test_pin = NULL;
    } else if (range_op) {
        for (i = 0; i < a->count; i++)
            b->result[i].state = GPGPU_PAGE_UNRESOLVED;
        for (i = 0; i < a->count; ) {
            unsigned long va = a->cpu_va + (u64)i * PAGE_SIZE;
            struct vm_area_struct *vma = find_vma(current->mm, va);
            struct migration_page *r = lookup_mm(p, current->mm, va);
            unsigned n;

            if (!vma || va < vma->vm_start) {
                b->result[i++].status = -EFAULT;
                continue;
            }
            if (!supported_vma(vma)) {
                b->result[i++].status = -EOPNOTSUPP;
                continue;
            }
            if (!(vma->vm_flags & VM_READ)) {
                b->result[i++].status = -EACCES;
                continue;
            }
            if (a->op == GPGPU_MIGRATE_XOR32) {
                b->result[i].status = xor_owned(p, r, vma, va, a);
                if (!b->result[i].status) {
                    b->result[i].state = GPGPU_PAGE_GPU;
                    b->result[i].generation = r->generation;
                }
                i++;
            } else {
                n = min_t(unsigned long, a->count - i, (vma->vm_end - va) >> PAGE_SHIFT);
                if (soft) {
                    n = min(n, p->prefetch);
                    reclaim_pressure(p, n);
                }
                migrate_chunk(p, b, vma, va, i, n, a->op, soft);
                i += n;
            }
        }
        for (i = 0; i < a->count; i++) {
            /* migrated是该次达到目标域的成功页数（含幂等已驻留），非DMA次数。 */
            if (!b->result[i].status &&
                ((a->op == GPGPU_MIGRATE_TO_VRAM && b->result[i].state == GPGPU_PAGE_GPU) ||
                 (a->op == GPGPU_MIGRATE_TO_RAM && b->result[i].state == GPGPU_PAGE_CPU)))
                a->migrated++;
        }
    }
    a->resident = atomic_read(&p->resident);
    a->quota_bytes = (u64)p->n * PAGE_SIZE;
    for (i = 0; i < p->n; i++)
        if (p->slots[i].emergency)
            a->emergency_bytes += PAGE_SIZE;
    a->h2d_bytes = atomic64_read(&p->h2d);
    a->d2h_bytes = atomic64_read(&p->d2h);
    a->owner_notifications = atomic64_read(&gpu->migration_owner_notifications);
unlock:
    mutex_unlock(&p->gate);
    if (mm_locked)
        mmap_read_unlock(current->mm);
    if (!ret && range_op && copy_to_user(u64_to_user_ptr(a->results_ptr), b->result,
                                         a->count * sizeof(b->result[0])))
        ret = -EFAULT;
exit:
    drm_dev_exit(idx);
free:
    if (pin)
        unpin_user_page(pin);
    if (b) {
        for (i = 0; i < GPGPU_MIGRATE_MAX_PAGES; i++)
            if (b->old_mm[i])
                mmdrop(b->old_mm[i]);
        kfree(b);
    }
    return ret;
}

/* 策略查询/配置依赖池内策略状态；无池或未启用4B-3时统一拒绝。 */
bool gpgpu_migrate_policy_enabled(struct gpgpu_accel *gpu)
{
    return gpgpu_migrate_enabled(gpu) && gpu->migration->policy;
}

/* 策略配置/诊断独立于旧112B迁移布局。全部输入先清零，QUERY也不能携带
 * 旧输出计数；只在短drm_dev_enter下借pool，unbind后绝不追随悬空指针。 */
int gpgpu_migrate_policy_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_migrate_policy *a = data;
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct gpgpu_migration *p;
    int idx, ret = 0;
    unsigned i;

    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;
    if (current->mm != ((struct gpgpu_file *)file->driver_priv)->owner_mm)
        return -EXDEV;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->op > GPGPU_POLICY_INJECT || a->sampled ||
        a->scanned || a->evicted || a->fallback || a->cpu_faults || a->bounce_skips ||
        a->copy_errors || a->quarantined || a->emergency_pages || a->resident || a->pools)
        return -EINVAL;
    if (a->op == GPGPU_POLICY_CONFIG) {
        if (!a->low_percent || a->low_percent >= a->high_percent || a->high_percent > 100 ||
            !a->scan_limit || a->scan_limit > 256 || a->cooldown_ms > 10000 ||
            (a->prefetch_pages != 1 && a->prefetch_pages != 4 && a->prefetch_pages != 16) ||
            a->inject || a->inject_arg)
            return -EINVAL;
    } else {
        if (a->high_percent || a->low_percent || a->scan_limit ||
            a->prefetch_pages || a->cooldown_ms)
            return -EINVAL;
        if (a->op == GPGPU_POLICY_QUERY ? a->inject || a->inject_arg :
            !a->inject || a->inject > GPGPU_POLICY_D2H_STICKY || a->inject_arg > 1)
            return -EINVAL;
    }
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    p = gpu->migration;
    if (!p || !p->policy) {
        ret = -EOPNOTSUPP;
        goto exit;
    }
    mutex_lock(&p->gate);
    if (p->stopping || !p->online) {
        ret = -ENODEV;
        goto unlock;
    }
    if (a->op == GPGPU_POLICY_CONFIG) {
        p->high = a->high_percent;
        p->low = a->low_percent;
        p->scan_limit = a->scan_limit;
        p->prefetch = a->prefetch_pages;
        p->cooldown_ms = a->cooldown_ms;
    } else if (a->op == GPGPU_POLICY_INJECT) {
        if (a->inject == GPGPU_POLICY_REPLENISH_OOM)
            WRITE_ONCE(p->replenish_oom, !!a->inject_arg);
        if (a->inject == GPGPU_POLICY_D2H_ONCE)
            p->d2h_once = a->inject_arg;
        if (a->inject == GPGPU_POLICY_D2H_STICKY)
            p->d2h_sticky = a->inject_arg;
    }
    sample_access(p);
    a->high_percent = p->high;
    a->low_percent = p->low;
    a->scan_limit = p->scan_limit;
    a->prefetch_pages = p->prefetch;
    a->cooldown_ms = p->cooldown_ms;
    a->sampled = p->sampled;
    a->scanned = p->scanned;
    a->evicted = p->evicted;
    a->fallback = p->fallback;
    a->cpu_faults = p->cpu_faults;
    a->bounce_skips = p->bounce_skips;
    a->copy_errors = p->copy_errors;
    a->quarantined = atomic_read(&quarantined_pools);
    a->pools = atomic_read(&live_pools);
    a->resident = atomic_read(&p->resident);
    for (i = 0; i < p->n; i++)
        if (p->slots[i].emergency)
            a->emergency_pages++;
unlock:
    mutex_unlock(&p->gate);
exit:
    drm_dev_exit(idx);
    return ret;
}

void gpgpu_migrate_debug(struct seq_file *s, struct gpgpu_accel *gpu)
{
    /* 全局资源量即使旧设备已unplug仍可经已打开debugfs观察，均为原子计数。
     * pool的内部链表/指针不暴露，详细存活统计通过稳定大小的特权QUERY。 */
    seq_printf(s, "migration_pools %d\nmigration_quarantined %d\n",
               atomic_read(&live_pools), atomic_read(&quarantined_pools));
}
#else
/* 缺DEVICE_PRIVATE时旧设备/旧内核仍可构建使用；显式开启迁移必须拒绝。 */
int gpgpu_migrate_page_offset(struct gpgpu_accel *gpu, struct page *page, u64 *offset)
{
    return -EOPNOTSUPP;
}

int gpgpu_migrate_fault_page(struct gpgpu_accel *gpu, struct mm_struct *mm,
                             unsigned long va, bool write)
{
    return -EOPNOTSUPP;
}

int gpgpu_migrate_init(struct gpgpu_accel *gpu)
{
    return private_migrate ? -EOPNOTSUPP : 0;
}

void gpgpu_migrate_stop(struct gpgpu_accel *gpu)
{
}

void gpgpu_migrate_fini(struct gpgpu_accel *gpu)
{
}

bool gpgpu_migrate_enabled(struct gpgpu_accel *gpu)
{
    return false;
}

int gpgpu_migrate_reset_lock(struct gpgpu_accel *gpu)
{
    return 0;
}

void gpgpu_migrate_reset_unlock(struct gpgpu_accel *gpu)
{
}

int gpgpu_migrate_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    return -EOPNOTSUPP;
}

bool gpgpu_migrate_policy_enabled(struct gpgpu_accel *gpu)
{
    return false;
}

int gpgpu_migrate_policy_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    return -EOPNOTSUPP;
}

void gpgpu_migrate_debug(struct seq_file *s, struct gpgpu_accel *gpu)
{
}
#endif

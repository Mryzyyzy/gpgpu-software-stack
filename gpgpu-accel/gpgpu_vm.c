// SPDX-License-Identifier: GPL-2.0-only
/*
 * GPUVA 元数据交给 drm_gpuvm；页表采用不可变快照。bind 在 ioctl 内完整预检，
 * run_job 只安装已经准备好的根。旧快照由前序/当前 job 引用，ACK 前不能释放。
 */
#include <linux/ktime.h>
#include <linux/dma-mapping.h>
#include <linux/unaligned.h>
#include <linux/module.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include "gpgpu_vm.h"
#include "gpgpu_userptr.h"
#include "../gpgpu-kmd/gpgpu_hw.h"

/* 只优化无逻辑改动的userptr克隆；普通VM_BIND继续用易审计的全根重建。
 * 默认关闭，保留可复现A/B基线。共享L2绝不原地修改，userptr覆盖目录先COW。
 */
static bool userptr_l2_cow;
module_param(userptr_l2_cow, bool, 0600);
MODULE_PARM_DESC(userptr_l2_cow, "userptr根复用普通BO的L2，修改前独占复制；默认保留全根基线");

/* 预扣全设备页表预算，再申请coherent表。cpu用于写PTE，dma交给设备；
 * 二者不是同一个数。设备要求8KiB表对齐，数据页仍然是4KiB。 */
static int pt_alloc(struct gpgpu_accel *gpu, struct gpgpu_pt_page *page)
{
    int left;

    /* 原子的一次性分配失败：0命中后自动恢复-1，不留下持续破坏系统的开关。 */
    do {
        left = atomic_read(&gpu->fail_pt_after);
        if (left < 0) break;
    } while (atomic_cmpxchg(&gpu->fail_pt_after, left, left ? left-1 : -1) != left);
    if (!left) return -ENOMEM;
    if (atomic64_add_return(GPGPU_V2_TABLE_BYTES, &gpu->pt_bytes) > GPGPU_VM_PT_BUDGET) {
        atomic64_sub(GPGPU_V2_TABLE_BYTES, &gpu->pt_bytes);
        return -ENOSPC;
    }
    page->refs = kmalloc(sizeof(*page->refs), GFP_KERNEL);
    if (!page->refs) {
        atomic64_sub(GPGPU_V2_TABLE_BYTES, &gpu->pt_bytes);
        return -ENOMEM;
    }
    refcount_set(page->refs, 1);
    page->cpu = dma_alloc_coherent(&gpu->pdev->dev, GPGPU_V2_TABLE_BYTES,
                                    &page->dma, GFP_KERNEL);
    if (!page->cpu || !IS_ALIGNED(page->dma, GPGPU_V2_TABLE_BYTES)) {
        if (page->cpu)
            dma_free_coherent(&gpu->pdev->dev, GPGPU_V2_TABLE_BYTES, page->cpu, page->dma);
        page->cpu = NULL;
        kfree(page->refs);
        page->refs = NULL;
        atomic64_sub(GPGPU_V2_TABLE_BYTES, &gpu->pt_bytes);
        return -ENOMEM;
    }
    memset(page->cpu, 0, GPGPU_V2_TABLE_BYTES);
    gpgpu_count(gpu, GS_PT_ALLOCS, 1);
    gpgpu_peak(&gpu->peak_pt_bytes, atomic64_read(&gpu->pt_bytes));
    return 0;
}

/* NULL页表示稀疏空洞或分配失败，统一回滚可以直接遍历全部L2槽。
 * 只有image最后引用归零后调用，不能在UNMAP接受时释放硬件仍可能读取的表。 */
static void pt_free(struct gpgpu_accel *gpu, struct gpgpu_pt_page *page)
{
    if (!page->cpu)
        return;
    if (!refcount_dec_and_test(page->refs)) return;
    dma_free_coherent(&gpu->pdev->dev, GPGPU_V2_TABLE_BYTES, page->cpu, page->dma);
    kfree(page->refs);
    atomic64_sub(GPGPU_V2_TABLE_BYTES, &gpu->pt_bytes);
}

/* drm_gpuvm最后put后的底层析构。外层image_release已移除全部映射并放BO；
 * 此处只退表内存，最后才归还image额外取得的DRM引用。 */
static void image_free(struct drm_gpuvm *vm)
{
    struct gpgpu_vm_image *image = container_of(vm, struct gpgpu_vm_image, vm);
    unsigned i;
    struct drm_device *drm = &image->gpu->drm;

    for (i = 0; i < GPGPU_V2_ENTRIES; i++)
        pt_free(image->gpu, &image->l2[i]);
    pt_free(image->gpu, &image->root);
    gpgpu_count(image->gpu, GS_IMAGES, -1);
    kvfree(image);
    drm_dev_put(drm);
}

static void mapping_free(struct gpgpu_vm_image *image, struct drm_gpuva *va)
{
    drm_gpuva_remove(va);
    drm_gem_object_put(va->gem.obj);
    kfree(container_of(va, struct gpgpu_mapping, va));
    image->mappings--;
    gpgpu_count(image->gpu, GS_MAPPINGS, -1);
}

static void image_release(struct kref *ref)
{
    struct gpgpu_vm_image *image = container_of(ref, struct gpgpu_vm_image, ref);
    struct drm_gpuva *va, *next;

    /* 只有planned/active/job的所有引用归零才进入这里；UNMAP ioctl返回并
     * 不意味着设备已放弃旧根。drm_gpuvm_put要求树已清空，逐节点归还BO。 */
    drm_gpuvm_for_each_va_safe(va, next, &image->vm)
        mapping_free(image, va);
    drm_gpuvm_put(&image->vm);
}

struct gpgpu_vm_image *gpgpu_vm_get(struct gpgpu_vm_image *image)
{
    if (image)
        kref_get(&image->ref);
    return image;
}

void gpgpu_vm_put(struct gpgpu_vm_image *image)
{
    if (image)
        kref_put(&image->ref, image_release);
}

/* 每个版本的每段映射都独立get BO：关闭应用handle不会撤销在途页表的存储。
 * 新节点尚未进入区间树，插入失败时由mapping_insert负责放这份引用。 */
static struct gpgpu_mapping *mapping_alloc(const struct drm_gpuva_op_map *op, u16 perms)
{
    struct gpgpu_mapping *map = kzalloc(sizeof(*map), GFP_KERNEL);

    if (map) {
        drm_gpuva_init_from_op(&map->va, op);
        drm_gem_object_get(op->gem.obj);
        map->perms = perms;
    }
    return map;
}

/* 接收map所有权，无论成功/失败调用者都不能再次释放；先检查节点额度，
 * 再由框架拒绝重叠区间。部分UNMAP产生左右残片也会消耗节点数。 */
static int mapping_insert(struct gpgpu_vm_image *image, struct gpgpu_mapping *map)
{
    int ret;

    if (image->mappings == GPGPU_VM_MAX_MAPPINGS)
        ret = -E2BIG;
    else
        ret = drm_gpuva_insert(&image->vm, &map->va);
    if (ret) {
        drm_gem_object_put(map->va.gem.obj);
        kfree(map);
    } else {
        image->mappings++;
        gpgpu_count(image->gpu, GS_MAPPINGS, 1);
    }
    return ret;
}

static int unmap_step(struct drm_gpuva_op *op, void *data)
{
    struct gpgpu_vm_image *image = data;

    mapping_free(image, op->unmap.va);
    return 0;
}

/* 这里的remap是框架为部分UNMAP生成的拆分步骤，不等于用户REMAP ioctl。
 * 左右残片保留原权限/BO偏移；任何后续失败只破坏未发布副本，整批可丢弃。 */
static int remap_step(struct drm_gpuva_op *op, void *data)
{
    struct gpgpu_vm_image *image = data;
    struct gpgpu_mapping *old = container_of(op->remap.unmap->va, struct gpgpu_mapping, va);
    struct gpgpu_mapping *prev = NULL, *next = NULL;
    int ret;

    /* 用框架计算部分 UNMAP 的左右残片；先分配并持有 BO，再删除旧节点。 */
    if (op->remap.prev) {
        prev = mapping_alloc(op->remap.prev, old->perms);
        if (!prev)
            return -ENOMEM;
    }
    if (op->remap.next) {
        next = mapping_alloc(op->remap.next, old->perms);
        if (!next) {
            if (prev) {
                drm_gem_object_put(prev->va.gem.obj);
                kfree(prev);
            }
            return -ENOMEM;
        }
    }
    mapping_free(image, &old->va);
    ret = prev ? mapping_insert(image, prev) : 0;
    if (ret) {
        if (next) {
            drm_gem_object_put(next->va.gem.obj);
            kfree(next);
        }
        return ret;
    }
    return next ? mapping_insert(image, next) : 0;
}

static const struct drm_gpuvm_ops vm_ops = {
    .vm_free = image_free,
    .sm_step_unmap = unmap_step,
    .sm_step_remap = remap_step,
};

/* 建一个空的CPU区间树和零根表；L2延后按需分配。
 * 这里不写设备寄存器，所以构造失败不影响active根或任何在途job。 */
static struct gpgpu_vm_image *image_new(struct gpgpu_file *ctx)
{
    struct gpgpu_vm_image *image = kvzalloc(sizeof(*image), GFP_KERNEL);
    int ret;

    if (!image)
        return ERR_PTR(-ENOMEM);
    /* root固定8KiB；l2按覆盖的4MiB区间延迟分配，空洞不分配整棵页表。 */
    image->gpu = ctx->gpu;
    /* vm的fini先put DRM再回调vm_free；额外引用覆盖回调中的coherent释放。 */
    drm_dev_get(&ctx->gpu->drm);
    gpgpu_count(ctx->gpu, GS_IMAGES, 1);
    kref_init(&image->ref);
    drm_gpuvm_init(&image->vm, "gpgpu-immutable-vm", 0, &ctx->gpu->drm,
                    ctx->vm_resv, GPGPU_V2_GPUVA_MIN,
                    GPGPU_V2_GPUVA_LIMIT - GPGPU_V2_GPUVA_MIN, 0, 0, &vm_ops);
    ret = pt_alloc(ctx->gpu, &image->root);
    if (ret) {
        gpgpu_vm_put(image);
        return ERR_PTR(ret);
    }
    return image;
}

/* 独立open创建GPUVM：拿有限硬件槽、记录代次、建立私有resv与空计划。
 * 旧ABI没有GPUVM则直接返回；失败由外层fini按已设置成员逆序回收。 */
int gpgpu_vm_file_init(struct gpgpu_file *ctx)
{
    int id;

    if (!ctx->gpu->gpuvm)
        return 0;
    id = ida_alloc_range(&ctx->gpu->context_ids, 1, GPGPU_V2_MAX_CONTEXTS, GFP_KERNEL);
    if (id < 0)
        return id;
    ctx->context_id = id;
    ctx->vm_epoch = READ_ONCE(ctx->gpu->reset_epoch);
    ctx->content_epoch = READ_ONCE(ctx->gpu->content_epoch);
    ctx->vm_resv = drm_gpuvm_resv_object_alloc(&ctx->gpu->drm);
    if (!ctx->vm_resv)
        return -ENOMEM;
    ctx->planned = image_new(ctx);
    if (IS_ERR(ctx->planned)) {
        int ret = PTR_ERR(ctx->planned);

        ctx->planned = NULL;
        return ret;
    }
    return 0;
}

/* ring_lock 保护单驻留 context 与 active 引用；这里只转移所有权，不做 GEM put。 */
struct gpgpu_vm_image *gpgpu_vm_hw_clear(struct gpgpu_accel *gpu)
{
    struct gpgpu_vm_image *old = gpu->active_image;

    gpu->active_image = NULL;
    gpu->hw_context = 0;
    gpu->hw_generation = 0;
    return old;
}

/* ctx最后引用的可睡眠析构，不在普通postclose里强行拆仍被job使用的VM。
 * 先停止/销毁自己的硬件槽，再放active/planned/排序fence，最后归还ID。 */
void gpgpu_vm_file_fini(struct gpgpu_file *ctx)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    struct gpgpu_vm_image *old = NULL;
    unsigned long flags;
    int idx;

    if (!ctx->context_id)
        return;
    if (drm_dev_enter(&gpu->drm, &idx)) {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        /* ctx 最后一个引用消失意味着其 job 已结束，不会与本 context DMA 并发。 */
        if (gpu->hw_context == ctx->context_id && !gpu->pending) {
            writel(GPGPU_QUEUE_CTRL_STOP, gpu->bar0 + GPGPU_REG_QUEUE_CTRL);
            writel(ctx->context_id, gpu->bar0 + GPGPU_V2_REG_CTX_SELECT);
            writel(GPGPU_V2_CTX_DESTROY, gpu->bar0 + GPGPU_V2_REG_CTX_CTRL);
            old = gpgpu_vm_hw_clear(gpu);
            /* 停队列只为销毁槽；全局ring还服务旧v1任务，不能让close永久留下STOP。 */
            writel(GPGPU_QUEUE_CTRL_ENABLE, gpu->bar0 + GPGPU_REG_QUEUE_CTRL);
        }
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    gpgpu_vm_put(old);
    gpgpu_vm_put(ctx->planned);
    dma_fence_put(ctx->last_vm_fence);
    if (ctx->vm_resv)
        drm_gem_object_put(ctx->vm_resv);
    ida_free(&gpu->context_ids, ctx->context_id);
}

struct emit_state { struct gpgpu_vm_image *image; struct gpgpu_mapping *map; };
/* gpgpu_bo_dma_pages逐页回调：VA拆成10位目录+10位叶索引+12位页内偏移。
 * 目录保存L2的DMA地址，叶保存SYSTEM DMA地址或VRAM offset，并编码R/W/X。
 * 使用显式小端格式，不能让宿主CPU字节序决定设备线协议。 */
static int emit_pte(void *data, u64 offset, u64 addr, bool vram)
{
    struct emit_state *state = data;
    struct gpgpu_vm_image *image = state->image;
    u64 va = state->map->va.va.addr + offset;
    unsigned dir = va >> 22, leaf = (va >> 12) & (GPGPU_V2_ENTRIES - 1);
    u64 flags = GPGPU_V2_PTE_VALID;
    int ret;

    if (!image->l2[dir].cpu) {
        ret = pt_alloc(image->gpu, &image->l2[dir]);
        if (ret)
            return ret;
        image->root.cpu[dir] = cpu_to_le64(image->l2[dir].dma |
                                      GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_TABLE);
    }
    /* 在发布/暂停维护之外预先独占化，notifier和fault补页不再申请表内存。
     * 先分配复制成功才put旧共享引用，失败不会破坏原image。 */
    if (refcount_read(image->l2[dir].refs) > 1) {
        struct gpgpu_pt_page fresh = { 0 };

        ret = pt_alloc(image->gpu, &fresh);
        if (ret) return ret;
        memcpy(fresh.cpu, image->l2[dir].cpu, GPGPU_V2_TABLE_BYTES);
        gpgpu_count(image->gpu, GS_PT_COPIED_BYTES, GPGPU_V2_TABLE_BYTES);
        pt_free(image->gpu, &image->l2[dir]);
        image->l2[dir] = fresh;
        image->root.cpu[dir] = cpu_to_le64(fresh.dma | GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_TABLE);
    }
    if (state->map->perms & GPGPU_ACCEL_PERM_READ) flags |= GPGPU_V2_PTE_READ;
    if (state->map->perms & GPGPU_ACCEL_PERM_WRITE) flags |= GPGPU_V2_PTE_WRITE;
    if (state->map->perms & GPGPU_ACCEL_PERM_EXEC) flags |= GPGPU_V2_PTE_EXEC;
    if (vram) flags |= GPGPU_V2_PTE_VRAM;
    image->l2[dir].cpu[leaf] = cpu_to_le64(addr | flags);
    return 0;
}

/* submit_lock内执行：克隆planned -> 按顺序应用batch -> 从最终树生成全部PTE。
 * 同batch后续操作能看见前一操作；任何一项失败返回ERR_PTR，原planned不变。
 * 成功返回image的一份引用；外层发布syncobj失败也仍可整份丢弃。 */
static struct gpgpu_vm_image *gpgpu_vm_batch_build(struct gpgpu_file *ctx, struct drm_file *file,
                                    const struct drm_gpgpu_bind_op *ops, unsigned count)
{
    struct gpgpu_vm_image *image = image_new(ctx);
    struct drm_gpuva *va;
    unsigned i;
    int ret = -ENOMEM;

    if (IS_ERR(image))
        return image;
    /* 先克隆元数据，全部操作/填表成功才允许外层publish；失败不动planned。
     * 这里有意采用全根重建，正确性容易审计，但不是范围COW性能实现。 */
    drm_gpuvm_for_each_va(va, &ctx->planned->vm) {
        struct drm_gpuva_op_map op = { .va = { va->va.addr, va->va.range },
                                      .gem = { va->gem.offset, va->gem.obj } };
        struct gpgpu_mapping *map = mapping_alloc(&op,
                                container_of(va, struct gpgpu_mapping, va)->perms);
        if (!map) {
            ret = -ENOMEM;
            goto fail;
        }
        ret = mapping_insert(image, map);
        if (ret)
            goto fail;
    }
    for (i = 0; i < count; i++) {
        const struct drm_gpgpu_bind_op *op = &ops[i];
        struct drm_gem_object *obj;
        struct gpgpu_mapping *map;
        struct drm_gpuva_op_map request;

        ret = -EINVAL;
        if (!op->bytes || !IS_ALIGNED(op->gpuva | op->bo_offset | op->bytes, PAGE_SIZE) ||
            !drm_gpuvm_range_valid(&image->vm, op->gpuva, op->bytes) ||
            op->op < GPGPU_ACCEL_BIND_MAP || op->op > GPGPU_ACCEL_BIND_REMAP)
            goto fail;
        /* UNMAP不需要handle权限，但只能改变当前file的VA树；不允许附带
         * 无意义BO/权限字段，避免将来扩展时产生模糊的旧程序行为。 */
        if (op->op == GPGPU_ACCEL_BIND_UNMAP) {
            if (op->handle || op->perms || op->bo_offset)
                goto fail;
            ret = drm_gpuvm_sm_unmap(&image->vm, image, op->gpuva, op->bytes);
            if (ret)
                goto fail;
            continue;
        }
        if (!op->perms || (op->perms & ~(GPGPU_ACCEL_PERM_READ |
                GPGPU_ACCEL_PERM_WRITE | GPGPU_ACCEL_PERM_EXEC)) ||
            ((op->perms & GPGPU_ACCEL_PERM_WRITE) && !(op->perms & GPGPU_ACCEL_PERM_READ)))
            goto fail;
        /* submit_lock 保护范围保留表与 planned；普通BO不得覆盖已注册CPU VA。
         * UNMAP不影响userptr的保留范围；注销后才能在该GPUVA绑定普通BO。 */
        if (gpgpu_userptr_overlap(ctx, op->gpuva, op->bytes)) {
            ret = -EEXIST;
            goto fail;
        }
        obj = drm_gem_object_lookup(file, op->handle);
        if (!obj) {
            ret = -ENOENT;
            goto fail;
        }
        if (op->bo_offset > obj->size || op->bytes > obj->size - op->bo_offset) {
            drm_gem_object_put(obj);
            goto fail;
        }
        if (op->op == GPGPU_ACCEL_BIND_MAP &&
            !drm_gpuvm_interval_empty(&image->vm, op->gpuva, op->bytes)) {
            drm_gem_object_put(obj);
            ret = -EEXIST;
            goto fail;
        }
        /* 用户REMAP先在副本拆除目标范围，再放入新BO；不原地改活跃PTE。 */
        if (op->op == GPGPU_ACCEL_BIND_REMAP) {
            ret = drm_gpuvm_sm_unmap(&image->vm, image, op->gpuva, op->bytes);
            if (ret) {
                drm_gem_object_put(obj);
                goto fail;
            }
        }
        request = (struct drm_gpuva_op_map) { .va = { op->gpuva, op->bytes },
                                            .gem = { op->bo_offset, obj } };
        map = mapping_alloc(&request, op->perms);
        drm_gem_object_put(obj);
        if (!map) {
            ret = -ENOMEM;
            goto fail;
        }
        ret = mapping_insert(image, map);
        if (ret)
            goto fail;
    }
    if (!count && READ_ONCE(userptr_l2_cow)) {
        /* 只有无bind操作时才能共享原计划的物理表。根始终独占；有userptr
         * 叶的目录会在emit_pte中先复制，未改动普通BO目录可一直共享。 */
        memcpy(image->root.cpu, ctx->planned->root.cpu, GPGPU_V2_TABLE_BYTES);
        gpgpu_count(image->gpu, GS_PT_COPIED_BYTES, GPGPU_V2_TABLE_BYTES);
        for (i = 0; i < GPGPU_V2_ENTRIES; i++) {
            if (!ctx->planned->l2[i].cpu) continue;
            image->l2[i] = ctx->planned->l2[i];
            refcount_inc(image->l2[i].refs);
            gpgpu_count(image->gpu, GS_PT_SHARED, 1);
        }
        return image;
    }
    /* 所有元数据已定稿才填表；SG展开/表分配中途失败同样走整批回滚。 */
    drm_gpuvm_for_each_va(va, &image->vm) {
        struct emit_state state = { image, container_of(va, struct gpgpu_mapping, va) };

        ret = gpgpu_bo_dma_pages(va->gem.obj, va->gem.offset, va->va.range, emit_pte, &state);
        if (ret)
            goto fail;
    }
    return image;
fail:
    gpgpu_vm_put(image); /* 所有修改都发生在未发布快照，丢弃即回滚整个 batch。 */
    return ERR_PTR(ret);
}

/* 只加观测，不改变全根重建、失败回滚或访问对象集合。时间包括clone及
 * PTE构建/失败清理，不能把它标成设备compute时间；纳秒来自内核单调时钟。 */
struct gpgpu_vm_image *gpgpu_vm_batch(struct gpgpu_file *ctx, struct drm_file *file,
                                    const struct drm_gpgpu_bind_op *ops, unsigned count)
{
    u64 start = ktime_get_ns();
    struct gpgpu_vm_image *image = gpgpu_vm_batch_build(ctx, file, ops, count);
    gpgpu_count(ctx->gpu, GS_PT_BUILD_NS, ktime_get_ns() - start);
    return image;
}

/* CPU侧提交预检：允许跨多个相邻映射，但不允许空洞或任一段权限不足。
 * 这只检查入口/已知COPY范围；恶意kernel动态生成的地址还由设备逐次检查。 */
int gpgpu_vm_range(struct gpgpu_vm_image *image, u64 addr, u64 bytes, unsigned perms)
{
    if (!bytes || !drm_gpuvm_range_valid(&image->vm, addr, bytes))
        return -EINVAL;
    while (bytes) {
        /* find 要求地址/长度完全相等；find_first 才是包含当前字节的区间查询。 */
        struct drm_gpuva *va = drm_gpuva_find_first(&image->vm, addr, 1);
        u64 chunk;

        if (!va || (container_of(va, struct gpgpu_mapping, va)->perms & perms) != perms)
            return -EACCES;
        chunk = min(bytes, va->va.addr + va->va.range - addr);
        addr += chunk;
        bytes -= chunk;
    }
    return 0;
}

/* 首版COPY不承诺memmove语义。VA不相交仍可能映射到同一共享backing，
 * 以共享resv和BO内实际区间识别别名；有界映射数下采用两层遍历。 */
bool gpgpu_vm_copy_overlap(struct gpgpu_vm_image *image, u64 src, u64 dst, u64 bytes)
{
    struct drm_gpuva *s, *d;

    /* 不同 GPUVA 也可能别名到同一 BO/resv，按实际 backing 偏移拒绝重叠。 */
    drm_gpuvm_for_each_va(s, &image->vm) {
        u64 begin = max(src, s->va.addr), end = min(src + bytes, s->va.addr + s->va.range);

        if (begin >= end)
            continue;
        drm_gpuvm_for_each_va(d, &image->vm) {
            u64 db = max(dst, d->va.addr), de = min(dst + bytes, d->va.addr + d->va.range);
            u64 so = s->gem.offset + begin - s->va.addr, doff = d->gem.offset + db - d->va.addr;

            if (db < de && s->gem.obj->resv == d->gem.obj->resv &&
                so < doff + de - db && doff < so + end - begin)
                return true;
        }
    }
    return false;
}

/* run_job持ring_lock、确认无硬件pending后调用；不再做可能睡眠的分配。
 * 跨file换槽用MMIO CREATE，同槽换根用v2 descriptor REPLACE；同快照可NOP。
 * active先持新引用，旧引用转给job，等整批FENCE/停止ACK后才在free_job归还。 */
int gpgpu_vm_install(struct gpgpu_file *ctx, struct gpgpu_vm_image *image,
                      void *payload, u8 *opcode, struct gpgpu_vm_image **retired)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    u32 op;

    if (READ_ONCE(gpgpu_reuse_vm) && gpu->hw_context == ctx->context_id && gpu->active_image == image) {
        *opcode = GPGPU_CMD_NOP; /* 相同快照直接复用 TLB，不为每次 compute 清缓存。 */
        gpgpu_count(gpu, GS_VM_REUSE, 1);
        return 0;
    }
    if (gpu->hw_context != ctx->context_id) {
        writel(GPGPU_QUEUE_CTRL_STOP, gpu->bar0 + GPGPU_REG_QUEUE_CTRL);
        if (gpu->hw_context) {
            writel(gpu->hw_context, gpu->bar0 + GPGPU_V2_REG_CTX_SELECT);
            writel(GPGPU_V2_CTX_DESTROY, gpu->bar0 + GPGPU_V2_REG_CTX_CTRL);
        }
        writel(ctx->context_id, gpu->bar0 + GPGPU_V2_REG_CTX_SELECT);
        writel(lower_32_bits(image->root.dma), gpu->bar0 + GPGPU_V2_REG_CTX_ROOT_LO);
        writel(upper_32_bits(image->root.dma), gpu->bar0 + GPGPU_V2_REG_CTX_ROOT_HI);
        writel(GPGPU_V2_CTX_CREATE, gpu->bar0 + GPGPU_V2_REG_CTX_CTRL);
        if (readl(gpu->bar0 + GPGPU_V2_REG_CTX_STATUS) != GPGPU_V2_CTX_VALID)
            return -EIO;
        gpu->hw_generation = (u64)readl(gpu->bar0 + GPGPU_V2_REG_CTX_EPOCH_HI) << 32 |
                                  readl(gpu->bar0 + GPGPU_V2_REG_CTX_EPOCH_LO);
        gpu->hw_context = ctx->context_id;
        writel(GPGPU_QUEUE_CTRL_ENABLE, gpu->bar0 + GPGPU_REG_QUEUE_CTRL);
        op = GPGPU_V2_BIND_PUBLISH;
        gpgpu_count(gpu, GS_VM_SWITCH, 1);
    } else {
        op = GPGPU_V2_BIND_REPLACE;
        gpu->hw_generation++;
        gpgpu_count(gpu, GS_VM_REPLACE, 1);
    }
    *retired = gpu->active_image; /* 旧根引用转交 job，失效 ACK 后才释放。 */
    gpu->active_image = gpgpu_vm_get(image);
    put_unaligned_le64(image->root.dma, payload + GPGPU_V2_BIND_ROOT_OFF);
    put_unaligned_le32(op, payload + GPGPU_V2_BIND_OP_OFF);
    put_unaligned_le64(gpu->hw_generation, payload + GPGPU_V2_BIND_GENERATION_OFF);
    return 0;
}

/* submit_lock内构建一次性根；普通端仍沿用drm_gpuvm范围/权限/resv校验。
 * SYSTEM叶只写DMA API返回值；CPU VA仅用作GPUVA索引，不强转成物理/DMA地址。
 */
struct gpgpu_vm_image *gpgpu_vm_userptr(struct gpgpu_file *ctx, struct drm_file *file,
                                      u64 start, u64 bytes, u32 perms,
                                      const dma_addr_t *dma)
{
    struct gpgpu_vm_image *image = gpgpu_vm_batch(ctx, file, NULL, 0);
    struct gpgpu_mapping map = { .perms = perms };
    struct emit_state state = { image, &map };
    unsigned i;
    int ret;

    if (IS_ERR(image)) return image;
    if (!drm_gpuvm_interval_empty(&image->vm, start, bytes)) {
        ret = -EEXIST;
        goto fail;
    }
    map.va.va.addr = start;
    for (i = 0; i < bytes / PAGE_SIZE; i++) {
        /* dma=NULL仅用于DEMAND：预分配L2但保留无效叶，避免暂停后再分配
         * 页表失败。临时写出的地址0从未发布给硬件，不把0当有效DMA映射。 */
        ret = emit_pte(&state, (u64)i * PAGE_SIZE, dma ? dma[i] : 0, false);
        if (ret) goto fail;
        if (!dma) {
            u64 va = start + (u64)i * PAGE_SIZE;

            image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)] = 0;
        }
    }
    return image;
fail:
    gpgpu_vm_put(image);
    return ERR_PTR(ret);
}

/* 唯一允许原地补PTE的快照：一次性userptr租期，绝不进入planned。
 * caller持lease_lock和ring_lock，且刚验证同一任务已暂停；随后必须通过
 * INSTALL_ROOT递增物理代次并全TLB失效，不能只写内存就直接RESUME。
 * L2在提交前全部预分配，此处不分配/睡眠，不修改普通BO的不可变映射。 */
void gpgpu_vm_userptr_page(struct gpgpu_vm_image *image, u64 va,
                          dma_addr_t dma, bool write)
{
    u64 pte = dma | GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_READ;

    if (write)
        pte |= GPGPU_V2_PTE_WRITE;
    WRITE_ONCE(image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)],
               cpu_to_le64(pte));
}

/* PRIVATE叶与SYSTEM叶使用同一授权/暂停/ACK协议，唯一差别是地址域。
 * offset来自驱动池内PFN账本，不能由应用输入；设备解码VRAM位后访问BAR2
 * backing。绝不把PRIVATE元数据PFN交给PCI DMA，也不创建RAM shadow。 */
void gpgpu_vm_userptr_private(struct gpgpu_vm_image *image, u64 va, u64 offset, bool write)
{
    u64 pte = offset | GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_READ | GPGPU_V2_PTE_VRAM;

    if (write) pte |= GPGPU_V2_PTE_WRITE;
    WRITE_ONCE(image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)], cpu_to_le64(pte));
}

/* notifier撤销不分配页表：L2已在提交前备齐。caller已确认精确暂停，
 * 清空全部本租期叶，再INSTALL_ROOT/全TLB失效ACK之后才允许归还DMA页。
 * 只清userptr区间，普通BO映射与已提交COPY游标均保留。 */
void gpgpu_vm_userptr_clear(struct gpgpu_vm_image *image, u64 start, u64 bytes)
{
    u64 va;

    for (va = start; va < start + bytes; va += PAGE_SIZE)
        WRITE_ONCE(image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)], 0);
}

/* 已等待当前COPY终态或设置临时根撤销位；不再等待scheduler的回收路径。
 * 不持submit_lock等待硬件；其他context可以运行，ring_lock下仅active仍为临时根
 * 时销毁该槽。排队临时job在超时后由userptr_revoked禁止安装。
 * DESTROY是已有ABI1.1的同步失效ACK；完成寄存器读回后才准许DMA unmap。
 * 若已经切换，之前的换槽ACK已消除旧可达性；reset/unplug同样先停DMA。
 */
void gpgpu_vm_revoke_userptr(struct gpgpu_file *ctx, struct gpgpu_vm_image *image, bool entered)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    struct gpgpu_vm_image *old = NULL;
    unsigned long flags;
    int idx;

    if (!entered && !drm_dev_enter(&gpu->drm, &idx)) {
        wait_for_completion(&gpu->dma_stopped);
        return;
    }

    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (gpu->active_image == image) {
        writel(GPGPU_QUEUE_CTRL_STOP, gpu->bar0 + GPGPU_REG_QUEUE_CTRL);
        writel(ctx->context_id, gpu->bar0 + GPGPU_V2_REG_CTX_SELECT);
        writel(GPGPU_V2_CTX_DESTROY, gpu->bar0 + GPGPU_V2_REG_CTX_CTRL);
        readl(gpu->bar0 + GPGPU_V2_REG_CTX_STATUS);
        old = gpgpu_vm_hw_clear(gpu);
        writel(GPGPU_QUEUE_CTRL_ENABLE, gpu->bar0 + GPGPU_REG_QUEUE_CTRL);
    }
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    gpgpu_vm_put(old);
    if (!entered) drm_dev_exit(idx);
}

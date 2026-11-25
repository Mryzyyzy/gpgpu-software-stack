// SPDX-License-Identifier: GPL-2.0-only
/*
 * GPUVA 元数据交给 drm_gpuvm；页表采用不可变快照。bind 在 ioctl 内完整预检，
 * run_job 只安装已经准备好的根。旧快照由前序/当前 job 引用，ACK 前不能释放。
 * submit_lock 串行化 planned 的克隆与提交，ring_lock 保护 active 根与硬件上下文。
 * image 由 kref 管理：planned/active/job 各持一份，最后一份触发页表回收。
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

/* 只优化无逻辑改动的 userptr 克隆；普通 VM_BIND 继续用易审计的全根重建。
 * 默认关闭，保留可复现的 A/B 基线。共享 L2 绝不原地修改，userptr 覆盖目录先 COW。
 */
static bool userptr_l2_cow;
module_param(userptr_l2_cow, bool, 0600);
MODULE_PARM_DESC(userptr_l2_cow, "userptr根复用普通BO的L2，修改前独占复制；默认保留全根基线");

/* 预扣全设备页表预算，再申请 coherent 表。cpu 用于写 PTE，dma 交给设备，
 * 二者不是同一个数。设备要求 8 KiB 表对齐，数据页仍然是 4 KiB。
 * 失败时已扣预算与已分配内存全部回滚。 */
static int pt_alloc(struct gpgpu_accel *gpu, struct gpgpu_pt_page *page)
{
    int left;

    /* 原子的一次性分配失败：0 命中后自动恢复 -1，不留下持续破坏系统的开关。 */
    do {
        left = atomic_read(&gpu->fail_pt_after);
        if (left < 0)
            break;
    } while (atomic_cmpxchg(&gpu->fail_pt_after, left, left ? left - 1 : -1) != left);
    if (!left)
        return -ENOMEM;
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

/* NULL 页表示稀疏空洞或分配失败，统一回滚可以直接遍历全部 L2 槽。
 * 只有 image 最后引用归零后调用，不能在 UNMAP 接受时释放硬件仍可能读取的表。 */
static void pt_free(struct gpgpu_accel *gpu, struct gpgpu_pt_page *page)
{
    if (!page->cpu)
        return;
    if (!refcount_dec_and_test(page->refs))
        return;
    dma_free_coherent(&gpu->pdev->dev, GPGPU_V2_TABLE_BYTES, page->cpu, page->dma);
    kfree(page->refs);
    atomic64_sub(GPGPU_V2_TABLE_BYTES, &gpu->pt_bytes);
}

/* drm_gpuvm 最后 put 后的底层析构。外层 image_release 已移除全部映射并放 BO；
 * 此处只退表内存，最后才归还 image 额外取得的 DRM 引用。 */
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

/* 从区间树移除 VA，归还 mapping 持有的 BO 引用并释放节点；
 * 调用者负责保证没有并发遍历。 */
static void mapping_free(struct gpgpu_vm_image *image, struct drm_gpuva *va)
{
    drm_gpuva_remove(va);
    drm_gem_object_put(va->gem.obj);
    kfree(container_of(va, struct gpgpu_mapping, va));
    image->mappings--;
    gpgpu_count(image->gpu, GS_MAPPINGS, -1);
}

/* image 最后引用回收：先清空 VA 树并归还 BO，再释放 drm_gpuvm（触发 vm_free）。 */
static void image_release(struct kref *ref)
{
    struct gpgpu_vm_image *image = container_of(ref, struct gpgpu_vm_image, ref);
    struct drm_gpuva *va, *next;

    /* 只有 planned/active/job 的所有引用归零才进入这里；UNMAP ioctl 返回
     * 并不意味着设备已放弃旧根。drm_gpuvm_put 要求树已清空，逐节点归还 BO。 */
    drm_gpuvm_for_each_va_safe(va, next, &image->vm)
        mapping_free(image, va);
    drm_gpuvm_put(&image->vm);
}

/* 取得一份 image 引用；允许 NULL，便于错误路径统一传递。 */
struct gpgpu_vm_image *gpgpu_vm_get(struct gpgpu_vm_image *image)
{
    if (image)
        kref_get(&image->ref);
    return image;
}

/* 释放一份 image 引用；最后一份进入 image_release。 */
void gpgpu_vm_put(struct gpgpu_vm_image *image)
{
    if (image)
        kref_put(&image->ref, image_release);
}

/* 每个版本的每段映射都独立 get BO：关闭应用 handle 不会撤销在途页表的存储。
 * 新节点尚未进入区间树，插入失败时由 mapping_insert 负责放这份引用。 */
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

/* 接收 map 所有权，无论成功/失败调用者都不能再次释放；先检查节点额度，
 * 再由框架拒绝重叠区间。部分 UNMAP 产生的左右残片也会消耗节点数。 */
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

/* 框架的部分 UNMAP 回调：删除 op 指定的 VA，BO 引用随 mapping 一并归还。 */
static int unmap_step(struct drm_gpuva_op *op, void *data)
{
    struct gpgpu_vm_image *image = data;

    mapping_free(image, op->unmap.va);
    return 0;
}

/* 这里的 remap 是框架为部分 UNMAP 生成的拆分步骤，不等于用户 REMAP ioctl。
 * 左右残片保留原权限/BO 偏移；任何后续失败只破坏未发布副本，整批可丢弃。 */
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

/* drm_gpuvm 回调：销毁时释放整棵表，部分 UNMAP 由 sm_step 分批处理。 */
static const struct drm_gpuvm_ops vm_ops = {
    .vm_free = image_free,
    .sm_step_unmap = unmap_step,
    .sm_step_remap = remap_step,
};

/* 建一个空的 CPU 区间树和零根表；L2 延后按需分配。
 * 这里不写设备寄存器，所以构造失败不影响 active 根或任何在途 job。 */
static struct gpgpu_vm_image *image_new(struct gpgpu_file *ctx)
{
    struct gpgpu_vm_image *image = kvzalloc(sizeof(*image), GFP_KERNEL);
    int ret;

    if (!image)
        return ERR_PTR(-ENOMEM);
    /* root 固定 8 KiB；l2 按覆盖的 4 MiB 区间延迟分配，空洞不分配整棵页表。 */
    image->gpu = ctx->gpu;
    /* vm 的 fini 先 put DRM 再回调 vm_free；额外引用覆盖回调中的 coherent 释放。 */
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

/* 独立 open 创建 GPUVM：拿有限硬件槽、记录代次、建立私有 resv 与空计划。
 * 旧 ABI 没有 GPUVM 则直接返回；失败由外层 fini 按已设置成员逆序回收。 */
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

/* ctx 最后引用的可睡眠析构，不在普通 postclose 里强行拆仍被 job 使用的 VM。
 * 先停止/销毁自己的硬件槽，再放 active/planned/排序 fence，最后归还 ID。 */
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
            /* 停队列只为销毁槽；全局 ring 还服务旧 v1 任务，不能让 close 永久留下 STOP。 */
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

/* emit_pte 的回调上下文：目标快照与正在填表的映射。 */
struct emit_state {
    struct gpgpu_vm_image *image;
    struct gpgpu_mapping *map;
};

/* gpgpu_bo_dma_pages 逐页回调：VA 拆成 10 位目录 + 10 位叶索引 + 12 位页内偏移。
 * 目录保存 L2 的 DMA 地址，叶保存 SYSTEM DMA 地址或 VRAM offset，并编码 R/W/X。
 * 使用显式小端格式，不能让宿主 CPU 字节序决定设备线协议。 */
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
    /* 在发布/暂停维护之外预先独占化，notifier 和 fault 补页不再申请表内存。
     * 先分配复制成功才 put 旧共享引用，失败不会破坏原 image。 */
    if (refcount_read(image->l2[dir].refs) > 1) {
        struct gpgpu_pt_page fresh = { 0 };

        ret = pt_alloc(image->gpu, &fresh);
        if (ret)
            return ret;
        memcpy(fresh.cpu, image->l2[dir].cpu, GPGPU_V2_TABLE_BYTES);
        gpgpu_count(image->gpu, GS_PT_COPIED_BYTES, GPGPU_V2_TABLE_BYTES);
        pt_free(image->gpu, &image->l2[dir]);
        image->l2[dir] = fresh;
        image->root.cpu[dir] = cpu_to_le64(fresh.dma | GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_TABLE);
    }
    if (state->map->perms & GPGPU_ACCEL_PERM_READ)
        flags |= GPGPU_V2_PTE_READ;
    if (state->map->perms & GPGPU_ACCEL_PERM_WRITE)
        flags |= GPGPU_V2_PTE_WRITE;
    if (state->map->perms & GPGPU_ACCEL_PERM_EXEC)
        flags |= GPGPU_V2_PTE_EXEC;
    if (vram)
        flags |= GPGPU_V2_PTE_VRAM;
    image->l2[dir].cpu[leaf] = cpu_to_le64(addr | flags);
    return 0;
}

/* submit_lock 内执行：克隆 planned -> 按顺序应用 batch -> 从最终树生成全部 PTE。
 * 同 batch 后续操作能看见前一操作；任何一项失败返回 ERR_PTR，原 planned 不变。
 * 成功返回 image 的一份引用；外层发布 syncobj 失败也仍可整份丢弃。 */
static struct gpgpu_vm_image *
gpgpu_vm_batch_build(struct gpgpu_file *ctx, struct drm_file *file,
                     const struct drm_gpgpu_bind_op *ops, unsigned count)
{
    struct gpgpu_vm_image *image = image_new(ctx);
    struct drm_gpuva *va;
    unsigned i;
    int ret = -ENOMEM;

    if (IS_ERR(image))
        return image;
    /* 先克隆元数据，全部操作/填表成功才允许外层 publish；失败不动 planned。
     * 这里有意采用全根重建，正确性容易审计，但不是范围 COW 的性能实现。 */
    drm_gpuvm_for_each_va(va, &ctx->planned->vm) {
        struct drm_gpuva_op_map op = { .va = { va->va.addr, va->va.range },
                                      .gem = { va->gem.offset, va->gem.obj } };
        struct gpgpu_mapping *map =
            mapping_alloc(&op, container_of(va, struct gpgpu_mapping, va)->perms);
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
        /* UNMAP 不需要 handle 权限，但只能改变当前 file 的 VA 树；不允许附带
         * 无意义 BO/权限字段，避免将来扩展时产生模糊的旧程序行为。 */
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
        /* submit_lock 保护范围保留表与 planned；普通 BO 不得覆盖已注册 CPU VA。
         * UNMAP 不影响 userptr 的保留范围；注销后才能在该 GPUVA 绑定普通 BO。 */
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
        /* 用户 REMAP 先在副本拆除目标范围，再放入新 BO；不原地改活跃 PTE。 */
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
        /* 只有无 bind 操作时才能共享原计划的物理表。根始终独占；含 userptr
         * 叶的目录会在 emit_pte 中先复制，未改动的普通 BO 目录可一直共享。 */
        memcpy(image->root.cpu, ctx->planned->root.cpu, GPGPU_V2_TABLE_BYTES);
        gpgpu_count(image->gpu, GS_PT_COPIED_BYTES, GPGPU_V2_TABLE_BYTES);
        for (i = 0; i < GPGPU_V2_ENTRIES; i++) {
            if (!ctx->planned->l2[i].cpu)
                continue;
            image->l2[i] = ctx->planned->l2[i];
            refcount_inc(image->l2[i].refs);
            gpgpu_count(image->gpu, GS_PT_SHARED, 1);
        }
        return image;
    }
    /* 所有元数据已定稿才填表；SG 展开/表分配中途失败同样走整批回滚。 */
    drm_gpuvm_for_each_va(va, &image->vm) {
        struct emit_state state = { image, container_of(va, struct gpgpu_mapping, va) };

        ret = gpgpu_bo_dma_pages(va->gem.obj, va->gem.offset, va->va.range, emit_pte, &state);
        if (ret)
            goto fail;
    }
    return image;
fail:
    gpgpu_vm_put(image);   /* 所有修改都发生在未发布快照，丢弃即回滚整个 batch。 */
    return ERR_PTR(ret);
}

/* 只加观测，不改变全根重建、失败回滚或访问对象集合。时间包括 clone 及
 * PTE 构建/失败清理，不能把它标成设备 compute 时间；纳秒来自内核单调时钟。 */
struct gpgpu_vm_image *gpgpu_vm_batch(struct gpgpu_file *ctx, struct drm_file *file,
                                      const struct drm_gpgpu_bind_op *ops, unsigned count)
{
    u64 start = ktime_get_ns();
    struct gpgpu_vm_image *image = gpgpu_vm_batch_build(ctx, file, ops, count);
    gpgpu_count(ctx->gpu, GS_PT_BUILD_NS, ktime_get_ns() - start);
    return image;
}

/* CPU 侧提交预检：允许跨多个相邻映射，但不允许空洞或任一段权限不足。
 * 这只检查入口/已知 COPY 范围；恶意 kernel 动态生成的地址还由设备逐次检查。 */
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

/* 首版 COPY 不承诺 memmove 语义。VA 不相交仍可能映射到同一共享 backing，
 * 以共享 resv 和 BO 内实际区间识别别名；有界映射数下采用两层遍历。 */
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

/* run_job 持 ring_lock、确认无硬件 pending 后调用；不再做可能睡眠的分配。
 * 跨 file 换槽用 MMIO CREATE，同槽换根用 v2 descriptor REPLACE；同快照可 NOP。
 * active 先持新引用，旧引用转给 job，等整批 FENCE/停止 ACK 后才在 free_job 归还。 */
int gpgpu_vm_install(struct gpgpu_file *ctx, struct gpgpu_vm_image *image,
                     void *payload, u8 *opcode, struct gpgpu_vm_image **retired)
{
    struct gpgpu_accel *gpu = ctx->gpu;
    u32 op;

    if (READ_ONCE(gpgpu_reuse_vm) && gpu->hw_context == ctx->context_id &&
        gpu->active_image == image) {
        *opcode = GPGPU_CMD_NOP;   /* 相同快照直接复用 TLB，不为每次 compute 清缓存。 */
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
    *retired = gpu->active_image;   /* 旧根引用转交 job，失效 ACK 后才释放。 */
    gpu->active_image = gpgpu_vm_get(image);
    put_unaligned_le64(image->root.dma, payload + GPGPU_V2_BIND_ROOT_OFF);
    put_unaligned_le32(op, payload + GPGPU_V2_BIND_OP_OFF);
    put_unaligned_le64(gpu->hw_generation, payload + GPGPU_V2_BIND_GENERATION_OFF);
    return 0;
}

/* submit_lock 内构建一次性根；普通端仍沿用 drm_gpuvm 范围/权限/resv 校验。
 * SYSTEM 叶只写 DMA API 返回值；CPU VA 仅用作 GPUVA 索引，不强转成物理/DMA 地址。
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

    if (IS_ERR(image))
        return image;
    if (!drm_gpuvm_interval_empty(&image->vm, start, bytes)) {
        ret = -EEXIST;
        goto fail;
    }
    map.va.va.addr = start;
    for (i = 0; i < bytes / PAGE_SIZE; i++) {
        /* dma=NULL 仅用于 DEMAND：预分配 L2 但保留无效叶，避免暂停后再分配
         * 页表失败。临时写出的地址 0 从未发布给硬件，不把 0 当有效 DMA 映射。 */
        ret = emit_pte(&state, (u64)i * PAGE_SIZE, dma ? dma[i] : 0, false);
        if (ret)
            goto fail;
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

/* 唯一允许原地补 PTE 的快照：一次性 userptr 租期，绝不进入 planned。
 * caller 持 lease_lock 和 ring_lock，且刚验证同一任务已暂停；随后必须通过
 * INSTALL_ROOT 递增物理代次并全 TLB 失效，不能只写内存就直接 RESUME。
 * L2 在提交前全部预分配，此处不分配/睡眠，不修改普通 BO 的不可变映射。 */
void gpgpu_vm_userptr_page(struct gpgpu_vm_image *image, u64 va,
                           dma_addr_t dma, bool write)
{
    u64 pte = dma | GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_READ;

    if (write)
        pte |= GPGPU_V2_PTE_WRITE;
    WRITE_ONCE(image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)],
               cpu_to_le64(pte));
}

/* PRIVATE 叶与 SYSTEM 叶使用同一授权/暂停/ACK 协议，唯一差别是地址域。
 * offset 来自驱动池内 PFN 账本，不能由应用输入；设备解码 VRAM 位后访问 BAR2
 * backing。绝不把 PRIVATE 元数据 PFN 交给 PCI DMA，也不创建 RAM shadow。 */
void gpgpu_vm_userptr_private(struct gpgpu_vm_image *image, u64 va, u64 offset, bool write)
{
    u64 pte = offset | GPGPU_V2_PTE_VALID | GPGPU_V2_PTE_READ | GPGPU_V2_PTE_VRAM;

    if (write)
        pte |= GPGPU_V2_PTE_WRITE;
    WRITE_ONCE(image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)],
               cpu_to_le64(pte));
}

/* notifier 撤销不分配页表：L2 已在提交前备齐。caller 已确认精确暂停，
 * 清空全部本租期叶，再 INSTALL_ROOT/全 TLB 失效 ACK 之后才允许归还 DMA 页。
 * 只清 userptr 区间，普通 BO 映射与已提交 COPY 游标均保留。 */
void gpgpu_vm_userptr_clear(struct gpgpu_vm_image *image, u64 start, u64 bytes)
{
    u64 va;

    for (va = start; va < start + bytes; va += PAGE_SIZE)
        WRITE_ONCE(image->l2[va >> 22].cpu[(va >> 12) & (GPGPU_V2_ENTRIES - 1)], 0);
}

/* 已等待当前 COPY 终态或设置临时根撤销位；不再等待 scheduler 的回收路径。
 * 不持 submit_lock 等待硬件；其他 context 可以运行，ring_lock 下仅 active 仍为
 * 临时根时销毁该槽。排队临时 job 在超时后由 userptr_revoked 禁止安装。
 * DESTROY 是已有 ABI1.1 的同步失效 ACK；完成寄存器读回后才准许 DMA unmap。
 * 若已经切换，之前的换槽 ACK 已消除旧可达性；reset/unplug 同样先停 DMA。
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
    if (!entered)
        drm_dev_exit(idx);
}

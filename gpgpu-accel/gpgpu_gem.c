// SPDX-License-Identifier: GPL-2.0-only
/* BO 层管理存储与 CPU 映射，不管理 GPUVA。handle 是 file 内权限，VMA/VM/job
 * 另持 GEM 引用；CPU_PREP/FINI 负责等待/可见性，不是排斥其他进程提交的互斥锁。
 * ctx->bo_lock 保护每 file 的 handle 记录与额度，gpu->memory_lock 保护 VRAM
 * 节点和全局字节账本；BO 在 GEM 最后引用归零后才回收。 */
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include "../include/hw/gpgpu_abi_v6.h"
#include "../include/hw/gpgpu_abi_v5.h"
#include "../include/hw/gpgpu_abi_v4.h"
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include "../include/uapi/drm/gpgpu_accel.h"
#include "gpgpu_gem.h"

/* VRAM 后备对象：drm_mm 节点占用 BAR2 内部相对区间，最后引用释放时交还。 */
struct gpgpu_vram_bo {
    struct drm_gem_object base;
    struct drm_mm_node node;   /* [start, start+size) 是 BAR2 内部偏移，由 memory_lock 保护。 */
};

/* 旧受控 DMA 路径按连续段生成 descriptor：SYSTEM 可能只连续到当前 SG 末尾，
 * VRAM 则连续到对象末尾。返回 space 区分两个地址命名空间，调用者还需分块。
 * 越界或找不到可用段时返回 -EINVAL。 */
int gpgpu_bo_dma_span(struct drm_gem_object *obj, u64 offset, u64 *addr,
                      u64 *length, u8 *space)
{
    struct scatterlist *sg;
    unsigned int i;

    if (offset >= obj->size)
        return -EINVAL;
    if (!gpgpu_is_system(obj)) {
        struct gpgpu_vram_bo *bo = container_of(obj, struct gpgpu_vram_bo, base);

        *addr = bo->node.start + offset;
        *length = obj->size - offset;
        *space = 1;   /* VRAM 内部偏移 */
        return 0;
    }
    /* shmem create/import 已经建立当前设备的 DMA mapping，job 引用固定其寿命。 */
    for_each_sgtable_dma_sg(to_drm_gem_shmem_obj(obj)->sgt, sg, i) {
        if (offset < sg_dma_len(sg)) {
            *addr = sg_dma_address(sg) + offset;
            *length = sg_dma_len(sg) - offset;
            *space = 0;   /* DMA 地址 */
            return 0;
        }
        offset -= sg_dma_len(sg);
    }
    return -EINVAL;
}

/* GPU 页表构建用的遍历器：emit 收到相对映射起点的字节偏移与设备页地址，
 * 失败立即停下，由未发布 image 的统一回滚释放已分配的表。
 * 偏移/长度必须页对齐且不能越过对象范围，否则返回 -EINVAL。 */
int gpgpu_bo_dma_pages(struct drm_gem_object *obj, u64 offset, u64 bytes,
                       int (*emit)(void *, u64, u64, bool), void *data)
{
    struct scatterlist *sg;
    u64 done = 0;
    unsigned i;
    int ret;

    if (!IS_ALIGNED(offset | bytes, PAGE_SIZE) || offset > obj->size ||
        bytes > obj->size - offset)
        return -EINVAL;
    if (!gpgpu_is_system(obj)) {
        struct gpgpu_vram_bo *bo = container_of(obj, struct gpgpu_vram_bo, base);

        for (; done < bytes; done += PAGE_SIZE) {
            ret = emit(data, done, bo->node.start + offset + done, true);
            if (ret)
                return ret;
        }
        return 0;
    }
    /* offset 只在开头跨 SG 消耗一次，之后顺序展开，避免每个 PTE 重扫 SG 形成 O(P*S)。 */
    for_each_sgtable_dma_sg(to_drm_gem_shmem_obj(obj)->sgt, sg, i) {
        u64 addr = sg_dma_address(sg), length = sg_dma_len(sg), at;

        if (offset >= length) {
            offset -= length;
            continue;
        }
        addr += offset;
        length = min(length - offset, bytes - done);
        offset = 0;
        if (!IS_ALIGNED(addr | length, PAGE_SIZE))
            return -EOPNOTSUPP;
        for (at = 0; at < length; at += PAGE_SIZE) {
            ret = emit(data, done + at, addr + at, false);
            if (ret)
                return ret;
        }
        done += length;
        if (done == bytes)
            return 0;
    }
    return -EINVAL;
}

/* 一个 file 对某 BO 的附加记录；obj 由 GEM handle 保活，这里不再额外 get。
 * 同 BO 的多个 handle 共享 PREP 状态，但各 handle 分别计入本 file 资源额度。 */
struct gpgpu_file_bo {
    struct list_head link;
    struct drm_gem_object *obj;
    unsigned int handles;   /* 本 file 的 handle 计数，不是 BO 全局引用计数。 */
    u32 cpu_access;   /* 当前 PREP 的访问方向；0 表示未持有 CPU 访问权。 */
};

/* 参数更新与消费使用同一把锁，保证并行 ioctl 中只有一次命中 0。
 * 正数只计算实际进入分配/导入阶段的调用，参数全局作用于所有设备。
 */
static DEFINE_MUTEX(gpgpu_fault_lock);
static int fail_alloc_after = -1;   /* 剩余放行次数；-1 表示关闭。 */
static int fail_import_after = -1;   /* 同上，作用于 PRIME 导入。 */

/* 故障注入参数 setter：校验取值后加锁写入，供并行 ioctl 读取。 */
static int gpgpu_fault_set(const char *value, const struct kernel_param *kp)
{
    int n, ret = kstrtoint(value, 0, &n);

    if (ret)
        return ret;
    if (n < -1)
        return -EINVAL;
    mutex_lock(&gpgpu_fault_lock);
    *(int *)kp->arg = n;
    mutex_unlock(&gpgpu_fault_lock);
    return 0;
}

/* 故障注入参数 getter：与 set 共用锁，避免读到半更新值。 */
static int gpgpu_fault_get(char *buf, const struct kernel_param *kp)
{
    int ret;

    mutex_lock(&gpgpu_fault_lock);
    ret = param_get_int(buf, kp);
    mutex_unlock(&gpgpu_fault_lock);
    return ret;
}

static const struct kernel_param_ops gpgpu_fault_ops = {
    .set = gpgpu_fault_set,
    .get = gpgpu_fault_get,
};
module_param_cb(fail_alloc_after, &gpgpu_fault_ops, &fail_alloc_after, 0600);
module_param_cb(fail_import_after, &gpgpu_fault_ops, &fail_import_after, 0600);
MODULE_PARM_DESC(fail_alloc_after, "BO创建：-1关闭，允许N次后注入一次ENOMEM");
MODULE_PARM_DESC(fail_import_after, "PRIME导入：-1关闭，尝试N次后注入一次ENOMEM");

/* -1 关闭，N 表示放行 N 次，再在 0 处失败一次并减到 -1；不能每次都失败。
 * 只在真实分配/导入阶段消费，参数校验失败不改变后续注入位置。 */
static bool gpgpu_fault_take(int *counter)
{
    bool fail;

    mutex_lock(&gpgpu_fault_lock);
    fail = *counter == 0;
    if (*counter >= 0)
        --*counter;
    mutex_unlock(&gpgpu_fault_lock);
    return fail;
}

/* PRIME 导入路径的故障注入入口，由导入流程在真正分配前消费计数。 */
bool gpgpu_fail_import(void)
{
    return gpgpu_fault_take(&fail_import_after);
}

/* DMA 方向按设备视角命名：CPU 读结果对应设备此前写入，即 FROM_DEVICE。 */
static enum dma_data_direction gpgpu_cpu_direction(u32 access)
{
    if (access == GPGPU_ACCEL_CPU_READ)
        return DMA_FROM_DEVICE;
    if (access == GPGPU_ACCEL_CPU_WRITE)
        return DMA_TO_DEVICE;
    return DMA_BIDIRECTIONAL;
}

/* 在本 file 的 BO 记录链表中按对象查找；须持有 ctx->bo_lock。 */
static struct gpgpu_file_bo *gpgpu_file_find(struct gpgpu_file *ctx,
                                             struct drm_gem_object *obj)
{
    struct gpgpu_file_bo *bo;

    list_for_each_entry(bo, &ctx->bos, link)
        if (bo->obj == obj)
            return bo;
    return NULL;
}

/* GEM 创建/导入 handle 时由框架调用，统一施加 file 额度，避免 PRIME 绕过
 * CREATE 限额。open 回调失败会让 handle 创建失败，因此先计费再交出名字。 */
static int gpgpu_handle_open(struct drm_gem_object *obj, struct drm_file *file)
{
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_file_bo *bo;
    int ret = 0;

    /* 记录的是 file 持有的 handle 计费，不能当作 BO 的全局引用计数。 */
    mutex_lock(&ctx->bo_lock);
    if (ctx->bo_handles >= GPGPU_FILE_MAX_HANDLES ||
        (ctx->bo_bytes > ctx->gpu->file_limit ||
         obj->size > ctx->gpu->file_limit - ctx->bo_bytes)) {
        ret = -EDQUOT;
        goto out;
    }
    bo = gpgpu_file_find(ctx, obj);
    if (!bo) {
        bo = kzalloc(sizeof(*bo), GFP_KERNEL);
        if (!bo) {
            ret = -ENOMEM;
            goto out;
        }
        bo->obj = obj;
        list_add(&bo->link, &ctx->bos);
    }
    ++bo->handles;
    ++ctx->bo_handles;
    ctx->bo_bytes += obj->size;
out:
    mutex_unlock(&ctx->bo_lock);
    return ret;
}

/* 同步本设备自己的 streaming 映射；coherent ring/PTE 不经过此处。
 * 调用者须持有 obj->resv。不创建映射，也不替代等待 fence；PRIME 层另同步
 * 其他 attachment 的设备视角。 */
void gpgpu_system_sync(struct drm_gem_object *obj, bool for_cpu)
{
    struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);

    dma_resv_assert_held(obj->resv);
    if (!shmem->sgt)
        return;
    if (for_cpu)
        dma_sync_sgtable_for_cpu(obj->dev->dev, shmem->sgt, DMA_BIDIRECTIONAL);
    else
        dma_sync_sgtable_for_device(obj->dev->dev, shmem->sgt, DMA_BIDIRECTIONAL);
}

/* 将 CPU 修改交回设备：VRAM 排空 WC 写，导入对象遵守 exporter 协议，
 * 本地 SYSTEM 同步全部已建立 DMA 映射。失败时显式 FINI 保留配对状态供调用者处理。 */
static int gpgpu_cpu_end(struct drm_gem_object *obj, u32 access)
{
    int idx, ret = 0;

    if (!gpgpu_is_system(obj)) {
        /* WC 写入在交回设备前排空；不访问已解除映射的 BAR。 */
        wmb();
        return 0;
    }
    if (drm_gem_is_imported(obj))
        return dma_buf_end_cpu_access(obj->import_attach->dmabuf,
                                      gpgpu_cpu_direction(access));
    /* 与 dma-buf END 一致：设备丢失时不把未执行的同步报告为成功。
     * 最后 handle 的隐式 FINI 即使失败，close 仍继续回收引用和计费。
     */
    if (!drm_dev_enter(obj->dev, &idx))
        return -ENODEV;
    dma_resv_lock(obj->resv, NULL);
    gpgpu_prime_sync_locked(obj, false);
    dma_resv_unlock(obj->resv);
    drm_dev_exit(idx);
    return ret;
}

/* 这里只移除当前 file 的名字/计费，不宣称 BO 已销毁；页表、VMA 和 dma-buf
 * 仍可能持有独立引用。最后 handle 遗漏的 CPU_FINI 也在此兜底配对。 */
static void gpgpu_handle_close(struct drm_gem_object *obj, struct drm_file *file)
{
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_file_bo *bo;

    mutex_lock(&ctx->bo_lock);
    bo = gpgpu_file_find(ctx, obj);
    if (WARN_ON(!bo))
        goto out;
    --ctx->bo_handles;
    ctx->bo_bytes -= obj->size;
    if (!--bo->handles) {
        /* 最后一个 handle 关闭即隐式 FINI，防止用户遗漏配对造成泄漏。
         * VMA 独立持有 GEM 引用，关闭名字不会释放仍在映射的 backing。
         */
        if (bo->cpu_access)
            gpgpu_cpu_end(obj, bo->cpu_access);
        list_del(&bo->link);
        kfree(bo);
    }
out:
    mutex_unlock(&ctx->bo_lock);
}

/* GEM 最后引用归零才进入：先释放 shmem/import 资源，退本地预算，再放 DRM 引用。
 * 读取 device_ref 到局部变量，因为 kfree 之后不能再读 bo 中的任何标记。 */
static void gpgpu_system_free(struct drm_gem_object *obj)
{
    struct gpgpu_system_bo *bo = container_of(to_drm_gem_shmem_obj(obj),
                                              struct gpgpu_system_bo, shmem);
    struct gpgpu_accel *gpu = to_gpgpu(obj->dev);
    struct drm_device *drm = obj->dev;
    bool device_ref = bo->device_ref;

    /* shmem release 区分本地 sgt 与 import attachment，各自只解除一次映射。 */
    drm_gem_shmem_release(&bo->shmem);
    if (bo->accounted) {
        mutex_lock(&gpu->memory_lock);
        gpu->system_bytes -= obj->size;
        mutex_unlock(&gpu->memory_lock);
    }
    kfree(bo);
    if (device_ref)
        gpgpu_count(gpu, GS_SYSTEM_BOS, -1);
    if (device_ref)
        drm_dev_put(drm);
}

/* shmem BO 缺页处理：把 VMA 起点换算成 BO 内页号后插入 RAM PFN。
 * 在 resv 下读取 pages，backing 随 GEM 引用存活。 */
static vm_fault_t gpgpu_system_fault(struct vm_fault *vmf)
{
    struct drm_gem_object *obj = vmf->vma->vm_private_data;
    struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);
    unsigned long offset = vmf->pgoff - drm_vma_node_start(&obj->vma_node);
    vm_fault_t ret = VM_FAULT_SIGBUS;

    /* 7.2 shmem fault 用 VMA 起点作相对下标，无法表达 BO 子范围。
     * 使用 BO fake offset 算下标，也适用于 fork/局部 munmap/mremap。
     * RAM backing 随 GEM 引用存活，不依赖 BAR，unplug 后仍可安全回收。
     */
    dma_resv_lock(obj->resv, NULL);
    if (offset < obj->size >> PAGE_SHIFT && shmem->pages)
        ret = vmf_insert_pfn_prot(vmf->vma, vmf->address,
                                  page_to_pfn(shmem->pages[offset]),
                                  vmf->vma->vm_page_prot);
    dma_resv_unlock(obj->resv);
    return ret;
}

/* VMA 再次打开：沿用 shmem 的引用计数规则。 */
static void gpgpu_system_vm_open(struct vm_area_struct *vma)
{
    drm_gem_shmem_vm_ops.open(vma);
}

/* VMA 关闭：沿用 shmem 的释放规则。 */
static void gpgpu_system_vm_close(struct vm_area_struct *vma)
{
    drm_gem_shmem_vm_ops.close(vma);
}

/* shmem BO 的 VMA 操作：open/close 复用 helper，仅 fault 换成驱动实现。 */
static const struct vm_operations_struct gpgpu_system_vm_ops = {
    .open = gpgpu_system_vm_open,
    .close = gpgpu_system_vm_close,
    .fault = gpgpu_system_fault,
};

/* 校验子范围与共享/不可执行属性后建立懒 fault 映射。
 * 导入对象的 backing 属于 exporter，因此成功时由 exporter VMA 接管引用与 vm_ops。 */
static int gpgpu_system_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    unsigned long start = drm_vma_node_start(&obj->vma_node);
    unsigned long pages = obj->size >> PAGE_SHIFT;
    unsigned long offset;
    int ret;

    if (vma->vm_pgoff < start)
        return -EINVAL;
    offset = vma->vm_pgoff - start;
    if (offset >= pages || vma_pages(vma) > pages - offset ||
        !(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
        return -EINVAL;
    vm_flags_clear(vma, VM_MAYEXEC);
    if (drm_gem_is_imported(obj)) {
        /* shmem helper 的 import mmap 固定 offset=0；这里保留子范围。
         * exporter 的 VMA 接管引用及 vm_ops，不再残留 importer 的指针。
         */
        vma->vm_private_data = NULL;
        vma->vm_ops = NULL;
        ret = dma_buf_mmap(obj->import_attach->dmabuf, vma, offset);
        if (!ret)
            drm_gem_object_put(obj);
        return ret;
    }
    ret = drm_gem_shmem_mmap(to_drm_gem_shmem_obj(obj), vma);
    if (!ret)
        vma->vm_ops = &gpgpu_system_vm_ops;
    return ret;
}

/* 对象回调区分三种生命周期：handle open/close、CPU VMA、对象最后 free。
 * 通用 shmem helper 承担 pin/SG/vmap，驱动只替换确实需要限制/计费的环节。 */
static const struct drm_gem_object_funcs gpgpu_system_funcs = {
    .free = gpgpu_system_free,
    .open = gpgpu_handle_open,
    .close = gpgpu_handle_close,
    .export = gpgpu_prime_export,
    .pin = drm_gem_shmem_object_pin,
    .unpin = drm_gem_shmem_object_unpin,
    .get_sg_table = drm_gem_shmem_object_get_sg_table,
    .vmap = drm_gem_shmem_object_vmap,
    .vunmap = drm_gem_shmem_object_vunmap,
    .mmap = gpgpu_system_mmap,
    .vm_ops = &gpgpu_system_vm_ops,
};

/* 用对象类型而非用户传入 domain 判定，避免把 VRAM 基类误转成 shmem 派生类。 */
bool gpgpu_is_system(struct drm_gem_object *obj)
{
    return obj->funcs == &gpgpu_system_funcs;
}

/* shmem helper 的构造回调只分配派生结构，不抢做 helper 尚未完成的初始化。
 * 外部资源/预算延后到 activate，确保 helper 早期失败可直接释放空壳。 */
struct drm_gem_object *gpgpu_system_alloc(struct drm_device *drm, size_t size)
{
    struct gpgpu_system_bo *bo = kzalloc(sizeof(*bo), GFP_KERNEL);

    if (!bo)
        return ERR_PTR(-ENOMEM);
    bo->shmem.base.funcs = &gpgpu_system_funcs;
    bo->shmem.pages_mark_dirty_on_put = true;
    INIT_LIST_HEAD(&bo->attachments);
    /* helper 尚可能直接 kfree() 初始化失败的对象，此处不能取得外部资源。 */
    return &bo->shmem.base;
}

/* helper 成功后建立设备保活与本地 backing 预算。失败也交对象 free 统一退引用；
 * accounted 只在真正加账后设置，不能在失败路径扣未加过的字节。 */
int gpgpu_system_activate(struct drm_gem_object *obj, bool local)
{
    struct gpgpu_system_bo *bo = container_of(to_drm_gem_shmem_obj(obj),
                                              struct gpgpu_system_bo, shmem);
    struct gpgpu_accel *gpu = to_gpgpu(obj->dev);

    drm_dev_get(obj->dev);
    bo->device_ref = true;
    gpgpu_count(gpu, GS_SYSTEM_BOS, 1);
    /* 导入对象仍须保活 importer device，但物理 backing 不重复记入本地分配字节。 */
    if (!local)
        return 0;
    mutex_lock(&gpu->memory_lock);
    if (obj->size > GPGPU_SYSTEM_MAX_BYTES - gpu->system_bytes) {
        mutex_unlock(&gpu->memory_lock);
        return -EDQUOT;
    }
    gpu->system_bytes += obj->size;
    gpu->peak_system_bytes = max(gpu->peak_system_bytes, gpu->system_bytes);
    bo->accounted = true;
    mutex_unlock(&gpu->memory_lock);
    return 0;
}

/* 最后引用释放才把 drm_mm 区间交还；仅关闭 handle 时不能提前分给另一个 BO。 */
static void gpgpu_vram_free(struct drm_gem_object *obj)
{
    struct gpgpu_vram_bo *bo = container_of(obj, struct gpgpu_vram_bo, base);
    struct drm_device *drm = obj->dev;
    struct gpgpu_accel *gpu = to_gpgpu(drm);

    mutex_lock(&gpu->memory_lock);
    if (drm_mm_node_allocated(&bo->node)) {
        gpgpu_count(gpu, GS_VRAM_BYTES, -obj->size);
        gpgpu_count(gpu, GS_VRAM_BOS, -1);
        drm_mm_remove_node(&bo->node);
    }
    mutex_unlock(&gpu->memory_lock);
    drm_gem_object_release(obj);
    kfree(bo);
    drm_dev_put(drm);
}

/* CPU 真正触碰 VRAM VMA 时才插入 BAR PFN。每次 fault 都做 unplug 保护，
 * 解绑后的旧 VMA 返回 SIGBUS，不能继续把失效 BAR 当作普通 RAM。 */
static vm_fault_t gpgpu_vram_fault(struct vm_fault *vmf)
{
    struct drm_gem_object *obj = vmf->vma->vm_private_data;
    struct gpgpu_vram_bo *bo = container_of(obj, struct gpgpu_vram_bo, base);
    struct gpgpu_accel *gpu = to_gpgpu(obj->dev);
    unsigned long offset = vmf->pgoff - drm_vma_node_start(&obj->vma_node);
    vm_fault_t ret;
    int idx;

    if (offset >= obj->size >> PAGE_SHIFT || !drm_dev_enter(obj->dev, &idx))
        return VM_FAULT_SIGBUS;
    /* BAR2 为 PCI I/O backing，仅插入本对象范围内的 PFN，不能当作 RAM。 */
    ret = vmf_insert_pfn_prot(vmf->vma, vmf->address,
                              ((gpu->vram_base + bo->node.start) >> PAGE_SHIFT) + offset,
                              vmf->vma->vm_page_prot);
    drm_dev_exit(idx);
    return ret;
}

/* VRAM VMA 操作：引用计数由 GEM 通用 helper 负责，fault 逐页插入 BAR PFN。 */
static const struct vm_operations_struct gpgpu_vram_vm_ops = {
    .open = drm_gem_vm_open,
    .close = drm_gem_vm_close,
    .fault = gpgpu_vram_fault,
};

/* 只建立映射属性，具体 PFN 由 fault 逐页插入。WC 适合顺序写，不允许执行，
 * DONTEXPAND/DONTDUMP 防止扩展越出 BO 或把设备窗口当普通匿名内存转储。 */
static int gpgpu_vram_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    unsigned long offset = vma->vm_pgoff - drm_vma_node_start(&obj->vma_node);
    unsigned long pages = obj->size >> PAGE_SHIFT;

    if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC) ||
        offset >= pages || vma_pages(vma) > pages - offset)
        return -EINVAL;
    vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
    vm_flags_clear(vma, VM_MAYEXEC);
    vma->vm_page_prot = pgprot_writecombine(vm_get_page_prot(vma->vm_flags));
    return 0;
}

/* BAR 显存没有实现跨设备 P2P/export 协议；明确拒绝，不能伪造 SYSTEM 页 SG 表。 */
static struct dma_buf *gpgpu_vram_export(struct drm_gem_object *obj, int flags)
{
    return ERR_PTR(-EOPNOTSUPP);
}

/* VRAM 对象回调：不导出、不 pin，mmap 只设属性，实际 PFN 由 fault 插入。 */
static const struct drm_gem_object_funcs gpgpu_vram_funcs = {
    .free = gpgpu_vram_free,
    .open = gpgpu_handle_open,
    .close = gpgpu_handle_close,
    .export = gpgpu_vram_export,
    .mmap = gpgpu_vram_mmap,
    .vm_ops = &gpgpu_vram_vm_ops,
};

/* 邮箱命令同步完成，没有后台清零，因此即使状态失败也可安全回收未发布节点。
 * 每段有界，段间释放邮箱锁/检查在线状态；不持 memory_lock 等待 MMIO。
 * done_seq 与 epoch 共同排除复位后的旧 DONE。序号 0 保留，回绕跳过 0。 */
static int gpgpu_zero_bo(struct gpgpu_accel *gpu, u64 offset, u64 bytes)
{
    while (bytes) {
        u32 chunk = min_t(u64, bytes, GPGPU_V6_ZERO_MAX_BYTES);
        u32 seq, epoch, status, done;
        int idx;

        if (!drm_dev_enter(&gpu->drm, &idx))
            return -ENODEV;
        mutex_lock(&gpu->zero_lock);
        seq = ++gpu->zero_seq;
        if (!seq)
            seq = ++gpu->zero_seq;
        epoch = readl(gpu->bar0 + GPGPU_V6_REG_ZERO_EPOCH);
        writel(lower_32_bits(offset), gpu->bar0 + GPGPU_V6_REG_ZERO_LO);
        writel(upper_32_bits(offset), gpu->bar0 + GPGPU_V6_REG_ZERO_HI);
        writel(chunk, gpu->bar0 + GPGPU_V6_REG_ZERO_LENGTH);
        writel(seq, gpu->bar0 + GPGPU_V6_REG_ZERO_SEQ);
        writel(GPGPU_V6_ZERO_EXEC, gpu->bar0 + GPGPU_V6_REG_ZERO_COMMAND);
        status = readl(gpu->bar0 + GPGPU_V6_REG_ZERO_STATUS);
        done = readl(gpu->bar0 + GPGPU_V6_REG_ZERO_DONE_SEQ);
        if (readl(gpu->bar0 + GPGPU_V6_REG_ZERO_EPOCH) != epoch)
            status = GPGPU_V6_ZERO_IO_ERROR;
        mutex_unlock(&gpu->zero_lock);
        drm_dev_exit(idx);
        if (status != GPGPU_V6_ZERO_DONE || done != seq)
            return -EIO;
        offset += chunk;
        bytes -= chunk;
        cond_resched();
    }
    return 0;
}

/* 只读查询不改变旧 QUERY 布局；所有输出字段的输入值必须为 0。 */
int gpgpu_memory_info(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct drm_gpgpu_memory_info *a = data;
    int idx;

    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->vram_bytes || a->max_vram_bo ||
        a->file_bytes || a->system_bytes || a->zero_chunk_bytes || a->access_words)
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    a->vram_bytes = gpu->vram_bytes;
    a->max_vram_bo = gpu->max_vram_bo;
    a->file_bytes = gpu->file_limit;
    a->system_bytes = GPGPU_SYSTEM_MAX_BYTES;
    a->zero_chunk_bytes = gpu->sparse_vram ? GPGPU_V6_ZERO_MAX_BYTES : 0;
    a->access_words = readl(gpu->bar0 + GPGPU_V4_REG_DEVICE_CAPS) & GPGPU_V5_CAP_ACCESS ?
                      readl(gpu->bar0 + GPGPU_V5_REG_ACCESS_WORDS) : 0;
    drm_dev_exit(idx);
    return 0;
}

/* 分配元数据 -> 预留显存区间 -> 清零 -> 创建 mmap 索引；成功才由外层发布 handle。
 * 任一失败统一 put，free 回调依据 node 是否成功插入来决定是否退显存。 */
static struct drm_gem_object *gpgpu_vram_create(struct gpgpu_accel *gpu, u64 bytes)
{
    struct gpgpu_vram_bo *bo;
    int ret;

    bo = kzalloc(sizeof(*bo), GFP_KERNEL);
    if (!bo)
        return ERR_PTR(-ENOMEM);
    bo->base.funcs = &gpgpu_vram_funcs;
    drm_gem_private_object_init(&gpu->drm, &bo->base, bytes);
    drm_dev_get(&gpu->drm);
    mutex_lock(&gpu->memory_lock);
    ret = drm_mm_insert_node_generic(&gpu->vram_mm, &bo->node, bytes,
                                     GPGPU_ACCEL_PAGE_SIZE, 0, DRM_MM_INSERT_BEST);
    mutex_unlock(&gpu->memory_lock);
    if (ret)
        goto fail;
    gpgpu_count(gpu, GS_VRAM_BYTES, bytes);
    gpgpu_count(gpu, GS_VRAM_BOS, 1);
    /* 在发布 handle 前清零；未拿到 handle 的失败对象也可走同一个 free。 */
    if (gpu->sparse_vram) {
        ret = gpgpu_zero_bo(gpu, bo->node.start, bytes);
        if (ret)
            goto fail;   /* 未发布对象，统一 put 退节点和当前量。 */
    } else {
        memset_io(gpu->vram + bo->node.start, 0, bytes);
    }
    wmb();
    ret = drm_gem_create_mmap_offset(&bo->base);
    if (ret)
        goto fail;
    return &bo->base;
fail:
    drm_gem_object_put(&bo->base);
    return ERR_PTR(ret);
}

/* VFS 的 mmap 入口：fake offset 用于查 BO，不等于物理地址或访问凭证。
 * 查找到对象后仍须验证当前 file 授权；取得引用后才可以放查找锁。 */
int gpgpu_gem_mmap(struct file *filp, struct vm_area_struct *vma)
{
    struct drm_file *file = filp->private_data;
    struct drm_device *drm = file->minor->dev;
    struct drm_vma_offset_node *node;
    struct drm_gem_object *obj = NULL;
    unsigned long offset = 0;
    int ret, idx;

    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    /* 普通 drm_gem_mmap 仅精确匹配起点，这里允许对象内部子范围。
     * 查找锁内取得非零引用，锁外检查授权，避免与最终 free 竞争。
     */
    drm_vma_offset_lock_lookup(drm->vma_offset_manager);
    node = drm_vma_offset_lookup_locked(drm->vma_offset_manager,
                                        vma->vm_pgoff, vma_pages(vma));
    if (node) {
        obj = container_of(node, struct drm_gem_object, vma_node);
        if (!kref_get_unless_zero(&obj->refcount))
            obj = NULL;
        else
            offset = vma->vm_pgoff - drm_vma_node_start(node);
    }
    drm_vma_offset_unlock_lookup(drm->vma_offset_manager);
    ret = -EINVAL;
    if (!obj)
        goto out;
    ret = -EACCES;
    /* fake offset 只是查找索引，不是授权；必须再次检查当前 file 的 GEM 访问权限。 */
    if (drm_vma_node_is_allowed(node, file))
        ret = drm_gem_mmap_obj(obj, obj->size - (offset << PAGE_SHIFT), vma);
    drm_gem_object_put(obj);
out:
    drm_dev_exit(idx);
    return ret;
}

/* 校验 ioctl 扩展头：尺寸/版本匹配且 flags/reserved 全为 0，否则由调用者返回
 * -EINVAL。 */
static bool gpgpu_header_ok(u32 size, u32 expected, u32 version, u32 flags,
                            u32 reserved)
{
    return size == expected && version == GPGPU_ACCEL_UAPI_VERSION &&
           !flags && !reserved;
}

/* CREATE 只创建存储和 file-local handle，不创建 GPUVA 映射。
 * 临时 obj 引用最终总是 put：成功时 handle 已经接手，失败时统一触发回收。 */
int gpgpu_bo_create(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_bo_create *args = data;
    struct drm_gem_shmem_object *shmem;
    struct drm_gem_object *obj;
    u64 bytes;
    int ret, idx;

    if (!gpgpu_header_ok(args->size, sizeof(*args), args->version,
                         args->flags, args->reserved) || args->handle ||
        !args->bytes || !IS_ALIGNED(args->bytes, GPGPU_ACCEL_PAGE_SIZE) ||
        (args->domain != GPGPU_ACCEL_DOMAIN_SYSTEM &&
         args->domain != GPGPU_ACCEL_DOMAIN_VRAM))
        return -EINVAL;
    if (check_add_overflow(args->bytes, (u64)PAGE_SIZE - 1, &bytes))
        return -EOVERFLOW;
    bytes &= PAGE_MASK;
    if (bytes > (args->domain == GPGPU_ACCEL_DOMAIN_VRAM ?
                 to_gpgpu(drm)->max_vram_bo : GPGPU_BO_MAX_BYTES))
        return -E2BIG;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    ret = -ENOMEM;
    if (gpgpu_fault_take(&fail_alloc_after))
        goto out;
    if (args->domain == GPGPU_ACCEL_DOMAIN_SYSTEM) {
        shmem = drm_gem_shmem_create(drm, bytes);
        if (IS_ERR(shmem)) {
            ret = PTR_ERR(shmem);
            goto out;
        }
        obj = &shmem->base;
        ret = gpgpu_system_activate(obj, true);
        if (!ret) {
            struct sg_table *sgt = drm_gem_shmem_get_pages_sgt(shmem);

            /* 此 helper 已完成本设备 DMA map，禁止再次 dma_map_sgtable。 */
            if (IS_ERR(sgt))
                ret = PTR_ERR(sgt);
        }
        if (ret)
            goto put;
    } else {
        obj = gpgpu_vram_create(to_gpgpu(drm), bytes);
        if (IS_ERR(obj)) {
            ret = PTR_ERR(obj);
            goto out;
        }
    }
    ret = drm_gem_handle_create(file, obj, &args->handle);
    if (!ret)
        args->bytes = bytes;
put:
    drm_gem_object_put(obj);
out:
    drm_dev_exit(idx);
    return ret;
}

/* lookup 只在当前 file 的 handle 表查询，不能用另一进程碰巧相同的数字访问其 BO。 */
int gpgpu_bo_info(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_bo_info *args = data;
    struct drm_gem_object *obj;

    if (!gpgpu_header_ok(args->size, sizeof(*args), args->version,
                         args->flags, args->reserved) || args->domain || args->bytes)
        return -EINVAL;
    obj = drm_gem_object_lookup(file, args->handle);
    if (!obj)
        return -ENOENT;
    args->domain = gpgpu_is_system(obj) ? GPGPU_ACCEL_DOMAIN_SYSTEM : GPGPU_ACCEL_DOMAIN_VRAM;
    args->bytes = obj->size;
    drm_gem_object_put(obj);
    return 0;
}

/* 返回交给 mmap 的 DRM 虚拟文件偏移；它不泄露 DMA 地址、GPUVA 或 BAR 物理基址。 */
int gpgpu_bo_mmap_offset(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_bo_mmap_offset *args = data;
    struct drm_gem_object *obj;

    if (!gpgpu_header_ok(args->size, sizeof(*args), args->version,
                         args->flags, args->reserved) || args->reserved2 || args->offset)
        return -EINVAL;
    obj = drm_gem_object_lookup(file, args->handle);
    if (!obj)
        return -ENOENT;
    args->offset = drm_vma_node_offset_addr(&obj->vma_node);
    drm_gem_object_put(obj);
    return 0;
}

/* PREP/FINI 共用校验与 file 配对记录。PREP 先等 GPU 使用者，再转换 cache
 * ownership；FINI 方向必须匹配 PREP，成功才清状态。bo_lock 防止本 file 重复
 * PREP/关闭交错，不跨用户读写持锁，也不阻止其他进程提交，应用仍需协调
 * CPU/GPU 并发访问。 */
static int gpgpu_cpu_access(struct drm_device *drm, void *data,
                            struct drm_file *file, bool prep)
{
    struct drm_gpgpu_cpu_access *args = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_file_bo *bo;
    struct drm_gem_object *obj;
    unsigned long timeout;
    long waited;
    int ret = 0, idx;

    if (!gpgpu_header_ok(args->size, sizeof(*args), args->version,
                         args->flags, args->reserved) || !args->access ||
        args->access & ~(GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE) ||
        args->timeout_ns > GPGPU_CPU_TIMEOUT_NS || (!prep && args->timeout_ns))
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    obj = drm_gem_object_lookup(file, args->handle);
    if (!obj) {
        ret = -ENOENT;
        goto exit;
    }
    mutex_lock(&ctx->bo_lock);
    bo = gpgpu_file_find(ctx, obj);
    if (!bo) {
        ret = -ENOENT;
        goto unlock;
    }
    if (prep) {
        if (bo->cpu_access) {
            ret = -EBUSY;
            goto unlock;
        }
        timeout = args->timeout_ns ?
                  max_t(unsigned long, 1, nsecs_to_jiffies(args->timeout_ns)) : 0;
        /* CPU 读只等 writer；CPU 写还要等所有 reader。超时不获得 CPU 接管状态，
         * 因而后续不能误执行一次 FINI，也不能把 cache 同步当完成通知。 */
        waited = dma_resv_wait_timeout(obj->resv,
                                       dma_resv_usage_rw(args->access & GPGPU_ACCEL_CPU_WRITE),
                                       true, timeout);
        if (waited <= 0) {
            ret = waited < 0 ? waited : -ETIMEDOUT;
            goto unlock;
        }
        if (gpgpu_is_system(obj)) {
            if (drm_gem_is_imported(obj)) {
                struct dma_buf *buf = obj->import_attach->dmabuf;

                /* 有界等待已经完成；本地 exporter 跳过其供 DMA_BUF_IOCTL_SYNC
                 * 使用的无限等待阶段，其他 exporter 保留自己的 cache/backing 约定。 */
                ret = gpgpu_prime_begin_cpu_access(buf,
                                                   gpgpu_cpu_direction(args->access));
            } else {
                dma_resv_lock(obj->resv, NULL);
                gpgpu_prime_sync_locked(obj, true);
                dma_resv_unlock(obj->resv);
            }
        } else {
            rmb();
        }
        if (!ret)
            bo->cpu_access = args->access;
    } else {
        if (bo->cpu_access != args->access) {
            ret = -EINVAL;
            goto unlock;
        }
        ret = gpgpu_cpu_end(obj, args->access);
        if (!ret)
            bo->cpu_access = 0;
    }
unlock:
    mutex_unlock(&ctx->bo_lock);
    drm_gem_object_put(obj);
exit:
    drm_dev_exit(idx);
    return ret;
}

/* ioctl 入口：请求 CPU 访问权，成功后才允许用户读写 backing。 */
int gpgpu_cpu_prep(struct drm_device *drm, void *data, struct drm_file *file)
{
    return gpgpu_cpu_access(drm, data, file, true);
}

/* ioctl 入口：归还 CPU 访问权，并完成与 PREP 配对的 cache 同步。 */
int gpgpu_cpu_fini(struct drm_device *drm, void *data, struct drm_file *file)
{
    return gpgpu_cpu_access(drm, data, file, false);
}

/* drmm 动作晚于最后一个持设备引用的 BO；此时 drm_mm 应无分配节点。
 * 这与 PCI remove 立即释放 BAR 是两个不同的资源生命周期。 */
static void gpgpu_memory_release(struct drm_device *drm, void *unused)
{
    struct gpgpu_accel *gpu = to_gpgpu(drm);

    /* 每个 BO 另持 drm_device 引用，直到最后 VMA/dma-buf 释放才到此处。 */
    WARN_ON(gpu->system_bytes);
    drm_mm_takedown(&gpu->vram_mm);
}

/* 初始化 VRAM 分配器与全局锁；注册 drmm 释放动作，失败随设备清理回滚。 */
int gpgpu_gem_init(struct gpgpu_accel *gpu)
{
    mutex_init(&gpu->memory_lock);
    /* 低 4 KiB 永远不分配，避免 null/小偏移访问落在有效对象上。 */
    drm_mm_init(&gpu->vram_mm, GPGPU_ACCEL_PAGE_SIZE,
                gpu->vram_bytes - GPGPU_ACCEL_PAGE_SIZE);
    return drmm_add_action_or_reset(&gpu->drm, gpgpu_memory_release, NULL);
}

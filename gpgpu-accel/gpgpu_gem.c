// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <drm/gpgpu_accel.h>
#include "gpgpu_gem.h"

struct gpgpu_vram_bo {
    struct drm_gem_object base;
    struct drm_mm_node node;
};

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
        *space = 1;
        return 0;
    }
    /* shmem create/import 已经建立当前设备的 DMA mapping，job 引用固定其寿命。 */
    for_each_sgtable_dma_sg(to_drm_gem_shmem_obj(obj)->sgt, sg, i) {
        if (offset < sg_dma_len(sg)) {
            *addr = sg_dma_address(sg) + offset;
            *length = sg_dma_len(sg) - offset;
            *space = 0;
            return 0;
        }
        offset -= sg_dma_len(sg);
    }
    return -EINVAL;
}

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

struct gpgpu_file_bo {
    struct list_head link;
    struct drm_gem_object *obj;
    unsigned int handles;
    u32 cpu_access;
};

/* 参数更新与消费使用同一把锁，保证并行 ioctl 中只有一次命中 0。
 * 正数只计算实际进入分配/导入阶段的调用，参数全局作用于所有设备。
 */
static DEFINE_MUTEX(gpgpu_fault_lock);
static int fail_alloc_after = -1;
static int fail_import_after = -1;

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
MODULE_PARM_DESC(fail_alloc_after, "BO create: -1 disabled, N successes then one ENOMEM");
MODULE_PARM_DESC(fail_import_after, "PRIME import: -1 disabled, N attempts then one ENOMEM");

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

bool gpgpu_fail_import(void)
{
    return gpgpu_fault_take(&fail_import_after);
}

static enum dma_data_direction gpgpu_cpu_direction(u32 access)
{
    if (access == GPGPU_ACCEL_CPU_READ)
        return DMA_FROM_DEVICE;
    if (access == GPGPU_ACCEL_CPU_WRITE)
        return DMA_TO_DEVICE;
    return DMA_BIDIRECTIONAL;
}

static struct gpgpu_file_bo *gpgpu_file_find(struct gpgpu_file *ctx,
                                            struct drm_gem_object *obj)
{
    struct gpgpu_file_bo *bo;

    list_for_each_entry(bo, &ctx->bos, link)
        if (bo->obj == obj)
            return bo;
    return NULL;
}

static int gpgpu_handle_open(struct drm_gem_object *obj, struct drm_file *file)
{
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_file_bo *bo;
    int ret = 0;

    mutex_lock(&ctx->bo_lock);
    if (ctx->bo_handles >= GPGPU_FILE_MAX_HANDLES ||
        obj->size > GPGPU_FILE_MAX_BYTES - ctx->bo_bytes) {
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
                    page_to_pfn(shmem->pages[offset]), vmf->vma->vm_page_prot);
    dma_resv_unlock(obj->resv);
    return ret;
}

static void gpgpu_system_vm_open(struct vm_area_struct *vma)
{
    drm_gem_shmem_vm_ops.open(vma);
}

static void gpgpu_system_vm_close(struct vm_area_struct *vma)
{
    drm_gem_shmem_vm_ops.close(vma);
}

static const struct vm_operations_struct gpgpu_system_vm_ops = {
    .open = gpgpu_system_vm_open,
    .close = gpgpu_system_vm_close,
    .fault = gpgpu_system_fault,
};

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

bool gpgpu_is_system(struct drm_gem_object *obj)
{
    return obj->funcs == &gpgpu_system_funcs;
}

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

int gpgpu_system_activate(struct drm_gem_object *obj, bool local)
{
    struct gpgpu_system_bo *bo = container_of(to_drm_gem_shmem_obj(obj),
                                             struct gpgpu_system_bo, shmem);
    struct gpgpu_accel *gpu = to_gpgpu(obj->dev);

    drm_dev_get(obj->dev);
    bo->device_ref = true;
    gpgpu_count(gpu, GS_SYSTEM_BOS, 1);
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

static const struct vm_operations_struct gpgpu_vram_vm_ops = {
    .open = drm_gem_vm_open,
    .close = drm_gem_vm_close,
    .fault = gpgpu_vram_fault,
};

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

static struct dma_buf *gpgpu_vram_export(struct drm_gem_object *obj, int flags)
{
    return ERR_PTR(-EOPNOTSUPP);
}

static const struct drm_gem_object_funcs gpgpu_vram_funcs = {
    .free = gpgpu_vram_free,
    .open = gpgpu_handle_open,
    .close = gpgpu_handle_close,
    .export = gpgpu_vram_export,
    .mmap = gpgpu_vram_mmap,
    .vm_ops = &gpgpu_vram_vm_ops,
};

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
    memset_io(gpu->vram + bo->node.start, 0, bytes);
    wmb();
    ret = drm_gem_create_mmap_offset(&bo->base);
    if (ret)
        goto fail;
    return &bo->base;
fail:
    drm_gem_object_put(&bo->base);
    return ERR_PTR(ret);
}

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
    if (drm_vma_node_is_allowed(node, file))
        ret = drm_gem_mmap_obj(obj, obj->size - (offset << PAGE_SHIFT), vma);
    drm_gem_object_put(obj);
out:
    drm_dev_exit(idx);
    return ret;
}

static bool gpgpu_header_ok(u32 size, u32 expected, u32 version, u32 flags,
                             u32 reserved)
{
    return size == expected && version == GPGPU_ACCEL_UAPI_VERSION &&
           !flags && !reserved;
}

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
    if (bytes > GPGPU_BO_MAX_BYTES)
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
        timeout = args->timeout_ns ? max_t(unsigned long, 1,
                    nsecs_to_jiffies(args->timeout_ns)) : 0;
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

                /* 已做有界 resv 等待，直接调用 exporter cache 回调。
                 * dma_buf_begin_cpu_access 会再次无限等待，违背 timeout。
                 * exporter 本身的 callback 应只准备 backing/cache；与
                 * DMA_BUF_IOCTL_SYNC 使用的是同一组 begin/end 操作。
                 */
                if (buf->ops->begin_cpu_access)
                    ret = buf->ops->begin_cpu_access(buf,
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

int gpgpu_cpu_prep(struct drm_device *drm, void *data, struct drm_file *file)
{
    return gpgpu_cpu_access(drm, data, file, true);
}

int gpgpu_cpu_fini(struct drm_device *drm, void *data, struct drm_file *file)
{
    return gpgpu_cpu_access(drm, data, file, false);
}

static void gpgpu_memory_release(struct drm_device *drm, void *unused)
{
    struct gpgpu_accel *gpu = to_gpgpu(drm);

    /* 每个 BO 另持 drm_device 引用，直到最后 VMA/dma-buf 释放才到此处。 */
    WARN_ON(gpu->system_bytes);
    drm_mm_takedown(&gpu->vram_mm);
}

int gpgpu_gem_init(struct gpgpu_accel *gpu)
{
    mutex_init(&gpu->memory_lock);
    /* 低 4 KiB 永远不分配，避免 null/小偏移访问落在有效对象上。 */
    drm_mm_init(&gpu->vram_mm, GPGPU_ACCEL_PAGE_SIZE,
                 gpu->vram_bytes - GPGPU_ACCEL_PAGE_SIZE);
    return drmm_add_action_or_reset(&gpu->drm, gpgpu_memory_release, NULL);
}

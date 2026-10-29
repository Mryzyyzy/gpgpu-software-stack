// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/highmem.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_prime.h>
#include "gpgpu_gem.h"

struct gpgpu_prime_attachment {
    struct list_head link;
    struct list_head maps;
    struct device *dev;
};

struct gpgpu_prime_map {
    struct list_head link;
    struct sg_table *sgt;
    enum dma_data_direction direction;
};

static struct gpgpu_system_bo *gpgpu_export_bo(struct drm_gem_object *obj)
{
    return container_of(to_drm_gem_shmem_obj(obj), struct gpgpu_system_bo, shmem);
}

static int gpgpu_dmabuf_attach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    struct drm_gem_object *obj = buf->priv;
    struct gpgpu_prime_attachment *a;
    int ret, idx;

    if (!drm_dev_enter(obj->dev, &idx))
        return -ENODEV;
    a = kzalloc(sizeof(*a), GFP_KERNEL);
    if (!a) {
        ret = -ENOMEM;
        goto exit;
    }
    ret = drm_gem_map_attach(buf, attach);
    if (ret) {
        kfree(a);
        goto exit;
    }
    a->dev = attach->dev;
    INIT_LIST_HEAD(&a->maps);
    attach->priv = a;
    dma_resv_lock(obj->resv, NULL);
    list_add(&a->link, &gpgpu_export_bo(obj)->attachments);
    gpgpu_count(to_gpgpu(obj->dev), GS_ATTACHMENTS, 1);
    dma_resv_unlock(obj->resv);
exit:
    drm_dev_exit(idx);
    return ret;
}

static void gpgpu_dmabuf_detach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    struct drm_gem_object *obj = buf->priv;
    struct gpgpu_prime_attachment *a = attach->priv;

    dma_resv_lock(obj->resv, NULL);
    WARN_ON(!list_empty(&a->maps));
    list_del(&a->link);
    gpgpu_count(to_gpgpu(obj->dev), GS_ATTACHMENTS, -1);
    dma_resv_unlock(obj->resv);
    drm_gem_map_detach(buf, attach);
    kfree(a);
}

static struct sg_table *gpgpu_dmabuf_map(struct dma_buf_attachment *attach,
                                         enum dma_data_direction direction)
{
    struct drm_gem_object *obj = attach->dmabuf->priv;
    struct gpgpu_prime_attachment *a = attach->priv;
    struct gpgpu_prime_map *map;
    struct sg_table *sgt;
    int idx;

    dma_resv_assert_held(obj->resv);
    if (!drm_dev_enter(obj->dev, &idx))
        return ERR_PTR(-ENODEV);
    map = kzalloc(sizeof(*map), GFP_KERNEL);
    if (!map) {
        sgt = ERR_PTR(-ENOMEM);
        goto exit;
    }
    /* get_sg_table 返回全新的未映射表，通用 helper 仅对 attach->dev map
     * 一次。本地 shmem->sgt 已映射，不能将其交给这个 helper 再次 map。
     */
    sgt = drm_gem_map_dma_buf(attach, direction);
    if (IS_ERR(sgt)) {
        kfree(map);
        goto exit;
    }
    map->sgt = sgt;
    map->direction = direction;
    list_add(&map->link, &a->maps);
    gpgpu_count(to_gpgpu(obj->dev), GS_DMA_MAPS, 1);
exit:
    drm_dev_exit(idx);
    return sgt;
}

static void gpgpu_dmabuf_unmap(struct dma_buf_attachment *attach,
                                struct sg_table *sgt,
                                enum dma_data_direction direction)
{
    struct drm_gem_object *obj = attach->dmabuf->priv;
    struct gpgpu_prime_attachment *a = attach->priv;
    struct gpgpu_prime_map *map, *next;

    dma_resv_assert_held(attach->dmabuf->resv);
    list_for_each_entry_safe(map, next, &a->maps, link) {
        if (map->sgt != sgt)
            continue;
        list_del(&map->link);
        gpgpu_count(to_gpgpu(obj->dev), GS_DMA_MAPS, -1);
        drm_gem_unmap_dma_buf(attach, sgt, map->direction);
        kfree(map);
        return;
    }
    WARN_ON_ONCE(1);
}

void gpgpu_prime_sync_locked(struct drm_gem_object *obj, bool for_cpu)
{
    struct drm_gem_shmem_object *shmem = &gpgpu_export_bo(obj)->shmem;
    struct gpgpu_prime_attachment *a;
    struct gpgpu_prime_map *map;

    dma_resv_assert_held(obj->resv);
    /* DMA SG 同步不能替代内核 vmap 别名的 cache 维护：CPU 接管前使旧
     * 别名失效，交回设备前先写回该别名的脏数据，再同步各设备的 SG。
     * shmem 的 vmap/vunmap 也持有同一 resv，计数非零时 vaddr 不会被
     * 并发撤销；无需为了同步额外建立或延长一个 vmap。
     */
    if (refcount_read(&shmem->vmap_use_count) && shmem->vaddr) {
        if (for_cpu)
            invalidate_kernel_vmap_range(shmem->vaddr, obj->size);
        else
            flush_kernel_vmap_range(shmem->vaddr, obj->size);
    }
    gpgpu_system_sync(obj, for_cpu);
    /* DMA 地址属于 attachment 的设备，不能用 exporter 的 dev 同步它。
     * resv 同时保护 attach/map/unmap 与 CPU cache 同步，避免释放中访问。
     */
    list_for_each_entry(a, &gpgpu_export_bo(obj)->attachments, link) {
        list_for_each_entry(map, &a->maps, link) {
            if (for_cpu)
                dma_sync_sgtable_for_cpu(a->dev, map->sgt, map->direction);
            else
                dma_sync_sgtable_for_device(a->dev, map->sgt, map->direction);
        }
    }
}

static int gpgpu_dmabuf_cpu_sync(struct dma_buf *buf, bool for_cpu)
{
    struct drm_gem_object *obj = buf->priv;
    int idx;

    /* unplug 后无法保证各设备映射的同步仍然完成，begin/end 均必须
     * 明确失败。特别是 PREP 后发生 unplug，FINI 不能跳过同步却报成功。
     * backing 的引用和 attachment 仍由独立的释放路径负责回收。
     */
    if (!drm_dev_enter(obj->dev, &idx))
        return -ENODEV;
    dma_resv_lock(obj->resv, NULL);
    gpgpu_prime_sync_locked(obj, for_cpu);
    dma_resv_unlock(obj->resv);
    drm_dev_exit(idx);
    return 0;
}

static int gpgpu_dmabuf_begin_cpu(struct dma_buf *buf, enum dma_data_direction dir)
{
    return gpgpu_dmabuf_cpu_sync(buf, true);
}

static int gpgpu_dmabuf_end_cpu(struct dma_buf *buf, enum dma_data_direction dir)
{
    return gpgpu_dmabuf_cpu_sync(buf, false);
}

static int gpgpu_dmabuf_mmap(struct dma_buf *buf, struct vm_area_struct *vma)
{
    struct drm_gem_object *obj = buf->priv;
    unsigned long pages = obj->size >> PAGE_SHIFT;
    int ret, idx;

    if (vma->vm_pgoff >= pages || vma_pages(vma) > pages - vma->vm_pgoff)
        return -EINVAL;
    if (!drm_dev_enter(obj->dev, &idx))
        return -ENODEV;
    vma->vm_pgoff += drm_vma_node_start(&obj->vma_node);
    ret = drm_gem_mmap_obj(obj, obj->size, vma);
    drm_dev_exit(idx);
    return ret;
}

static const struct dma_buf_ops gpgpu_dmabuf_ops = {
    .attach = gpgpu_dmabuf_attach,
    .detach = gpgpu_dmabuf_detach,
    .map_dma_buf = gpgpu_dmabuf_map,
    .unmap_dma_buf = gpgpu_dmabuf_unmap,
    .release = drm_gem_dmabuf_release,
    .mmap = gpgpu_dmabuf_mmap,
    .vmap = drm_gem_dmabuf_vmap,
    .vunmap = drm_gem_dmabuf_vunmap,
    .begin_cpu_access = gpgpu_dmabuf_begin_cpu,
    .end_cpu_access = gpgpu_dmabuf_end_cpu,
};

struct dma_buf *gpgpu_prime_export(struct drm_gem_object *obj, int flags)
{
    struct dma_buf_export_info info = {
        .exp_name = KBUILD_MODNAME,
        .owner = THIS_MODULE,
        .ops = &gpgpu_dmabuf_ops,
        .size = obj->size,
        .flags = flags,
        .priv = obj,
        .resv = obj->resv,
    };
    struct dma_buf *buf;
    int idx;

    if (!drm_dev_enter(obj->dev, &idx))
        return ERR_PTR(-ENODEV);
    buf = drm_gem_dmabuf_export(obj->dev, &info);
    drm_dev_exit(idx);
    return buf;
}

struct drm_gem_object *gpgpu_prime_import(struct drm_device *drm, struct dma_buf *buf)
{
    struct drm_gem_object *obj;
    int idx;

    if (!buf->size || !IS_ALIGNED(buf->size, PAGE_SIZE))
        return ERR_PTR(-EINVAL);
    if (buf->size > GPGPU_BO_MAX_BYTES)
        return ERR_PTR(-E2BIG);
    if (!drm_dev_enter(drm, &idx))
        return ERR_PTR(-ENODEV);
    /* 自定义 export ops 不会命中 DRM 内建的同设备快速路径；补回该判断，
     * 避免同设备自导入产生无意义 attachment，同时仍接受标准外部 exporter。
     */
    if (buf->ops == &gpgpu_dmabuf_ops &&
        ((struct drm_gem_object *)buf->priv)->dev == drm) {
        obj = buf->priv;
        if (gpgpu_fail_import())
            obj = ERR_PTR(-ENOMEM);
        else
            drm_gem_object_get(obj);
    } else {
        obj = drm_gem_prime_import_dev(drm, buf, drm->dev);
    }
    drm_dev_exit(idx);
    return obj;
}

struct drm_gem_object *gpgpu_prime_import_sg(struct drm_device *drm,
                                            struct dma_buf_attachment *attach,
                                            struct sg_table *sgt)
{
    struct drm_gem_object *obj;
    int ret;

    /* 在 attach/map 已成功后注入，真正覆盖通用 helper 的 unmap/detach/put
     * 错误回收路径。重复 fd->handle 命中 DRM 缓存时不消费故障计数。
     */
    if (gpgpu_fail_import())
        return ERR_PTR(-ENOMEM);
    obj = drm_gem_shmem_prime_import_sg_table(drm, attach, sgt);
    if (IS_ERR(obj))
        return obj;
    ret = gpgpu_system_activate(obj, false);
    if (ret) {
        /* sgt 此时仍归调用者所有，尚未设置 import_attach。 */
        to_drm_gem_shmem_obj(obj)->sgt = NULL;
        drm_gem_object_put(obj);
        return ERR_PTR(ret);
    }
    /* import_attach 与共享 resv 由 drm_gem_prime_import_dev 随后设置。 */
    return obj;
}

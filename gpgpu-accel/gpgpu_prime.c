// SPDX-License-Identifier: GPL-2.0-only
/* PRIME共享backing与dma_resv，不共享另一个file的GPUVA权限。
 * exporter固定页；每个attachment用自己的device建立DMA映射，CPU cache同步
 * 也必须匹配该device/direction。不得把本地已映射sgt交给helper再次map。 */
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/highmem.h>
#include <linux/module.h>
#include <linux/dma-resv.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_prime.h>
#include "gpgpu_gem.h"

/* exporter给每个importer设备一份attachment私有记录。maps可有多次不同方向
 * 的映射；全部使用共享resv串行化，与CPU同步遍历互斥，避免遍历中unmap。 */
struct gpgpu_prime_attachment {
    struct list_head link;
    struct list_head maps;   /* 该attachment上的全部DMA映射，持resv访问。 */
    struct device *dev;   /* 使用这些页的importer设备，不是exporter设备。 */
};

/* attachment 下的一次DMA映射；sgt只在该attachment的dev上有效，
 * direction用于精确unmap和cache同步。 */
struct gpgpu_prime_map {
    struct list_head link;
    struct sg_table *sgt;
    enum dma_data_direction direction;
};

/* 仅SYSTEM BO内嵌shmem；调用者须先确认对象类型。 */
static struct gpgpu_system_bo *gpgpu_export_bo(struct drm_gem_object *obj)
{
    return container_of(to_drm_gem_shmem_obj(obj), struct gpgpu_system_bo, shmem);
}

/* attach建立设备与共享backing的关系并由GEM helper固定页；此时尚未DMA map。
 * attach->dev是使用这些页的设备，不是exporter设备。 */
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

/* 摘除attachment记录并解除GEM固定页；遗留map会在此WARN。
 * 内部自行持resv，调用者不持锁。 */
static void gpgpu_dmabuf_detach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    struct drm_gem_object *obj = buf->priv;
    struct gpgpu_prime_attachment *a = attach->priv;

    /* DMA-BUF调用者先unmap再detach；这里不替调用者补做一次重复的unmap。 */
    dma_resv_lock(obj->resv, NULL);
    WARN_ON(!list_empty(&a->maps));
    list_del(&a->link);
    gpgpu_count(to_gpgpu(obj->dev), GS_ATTACHMENTS, -1);
    dma_resv_unlock(obj->resv);
    drm_gem_map_detach(buf, attach);
    kfree(a);
}

/* map把固定的页翻译成importer可用的DMA地址；同一backing在不同设备上
 * 可能得到不同IOVA，因此不能复用exporter本地sgt中的地址。调用者持resv。 */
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

/* 以返回给调用者的sgt找回原方向，精确撤销一次映射并删除cache同步记录。
 * 已解绑也必须走释放，不把“不能继续工作”解释成“可以跳过unmap”。 */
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

/* 一个共享BO的可见性转换包含CPU vmap别名、本地DMA映射、所有attachment。
 * resv稳定映射集合，但这里不等待fence；等待必须在cache转换之前单独完成。 */
void gpgpu_prime_sync_locked(struct drm_gem_object *obj, bool for_cpu)
{
    struct drm_gem_shmem_object *shmem = &gpgpu_export_bo(obj)->shmem;
    struct gpgpu_prime_attachment *a;
    struct gpgpu_prime_map *map;

    dma_resv_assert_held(obj->resv);
    if (for_cpu)
        gpgpu_count(to_gpgpu(obj->dev), GS_CPU_SYNCS, 1);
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

/* 包住drm_dev_enter与resv锁后执行一次同步；设备unplug时返回-ENODEV。
 * 成功返回0，同步动作本身不返回值。 */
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

/* begin_cpu_access回调：先等相关fence，再做CPU方向的cache同步。
 * 等待必须发生在invalidate之前，失败错误码原样返回。 */
static int gpgpu_dmabuf_begin_cpu(struct dma_buf *buf, enum dma_data_direction dir)
{
    bool write = dir == DMA_TO_DEVICE || dir == DMA_BIDIRECTIONAL;
    long ret;

    /* DMA-BUF核心先调用本回调、之后才做通用fence等待。非一致性DMA不能
     * 先invalidate cache再等设备写完，否则CPU仍可能读到设备写入前的旧数据。 */
    ret = dma_resv_wait_timeout(buf->resv, dma_resv_usage_rw(write), true,
                                MAX_SCHEDULE_TIMEOUT);
    if (ret < 0)
        return ret;
    return gpgpu_dmabuf_cpu_sync(buf, true);
}

/* end_cpu_access回调：把CPU写入刷回并同步所有attachment的DMA映射。 */
static int gpgpu_dmabuf_end_cpu(struct dma_buf *buf, enum dma_data_direction dir)
{
    return gpgpu_dmabuf_cpu_sync(buf, false);
}

/* dma-buf mmap传入的是BO内相对页偏移；GEM mmap使用fake offset空间。
 * 显式转换后仍走本驱动SYSTEM mmap校验，不能直接把偏移当PFN。 */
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

/* vmap/vunmap/release沿用GEM shmem helper；attach/map/unmap与cache同步
 * 由本文件按attachment记录扩展。 */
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

/* CPU_PREP 的 exporter 入口，fence 等待已由调用者完成。 */
int gpgpu_prime_begin_cpu_access(struct dma_buf *buf, enum dma_data_direction dir)
{
    /* importer的CPU_PREP已按用户预算等过resv；对本驱动的exporter直接进入
     * cache阶段，不让新提交的任务把原本有界的等待变成第二次无限等待。
     * 外部exporter仍走自己的回调，其backing准备耗时不受本驱动控制。 */
    if (buf->ops == &gpgpu_dmabuf_ops)
        return gpgpu_dmabuf_cpu_sync(buf, true);
    return buf->ops->begin_cpu_access ? buf->ops->begin_cpu_access(buf, dir) : 0;
}

/* 导出共享存储与同一个resv，helper负责GEM保活和最终release配对。
 * .owner保住exporter模块；这里只承诺SYSTEM，不携带任何GPUVA权限。 */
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

/* 同设备自导入返回原GEM引用；真正跨设备才建立attachment和新的对象外壳。
 * 新外壳共享存储/resv，但有自己的DMA映射和file-local handle。 */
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

/* 通用PRIME已完成attach/map后回调这里；sgt已映射，绝不能再dma_map。
 * 成功后外层helper设置import_attach/shared resv并接手资源；失败前所有权
 * 仍在外层，所以清掉临时shmem->sgt，避免内外层都unmap同一张表。 */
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

/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_GEM_H
#define GPGPU_GEM_H

#include <drm/drm_gem_shmem_helper.h>
#include <linux/dma-direction.h>
#include "gpgpu_drv.h"

/*
 * SYSTEM BO 必须以 shmem 开头，供 shmem create/import helper 安全转换；
 * VRAM BO 另用普通 GEM 类型，绝不借助 domain 强转为 shmem。
 */
struct gpgpu_system_bo {
    struct drm_gem_shmem_object shmem;   /* 必须是首成员，便于 container_of/to_drm_gem_shmem_obj */
    bool accounted;   /* 是否已计入设备 SYSTEM 字节预算；失败/销毁只退账一次 */
    bool device_ref;   /* 激活后持有 DRM 设备引用，覆盖导入/导出后的延长寿命 */
    struct list_head attachments;   /* exporter 的各设备 attachment；持 resv 访问 */
};

/* 容量/BO 查询与创建 */
int gpgpu_memory_info(struct drm_device *, void *, struct drm_file *);
int gpgpu_gem_init(struct gpgpu_accel *gpu);
struct drm_gem_object *gpgpu_system_alloc(struct drm_device *drm, size_t size);
int gpgpu_system_activate(struct drm_gem_object *obj, bool local);
bool gpgpu_is_system(struct drm_gem_object *obj);
int gpgpu_gem_mmap(struct file *filp, struct vm_area_struct *vma);
int gpgpu_bo_create(struct drm_device *, void *, struct drm_file *);
int gpgpu_bo_info(struct drm_device *, void *, struct drm_file *);
int gpgpu_bo_mmap_offset(struct drm_device *, void *, struct drm_file *);
int gpgpu_cpu_prep(struct drm_device *, void *, struct drm_file *);
int gpgpu_cpu_fini(struct drm_device *, void *, struct drm_file *);

/* PRIME/dma-buf 导入导出；失败注入用于验收错误回收路径。 */
bool gpgpu_fail_import(void);
struct dma_buf *gpgpu_prime_export(struct drm_gem_object *obj, int flags);
struct drm_gem_object *gpgpu_prime_import(struct drm_device *, struct dma_buf *);
struct drm_gem_object *gpgpu_prime_import_sg(struct drm_device *,
                                             struct dma_buf_attachment *,
                                             struct sg_table *);

/* 调用者持有 resv；只同步已存在的本地 DMA 映射，不重复 dma_map。 */
void gpgpu_system_sync(struct drm_gem_object *, bool for_cpu);
void gpgpu_prime_sync_locked(struct drm_gem_object *, bool for_cpu);

/* CPU_PREP 已完成有界 resv 等待；这里只执行 exporter 的 cache 阶段。 */
int gpgpu_prime_begin_cpu_access(struct dma_buf *, enum dma_data_direction);

/* 返回从 offset 开始的一段连续 DMA 地址/VRAM offset；不接受用户物理地址。 */
int gpgpu_bo_dma_span(struct drm_gem_object *, u64 offset, u64 *addr,
                      u64 *length, u8 *space);

/* 按 DMA-mapped SG 顺序展开设备页，复杂度 O(SG 数 + 页数)，不逐页重扫 SG。 */
int gpgpu_bo_dma_pages(struct drm_gem_object *, u64 offset, u64 bytes,
                       int (*emit)(void *, u64, u64, bool), void *data);

#endif   /* GPGPU_GEM_H */

/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_DRV_H
#define GPGPU_DRV_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <drm/drm_device.h>
#include <drm/drm_mm.h>

#define GPGPU_BO_MAX_BYTES (64ULL << 20)
#define GPGPU_FILE_MAX_BYTES (128ULL << 20)
#define GPGPU_SYSTEM_MAX_BYTES (256ULL << 20)
#define GPGPU_FILE_MAX_HANDLES 4096U
#define GPGPU_CPU_TIMEOUT_NS 5000000000ULL

struct gpgpu_accel {
    struct drm_device drm;
    struct pci_dev *pdev;
    void __iomem *bar0;
    void __iomem *vram;
    resource_size_t vram_base;
    u64 vram_bytes;
    atomic64_t next_context_id;
    /* 同时保护 drm_mm 和设备级 SYSTEM 配额；不跨用户 CPU 访问持锁。 */
    struct mutex memory_lock;
    struct drm_mm vram_mm;
    u64 system_bytes;
};

struct gpgpu_file {
    u64 logical_context_id;
    /* 保护 handle 计费、同一 file 的 PREP/FINI 配对和关闭清理。 */
    struct mutex bo_lock;
    struct list_head bos;
    u64 bo_bytes;
    unsigned int bo_handles;
};

static inline struct gpgpu_accel *to_gpgpu(struct drm_device *drm)
{
    return container_of(drm, struct gpgpu_accel, drm);
}

#endif

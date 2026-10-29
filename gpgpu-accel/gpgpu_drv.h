/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_DRV_H
#define GPGPU_DRV_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <drm/drm_device.h>
#include <drm/drm_mm.h>
#include <drm/gpu_scheduler.h>
#include <linux/kref.h>
#include <linux/idr.h>

#define GPGPU_BO_MAX_BYTES (64ULL << 20)
#define GPGPU_FILE_MAX_BYTES (128ULL << 20)
#define GPGPU_SYSTEM_MAX_BYTES (256ULL << 20)
#define GPGPU_FILE_MAX_HANDLES 4096U
#define GPGPU_CPU_TIMEOUT_NS 5000000000ULL
#define GPGPU_PENDING_LIMIT 128U

struct gpgpu_hw_fence;
struct gpgpu_vm_image;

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
    void __iomem *doorbell;
    struct drm_gpu_scheduler sched;
    /* submit_lock 串行化 syncobj 点发布；IRQ 不取这个可睡眠锁。 */
    struct mutex submit_lock;
    spinlock_t ring_lock;
    struct delayed_work poll_work;
    struct gpgpu_hw_fence *pending;
    void *ring;
    dma_addr_t ring_dma;
    u32 tail;
    u64 next_seqno, reset_epoch;
    bool stopping;
    unsigned irq_count;
    bool gpuvm;
    struct ida context_ids;
    atomic64_t pt_bytes;
    /* 单引擎只需一个驻留 context；切换时停空队列，销毁旧槽后安装新根。 */
    u32 hw_context;
    u64 hw_generation;
    struct gpgpu_vm_image *active_image;
};

struct gpgpu_file {
    u64 logical_context_id;
    /* 保护 handle 计费、同一 file 的 PREP/FINI 配对和关闭清理。 */
    struct mutex bo_lock;
    struct list_head bos;
    u64 bo_bytes;
    unsigned int bo_handles;
    struct kref ref;
    struct drm_sched_entity entity;
    atomic_t pending_jobs;
    struct gpgpu_accel *gpu;
    u32 context_id;
    u64 vm_epoch;
    struct drm_gem_object *vm_resv;
    struct gpgpu_vm_image *planned;
    struct dma_fence *last_vm_fence;
    u32 fault_reason;
    u64 fault_gpuva;
    struct work_struct release_work;
};

static inline struct gpgpu_accel *to_gpgpu(struct drm_device *drm)
{
    return container_of(drm, struct gpgpu_accel, drm);
}

void gpgpu_file_put(struct gpgpu_file *ctx);
int gpgpu_sched_init(struct gpgpu_accel *gpu);
int gpgpu_sched_module_init(void);
void gpgpu_sched_module_exit(void);
void gpgpu_sched_unplug(struct gpgpu_accel *gpu);
int gpgpu_test_submit(struct drm_device *, void *, struct drm_file *);
int gpgpu_context_status(struct drm_device *, void *, struct drm_file *);
int gpgpu_vm_bind_ioctl(struct drm_device *, void *, struct drm_file *);
int gpgpu_submit_ioctl(struct drm_device *, void *, struct drm_file *);
int gpgpu_copy_ioctl(struct drm_device *, void *, struct drm_file *);
void gpgpu_release_queue(struct work_struct *work);

#endif

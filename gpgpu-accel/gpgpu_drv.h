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

/* 活跃数用于泄漏门禁，累计数用于定位/性能；不能把两种数字混为一谈。 */
enum gpgpu_stat {
    GS_CONTEXTS, GS_JOBS, GS_IMAGES, GS_MAPPINGS, GS_SYSTEM_BOS, GS_VRAM_BOS,
    GS_VRAM_BYTES, GS_ATTACHMENTS, GS_DMA_MAPS, GS_SUBMITTED, GS_RUN, GS_FINISHED,
    GS_ERRORS, GS_IRQ, GS_POLL, GS_RESETS, GS_FULL_RESETS, GS_VM_REUSE,
    GS_VM_REPLACE, GS_VM_SWITCH, GS_DESCRIPTORS, GS_DOORBELLS, GS_COPY_BYTES,
    GS_RUN_NS, GS_TOTAL_NS, GS_PT_ALLOCS, GS_COUNT
};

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
    atomic64_t stats[GS_COUNT];
    atomic64_t peaks[GS_DMA_MAPS + 1], peak_pt_bytes;
    u64 peak_system_bytes; /* memory_lock保护，统计自probe以来的成功分配峰值。 */
    struct list_head contexts; /* submit_lock 保护，只记录仍持有ctx引用的对象。 */
    atomic_t inject_next, fail_pt_after;
    u64 content_epoch; /* full reset推进，旧context不能把清零后的VRAM误当原数据。 */
    u64 last_fault_context, last_fault_gpuva, last_fault_seqno;
    u32 last_fault_reason;
    int last_error;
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
    struct list_head link;
    u64 content_epoch;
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
void gpgpu_debugfs_init(struct drm_minor *minor);
int gpgpu_device_reset(struct gpgpu_accel *, bool full);
extern bool gpgpu_reuse_vm;

static inline void gpgpu_peak(atomic64_t *peak, s64 value)
{
    s64 old = atomic64_read(peak);

    while (value > old && !atomic64_try_cmpxchg(peak, &old, value))
        ;
}

static inline void gpgpu_count(struct gpgpu_accel *gpu, enum gpgpu_stat stat, s64 delta)
{
    s64 now = atomic64_add_return(delta, &gpu->stats[stat]);

    /* 只给当前存活量记峰值，submitted等累计计数不再重复记录。 */
    if (delta > 0 && stat <= GS_DMA_MAPS)
        gpgpu_peak(&gpu->peaks[stat], now);
}

#endif

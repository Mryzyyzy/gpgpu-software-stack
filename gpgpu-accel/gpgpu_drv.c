// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include "../include/uapi/drm/gpgpu_accel.h"
#include "gpgpu_gem.h"
#include "gpgpu_vm.h"

#define GPGPU_PCI_VENDOR 0x1234
#define GPGPU_PCI_DEVICE 0x1337
#define GPGPU_BAR_CTRL 0
#define GPGPU_BAR_VRAM 2
#define GPGPU_BAR_DOORBELL 4
#define GPGPU_REG_ID 0x0000
#define GPGPU_REG_CAPS 0x0008
#define GPGPU_REG_VRAM_LO 0x000c
#define GPGPU_REG_VRAM_HI 0x0010
#define GPGPU_REG_ABI 0x0014
#define GPGPU_ID_MAGIC 0x47505055U
#define GPGPU_ABI_V1 0x00010000U
#define GPGPU_ABI_GPUVM 0x00010001U

static int fail_probe_step = -1;
module_param(fail_probe_step, int, 0600);
MODULE_PARM_DESC(fail_probe_step, "一次性probe失败注入：1=映射BAR后，2=GEM后，3=scheduler后；-1关闭");

static int gpgpu_open(struct drm_device *drm, struct drm_file *file)
{
    struct gpgpu_accel *gpu = container_of(drm, struct gpgpu_accel, drm);
    struct gpgpu_file *ctx;

    ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx)
        return -ENOMEM;

    ctx->gpu = gpu;
    /* 用户看到的逻辑 ID 单调增长；硬件槽 ID 由内核单独分配和回收。 */
    ctx->logical_context_id = atomic64_inc_return(&gpu->next_context_id);
    mutex_init(&ctx->bo_lock);
    INIT_LIST_HEAD(&ctx->bos);
    kref_init(&ctx->ref);
    atomic_set(&ctx->pending_jobs, 0);
    {
        struct drm_gpu_scheduler *sched = &gpu->sched;
        int ret = drm_sched_entity_init(&ctx->entity, DRM_SCHED_PRIORITY_NORMAL,
                                         &sched, 1, NULL);

        if (ret) {
            kfree(ctx);
            return ret;
        }
        ret = gpgpu_vm_file_init(ctx);
        if (ret) {
            gpgpu_vm_file_fini(ctx);
            drm_sched_entity_fini(&ctx->entity);
            kfree(ctx);
            return ret;
        }
    }
    drm_dev_get(drm);
    __module_get(THIS_MODULE);
    mutex_lock(&gpu->submit_lock);
    list_add_tail(&ctx->link, &gpu->contexts);
    mutex_unlock(&gpu->submit_lock);
    gpgpu_count(gpu, GS_CONTEXTS, 1);
    file->driver_priv = ctx;
    return 0;
}

static void gpgpu_file_release_work(struct work_struct *work)
{
    struct gpgpu_file *ctx = container_of(work, struct gpgpu_file, release_work);

    mutex_lock(&ctx->gpu->submit_lock);
    list_del(&ctx->link);
    mutex_unlock(&ctx->gpu->submit_lock);
    gpgpu_vm_file_fini(ctx);
    gpgpu_count(ctx->gpu, GS_CONTEXTS, -1);
    drm_dev_put(&ctx->gpu->drm);
    kfree(ctx);
    module_put(THIS_MODULE);
}

static void gpgpu_file_release(struct kref *ref)
{
    struct gpgpu_file *ctx = container_of(ref, struct gpgpu_file, ref);

    /* coherent 页和 GEM 的最终释放可能睡眠，不能借 IRQ/scheduler 栈完成。 */
    INIT_WORK(&ctx->release_work, gpgpu_file_release_work);
    gpgpu_release_queue(&ctx->release_work);
}

void gpgpu_file_put(struct gpgpu_file *ctx)
{
    kref_put(&ctx->ref, gpgpu_file_release);
}

static void gpgpu_postclose(struct drm_device *drm, struct drm_file *file)
{
    struct gpgpu_file *ctx = file->driver_priv;

    /* DRM 已先关闭所有 GEM handle，close 回调负责 CPU FINI 与计费回收。 */
    WARN_ON(!list_empty(&ctx->bos) || ctx->bo_handles || ctx->bo_bytes);
    /* entity 关闭新提交，job 自己持有 ctx 引用直到异步 free_job 完成。 */
    /* 不在 close 等待外部依赖：未发出的任务由 helper 异步错误回收。 */
    drm_sched_entity_fini(&ctx->entity);
    gpgpu_file_put(ctx);
}

static int gpgpu_query(struct drm_device *drm, void *data,
                       struct drm_file *file)
{
    struct gpgpu_accel *gpu = container_of(drm, struct gpgpu_accel, drm);
    struct drm_gpgpu_query *query = data;
    struct gpgpu_file *ctx = file->driver_priv;
    u32 abi, caps, lo, hi;
    int idx;

    if (query->size != sizeof(*query) ||
        query->version != GPGPU_ACCEL_UAPI_VERSION ||
        query->flags || query->reserved || query->device_abi ||
        query->device_caps || query->accel_caps || query->gpuva_bits ||
        query->page_size || query->max_contexts || query->max_bind_ops ||
        query->max_pending_jobs || query->vram_bytes || query->context_id ||
        query->reset_epoch)
        return -EINVAL;

    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;

    abi = readl(gpu->bar0 + GPGPU_REG_ABI);
    caps = readl(gpu->bar0 + GPGPU_REG_CAPS);
    lo = readl(gpu->bar0 + GPGPU_REG_VRAM_LO);
    hi = readl(gpu->bar0 + GPGPU_REG_VRAM_HI);
    drm_dev_exit(idx);

    query->device_abi = abi;
    query->device_caps = caps;
    query->accel_caps = GPGPU_ACCEL_CAP_BO | GPGPU_ACCEL_CAP_PRIME;
    if (gpu->gpuvm)
        query->accel_caps |= GPGPU_ACCEL_CAP_GPUVM | GPGPU_ACCEL_CAP_SCHED;
    query->gpuva_bits = gpu->gpuvm ? GPGPU_ACCEL_GPUVA_BITS : 0;
    query->page_size = GPGPU_ACCEL_PAGE_SIZE;
    query->max_contexts = gpu->gpuvm ? GPGPU_ACCEL_MAX_CONTEXTS : 1;
    query->max_bind_ops = gpu->gpuvm ? GPGPU_ACCEL_MAX_BIND_OPS : 0;
    query->max_pending_jobs = gpu->gpuvm ? GPGPU_PENDING_LIMIT : 0;
    query->vram_bytes = (u64)hi << 32 | lo;
    query->context_id = ctx->logical_context_id;
    query->reset_epoch = READ_ONCE(gpu->reset_epoch);
    return 0;
}

static const struct drm_ioctl_desc gpgpu_ioctls[] = {
    DRM_IOCTL_DEF_DRV(GPGPU_QUERY, gpgpu_query, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_BO_CREATE, gpgpu_bo_create, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_BO_INFO, gpgpu_bo_info, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_BO_MMAP_OFFSET, gpgpu_bo_mmap_offset, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_CPU_PREP, gpgpu_cpu_prep, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_CPU_FINI, gpgpu_cpu_fini, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_VM_BIND, gpgpu_vm_bind_ioctl, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_SUBMIT, gpgpu_submit_ioctl, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_COPY, gpgpu_copy_ioctl, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_CONTEXT_STATUS, gpgpu_context_status, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_TEST_JOB, gpgpu_test_submit, 0),
};

static const struct file_operations gpgpu_fops = {
    .owner = THIS_MODULE,
    .open = accel_open,
    .release = drm_release,
    .unlocked_ioctl = drm_ioctl,
    .compat_ioctl = drm_compat_ioctl,
    .poll = drm_poll,
    .read = drm_read,
    .llseek = noop_llseek,
    .mmap = gpgpu_gem_mmap,
    .fop_flags = FOP_UNSIGNED_OFFSET,
};

static const struct drm_driver gpgpu_drm_driver = {
    .driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM |
                       DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
    .open = gpgpu_open,
    .postclose = gpgpu_postclose,
    .gem_create_object = gpgpu_system_alloc,
    .gem_prime_import = gpgpu_prime_import,
    .gem_prime_import_sg_table = gpgpu_prime_import_sg,
    .ioctls = gpgpu_ioctls,
    .num_ioctls = ARRAY_SIZE(gpgpu_ioctls),
    .fops = &gpgpu_fops,
    .name = "gpgpu_accel",
    .desc = "QEMU GPGPU compute accelerator",
    .major = 0,
    .minor = 1,
};

static void gpgpu_ids_fini(struct drm_device *drm, void *data)
{
    ida_destroy(&to_gpgpu(drm)->context_ids);
}

static int gpgpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct gpgpu_accel *gpu;
    u64 vram_bytes;
    u32 abi;
    int ret;

    ret = pcim_enable_device(pdev);
    if (ret)
        return ret;
    ret = pcim_iomap_regions(pdev, BIT(GPGPU_BAR_CTRL) | BIT(GPGPU_BAR_VRAM) |
                                   BIT(GPGPU_BAR_DOORBELL),
                             "gpgpu_accel");
    if (ret)
        return ret;

    if (cmpxchg(&fail_probe_step, 1, -1) == 1) return -ENOMEM;
    gpu = devm_drm_dev_alloc(&pdev->dev, &gpgpu_drm_driver,
                            struct gpgpu_accel, drm);
    if (IS_ERR(gpu))
        return PTR_ERR(gpu);

    gpu->pdev = pdev;
    gpu->bar0 = pcim_iomap_table(pdev)[GPGPU_BAR_CTRL];
    gpu->vram = pcim_iomap_table(pdev)[GPGPU_BAR_VRAM];
    gpu->doorbell = pcim_iomap_table(pdev)[GPGPU_BAR_DOORBELL];
    abi = readl(gpu->bar0 + GPGPU_REG_ABI);
    if (readl(gpu->bar0 + GPGPU_REG_ID) != GPGPU_ID_MAGIC ||
        (abi >> 16) != 1 || (abi & 0xffff) > 1)
        return -ENODEV;

    /* 设备报告的容量不能越过 BAR；4 KiB GPU 页与当前 CPU 页必须一致。 */
    vram_bytes = (u64)readl(gpu->bar0 + GPGPU_REG_VRAM_HI) << 32 |
                 readl(gpu->bar0 + GPGPU_REG_VRAM_LO);
    if (PAGE_SIZE != GPGPU_ACCEL_PAGE_SIZE ||
        !(pci_resource_flags(pdev, GPGPU_BAR_VRAM) & IORESOURCE_MEM) ||
        vram_bytes > pci_resource_len(pdev, GPGPU_BAR_VRAM) ||
        vram_bytes <= GPGPU_ACCEL_PAGE_SIZE ||
        !IS_ALIGNED(vram_bytes, GPGPU_ACCEL_PAGE_SIZE))
        return -ENODEV;
    gpu->vram_bytes = vram_bytes;
    gpu->vram_base = pci_resource_start(pdev, GPGPU_BAR_VRAM);
    ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (ret) {
        ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
        if (ret)
            return ret;
    }
    ret = gpgpu_gem_init(gpu);
    if (ret)
        return ret;
    if (cmpxchg(&fail_probe_step, 2, -1) == 2) return -ENOMEM;

    atomic64_set(&gpu->next_context_id, 0);
    atomic64_set(&gpu->pt_bytes, 0);
    INIT_LIST_HEAD(&gpu->contexts);
    atomic_set(&gpu->fail_pt_after, -1);
    ida_init(&gpu->context_ids);
    ret = drmm_add_action_or_reset(&gpu->drm, gpgpu_ids_fini, NULL);
    if (ret)
        return ret;
    gpu->gpuvm = abi == GPGPU_ABI_GPUVM &&
        (readl(gpu->bar0 + GPGPU_REG_CAPS) &
         (GPGPU_V2_CAP_GPUVM | GPGPU_V2_CAP_ENGINE_RESET)) ==
         (GPGPU_V2_CAP_GPUVM | GPGPU_V2_CAP_ENGINE_RESET);
    pci_set_drvdata(pdev, gpu);
    pci_set_master(pdev);
    ret = gpgpu_sched_init(gpu);
    if (ret) {
        pci_clear_master(pdev);
        return ret;
    }
    ret = drm_dev_register(&gpu->drm, 0);
    if (!ret && cmpxchg(&fail_probe_step, 3, -1) == 3) {
        drm_dev_unregister(&gpu->drm);
        ret = -ENOMEM;
    }
    if (ret) {
        gpgpu_sched_unplug(gpu);
        pci_clear_master(pdev);
    } else {
        /* Linux7.2的accel注册绕过旧driver.debugfs_init，须在device注册后显式建立。 */
        gpgpu_debugfs_init(gpu->drm.accel);
        dev_info(&pdev->dev, "DRM/accel BO/PRIME/scheduler 可用，设备 ABI 1.%u\n",
                 abi & 0xffff);
    }
    return ret;
}

static void gpgpu_remove(struct pci_dev *pdev)
{
    struct gpgpu_accel *gpu = pci_get_drvdata(pdev);

    /* unplug 阻止新的 ioctl，并等待 drm_dev_enter() 保护的 MMIO 完成。 */
    drm_dev_unplug(&gpu->drm);
    gpgpu_sched_unplug(gpu);
    pci_clear_master(pdev);
}

static const struct pci_device_id gpgpu_ids[] = {
    { PCI_DEVICE(GPGPU_PCI_VENDOR, GPGPU_PCI_DEVICE) },
    { }
};
MODULE_DEVICE_TABLE(pci, gpgpu_ids);

static struct pci_driver gpgpu_pci_driver = {
    .name = "gpgpu_accel",
    .id_table = gpgpu_ids,
    .probe = gpgpu_probe,
    .remove = gpgpu_remove,
};
static int __init gpgpu_init(void)
{
    int ret = gpgpu_sched_module_init();

    if (ret)
        return ret;
    ret = pci_register_driver(&gpgpu_pci_driver);
    if (ret)
        gpgpu_sched_module_exit();
    return ret;
}

static void __exit gpgpu_exit(void)
{
    pci_unregister_driver(&gpgpu_pci_driver);
    /* 最后一个 job 的 module_put 可能正在 release worker 的尾部，退出前必须排空。 */
    gpgpu_sched_module_exit();
}
module_init(gpgpu_init);
module_exit(gpgpu_exit);

MODULE_DESCRIPTION("QEMU GPGPU DRM/accel driver, GEM/PRIME and scheduler");
MODULE_AUTHOR("GPGPU project");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");

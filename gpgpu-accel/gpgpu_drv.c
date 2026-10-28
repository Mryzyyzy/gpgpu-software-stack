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
#include <drm/gpgpu_accel.h>

#define GPGPU_PCI_VENDOR 0x1234
#define GPGPU_PCI_DEVICE 0x1337
#define GPGPU_BAR_CTRL 0
#define GPGPU_REG_ID 0x0000
#define GPGPU_REG_CAPS 0x0008
#define GPGPU_REG_VRAM_LO 0x000c
#define GPGPU_REG_VRAM_HI 0x0010
#define GPGPU_REG_ABI 0x0014
#define GPGPU_ID_MAGIC 0x47505055U
#define GPGPU_ABI_V1 0x00010000U

struct gpgpu_accel {
    struct drm_device drm;
    struct pci_dev *pdev;
    void __iomem *bar0;
    atomic64_t next_context_id;
};

struct gpgpu_file {
    u64 logical_context_id;
};

static int gpgpu_open(struct drm_device *drm, struct drm_file *file)
{
    struct gpgpu_accel *gpu = container_of(drm, struct gpgpu_accel, drm);
    struct gpgpu_file *ctx;

    ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx)
        return -ENOMEM;

    /* 3A 只有逻辑 ID，不能将它提交给尚不支持 GPUVM 的 v1 硬件。 */
    ctx->logical_context_id = atomic64_inc_return(&gpu->next_context_id);
    file->driver_priv = ctx;
    return 0;
}

static void gpgpu_postclose(struct drm_device *drm, struct drm_file *file)
{
    kfree(file->driver_priv);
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
    /* 3A 未注册 BO/VM_BIND/SUBMIT；GPUVA 参数仅是下一版规范。 */
    query->accel_caps = 0;
    query->gpuva_bits = 0;
    query->page_size = 0;
    query->max_contexts = 1;
    query->max_bind_ops = 0;
    query->max_pending_jobs = 0;
    query->vram_bytes = (u64)hi << 32 | lo;
    query->context_id = ctx->logical_context_id;
    query->reset_epoch = 0;
    return 0;
}

static const struct drm_ioctl_desc gpgpu_ioctls[] = {
    DRM_IOCTL_DEF_DRV(GPGPU_QUERY, gpgpu_query, 0),
};

DEFINE_DRM_ACCEL_FOPS(gpgpu_fops);

static const struct drm_driver gpgpu_drm_driver = {
    .driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM |
                       DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
    .open = gpgpu_open,
    .postclose = gpgpu_postclose,
    .ioctls = gpgpu_ioctls,
    .num_ioctls = ARRAY_SIZE(gpgpu_ioctls),
    .fops = &gpgpu_fops,
    .name = "gpgpu_accel",
    .desc = "QEMU GPGPU compute accelerator",
    .major = 0,
    .minor = 1,
};

static int gpgpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct gpgpu_accel *gpu;
    int ret;

    ret = pcim_enable_device(pdev);
    if (ret)
        return ret;
    ret = pcim_iomap_regions(pdev, BIT(GPGPU_BAR_CTRL), "gpgpu_accel");
    if (ret)
        return ret;

    gpu = devm_drm_dev_alloc(&pdev->dev, &gpgpu_drm_driver,
                            struct gpgpu_accel, drm);
    if (IS_ERR(gpu))
        return PTR_ERR(gpu);

    gpu->pdev = pdev;
    gpu->bar0 = pcim_iomap_table(pdev)[GPGPU_BAR_CTRL];
    if (readl(gpu->bar0 + GPGPU_REG_ID) != GPGPU_ID_MAGIC ||
        readl(gpu->bar0 + GPGPU_REG_ABI) != GPGPU_ABI_V1)
        return -ENODEV;

    atomic64_set(&gpu->next_context_id, 0);
    pci_set_drvdata(pdev, gpu);
    pci_set_master(pdev);
    ret = drm_dev_register(&gpu->drm, 0);
    if (ret)
        pci_clear_master(pdev);
    else
        dev_info(&pdev->dev, "DRM/accel 3A QUERY 可用，设备 ABI 1.0\n");
    return ret;
}

static void gpgpu_remove(struct pci_dev *pdev)
{
    struct gpgpu_accel *gpu = pci_get_drvdata(pdev);

    /* unplug 阻止新的 ioctl，并等待 drm_dev_enter() 保护的 MMIO 完成。 */
    drm_dev_unplug(&gpu->drm);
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
module_pci_driver(gpgpu_pci_driver);

MODULE_DESCRIPTION("QEMU GPGPU DRM/accel driver, stage 3A");
MODULE_AUTHOR("GPGPU project");
MODULE_LICENSE("GPL");

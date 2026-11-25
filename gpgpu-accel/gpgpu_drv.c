// SPDX-License-Identifier: GPL-2.0-only
/* 入口层只负责PCI/DRM注册、能力协商和file生命周期；不在probe中偷做用户计算。
 * pcim管理BAR的绑定期资源，drmm管理可被BO/VM/job引用延长的DRM对象，二者寿命不同。
 * submit_lock串行化context链表的增删；BAR访问由drm_dev_enter/unplug配对保护。
 * 阅读顺序：probe -> open -> ioctl表 -> postclose/remove -> 最后引用的release worker。 */
#include <linux/atomic.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/sched/mm.h>

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include "../include/uapi/drm/gpgpu_accel.h"
#include "gpgpu_private.h"
#include "gpgpu_migrate.h"
#include "gpgpu_gem.h"
#include "gpgpu_vm.h"
#include "gpgpu_userptr.h"
#include "gpgpu_fault.h"
#include "../include/hw/gpgpu_abi_v6.h"
#include "../include/hw/gpgpu_abi_v7.h"

#define GPGPU_PCI_VENDOR 0x1234
#define GPGPU_PCI_DEVICE 0x1337
#define GPGPU_BAR_CTRL 0
#define GPGPU_BAR_VRAM 2
#define GPGPU_BAR_DOORBELL 4
#define GPGPU_REG_ID 0x0000
#define GPGPU_REG_VRAM_LO 0x000c
#define GPGPU_REG_VRAM_HI 0x0010
#define GPGPU_REG_ABI 0x0014
#define GPGPU_ID_MAGIC 0x47505055U
#define GPGPU_ABI_V1 0x00010000U
#define GPGPU_ABI_GPUVM 0x00010001U

/* 一次性故障注入：probe 各阶段用 cmpxchg 消费，命中后自动恢复为 -1。 */
static int fail_probe_step = -1;
module_param(fail_probe_step, int, 0600);
MODULE_PARM_DESC(fail_probe_step,
                 "一次性probe失败注入：1=映射BAR后，2=GEM后，3=scheduler后；-1关闭");

/* 诊断开关：true 强制 32 位 DMA mask，false 先试 64 位、失败再回退。 */
static bool force_dma32;
module_param(force_dma32, bool, 0444);
MODULE_PARM_DESC(force_dma32,
                 "验证32位DMA路径；默认优先64位，不改变硬件ABI或用户地址格式");

/* accel_open经DRM核心调用这里：先建entity和VM，再发布driver_priv。
 * 任一步失败只回收已创建部分，不能把未初始化ctx交给postclose。 */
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
    ctx->done_context = dma_fence_context_alloc(1);
    mutex_init(&ctx->userptr_lock);
    INIT_LIST_HEAD(&ctx->userptrs);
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
    /* file关闭后job仍可能存活；ctx的最终put而非postclose负责归还设备/模块引用。 */
    drm_dev_get(drm);
    __module_get(THIS_MODULE);
    mutex_lock(&gpu->submit_lock);
    list_add_tail(&ctx->link, &gpu->contexts);
    mutex_unlock(&gpu->submit_lock);
    gpgpu_count(gpu, GS_CONTEXTS, 1);
    ctx->owner_mm = current->mm;
    mmgrab(ctx->owner_mm);
    file->driver_priv = ctx;
    return 0;
}

/* kref归零后的真正析构：先从诊断链移除，再销毁VM，最后放设备/模块引用。
 * 此时没有job会再访问ctx；工作队列提供可睡眠上下文供GEM/coherent回收。 */
static void gpgpu_file_release_work(struct work_struct *work)
{
    struct gpgpu_file *ctx = container_of(work, struct gpgpu_file, release_work);

    mutex_lock(&ctx->gpu->submit_lock);
    list_del(&ctx->link);
    mutex_unlock(&ctx->gpu->submit_lock);
    gpgpu_vm_file_fini(ctx);
    gpgpu_count(ctx->gpu, GS_CONTEXTS, -1);
    drm_dev_put(&ctx->gpu->drm);
    mmdrop(ctx->owner_mm);
    kfree(ctx);
    module_put(THIS_MODULE);
}

/* kref 归零回调：coherent 页和 GEM 的最终释放可能睡眠，
 * 不能借 IRQ/scheduler 栈完成，转交工作队列。 */
static void gpgpu_file_release(struct kref *ref)
{
    struct gpgpu_file *ctx = container_of(ref, struct gpgpu_file, ref);

    INIT_WORK(&ctx->release_work, gpgpu_file_release_work);
    gpgpu_release_queue(&ctx->release_work);
}

/* 放掉一个 ctx 引用；最后一个引用触发 release 回调。 */
void gpgpu_file_put(struct gpgpu_file *ctx)
{
    kref_put(&ctx->ref, gpgpu_file_release);
}

/* 用户最后close的是file这一份所有权；在途job可能仍需ctx和BO。
 * 不在这里直接kfree(ctx)，否则异步完成/取消路径会引用已释放对象。 */
static void gpgpu_postclose(struct drm_device *drm, struct drm_file *file)
{
    struct gpgpu_file *ctx = file->driver_priv;

    /* DRM 已先关闭所有 GEM handle，close 回调负责 CPU FINI 与计费回收。 */
    WARN_ON(!list_empty(&ctx->bos) || ctx->bo_handles || ctx->bo_bytes);
    /* entity 关闭新提交，job 自己持有 ctx 引用直到异步 free_job 完成。 */
    /* 不在 close 等待外部依赖：未发出的任务由 helper 异步错误回收。 */
    gpgpu_userptr_fini(ctx);
    drm_sched_entity_fini(&ctx->entity);
    gpgpu_file_put(ctx);
}

/* 应答 QUERY：要求用户把输出字段清零，再在 drm_dev_enter 保护下读取硬件。
 * accel_caps 是当前配置下用户可见的能力集合，不代表硬件全部特性。 */
static int gpgpu_query(struct drm_device *drm, void *data,
                       struct drm_file *file)
{
    struct gpgpu_accel *gpu = container_of(drm, struct gpgpu_accel, drm);
    struct drm_gpgpu_query *query = data;
    struct gpgpu_file *ctx = file->driver_priv;
    u32 abi, caps, lo, hi;
    bool private_ready, migrate_ready, policy_ready;
    int idx;

    /* 输出字段也要求输入为0：避免旧程序误传垃圾，保留未来扩展的可判别性。
     * DRM核心已复制固定结构；这里验证的是协议，而不是再次解引用用户指针。 */
    if (query->size != sizeof(*query) ||
        query->version != GPGPU_ACCEL_UAPI_VERSION ||
        query->flags || query->reserved || query->device_abi ||
        query->device_caps || query->accel_caps || query->gpuva_bits ||
        query->page_size || query->max_contexts || query->max_bind_ops ||
        query->max_pending_jobs || query->vram_bytes || query->context_id ||
        query->reset_epoch)
        return -EINVAL;

    /* 软件对象尚存不代表PCI仍绑定；enter/exit与remove的unplug配对保护MMIO。 */
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;

    abi = readl(gpu->bar0 + GPGPU_REG_ABI);
    caps = readl(gpu->bar0 + GPGPU_REG_CAPS);
    lo = readl(gpu->bar0 + GPGPU_REG_VRAM_LO);
    hi = readl(gpu->bar0 + GPGPU_REG_VRAM_HI);
    private_ready = gpgpu_private_enabled(gpu);
    migrate_ready = gpgpu_migrate_enabled(gpu);
    policy_ready = gpgpu_migrate_policy_enabled(gpu);
    drm_dev_exit(idx);

    /* 设备caps描述硬件协议；accel_caps描述普通用户实际可调用的功能，两者不混用。 */
    query->device_abi = abi;
    query->device_caps = caps;
    query->accel_caps = GPGPU_ACCEL_CAP_BO | GPGPU_ACCEL_CAP_PRIME;
    if (gpu->gpuvm)
        query->accel_caps |= GPGPU_ACCEL_CAP_GPUVM | GPGPU_ACCEL_CAP_SCHED;
    if (gpgpu_userptr_supported(gpu))
        query->accel_caps |= GPGPU_ACCEL_CAP_USERPTR_COPY;
    if (gpu->replay && gpgpu_userptr_supported(gpu))
        query->accel_caps |= GPGPU_ACCEL_CAP_USERPTR_REPLAY | GPGPU_ACCEL_CAP_USERPTR_COMPUTE |
                             GPGPU_ACCEL_CAP_PREFETCH_ON_START;
    if (private_ready)
        query->accel_caps |= GPGPU_ACCEL_CAP_PRIVATE_SPIKE;
    if (migrate_ready)
        query->accel_caps |= GPGPU_ACCEL_CAP_PRIVATE_MIGRATE;
    if (policy_ready)
        query->accel_caps |= GPGPU_ACCEL_CAP_PRIVATE_POLICY;
    /* 策略可用不等于HMM计算租期可用；非coherent/无HMM配置不能虚报bit10。
     * 此条件与userptr_prepare的准入一致，避免QUERY说支持、SUBMIT却拒绝。 */
    if (policy_ready && gpu->replay && gpgpu_userptr_supported(gpu))
        query->accel_caps |= GPGPU_ACCEL_CAP_PRIVATE_COMPUTE;
    if (gpu->sparse_vram)
        query->accel_caps |= GPGPU_ACCEL_CAP_VRAM_STORAGE;
    if (gpu->gpuvm && (caps & GPGPU_V7_CAP_KERNEL_ABI))
        query->accel_caps |= GPGPU_ACCEL_CAP_KERNEL_CONTRACT;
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

/* 计算元数据通过驱动读取，应用不直接mmap BAR0；旧设备明确拒绝新查询。
 * 这些是契约预算，不代表fast已经存在；MAC与解释器cycle不是同一计量。 */
static int gpgpu_compute_info(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct drm_gpgpu_compute_info *a = data;
    int idx;

    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->kernel_abi || a->backend ||
        a->builtin_mask || a->fast_mask || a->package_limit || a->scratch_limit ||
        a->step_bytes || a->step_macs)
        return -EINVAL;

    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;

    if (!gpu->gpuvm || !(readl(gpu->bar0 + GPGPU_REG_CAPS) & GPGPU_V7_CAP_KERNEL_ABI)) {
        drm_dev_exit(idx);
        return -EOPNOTSUPP;
    }

    a->kernel_abi = readl(gpu->bar0 + GPGPU_V7_REG_KERNEL_ABI);
    a->backend = readl(gpu->bar0 + GPGPU_V7_REG_BACKEND);
    a->builtin_mask = (u64)readl(gpu->bar0 + GPGPU_V7_REG_BUILTIN_MASK_HI) << 32 |
                      readl(gpu->bar0 + GPGPU_V7_REG_BUILTIN_MASK_LO);
    a->fast_mask = (u64)readl(gpu->bar0 + GPGPU_V7_REG_FAST_MASK_HI) << 32 |
                   readl(gpu->bar0 + GPGPU_V7_REG_FAST_MASK_LO);
    a->package_limit = readl(gpu->bar0 + GPGPU_V7_REG_PACKAGE_LIMIT);
    a->scratch_limit = readl(gpu->bar0 + GPGPU_V7_REG_SCRATCH_LIMIT);
    /* step预算目前只是冻结的下一阶段上限，不暗称builtin使用MAC计数器。 */
    a->step_bytes = GPGPU_V7_STEP_BYTES;
    a->step_macs = GPGPU_V7_STEP_MACS;
    drm_dev_exit(idx);
    return 0;
}

/* 自定义命令只实现本设备语义；GEM_CLOSE、PRIME和syncobj等通用ioctl由DRM分发。
 * TEST_JOB的特权检查在处理函数内，表中flags=0不代表普通用户能绕过它。 */
static const struct drm_ioctl_desc gpgpu_ioctls[] = {
    DRM_IOCTL_DEF_DRV(GPGPU_USERPTR_QUERY, gpgpu_userptr_query, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_USERPTR_REGISTER, gpgpu_userptr_register, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_USERPTR_UNREGISTER, gpgpu_userptr_unregister, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_USERPTR_COPY, gpgpu_userptr_copy, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_PRIVATE_SPIKE, gpgpu_private_ioctl, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_MIGRATE, gpgpu_migrate_ioctl, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_MIGRATE_POLICY, gpgpu_migrate_policy_ioctl, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_COMPUTE_INFO, gpgpu_compute_info, 0),
    DRM_IOCTL_DEF_DRV(GPGPU_MEMORY_INFO, gpgpu_memory_info, 0),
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

/* VFS入口先走accel/DRM框架，再分派到上面的设备回调；mmap额外施加本驱动限制。
 * compat_ioctl共用固定宽度UAPI布局，不把用户指针直接放进内核私有结构。 */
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

/* 这里只声明计算/GEM/同步能力，不声明MODESET或显示管线。
 * gem_create_object让shmem helper创建本驱动的派生SYSTEM对象。 */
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

/* drmm 清理动作：销毁 context ID 分配器，在设备释放前执行。 */
static void gpgpu_ids_fini(struct drm_device *drm, void *data)
{
    ida_destroy(&to_gpgpu(drm)->context_ids);
}

/* 绑定顺序：PCI使能/映射 -> 校验硬件 -> DMA mask -> GEM/VM -> scheduler/IRQ
 * -> 最后注册用户节点。后续失败按相反顺序收回，避免半初始化设备被应用使用。 */
static int gpgpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct gpgpu_accel *gpu;
    u64 vram_bytes;
    u32 abi;
    int ret;

    /* pcim负责绑定期自动清理；它开启PCI decode，但Bus Master另由后面使能。 */
    ret = pcim_enable_device(pdev);
    if (ret)
        return ret;
    ret = pcim_iomap_regions(pdev, BIT(GPGPU_BAR_CTRL) | BIT(GPGPU_BAR_VRAM) |
                             BIT(GPGPU_BAR_DOORBELL),
                             "gpgpu_accel");
    if (ret)
        return ret;

    /* 一次性注入：命中后自动清除，避免重试时重复失败。 */
    if (cmpxchg(&fail_probe_step, 1, -1) == 1)
        return -ENOMEM;
    /* DRM引用可被file/GEM延长；devm解除绑定时放初始引用，而不是强制释放所有BO。 */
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
        (abi >> 16) != 1 || (abi & 0xffff) > 3)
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
    gpu->sparse_vram = abi >= GPGPU_V6_ABI_VERSION &&
                       (readl(gpu->bar0 + GPGPU_REG_CAPS) & GPGPU_V6_CAP_VRAM_ZERO);
    /* 大容量不能降级成逐字节MMIO初始化；缺少清零协议直接拒绝probe。 */
    if (vram_bytes > GPGPU_BO_MAX_BYTES && !gpu->sparse_vram)
        return -EOPNOTSUPP;
    /* 稀疏模式下单 BO 可覆盖整个 VRAM（留一页），否则受单 BO 上限约束。 */
    gpu->max_vram_bo = gpu->sparse_vram && vram_bytes > GPGPU_BO_MAX_BYTES ?
                       vram_bytes - PAGE_SIZE : GPGPU_BO_MAX_BYTES;
    /* 稀疏 VRAM 的 per-file 预算同步放宽，否则用户无法映射大 BAR。 */
    gpu->file_limit = gpu->sparse_vram ?
                      max_t(u64, GPGPU_FILE_MAX_BYTES,
                            vram_bytes + GPGPU_BO_MAX_BYTES) :
                      GPGPU_FILE_MAX_BYTES;
    mutex_init(&gpu->zero_lock);
    gpu->vram_base = pci_resource_start(pdev, GPGPU_BAR_VRAM);
    /* streaming SG和coherent ring/PTE必须使用同一个可达范围。诊断选项
     * 真正设置DMA API的32位mask，不靠截断地址或把CPU物理地址填进PTE。 */
    ret = dma_set_mask_and_coherent(&pdev->dev,
                                    force_dma32 ? DMA_BIT_MASK(32) : DMA_BIT_MASK(64));
    if (ret && !force_dma32)
        ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret)
        return ret;
    ret = gpgpu_gem_init(gpu);
    if (ret)
        return ret;
    if (cmpxchg(&fail_probe_step, 2, -1) == 2)
        return -ENOMEM;

    atomic64_set(&gpu->next_context_id, 0);
    atomic64_set(&gpu->pt_bytes, 0);
    INIT_LIST_HEAD(&gpu->contexts);
    atomic_set(&gpu->fail_pt_after, -1);
    ida_init(&gpu->context_ids);
    ret = drmm_add_action_or_reset(&gpu->drm, gpgpu_ids_fini, NULL);
    if (ret)
        return ret;
    /* GPUVM 需要 ABI 版本与硬件 caps 同时声明，缺项则退回无 VM 路径。 */
    gpu->gpuvm = abi >= GPGPU_ABI_GPUVM &&
                 (readl(gpu->bar0 + GPGPU_REG_CAPS) &
                  (GPGPU_V2_CAP_GPUVM | GPGPU_V2_CAP_ENGINE_RESET)) ==
                 (GPGPU_V2_CAP_GPUVM | GPGPU_V2_CAP_ENGINE_RESET);
    gpu->replay = abi >= GPGPU_V3_ABI_VERSION && gpu->gpuvm &&
                  (readl(gpu->bar0 + GPGPU_REG_CAPS) & GPGPU_V3_CAP_REPLAY);
    /* 声称1.2却没有恢复协议的设备不能退回旧fatal路径继续使用。 */
    if (abi >= GPGPU_V3_ABI_VERSION && !gpu->replay)
        return -ENODEV;
    pci_set_drvdata(pdev, gpu);
    /* 只有完成能力与地址mask检查后，才允许设备经PCI DMA读取ring/PTE。 */
    pci_set_master(pdev);
    ret = gpgpu_sched_init(gpu);
    if (ret) {
        pci_clear_master(pdev);
        return ret;
    }
    ret = gpgpu_private_init(gpu);
    if (ret) {
        gpgpu_sched_unplug(gpu);
        pci_clear_master(pdev);
        return ret;
    }
    ret = gpgpu_migrate_init(gpu);
    if (ret) {
        gpgpu_private_stop(gpu);
        gpgpu_private_fini(gpu);
        gpgpu_sched_unplug(gpu);
        pci_clear_master(pdev);
        return ret;
    }
    /* 发布节点是外部可见边界；发布后失败必须考虑已经open的file。 */
    ret = drm_dev_register(&gpu->drm, 0);
    if (!ret && cmpxchg(&fail_probe_step, 3, -1) == 3) {
        /* minor一旦发布，可能已有进程open；只unregister不阻止这些fd继续
         * 做MMIO。失败回滚也要先unplug，再撤销BAR/ring，不能只测试无并发probe。 */
        drm_dev_unplug(&gpu->drm);
        ret = -ENOMEM;
    }
    if (ret) {
        gpgpu_migrate_stop(gpu);
        gpgpu_private_stop(gpu);
        gpgpu_sched_unplug(gpu);
        gpgpu_migrate_fini(gpu);
        gpgpu_private_fini(gpu);
        pci_clear_master(pdev);
    } else {
        /* Linux7.2的accel注册绕过旧driver.debugfs_init，须在device注册后显式建立。 */
        gpgpu_debugfs_init(gpu->drm.accel);
        dev_info(&pdev->dev, "DRM/accel BO/PRIME/scheduler 可用，设备 ABI 1.%u\n",
                 abi & 0xffff);
    }
    return ret;
}

/* 解绑：先让可能访问 BAR 的硬件与租期停下，再 unplug 用户入口，
 * 最后校验所有 pin/map 均已归还；软件对象由最后的引用释放。 */
static void gpgpu_remove(struct pci_dev *pdev)
{
    struct gpgpu_accel *gpu = pci_get_drvdata(pdev);

    /* 在BAR仍有效时先回迁PRIVATE页；按PFN台账处理，不能只遍历仍打开的file。 */
    gpgpu_migrate_stop(gpu);
    gpgpu_private_stop(gpu);
    /* unplug 阻止新的 ioctl，并等待 drm_dev_enter() 保护的 MMIO 完成。 */
    drm_dev_unplug(&gpu->drm);
    /* 停旧DMA、给任务错误终态、注销IRQ/ring；保留软件对象到最后引用消失。 */
    gpgpu_sched_unplug(gpu);
    /* DEMAND等待不再钉住SRCU。sched_unplug先完成dma_stopped，再排空worker
     * 与fault_slot保护的租期；到这里才断言全部pin/map确实已经归还。 */
    gpgpu_migrate_fini(gpu);
    gpgpu_private_fini(gpu);
    WARN_ON_ONCE(atomic64_read(&gpu->stats[GS_UP_PINS]));
    WARN_ON_ONCE(atomic64_read(&gpu->stats[GS_UP_DMA]));
    WARN_ON_ONCE(atomic64_read(&gpu->stats[GS_UP_PRIVATE]));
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

/* PCI 注册会同步触发已有设备的 probe，回收工作队列必须提前可用。 */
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

/* 先让全部设备 remove，之后才能销毁它们仍可能使用的公共回收设施。 */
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

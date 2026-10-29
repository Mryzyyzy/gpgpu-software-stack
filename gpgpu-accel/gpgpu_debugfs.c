// SPDX-License-Identifier: GPL-2.0-only
/* debugfs只作诊断/受控注入，不是稳定UAPI；每个已打开文件独立持有DRM引用。 */
#include <linux/capability.h>
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include "gpgpu_vm.h"

static const char * const names[GS_COUNT] = {
    "contexts", "jobs", "images", "mappings", "system_bos", "vram_bos",
    "vram_bytes", "attachments", "dma_maps", "submitted", "run", "finished",
    "errors", "irq", "poll", "resets", "full_resets", "vm_reuse",
    "vm_replace", "vm_switch", "descriptors", "doorbells", "copy_bytes",
    "run_ns", "total_ns", "pt_allocs"
};

static u64 counter_read(struct gpgpu_accel *gpu, u32 lo)
{
    u32 hi, low, again;

    do {
        hi = readl(gpu->bar0 + lo + sizeof(u32));
        low = readl(gpu->bar0 + lo);
        again = readl(gpu->bar0 + lo + sizeof(u32));
    } while (hi != again);
    return ((u64)hi << 32) | low;
}

static int stats_show(struct seq_file *s, void *unused)
{
    struct gpgpu_accel *gpu = s->private;
    unsigned long flags;
    unsigned i;
    u64 system, peak_system;
    int idx;

    mutex_lock(&gpu->memory_lock);
    system = gpu->system_bytes;
    peak_system = gpu->peak_system_bytes;
    mutex_unlock(&gpu->memory_lock);
    for (i = 0; i < GS_COUNT; i++)
        seq_printf(s, "%s %lld\n", names[i], atomic64_read(&gpu->stats[i]));
    seq_printf(s, "pt_bytes %lld\nsystem_bytes %llu\n", atomic64_read(&gpu->pt_bytes), system);
    for (i = 0; i <= GS_DMA_MAPS; i++)
        seq_printf(s, "peak_%s %lld\n", names[i], atomic64_read(&gpu->peaks[i]));
    seq_printf(s, "peak_pt_bytes %lld\npeak_system_bytes %llu\n",
        atomic64_read(&gpu->peak_pt_bytes), peak_system);
    /* 不取submit_lock，不访问已卸载的BAR；这里只复制同代元数据。 */
    spin_lock_irqsave(&gpu->ring_lock, flags);
    seq_printf(s, "epoch %llu\ncontent_epoch %llu\nstopping %u\npending %u\n",
               gpu->reset_epoch, gpu->content_epoch, gpu->stopping, !!gpu->pending);
    seq_printf(s, "last_context %llu\nlast_gpuva %llx\nlast_seqno %llu\nlast_reason %x\nlast_error %d\n",
        gpu->last_fault_context, gpu->last_fault_gpuva, gpu->last_fault_seqno,
        gpu->last_fault_reason, gpu->last_error);
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    /* 可选研究寄存器只有进入设备存活临界区后才能读取；拔除后软件统计仍可读。 */
    if (gpu->gpuvm && drm_dev_enter(&gpu->drm, &idx)) {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        seq_printf(s, "tlb_hits %llu\ntlb_misses %llu\npte_reads %llu\ntlb_evictions %llu\n",
            counter_read(gpu, GPGPU_V2_REG_TLB_HITS_LO),
            counter_read(gpu, GPGPU_V2_REG_TLB_MISSES_LO),
            counter_read(gpu, GPGPU_V2_REG_PTE_READS_LO),
            counter_read(gpu, GPGPU_V2_REG_TLB_EVICT_LO));
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    return 0;
}

static int contexts_show(struct seq_file *s, void *unused)
{
    struct gpgpu_accel *gpu = s->private;
    struct gpgpu_file *ctx;

    mutex_lock(&gpu->submit_lock);
    list_for_each_entry(ctx, &gpu->contexts, link) {
        struct drm_gpuva *va;

        seq_printf(s, "ctx=%llu slot=%u epoch=%llu jobs=%d fault=%x\n",
            ctx->logical_context_id, ctx->context_id, ctx->vm_epoch,
            atomic_read(&ctx->pending_jobs), READ_ONCE(ctx->fault_reason));
        if (!ctx->planned)
            continue;
        drm_gpuvm_for_each_va(va, &ctx->planned->vm)
            seq_printf(s, "  va=%llx bytes=%llx offset=%llx perms=%x\n",
                va->va.addr, va->va.range, va->gem.offset,
                container_of(va, struct gpgpu_mapping, va)->perms);
    }
    mutex_unlock(&gpu->submit_lock);
    return 0;
}

static int stats_open(struct inode *inode, struct file *file)
{
    struct gpgpu_accel *gpu = inode->i_private;
    int ret;

    drm_dev_get(&gpu->drm);
    ret = single_open(file, stats_show, gpu);
    if (ret) drm_dev_put(&gpu->drm);
    return ret;
}
static int contexts_open(struct inode *inode, struct file *file)
{
    struct gpgpu_accel *gpu = inode->i_private;
    int ret;

    drm_dev_get(&gpu->drm);
    ret = single_open(file, contexts_show, gpu);
    if (ret) drm_dev_put(&gpu->drm);
    return ret;
}
static int info_release(struct inode *inode, struct file *file)
{
    struct gpgpu_accel *gpu = ((struct seq_file *)file->private_data)->private;
    int ret = single_release(inode, file);

    drm_dev_put(&gpu->drm);
    return ret;
}
static const struct file_operations stats_fops = {
    .owner=THIS_MODULE, .open=stats_open, .read=seq_read, .llseek=seq_lseek, .release=info_release,
};
static const struct file_operations contexts_fops = {
    .owner=THIS_MODULE, .open=contexts_open, .read=seq_read, .llseek=seq_lseek, .release=info_release,
};

static int control_open(struct inode *inode, struct file *file)
{
    struct gpgpu_accel *gpu = inode->i_private;
    drm_dev_get(&gpu->drm);
    file->private_data = gpu;
    return 0;
}
static int control_release(struct inode *inode, struct file *file)
{
    drm_dev_put(&((struct gpgpu_accel *)file->private_data)->drm);
    return 0;
}
static ssize_t control_write(struct file *file, const char __user *user, size_t n, loff_t *pos)
{
    struct gpgpu_accel *gpu = file->private_data;
    char buf[48];
    int val, idx, ret = 0;

    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (!n || n >= sizeof(buf)) return -EINVAL;
    if (copy_from_user(buf, user, n)) return -EFAULT;
    buf[n] = 0;
    strim(buf);
    if (!strcmp(buf, "engine_reset") || !strcmp(buf, "full_reset")) {
        ret = gpgpu_device_reset(gpu, !strcmp(buf, "full_reset"));
        return ret ? ret : n;
    }
    if (!drm_dev_enter(&gpu->drm, &idx)) return -ENODEV;
    if (!strncmp(buf, "inject ", 7) && !kstrtoint(buf+7, 0, &val) &&
        val >= 0 && !(val & ~15) && (val & 12) != 12)
        atomic_set(&gpu->inject_next, val);
    else if (!strncmp(buf, "fail_pt ", 8) && !kstrtoint(buf+8, 0, &val) && val >= -1)
        atomic_set(&gpu->fail_pt_after, val);
    else ret = -EINVAL;
    drm_dev_exit(idx);
    return ret ? ret : n;
}
static const struct file_operations control_fops = {
    .owner=THIS_MODULE, .open=control_open, .write=control_write,
    .release=control_release, .llseek=noop_llseek,
};

void gpgpu_debugfs_init(struct drm_minor *minor)
{
    struct gpgpu_accel *gpu = to_gpgpu(minor->dev);
    struct dentry *root = debugfs_create_dir("gpgpu", minor->debugfs_root);

    if (IS_ERR_OR_NULL(root)) return;
    debugfs_create_file("stats", 0400, root, gpu, &stats_fops);
    debugfs_create_file("contexts", 0400, root, gpu, &contexts_fops);
    debugfs_create_file("vm_mappings", 0400, root, gpu, &contexts_fops);
    debugfs_create_file("control", 0200, root, gpu, &control_fops);
}

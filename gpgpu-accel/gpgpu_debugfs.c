// SPDX-License-Identifier: GPL-2.0-only
/* debugfs只作诊断/受控注入，不是稳定UAPI；每个已打开文件独立持有DRM引用。 */
#include <linux/capability.h>
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include "gpgpu_vm.h"
#include "gpgpu_fault.h"
#include "gpgpu_migrate.h"
#include "../include/hw/gpgpu_abi_v7.h"

/* 顺序必须和enum gpgpu_stat一致；前GS_DMA_MAPS+1项是存活量，后面是累计量。
 * debugfs格式仅供诊断，不是可以让普通应用依赖的稳定UAPI。 */
static const char * const names[GS_COUNT] = {
    "contexts", "jobs", "images", "mappings", "system_bos", "vram_bos",
    "vram_bytes", "attachments", "dma_maps", "submitted", "run", "finished",
    "errors", "irq", "poll", "resets", "full_resets", "vm_reuse",
    "vm_replace", "vm_switch", "descriptors", "doorbells", "copy_bytes",
    "run_ns", "total_ns", "pt_allocs", "cpu_syncs",
    "userptr_ranges", "userptr_pins", "userptr_dma_maps", "userptr_hmm",
    "userptr_invalidations", "userptr_retries",
    "fault_received", "fault_repaired", "fault_stale", "fault_fatal",
    "userptr_revoked", "userptr_resumed", "userptr_rebased", "userptr_nonblock_retry",
    "fault_workers", "userptr_ack_failures", "userptr_mm_released", "pt_copied_bytes", "pt_l2_shared", "userptr_private_refs", "private_pte_installs", "private_fault_attempts",
    "start_prepare_jobs", "start_prepare_pages", "start_prepare_ns", "start_prepare_errors",
    "sync_objects", "sync_ns", "pt_build_ns", "queue_ns"
};

/* 设备64位计数拆成两次32位MMIO，高-低-高重读避免进位时拼接错误。 */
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

    gpgpu_migrate_debug(s, gpu);
    mutex_lock(&gpu->memory_lock);
    system = gpu->system_bytes;
    peak_system = gpu->peak_system_bytes;
    mutex_unlock(&gpu->memory_lock);
    /* 每个atomic字段独立采样，不把整份统计冒称原子的设备快照。
     * 真正要求同代一致的epoch/fault元组在后面ring_lock内读取。 */
    for (i = 0; i < GS_COUNT; i++)
        seq_printf(s, "%s %lld\n", names[i], atomic64_read(&gpu->stats[i]));
    seq_printf(s, "peak_userptr_pins %lld\n", atomic64_read(&gpu->peak_up_pins));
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
    seq_printf(s, "fault_gate %d\nfault_gate_reached %d\nfault_inject %d\n",
        atomic_read(&gpu->fault_gate), atomic_read(&gpu->fault_gate_reached),
        atomic_read(&gpu->fault_inject));
    /* 可选研究寄存器只有进入设备存活临界区后才能读取；拔除后软件统计仍可读。 */
    if (gpu->gpuvm && drm_dev_enter(&gpu->drm, &idx)) {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        /* 性能采样仍经过设备存活与高低重读规则；这些是累计硬件次数，
         * 与run_ns（描述符发布到完成）的墙钟不同，不把两者混成MAC耗时。 */
        if (readl(gpu->bar0 + GPGPU_REG_CAPS) & GPGPU_V7_CAP_KERNEL_ABI) {
            seq_printf(s, "fast_jobs %llu\nfallback_jobs %llu\nfast_macs %llu\nfast_bytes %llu\n",
                counter_read(gpu, GPGPU_V7_REG_FAST_JOBS),
                counter_read(gpu, GPGPU_V7_REG_FALLBACK_JOBS),
                counter_read(gpu, GPGPU_V7_REG_FAST_MACS),
                counter_read(gpu, GPGPU_V7_REG_FAST_BYTES));
        }
        seq_printf(s, "tlb_hits %llu\ntlb_misses %llu\npte_reads %llu\ntlb_evictions %llu\n",
            counter_read(gpu, GPGPU_V2_REG_TLB_HITS_LO),
            counter_read(gpu, GPGPU_V2_REG_TLB_MISSES_LO),
            counter_read(gpu, GPGPU_V2_REG_PTE_READS_LO),
            counter_read(gpu, GPGPU_V2_REG_TLB_EVICT_LO));
        if (gpu->replay)
            seq_printf(s, "fault_records_pending %u\nreplay_status %u\n",
                (u32)(readl(gpu->bar0 + GPGPU_V3_REG_FQ_PRODUCER) - gpu->fault_consumer),
                readl(gpu->bar0 + GPGPU_V3_REG_EXEC_STATUS));
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
    }
    return 0;
}

/* submit_lock稳定file链及planned树，只展示VA/权限，不泄露页表DMA根。
 * planned是已接受的计划，可能领先实际active硬件状态，不能当作即时硬件转储。 */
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

/* seq_file处理分段read/seek；每个打开的诊断fd额外get DRM对象，确保设备
 * unbind后用户仍持fd时，show/release不会解引用已释放gpu。 */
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
/* single_release会释放seq_file本体，故先取出gpu，再释放seq_file，最后put设备。 */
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
/* root诊断控制：短文本复制到内核后解析，不在用户指针上原地操作。
 * reset影响全设备旧epoch，注入只影响下一次合格操作；权限检查在驱动里
 * 再做一次，不能仅依赖debugfs文件权限。未知命令明确失败，不默认为reset。 */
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
    if (!strcmp(buf, "sched_pause") || !strcmp(buf, "sched_resume")) {
        /* 仅root诊断：先停止取job，且只允许在硬件空闲时保持暂停。
         * 配额测试因此不必抢在1秒真实超时之前完成128次提交；正常超时不变。
         * run/free回调不获取submit_lock，不能把cancel_work_sync放到ring锁内。 */
        mutex_lock(&gpu->submit_lock);
        if (READ_ONCE(gpu->stopping)) {
            ret = -ENODEV;
        } else if (!strcmp(buf, "sched_pause")) {
            drm_sched_wqueue_stop(&gpu->sched);
            if (READ_ONCE(gpu->pending)) {
                drm_sched_wqueue_start(&gpu->sched);
                ret = -EBUSY;
            }
        } else {
            drm_sched_wqueue_start(&gpu->sched);
        }
        mutex_unlock(&gpu->submit_lock);
    } else if (!strncmp(buf, "fault_gate ", 11) && !kstrtoint(buf+11, 0, &val) &&
               val >= 0 && val <= 6) {
        /* 有界单次门闩只停work，用户不能凭它安装PTE或指定DMA地址。 */
        if (val) atomic_set(&gpu->fault_gate_reached, 0);
        atomic_set(&gpu->fault_gate, val);
    } else if (!strncmp(buf, "fault_inject ", 13) && !kstrtoint(buf+13, 0, &val) &&
               val >= 0 && val <= 6) {
        atomic_set(&gpu->fault_inject, val);
    } else if (!strncmp(buf, "inject ", 7) && !kstrtoint(buf+7, 0, &val) &&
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

/* accel节点注册成功后显式调用；本地内核不会走旧DRM debugfs_init钩子。
 * vm_mappings复用contexts展示，不维护第二份可能不一致的映射快照。 */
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

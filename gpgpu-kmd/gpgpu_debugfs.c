// SPDX-License-Identifier: GPL-2.0-only
/* debugfs 是只读观察窗：任何文件都不能影响设备状态或用户 ABI。 */
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/seq_file.h>

#include "gpgpu_drv.h"

/*
 * gpgpu_debugfs_ring_show - 输出 ring 的软件影子快照。
 * seq_printf() 是 seq_file 的格式化输出接口；这里只读快照，不改设备状态。
 */
static int gpgpu_debugfs_ring_show(struct seq_file *m, void *unused)
{
	/* ring 文件展示软件影子 head/tail，不直接修改设备寄存器。 */
	struct gpgpu_device *gdev = m->private;
	struct gpgpu_ring *ring = &gdev->ring;
	u32 head, tail;
	u64 completed, next;

	mutex_lock(&ring->lock);
	head = ring->head_shadow;
	tail = ring->tail_shadow;
	completed = ring->completed_seqno;
	next = ring->next_seqno;
	mutex_unlock(&ring->lock);
	seq_printf(m, "entries: %u\nhead: %u\ntail: %u\nused: %u\n"
		   "completed_seqno: %llu\nnext_seqno: %llu\n",
		   ring->entries, head, tail, tail - head, completed, next);
	return 0;
}

/* gpgpu_debugfs_jobs_show - 输出在途/提交/成功/失败 job 计数。 */
static int gpgpu_debugfs_jobs_show(struct seq_file *m, void *unused)
{
	/* jobs 文件帮助判断提交、成功完成和失败完成是否守恒。 */
	struct gpgpu_device *gdev = m->private;

	seq_printf(m, "pending_jobs: %lld\nsubmitted_jobs: %lld\n"
		   "completed_jobs: %lld\nfailed_jobs: %lld\n",
		   atomic64_read(&gdev->pending_job_count),
		   atomic64_read(&gdev->submitted_jobs),
		   atomic64_read(&gdev->completed_jobs),
		   atomic64_read(&gdev->failed_jobs));
	return 0;
}

/* gpgpu_debugfs_bos_show - 输出存活 BO 数、已分配 VRAM 字节和总容量。 */
static int gpgpu_debugfs_bos_show(struct seq_file *m, void *unused)
{
	/* bos 文件观察 BO 引用和 gen_pool 的 VRAM 占用是否回到零。 */
	struct gpgpu_device *gdev = m->private;

	seq_printf(m, "active_bos: %lld\nallocated_vram_bytes: %lld\n"
		   "vram_bytes: %llu\n",
		   atomic64_read(&gdev->active_bos),
		   atomic64_read(&gdev->allocated_vram_bytes), gdev->vram_size);
	return 0;
}

/* gpgpu_debugfs_stats_show - 输出 DMA/描述符/doorbell/IRQ/复位等累计计数。 */
static int gpgpu_debugfs_stats_show(struct seq_file *m, void *unused)
{
	/* stats 文件是测试脚本读取的单调计数器快照。 */
	struct gpgpu_device *gdev = m->private;

	seq_printf(m,
		   "submitted_jobs: %lld\ncompleted_jobs: %lld\nfailed_jobs: %lld\n"
		   "dma_bytes: %lld\ndma_segments: %lld\ndescriptors: %lld\n"
		   "doorbells: %lld\ninterrupts: %lld\nring_waits: %lld\n"
		   "resets: %lld\nerrors: %lld\n",
		   atomic64_read(&gdev->submitted_jobs),
		   atomic64_read(&gdev->completed_jobs),
		   atomic64_read(&gdev->failed_jobs),
		   atomic64_read(&gdev->dma_bytes),
		   atomic64_read(&gdev->dma_segments),
		   atomic64_read(&gdev->descriptors),
		   atomic64_read(&gdev->doorbells),
		   atomic64_read(&gdev->interrupts),
		   atomic64_read(&gdev->ring_waits),
		   atomic64_read(&gdev->reset_count),
		   atomic64_read(&gdev->error_count));
	return 0;
}

/* gpgpu_debugfs_last_error_show - 输出最近一次 reset/error 的 errno。 */
static int gpgpu_debugfs_last_error_show(struct seq_file *m, void *unused)
{
	/* last_error 保留最近一次 reset/error 的 Linux errno。 */
	struct gpgpu_device *gdev = m->private;

	seq_printf(m, "%d\n", atomic_read(&gdev->last_error));
	return 0;
}

/*
 * 五个文件的打开方式一致，避免为只读快照复制样板代码。
 * single_open() 把 show 回调注册给 seq_file；seq_read()/seq_lseek()/
 * single_release() 是单页 seq_file 的标准读写与释放回调。
 */
#define GPGPU_DEBUGFS_FOPS(name) \
	static int gpgpu_debugfs_##name##_open(struct inode *inode, struct file *file) \
	{ \
		return single_open(file, gpgpu_debugfs_##name##_show, inode->i_private); \
	} \
	static const struct file_operations gpgpu_debugfs_##name##_fops = { \
		.owner = THIS_MODULE, \
		.open = gpgpu_debugfs_##name##_open, \
		.read = seq_read, \
		.llseek = seq_lseek, \
		.release = single_release, \
	}

GPGPU_DEBUGFS_FOPS(ring);
GPGPU_DEBUGFS_FOPS(jobs);
GPGPU_DEBUGFS_FOPS(bos);
GPGPU_DEBUGFS_FOPS(stats);
GPGPU_DEBUGFS_FOPS(last_error);

/*
 * gpgpu_debugfs_init - 创建 /sys/kernel/debug/gpgpu0 及五个只读文件。
 * debugfs_create_dir()/debugfs_create_file() 建立节点，权限 0444 只读；
 * debugfs 是可选调试接口，不属于稳定 UAPI。
 */
int gpgpu_debugfs_init(struct gpgpu_device *gdev)
{
	/* 创建设备级只读目录；debugfs 不属于稳定用户 ABI。 */
	struct dentry *root;

	root = debugfs_create_dir("gpgpu0", NULL);
	if (IS_ERR(root))
		return PTR_ERR(root);
	if (!root)
		return -ENODEV;
	gdev->debugfs_root = root;
	debugfs_create_file("ring", 0444, root, gdev, &gpgpu_debugfs_ring_fops);
	debugfs_create_file("jobs", 0444, root, gdev, &gpgpu_debugfs_jobs_fops);
	debugfs_create_file("bos", 0444, root, gdev, &gpgpu_debugfs_bos_fops);
	debugfs_create_file("stats", 0444, root, gdev, &gpgpu_debugfs_stats_fops);
	debugfs_create_file("last_error", 0444, root, gdev,
			    &gpgpu_debugfs_last_error_fops);
	return 0;
}

/* gpgpu_debugfs_fini - 递归删除 debugfs 目录及全部文件。 */
void gpgpu_debugfs_fini(struct gpgpu_device *gdev)
{
	/* remove 时递归删除目录及其所有只读快照文件。 */
	debugfs_remove_recursive(gdev->debugfs_root);
	gdev->debugfs_root = NULL;
}

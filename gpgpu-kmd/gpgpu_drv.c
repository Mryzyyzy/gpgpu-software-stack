// SPDX-License-Identifier: GPL-2.0-only
/*
 * 教学 GPGPU 的 PCI 入口。
 *
 * miscdevice 承担稳定的 /dev/gpgpu0 生命周期锚点；KMD 在这里串行化 submit、
 * reset 和 close。probe 的 DMA ring 自检仍是 PCI 绑定成功的端到端基础验收。
 */
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "gpgpu_drv.h"
#include "include/uapi/linux/gpgpu.h"
#include "gpgpu_trace.h"

/* 最后一个打开文件和 PCI remove 都放手后，才允许释放整个设备对象。 */
static void gpgpu_device_release(struct kref *refcount)
{
	struct gpgpu_device *gdev = container_of(refcount, struct gpgpu_device,
						    refcount);

	/* 到这里说明 PCI remove 引用和所有 file/BO 引用都已消失。 */
	gpgpu_bo_fini(gdev);
	kfree(gdev);
}

void gpgpu_device_get(struct gpgpu_device *gdev)
{
	kref_get(&gdev->refcount);
}

void gpgpu_device_put(struct gpgpu_device *gdev)
{
	kref_put(&gdev->refcount, gpgpu_device_release);
}

/* 返回 1 表示调用者取得 reset 所有权；0 表示已有 reset 正在执行。 */
static int gpgpu_begin_reset(struct gpgpu_device *gdev, s32 status)
{
	int ret = 0;

	mutex_lock(&gdev->lifecycle_lock);
	if (gdev->state == GPGPU_STATE_ONLINE) {
		/* 只有第一个触发者把 ONLINE 切走，其他人会等待同一轮 reset_done。 */
		WRITE_ONCE(gdev->state, GPGPU_STATE_RESETTING);
		gdev->reset_status = status;
		reinit_completion(&gdev->reset_done);
		ret = 1;
	} else if (gdev->state == GPGPU_STATE_RESETTING) {
		ret = 0;
	} else {
		ret = -ENODEV;
	}
	mutex_unlock(&gdev->lifecycle_lock);
	return ret;
}

/* 调用者已经将 state 切到 RESETTING；本函数负责完整的设备级恢复。 */
static int gpgpu_finish_reset(struct gpgpu_device *gdev)
{
	s32 status;
	u64 generation;
	int ret;

	/* submit_lock 把“发布 descriptor”与“重配同一个 ring”变成互斥事务。 */
	mutex_lock(&gdev->submit_lock);
	/* 先让设备安静下来，再把所有旧 generation 的 job 送入 completed FIFO。 */
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
	mutex_lock(&gdev->lifecycle_lock);
	status = gdev->reset_status;
	mutex_unlock(&gdev->lifecycle_lock);
	gpgpu_abort_all_jobs(gdev, status);
	ret = gpgpu_queue_reset(gdev);
	mutex_unlock(&gdev->submit_lock);

	mutex_lock(&gdev->lifecycle_lock);
	gdev->reset_result = ret;
	if (ret) {
		WRITE_ONCE(gdev->state, GPGPU_STATE_DEAD);
	} else {
		/* generation 只在成功重建后递增，用户可据此判断旧异步上下文已经作废。 */
		gdev->reset_generation++;
		WRITE_ONCE(gdev->state, GPGPU_STATE_ONLINE);
	}
	generation = gdev->reset_generation;
	complete_all(&gdev->reset_done);
	mutex_unlock(&gdev->lifecycle_lock);
	atomic64_inc(&gdev->reset_count);
	atomic_set(&gdev->last_error, status);
	trace_gpgpu_reset(status, generation);
	return ret;
}

void gpgpu_schedule_reset(struct gpgpu_device *gdev, s32 status)
{
	if (gpgpu_begin_reset(gdev, status) > 0)
		schedule_work(&gdev->reset_work);
}

int gpgpu_device_reset(struct gpgpu_device *gdev, s32 status, u64 *generation)
{
	int owner, ret;

	owner = gpgpu_begin_reset(gdev, status);
	if (owner < 0)
		return owner;
	if (owner > 0)
		ret = gpgpu_finish_reset(gdev);
	else {
		wait_for_completion(&gdev->reset_done);
		mutex_lock(&gdev->lifecycle_lock);
		ret = gdev->reset_result;
		mutex_unlock(&gdev->lifecycle_lock);
	}
	if (!ret && generation) {
		mutex_lock(&gdev->lifecycle_lock);
		*generation = gdev->reset_generation;
		mutex_unlock(&gdev->lifecycle_lock);
	}
	return ret;
}

/* error IRQ 调度的恢复工作；正常 remove 会先把 state 切到 REMOVING。 */
static void gpgpu_reset_workfn(struct work_struct *work)
{
	struct gpgpu_device *gdev = container_of(work, struct gpgpu_device,
						    reset_work);
	int ret;

	ret = gpgpu_finish_reset(gdev);
	if (ret)
		dev_err(&gdev->pdev->dev, "queue reset 失败：%d\n", ret);
}

/*
 * 用户 open("/dev/gpgpu0") 的入口。
 *
 * 每次 open 都创建一个 gpgpu_file：它拥有本进程私有的 BO handle、mmap token 和
 * job ID 表。注意它不是硬件 context；阶段 2 的所有 file 仍共享同一个硬件 ring。
 */
static int gpgpu_open(struct inode *inode, struct file *file)
{
	struct miscdevice *miscdev = file->private_data;
	struct gpgpu_device *gdev = container_of(miscdev, struct gpgpu_device,
						      miscdev);
	struct gpgpu_file *gfile;
	int ret = 0;

	/* 取设备引用必须和 ONLINE 检查在同一临界区，避免 remove 刚好释放 gdev。 */
	mutex_lock(&gdev->lifecycle_lock);
	if (gdev->state != GPGPU_STATE_ONLINE)
		ret = -ENODEV;
	else
		gpgpu_device_get(gdev);
	mutex_unlock(&gdev->lifecycle_lock);
	if (ret)
		return ret;
	gfile = kzalloc_obj(*gfile, GFP_KERNEL);
	if (!gfile) {
		gpgpu_device_put(gdev);
		return -ENOMEM;
	}
	gfile->gdev = gdev;
	mutex_init(&gfile->object_lock);
	xa_init(&gfile->bos);
	xa_init(&gfile->mmap_tokens);
	ida_init(&gfile->handles);
	ida_init(&gfile->mmap_ids);
	xa_init(&gfile->jobs);
	ida_init(&gfile->job_ids);
	INIT_LIST_HEAD(&gfile->completed_jobs);
	init_waitqueue_head(&gfile->job_wq);

	/* 后续 ioctl 只从 file 得到私有对象表，不暴露全局设备地址。 */
	file->private_data = gfile;
	return nonseekable_open(inode, file);
}

/*
 * 用户 close(fd) 的入口。不能直接 free gfile，因为已发布的 DMA/COMPUTE job 可能
 * 还在设备中运行。先等待；没有进展才 reset；最后 REAP 所有完成 job，才撤销 BO 表。
 */
static int gpgpu_release(struct inode *inode, struct file *file)
{
	struct gpgpu_file *gfile = file->private_data;
	struct gpgpu_device *gdev = gfile->gdev;
	long left;

	/* close 是关闭闸门，不立即释放仍可能被硬件引用的对象。 */
	WRITE_ONCE(gfile->closing, true);
	left = wait_event_timeout(gfile->job_wq, gpgpu_file_jobs_done(gfile),
				  msecs_to_jiffies(GPGPU_QUEUE_TIMEOUT_MS));
	if (!left && !gpgpu_file_jobs_done(gfile))
		gpgpu_device_reset(gdev, -ETIMEDOUT, NULL);

	while (!gpgpu_job_reap(gfile, &(u64){ 0 }, &(s32){ 0 }, &(u64){ 0 }))
		;
	/* 所有 job 已从 xarray/FIFO 删除后，才能销毁 file 私有的 ID 与 BO capability 表。 */
	ida_destroy(&gfile->job_ids);
	xa_destroy(&gfile->jobs);
	gpgpu_bo_close_file(gfile);
	kfree(gfile);
	gpgpu_device_put(gdev);
	return 0;
}

/* 提交操作必须与 reset 串行；closing file 或非 ONLINE 设备都不能再发布 doorbell。 */
static int gpgpu_submit_lock(struct gpgpu_file *gfile)
{
	struct gpgpu_device *gdev = gfile->gdev;
	int ret = 0;

	/* 成功返回时调用者拥有 submit_lock，必须在所有失败分支之外显式 unlock。 */
	mutex_lock(&gdev->submit_lock);
	if (READ_ONCE(gfile->closing))
		ret = -ESHUTDOWN;
	else if (READ_ONCE(gdev->state) != GPGPU_STATE_ONLINE)
		ret = -EAGAIN;
	if (ret)
		mutex_unlock(&gdev->submit_lock);
	return ret;
}

/*
 * 用户态 UAPI 的总入口。统一流程是：
 * 1. copy_from_user 把不可信参数复制进内核；2. 检查 size/flags/reserved；
 * 3. 仅把 handle/offset 交给下层；4. 成功后 copy_to_user 返回 job ID 或查询结果。
 *
 * 用户态始终不会把 descriptor、DMA address、VRAM 绝对 offset 传到这里。
 */
static long gpgpu_ioctl(struct file *file, unsigned int command,
			 unsigned long argument)
{
	struct gpgpu_file *gfile = file->private_data;
	void __user *argp = (void __user *)argument;

	switch (command) {
	case GPGPU_IOCTL_BO_CREATE: {
		struct gpgpu_ioctl_bo_create args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0 ||
		    !args.bytes || !IS_ALIGNED(args.bytes, PAGE_SIZE))
			return -EINVAL;
		/* 返回的是当前 file 私有 capability，不是 BAR2 中的真实位置。 */
		ret = gpgpu_bo_create(gfile, args.bytes, &args.handle,
				      &args.mmap_offset);
		if (ret)
			return ret;
		if (copy_to_user(argp, &args, sizeof(args))) {
			gpgpu_bo_destroy(gfile, args.handle);
			return -EFAULT;
		}
		return 0;
	}
	case GPGPU_IOCTL_GET_INFO: {
		struct gpgpu_ioctl_get_info args;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0 ||
		    args.uapi_version != GPGPU_UAPI_VERSION)
			return -EINVAL;
		/* 这是纯查询，不创建 BO、不触碰 ring，也不会改变设备状态。 */
		args.device_abi = (GPGPU_ABI_MAJOR << 16) | GPGPU_ABI_MINOR;
		args.caps = gpgpu_readl(gfile->gdev, GPGPU_REG_DEVICE_CAPS);
		args.queue_entries = gfile->gdev->ring.entries;
		args.kernel_args_bytes = GPGPU_KERNEL_ARGS_BYTES;
		args.vram_bytes = gfile->gdev->vram_size;
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
	}
	case GPGPU_IOCTL_BO_DESTROY: {
		struct gpgpu_ioctl_bo_destroy args;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.reserved0)
			return -EINVAL;
		return gpgpu_bo_destroy(gfile, args.handle);
	}
	case GPGPU_IOCTL_MEMCPY: {
		struct gpgpu_ioctl_memcpy args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* submit_lock 防止 reset 与“写 descriptor + doorbell”交错发生。 */
		ret = gpgpu_submit_lock(gfile);
		if (ret)
			return ret;
		ret = gpgpu_dma_submit(gfile, args.direction, args.handle,
				       args.bo_offset, args.user_ptr, args.bytes,
				       &args.job_id);
		mutex_unlock(&gfile->gdev->submit_lock);
		if (ret)
			return ret;
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
	}
	case GPGPU_IOCTL_SUBMIT: {
		struct gpgpu_ioctl_submit args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0 ||
		    args.reserved1)
			return -EINVAL;
		/* COMPUTE 和 DMA 共享硬件 ring，故也必须拿同一把提交锁。 */
		ret = gpgpu_submit_lock(gfile);
		if (ret)
			return ret;
		ret = gpgpu_compute_submit(gfile, args.kernel_handle, args.args_handle,
			args.kernel_offset, args.args_offset, args.args_size, args.grid,
			args.block, args.max_cycles, args.address_arg_mask, args.bindings,
			&args.job_id);
		mutex_unlock(&gfile->gdev->submit_lock);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	case GPGPU_IOCTL_WAIT: {
		struct gpgpu_ioctl_wait args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* WAIT 只观察 job；真正移除 job 和释放其元数据的是 REAP。 */
		ret = gpgpu_job_wait(gfile, args.job_id, args.timeout_ns, &args.status,
				     &args.terminal_seqno);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	case GPGPU_IOCTL_REAP: {
		struct gpgpu_ioctl_reap args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* REAP 按该 file 的完成 FIFO 取一个 job，并使其 job ID 失效。 */
		ret = gpgpu_job_reap(gfile, &args.job_id, &args.status,
				      &args.terminal_seqno);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	case GPGPU_IOCTL_RESET: {
		struct gpgpu_ioctl_reset args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* 显式 reset 与 error/timeout reset 走同一状态机和统一清理路径。 */
		ret = gpgpu_device_reset(gfile->gdev, -EIO, &args.generation);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	default:
		return -ENOTTY;
	}
}

/* mmap 只转交给 BO 层；它会按 file 私有 token 验证，不能映射 BAR0/BAR4。 */
static int gpgpu_mmap(struct file *file, struct vm_area_struct *vma)
{
	return gpgpu_bo_mmap(file->private_data, vma);
}

/* poll 的可读含义是“至少有一个完成但还未 REAP 的 job”，不是可读 VRAM 数据。 */
static __poll_t gpgpu_poll(struct file *file, poll_table *wait)
{
	struct gpgpu_file *gfile = file->private_data;
	__poll_t mask = 0;

	/* poll_wait 只登记等待队列；真正的可读状态仍需在 object_lock 下重新检查。 */
	poll_wait(file, &gfile->job_wq, wait);
	mutex_lock(&gfile->object_lock);
	if (!list_empty(&gfile->completed_jobs))
		mask |= EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&gfile->object_lock);
	if (READ_ONCE(gfile->gdev->state) == GPGPU_STATE_RESETTING ||
	    READ_ONCE(gfile->gdev->state) == GPGPU_STATE_DEAD)
		mask |= EPOLLERR;
	if (READ_ONCE(gfile->gdev->state) >= GPGPU_STATE_REMOVING)
		mask |= EPOLLHUP;
	return mask;
}

static const struct file_operations gpgpu_fops = {
	/* miscdevice 将这些回调绑定到每个 /dev/gpgpu0 文件描述符。 */
	.owner = THIS_MODULE,
	.open = gpgpu_open,
	.release = gpgpu_release,
	.unlocked_ioctl = gpgpu_ioctl,
	.mmap = gpgpu_mmap,
	.poll = gpgpu_poll,
	.llseek = noop_llseek,
};

/*
 * BAR 已映射后先确认眼前确实是兼容的 GPGPU，而非只相信 PCI ID。
 * 这样未来设备 ABI 或 capability 不兼容时，驱动会在创建 /dev/gpgpu0 前失败。
 */
static int gpgpu_validate_device(struct gpgpu_device *gdev)
{
	u32 magic, abi, caps;
	u64 vram_size;

	magic = gpgpu_readl(gdev, GPGPU_REG_DEVICE_ID);
	abi = gpgpu_readl(gdev, GPGPU_REG_ABI_VERSION);
	caps = gpgpu_readl(gdev, GPGPU_REG_DEVICE_CAPS);
	vram_size = (u64)gpgpu_readl(gdev, GPGPU_REG_VRAM_SIZE_LO) |
		    ((u64)gpgpu_readl(gdev, GPGPU_REG_VRAM_SIZE_HI) << 32);

	if (magic != GPGPU_DEVICE_ID_VALUE) {
		dev_err(&gdev->pdev->dev, "错误的设备 magic：%#x\n", magic);
		return -ENODEV;
	}
	/* ABI_VERSION 的高 16 位为 major，低 16 位为 minor（设备值为 0x00010000）。 */
	if ((abi >> 16) != GPGPU_ABI_MAJOR) {
		dev_err(&gdev->pdev->dev, "不兼容的 ABI：%u.%u\n", abi >> 16,
			abi & 0xffff);
		return -EPROTONOSUPPORT;
	}
	if ((caps & GPGPU_REQUIRED_CAPS) != GPGPU_REQUIRED_CAPS) {
		dev_err(&gdev->pdev->dev, "设备 capability 不完整：%#x\n", caps);
		return -EOPNOTSUPP;
	}
	if (!vram_size)
		return -EINVAL;
	gdev->vram_size = vram_size;

	dev_info(&gdev->pdev->dev,
		 "已确认 ABI %u.%u，VRAM=%llu MiB，caps=%#x\n",
		 abi >> 16, abi & 0xffff, vram_size >> 20, caps);
	return 0;
}

/*
 * PCI 枚举匹配 1234:1337 后由内核调用。资源取得顺序很重要：设备使能 -> DMA mask
 * -> BAR -> ABI 检查 -> BO allocator -> IRQ -> ring -> 自检 -> /dev/gpgpu0。
 * 下面每个 err_ 标签只回收此前已经成功取得的资源。
 */
static int gpgpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct gpgpu_device *gdev;
	void __iomem * const *bars;
	int ret;

	gdev = kzalloc_obj(*gdev, GFP_KERNEL);
	if (!gdev)
		return -ENOMEM;

	kref_init(&gdev->refcount);
	gdev->pdev = pdev;
	gdev->state = GPGPU_STATE_PROBING;
	mutex_init(&gdev->lifecycle_lock);
	mutex_init(&gdev->submit_lock);
	init_completion(&gdev->reset_done);
	atomic_set(&gdev->pending_irq_bits, 0);
	mutex_init(&gdev->pending_lock);
	INIT_LIST_HEAD(&gdev->pending_jobs);
	INIT_WORK(&gdev->reset_work, gpgpu_reset_workfn);
	atomic_set(&gdev->last_error, 0);
	pci_set_drvdata(pdev, gdev);

	ret = pcim_enable_device(pdev);
	/* pcim_ 前缀表示 BAR 映射等 devres 资源会在 probe 失败/remove 时自动回收。 */
	if (ret)
		goto err_put;

	/* 优先请求 64 位 DMA 地址；旧平台不支持时回退到 32 位，并非立即失败。 */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (ret)
			goto err_put;
	}
	/* 设置 Command.BusMaster，使 QEMU 设备经 pci_dma_read/write 访问 guest RAM。 */
	pci_set_master(pdev);

	/* pcim_iomap_regions 同时申请并映射三个 BAR，失败路径由 devres 自动回收。 */
	ret = pcim_iomap_regions(pdev, BIT(GPGPU_BAR_CTRL) |
				 BIT(GPGPU_BAR_VRAM) |
				 BIT(GPGPU_BAR_DOORBELL), KBUILD_MODNAME);
	if (ret)
		goto err_clear_master;
	bars = pcim_iomap_table(pdev);
	/* 表项按 BAR 编号索引；每个指针是内核虚拟 MMIO 地址，而非 PCI 物理地址。 */
	gdev->bar0 = bars[GPGPU_BAR_CTRL];
	gdev->bar2 = bars[GPGPU_BAR_VRAM];
	gdev->bar4 = bars[GPGPU_BAR_DOORBELL];
	if (!gdev->bar0 || !gdev->bar2 || !gdev->bar4) {
		ret = -ENODEV;
		goto err_clear_master;
	}

	ret = gpgpu_validate_device(gdev);
	if (ret)
		goto err_clear_master;
	/* allocator 在任何用户打开设备前建好，避免 ioctl 首次分配时才暴露半初始化状态。 */
	ret = gpgpu_bo_init(gdev);
	if (ret)
		goto err_clear_master;

	ret = gpgpu_irq_init(gdev);
	if (ret) {
		dev_err(&pdev->dev, "无法分配三路 MSI-X：%d\n", ret);
		goto err_bo;
	}

	/* IRQ 必须先注册：ring 自检提交后需要真实 MSI-X 或轮询路径来得到完成。 */
	ret = gpgpu_queue_init(gdev);
	if (ret)
		goto err_irq;

	/* IRQ 已就绪、ring 已启用，才允许后续打开 /dev/gpgpu0。 */
	WRITE_ONCE(gdev->state, GPGPU_STATE_ONLINE);
	ret = gpgpu_queue_probe_selftest(gdev);
	if (ret)
		goto err_queue;

	/* misc core 选一个空闲 minor，udev/Buildroot 据此创建 /dev/gpgpu0。 */
	gdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	gdev->miscdev.name = "gpgpu0";
	gdev->miscdev.fops = &gpgpu_fops;
	gdev->miscdev.parent = &pdev->dev;
	ret = misc_register(&gdev->miscdev);
	if (ret) {
		dev_err(&pdev->dev, "无法注册 /dev/gpgpu0：%d\n", ret);
		goto err_queue;
	}
	ret = gpgpu_debugfs_init(gdev);
	if (ret && ret != -ENODEV)
		dev_warn(&pdev->dev, "无法创建 debugfs 观察节点：%d\n", ret);

	dev_info(&pdev->dev, "阶段 2 驱动已上线，/dev/gpgpu0 可用\n");
	return 0;

err_queue:
	/* 从这里向下是 probe 的反向清理路径，顺序与上面的获取顺序相反。 */
	WRITE_ONCE(gdev->state, GPGPU_STATE_DEAD);
	cancel_work_sync(&gdev->reset_work);
	gpgpu_queue_fini(gdev);
err_irq:
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
	gpgpu_irq_fini(gdev);
err_bo:
err_clear_master:
	pci_clear_master(pdev);
err_put:
	pci_set_drvdata(pdev, NULL);
	gpgpu_device_put(gdev);
	return ret;
}

/* PCI 设备卸载路径：先隔离新用户，再结束异步活动，最后归还硬件/DMA 资源。 */
static void gpgpu_remove(struct pci_dev *pdev)
{
	struct gpgpu_device *gdev = pci_get_drvdata(pdev);

	/* 先阻止新 open，再屏蔽和同步中断，最后释放设备可见的 DMA ring。 */
	mutex_lock(&gdev->lifecycle_lock);
	WRITE_ONCE(gdev->state, GPGPU_STATE_REMOVING);
	mutex_unlock(&gdev->lifecycle_lock);
	misc_deregister(&gdev->miscdev);
	/* 已打开 fd 不会被强行失效；它们持有的 gdev kref 会延后最终释放。 */
	gpgpu_debugfs_fini(gdev);
	cancel_work_sync(&gdev->reset_work);
	gpgpu_abort_all_jobs(gdev, -EIO);
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
	gpgpu_irq_fini(gdev);
	gpgpu_queue_fini(gdev);
	pci_clear_master(pdev);
	pci_set_drvdata(pdev, NULL);
	WRITE_ONCE(gdev->state, GPGPU_STATE_DEAD);
	gpgpu_device_put(gdev);
}

static const struct pci_device_id gpgpu_pci_ids[] = {
	{ PCI_DEVICE(GPGPU_PCI_VENDOR_ID, GPGPU_PCI_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, gpgpu_pci_ids);

static struct pci_driver gpgpu_pci_driver = {
	.name = "gpgpu",
	.id_table = gpgpu_pci_ids,
	.probe = gpgpu_probe,
	.remove = gpgpu_remove,
};
module_pci_driver(gpgpu_pci_driver);

MODULE_DESCRIPTION("QEMU 教学 GPGPU PCI 驱动（阶段 2）");
MODULE_LICENSE("GPL");

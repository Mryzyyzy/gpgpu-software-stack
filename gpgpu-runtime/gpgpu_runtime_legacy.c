// SPDX-License-Identifier: MIT
/* ioctl 适配层：KMD 仍执行所有权限、范围和状态校验。 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "gpgpu.h"
#include "linux/gpgpu.h"

struct gpgpu_device {
	/* 一个 runtime device 对应一个 /dev/gpgpu0 fd 和一把 API 串行化锁。 */
	int fd;                                  /* 打开设备得到的文件描述符。 */
	pthread_mutex_t lock;                    /* 保护 fd、last_job_id 和完成缓存。 */
	uint64_t last_job_id;                    /* 本 runtime 最近发布、尚未等待的 job。 */
	gpgpu_device_info info;                  /* gpgpuOpen 协商得到的只读能力快照。 */
	struct gpgpu_completed_job *completed_cache; /* 为适配 FIFO REAP 保存的提前完成项。 */
};

struct gpgpu_buffer {
	/* 用户态只保存 KMD 返回的 file-private handle，不保存 VRAM 物理地址。 */
	gpgpu_device *dev; /* 所属 runtime；不能跨 device 或跨 fd 使用同一个 buffer。 */
	uint32_t handle;   /* KMD 返回的 file-private BO capability。 */
	size_t size;       /* 应用请求的逻辑大小；可能小于实际页对齐分配。 */
};

/*
 * KMD 的 REAP 按完成 FIFO 取 job，但 runtime API 允许调用者等待任意 gpgpu_job。
 * 若等待后面的 job 时先取到了前面的完成项，把状态缓存在这里，避免前一个 job
 * 在应用还没等待它时被“悄悄丢掉”。
 */
struct gpgpu_completed_job {
	struct gpgpu_completed_job *next; /* 简单链表；缓存项数量通常很小。 */
	uint64_t id;                      /* 被提前 REAP 的 KMD job ID。 */
	gpgpu_status status;              /* 已转换过 errno 的最终状态。 */
};

/* 将 Linux errno 收敛为 runtime 的少量跨平台状态码，调用者不必直接认识 errno。 */
static gpgpu_status gpgpu_status_from_errno(int error)
{
	switch (error) {
	case EINVAL:
	case ENOENT:
		return GPGPU_STATUS_INVALID;
	case ENOMEM:
	case ENOSPC:
		return GPGPU_STATUS_NO_MEMORY;
	case ETIMEDOUT:
		return GPGPU_STATUS_TIMEOUT;
	case EAGAIN:
		return GPGPU_STATUS_BUSY;
	case ENODEV:
	case ESHUTDOWN:
		/* remove 或 close 后的 fd 不可恢复，调用者应停止使用该 device。 */
		return GPGPU_STATUS_DEVICE_LOST;
	default:
		return GPGPU_STATUS_IO;
	}
}

/* 用减法形式检查范围，避免 offset + bytes 自身先发生 size_t 溢出。 */
static bool gpgpu_range_valid(size_t size, size_t offset, size_t bytes)
{
	return offset <= size && bytes <= size - offset;
}

/* 调用者已持有 dev->lock；命中后从本地完成缓存中取走该 job 的最终状态。 */
static bool gpgpu_take_completed_locked(gpgpu_device *dev, uint64_t id,
					gpgpu_status *status)
{
	struct gpgpu_completed_job **link = &dev->completed_cache;

	while (*link) {
		struct gpgpu_completed_job *entry = *link;

		if (entry->id == id) {
			*link = entry->next;
			*status = entry->status;
			free(entry);
			return true;
		}
		link = &entry->next;
	}
	return false;
}

/* 调用者已持有 dev->lock；关闭设备前释放所有已被 runtime 缓存的完成项。 */
static void gpgpu_free_completed_cache_locked(gpgpu_device *dev)
{
	struct gpgpu_completed_job *entry = dev->completed_cache;

	while (entry) {
		struct gpgpu_completed_job *next = entry->next;

		free(entry);
		entry = next;
	}
	dev->completed_cache = NULL;
}

static gpgpu_status gpgpu_wait_locked(gpgpu_device *dev, uint64_t target,
				      uint64_t timeout_ns)
{
	/* 先查本地乱序缓存，再调用 KMD WAIT/REAP，适配 KMD 的 FIFO REAP 语义。 */
	struct gpgpu_ioctl_wait wait = {
		.size = sizeof(wait),
		.job_id = target,
		.timeout_ns = timeout_ns == UINT64_MAX ? -1 : (int64_t)timeout_ns,
	};
	struct gpgpu_ioctl_reap reap = { .size = sizeof(reap) };
	gpgpu_status status;

	if (gpgpu_take_completed_locked(dev, target, &status))
		/* 目标 job 先前为了等待更靠后的 job 已被 REAP，此处直接返回缓存结果。 */
		return status;
	if (ioctl(dev->fd, GPGPU_IOCTL_WAIT, &wait) < 0)
		return gpgpu_status_from_errno(errno);

	/*
	 * WAIT 不销毁 job。REAP 必须按 FIFO 进行，故提前取到的完成项先缓存；
	 * 这样调用者以后仍能等待任意较早的 gpgpu_job。
	 */
	for (;;) {
		struct gpgpu_completed_job *entry;

		/*
		 * 先分配缓存节点，失败时不执行 REAP，因此 KMD 中的完成项仍然保留，
		 * 调用者可以重试，不会因用户态分配失败丢掉 job 状态。
		 */
		entry = calloc(1, sizeof(*entry));
		if (!entry)
			return GPGPU_STATUS_NO_MEMORY;
		reap = (struct gpgpu_ioctl_reap) { .size = sizeof(reap) };
		if (ioctl(dev->fd, GPGPU_IOCTL_REAP, &reap) < 0) {
			free(entry);
			return gpgpu_status_from_errno(errno);
		}
		if (reap.status)
			status = gpgpu_status_from_errno(-reap.status);
		else
			status = GPGPU_STATUS_OK;
		if (reap.job_id == target) {
			free(entry);
			break;
		}
		/* 先完成的 job 不是错误；放入 runtime 缓存，直到应用显式等待它。 */
		entry->id = reap.job_id;
		entry->status = status;
		entry->next = dev->completed_cache;
		dev->completed_cache = entry;
	}
	if (dev->last_job_id == target)
		dev->last_job_id = 0;
	return status;
}

/* 打开设备时立即协商 UAPI，防止把未知版本的 ioctl 结构送进内核。 */
gpgpu_status gpgpuOpen(gpgpu_device **out)
{
	/* 打开设备的第一步就是 GET_INFO，先协商 UAPI 再允许后续 ioctl。 */
	gpgpu_device *dev;
	struct gpgpu_ioctl_get_info info = {
		.size = sizeof(info),
		.uapi_version = GPGPU_UAPI_VERSION,
	};

	if (!out)
		return GPGPU_STATUS_INVALID;
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return GPGPU_STATUS_NO_MEMORY;
	dev->fd = open("/dev/gpgpu0", O_RDWR | O_CLOEXEC);
	/* O_CLOEXEC 防止应用 exec 新程序时无意把可访问 GPU 的 fd 继承过去。 */
	if (dev->fd < 0) {
		free(dev);
		return gpgpu_status_from_errno(errno);
	}
	if (ioctl(dev->fd, GPGPU_IOCTL_GET_INFO, &info) < 0 ||
	    info.uapi_version != GPGPU_UAPI_VERSION) {
		int error = errno;

		close(dev->fd);
		free(dev);
		return gpgpu_status_from_errno(error ? error : EPROTO);
	}
	/* 只在 UAPI 协商成功后初始化锁，失败路径只需关闭 fd 和释放 dev。 */
	pthread_mutex_init(&dev->lock, NULL);
	dev->info = (gpgpu_device_info) {
		.uapi_version = info.uapi_version,
		.device_abi = info.device_abi,
		.caps = info.caps,
		.queue_entries = info.queue_entries,
		.kernel_args_bytes = info.kernel_args_bytes,
		.vram_bytes = info.vram_bytes,
	};
	*out = dev;
	return GPGPU_STATUS_OK;
}

gpgpu_status gpgpuGetInfo(gpgpu_device *dev, gpgpu_device_info *out)
{
	/* 返回打开时保存的能力快照，避免每次查询都重新碰 ioctl。 */
	if (!dev || !out)
		return GPGPU_STATUS_INVALID;
	pthread_mutex_lock(&dev->lock);
	*out = dev->info;
	pthread_mutex_unlock(&dev->lock);
	return GPGPU_STATUS_OK;
}

/* close 先等待最后一个提交 job；KMD 的 file release 再负责处理仍在途的异常情况。 */
void gpgpuClose(gpgpu_device *dev)
{
	/* close 前先同步所有已提交工作，再释放完成缓存、fd 和锁。 */
	if (!dev)
		return;
	(void)gpgpuDeviceSynchronize(dev);
	pthread_mutex_lock(&dev->lock);
	gpgpu_free_completed_cache_locked(dev);
	pthread_mutex_unlock(&dev->lock);
	close(dev->fd);
	pthread_mutex_destroy(&dev->lock);
	free(dev);
}

/* API 接受任意大小，KMD 分配时向上取整到 4 KiB；buffer->size 仍保存用户请求大小。 */
gpgpu_status gpgpuMalloc(gpgpu_device *dev, size_t size, gpgpu_buffer **out)
{
	/* runtime 接受任意字节数，真正的页对齐和 VRAM 分配由 KMD 完成。 */
	struct gpgpu_ioctl_bo_create create;
	gpgpu_buffer *buffer;
	size_t rounded;

	if (!dev || !out || !size || size > UINT32_MAX ||
	    size > SIZE_MAX - 4095)
		return GPGPU_STATUS_INVALID;
	/* KMD BO allocator 以页为粒度；对应用仍保留未对齐的原始逻辑大小。 */
	rounded = (size + 4095) & ~(size_t)4095;
	if (rounded > UINT32_MAX)
		return GPGPU_STATUS_INVALID;
	create = (struct gpgpu_ioctl_bo_create) {
		.size = sizeof(create),
		.bytes = rounded,
	};
	pthread_mutex_lock(&dev->lock);
	if (ioctl(dev->fd, GPGPU_IOCTL_BO_CREATE, &create) < 0) {
		pthread_mutex_unlock(&dev->lock);
		return gpgpu_status_from_errno(errno);
	}
	pthread_mutex_unlock(&dev->lock);
	buffer = calloc(1, sizeof(*buffer));
	if (!buffer) {
		struct gpgpu_ioctl_bo_destroy destroy = {
			.size = sizeof(destroy), .handle = create.handle,
		};

		pthread_mutex_lock(&dev->lock);
		(void)ioctl(dev->fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
		pthread_mutex_unlock(&dev->lock);
		return GPGPU_STATUS_NO_MEMORY;
	}
	buffer->dev = dev;
	buffer->handle = create.handle;
	buffer->size = size;
	*out = buffer;
	return GPGPU_STATUS_OK;
}

void gpgpuFree(gpgpu_buffer *buffer)
{
	/* 释放只撤销当前 file 的 handle；KMD 仍会保护在途 job 的 BO 引用。 */
	struct gpgpu_ioctl_bo_destroy destroy;

	if (!buffer)
		return;
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = buffer->handle,
	};
	pthread_mutex_lock(&buffer->dev->lock);
	(void)ioctl(buffer->dev->fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
	pthread_mutex_unlock(&buffer->dev->lock);
	free(buffer);
}

/* H2D 与 D2H 的公共封装：方向不同，但 UAPI 都只认识“BO capability + 用户指针”。 */
static gpgpu_status gpgpu_memcpy(gpgpu_buffer *buffer, size_t offset,
				 const void *ptr, size_t bytes, uint32_t direction,
				 gpgpu_job *job)
{
	/* H2D/D2H 共用一条封装，差别只在 direction 和 host 指针方向。 */
	struct gpgpu_ioctl_memcpy copy;

	if (!buffer || !ptr || !job || !bytes ||
	    !gpgpu_range_valid(buffer->size, offset, bytes))
		return GPGPU_STATUS_INVALID;
	copy = (struct gpgpu_ioctl_memcpy) {
		.size = sizeof(copy),
		.direction = direction,
		.handle = buffer->handle,
		.bo_offset = offset,
		.user_ptr = (uintptr_t)ptr,
		.bytes = bytes,
	};
	pthread_mutex_lock(&buffer->dev->lock);
	/* KMD 会 pin ptr 对应用户页并异步提交 DMA；runtime 不会也不能自己构造 descriptor。 */
	if (ioctl(buffer->dev->fd, GPGPU_IOCTL_MEMCPY, &copy) < 0) {
		pthread_mutex_unlock(&buffer->dev->lock);
		return gpgpu_status_from_errno(errno);
	}
	job->id = copy.job_id;
	buffer->dev->last_job_id = job->id;
	pthread_mutex_unlock(&buffer->dev->lock);
	return GPGPU_STATUS_OK;
}

gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *dst, size_t dst_offset,
			    const void *src, size_t size, gpgpu_job *job)
{
	return gpgpu_memcpy(dst, dst_offset, src, size, GPGPU_MEMCPY_H2D, job);
}

gpgpu_status gpgpuMemcpyD2H(void *dst, gpgpu_buffer *src, size_t src_offset,
			    size_t size, gpgpu_job *job)
{
	return gpgpu_memcpy(src, src_offset, dst, size, GPGPU_MEMCPY_D2H, job);
}

/* 将用户的 buffer + offset 绑定表转换为 UAPI；KMD 最终才写入内部 VRAM offset。 */
gpgpu_status gpgpuLaunchKernel(gpgpu_device *dev,
				const gpgpu_launch_info *info, gpgpu_job *job)
{
	/* 把用户态 BO 指针参数转换成 KMD 可校验的 handle+offset 绑定表。 */
	struct gpgpu_ioctl_submit submit;
	unsigned int i;

	if (!dev || !info || !job || !info->kernel || !info->args ||
	    info->kernel->dev != dev || info->args->dev != dev ||
	    info->args_size != GPGPU_KERNEL_ARGS_SLOTS * sizeof(uint64_t) ||
	    !gpgpu_range_valid(info->kernel->size, info->kernel_offset, 4) ||
	    !gpgpu_range_valid(info->args->size, info->args_offset, info->args_size))
		return GPGPU_STATUS_INVALID;

	submit = (struct gpgpu_ioctl_submit) {
		.size = sizeof(submit),
		.kernel_handle = info->kernel->handle,
		.args_handle = info->args->handle,
		.kernel_offset = info->kernel_offset,
		.args_offset = info->args_offset,
		.args_size = info->args_size,
		.max_cycles = info->max_cycles,
		.grid = { info->grid[0], info->grid[1], info->grid[2] },
		.block = { info->block[0], info->block[1], info->block[2] },
		.address_arg_mask = info->address_arg_mask,
	};
	/* 只有 mask 标记的槽被视为地址；其他槽可以存普通整数、float 位模式或长度。 */
	for (i = 0; i < GPGPU_KERNEL_ARGS_SLOTS; i++) {
		if (!(info->address_arg_mask & (1U << i)))
			continue;
		if (!info->arg_bindings[i].buffer ||
		    info->arg_bindings[i].buffer->dev != dev ||
		    info->arg_bindings[i].offset >= info->arg_bindings[i].buffer->size)
			return GPGPU_STATUS_INVALID;
		submit.bindings[i].handle = info->arg_bindings[i].buffer->handle;
		submit.bindings[i].offset = info->arg_bindings[i].offset;
	}
	pthread_mutex_lock(&dev->lock);
	if (ioctl(dev->fd, GPGPU_IOCTL_SUBMIT, &submit) < 0) {
		pthread_mutex_unlock(&dev->lock);
		return gpgpu_status_from_errno(errno);
	}
	job->id = submit.job_id;
	dev->last_job_id = job->id;
	pthread_mutex_unlock(&dev->lock);
	return GPGPU_STATUS_OK;
}

gpgpu_status gpgpuWait(gpgpu_device *dev, gpgpu_job job, uint64_t timeout_ns)
{
	/* 单 job 等待由锁保护，确保完成缓存和 fd 操作不会并发破坏。 */
	gpgpu_status status;

	if (!dev || !job.id)
		return GPGPU_STATUS_INVALID;
	pthread_mutex_lock(&dev->lock);
	status = gpgpu_wait_locked(dev, job.id, timeout_ns);
	pthread_mutex_unlock(&dev->lock);
	return status;
}

/* 单硬件 queue 保序，等待本 runtime 最新 job 即覆盖此前由它提交且尚未回收的工作。 */
gpgpu_status gpgpuDeviceSynchronize(gpgpu_device *dev)
{
	/* 等待 runtime 最近提交的 job；硬件 queue 保序，所以此前工作也已完成。 */
	gpgpu_status status;

	if (!dev)
		return GPGPU_STATUS_INVALID;
	pthread_mutex_lock(&dev->lock);
	if (!dev->last_job_id)
		status = GPGPU_STATUS_OK;
	else
		status = gpgpu_wait_locked(dev, dev->last_job_id, UINT64_MAX);
	pthread_mutex_unlock(&dev->lock);
	return status;
}

gpgpu_status gpgpuReset(gpgpu_device *dev)
{
	/* 显式 reset 仍由 KMD 统一处理在途 job、ring 和 generation。 */
	struct gpgpu_ioctl_reset reset = { .size = sizeof(reset) };

	if (!dev)
		return GPGPU_STATUS_INVALID;
	pthread_mutex_lock(&dev->lock);
	/* reset 成功后旧 job 语义已终结，所以本地 last_job_id 必须清零。 */
	if (ioctl(dev->fd, GPGPU_IOCTL_RESET, &reset) < 0) {
		pthread_mutex_unlock(&dev->lock);
		return gpgpu_status_from_errno(errno);
	}
	dev->last_job_id = 0;
	pthread_mutex_unlock(&dev->lock);
	return GPGPU_STATUS_OK;
}

const char *gpgpuStatusString(gpgpu_status status)
{
	/* 给 smoke 和应用提供稳定的可读状态名。 */
	switch (status) {
	case GPGPU_STATUS_OK: return "OK";
	case GPGPU_STATUS_INVALID: return "INVALID";
	case GPGPU_STATUS_NO_MEMORY: return "NO_MEMORY";
	case GPGPU_STATUS_TIMEOUT: return "TIMEOUT";
	case GPGPU_STATUS_DEVICE_LOST: return "DEVICE_LOST";
	case GPGPU_STATUS_BUSY: return "BUSY";
	default: return "IO";
	}
}

/* legacy cdev没有HMM/同址GPUVA契约，新增managed API明确拒绝，避免静默搬运冒充共享。 */
gpgpu_status gpgpuManagedAlloc(gpgpu_device *d, size_t n, void **p)
{ (void)d; (void)n; if (p) *p = NULL; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuManagedFree(gpgpu_device *d, void *p)
{ (void)d; (void)p; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuManagedRegister(gpgpu_device *d, void *p, size_t n)
{ (void)d; (void)p; (void)n; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuManagedUnregister(gpgpu_device *d)
{ (void)d; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuLaunchManaged(gpgpu_device *d, const gpgpu_launch_info *a,
        const uint64_t args[8], unsigned window, gpgpu_job *j)
{ (void)d; (void)a; (void)args; (void)window; (void)j; return GPGPU_STATUS_INVALID; }

/* PRIVATE只属于显式accel/HMM实验路径；legacy不能悄悄复制来冒充迁移。 */
gpgpu_status gpgpuManagedQuery(gpgpu_device *d, gpgpu_managed_stats *s) { (void)d; (void)s; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuManagedPrefetch(gpgpu_device *d, void *p, size_t n, gpgpu_managed_target t, unsigned w, gpgpu_managed_stats *s)
{ (void)d; (void)p; (void)n; (void)t; (void)w; (void)s; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuLaunchManagedPrivate(gpgpu_device *d, const gpgpu_launch_info *a, const uint64_t args[8], unsigned w, gpgpu_job *j)
{ (void)d; (void)a; (void)args; (void)w; (void)j; return GPGPU_STATUS_INVALID; }

/* legacy没有storage/view协议；明确返回不支持，不能把GPUVA当旧VRAM offset。 */
gpgpu_status gpgpuStorageAlloc(gpgpu_device *d, uint64_t n, gpgpu_storage **out)
{ (void)d; (void)n; if(out) *out=NULL; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuStorageFree(gpgpu_storage *s)
{ (void)s; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuStorageMap(gpgpu_storage *s, uint64_t o, size_t n, gpgpu_buffer **out)
{ (void)s; (void)o; (void)n; if(out) *out=NULL; return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuStorageUnmap(gpgpu_buffer *b)
{ (void)b; return GPGPU_STATUS_INVALID; }

/* 计算包算子库只属于accel/GPUVM路径；legacy显式拒绝，不自动降级。 */
gpgpu_status gpgpuGetComputeInfo(gpgpu_device *d,gpgpu_compute_info *out)
{ (void)d;(void)out;return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuCheckBufferRange(gpgpu_device *d,gpgpu_buffer *b,size_t off,size_t bytes)
{ (void)d;(void)b;(void)off;(void)bytes;return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuCheckBufferDisjoint(gpgpu_device *d,gpgpu_buffer *a,size_t ao,size_t an,gpgpu_buffer *b,size_t bo,size_t bn)
{ (void)d;(void)a;(void)ao;(void)an;(void)b;(void)bo;(void)bn;return GPGPU_STATUS_INVALID; }

/* 流式计算需要accel的配额/BO能力，legacy不伪造支持。 */
gpgpu_status gpgpuGetMemoryLimits(gpgpu_device *d,gpgpu_memory_limits *out)
{ (void)d;(void)out;return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuGetMemoryStats(gpgpu_device *d,gpgpu_memory_stats *out,int reset)
{ (void)d;(void)out;(void)reset;return GPGPU_STATUS_INVALID; }

/* 公共头新增符号也须在legacy后端可链接，但它没有accel的GPUVA/短租期
 * 合同。显式返回不支持，不能复制标量后拿旧VRAM offset冒充新接口。
 * 剖析同样不伪造0次“成功”；调用者必须先检查返回状态。 */
gpgpu_status gpgpuLaunchValues(gpgpu_device *d, const gpgpu_launch_info *a,
                               const uint64_t values[8], gpgpu_job *out)
{ (void)d;(void)a;(void)values;(void)out;return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuLaunchManagedStart(gpgpu_device *d, const gpgpu_launch_info *a,
        const uint64_t args[8], gpgpu_managed_target target, gpgpu_job *out)
{ (void)d;(void)a;(void)args;(void)target;(void)out;return GPGPU_STATUS_INVALID; }
gpgpu_status gpgpuGetRuntimeProfile(gpgpu_device *d, gpgpu_runtime_profile *out)
{ (void)d;(void)out;return GPGPU_STATUS_INVALID; }
/* legacy没有SYSTEM参数快照/正式GPUVA，明确拒绝缓存策略。 */
gpgpu_status gpgpuSetLaunchCache(gpgpu_device *d, unsigned capacity)
{ (void)d;(void)capacity;return GPGPU_STATUS_INVALID; }

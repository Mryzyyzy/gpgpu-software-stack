/* SPDX-License-Identifier: MIT */
/* 阶段 2D 的最小用户态运行时：不向调用者暴露 ring、doorbell 或 VRAM 原始地址。 */
#ifndef GPGPU_RUNTIME_H
#define GPGPU_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

typedef struct gpgpu_device gpgpu_device;
typedef struct gpgpu_buffer gpgpu_buffer;

/* 打开设备时协商得到的只读硬件信息。 */
typedef struct gpgpu_device_info {
	uint32_t uapi_version;
	uint32_t device_abi;
	uint32_t caps;
	uint32_t queue_entries;
	uint32_t kernel_args_bytes;
	uint64_t vram_bytes;
} gpgpu_device_info;

typedef struct gpgpu_job {
	uint64_t id;
} gpgpu_job;

typedef enum gpgpu_status {
	GPGPU_STATUS_OK = 0,
	GPGPU_STATUS_INVALID,
	GPGPU_STATUS_NO_MEMORY,
	GPGPU_STATUS_TIMEOUT,
	GPGPU_STATUS_DEVICE_LOST,
	GPGPU_STATUS_BUSY,
	GPGPU_STATUS_IO,
} gpgpu_status;

/* 指针参数只由 BO capability 表达，offset 始终相对于那个 BO。 */
typedef struct gpgpu_arg_binding {
	gpgpu_buffer *buffer;
	size_t offset;
} gpgpu_arg_binding;

typedef struct gpgpu_launch_info {
	gpgpu_buffer *kernel;
	size_t kernel_offset;
	gpgpu_buffer *args;
	size_t args_offset;
	size_t args_size;
	uint16_t grid[3];
	uint16_t block[3];
	uint32_t max_cycles;
	uint8_t address_arg_mask;
	gpgpu_arg_binding arg_bindings[8];
} gpgpu_launch_info;

gpgpu_status gpgpuOpen(gpgpu_device **out);
gpgpu_status gpgpuGetInfo(gpgpu_device *dev, gpgpu_device_info *out);
void gpgpuClose(gpgpu_device *dev);
gpgpu_status gpgpuMalloc(gpgpu_device *dev, size_t size, gpgpu_buffer **out);
void gpgpuFree(gpgpu_buffer *buffer);
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *dst, size_t dst_offset,
			    const void *src, size_t size, gpgpu_job *job);
gpgpu_status gpgpuMemcpyD2H(void *dst, gpgpu_buffer *src, size_t src_offset,
			    size_t size, gpgpu_job *job);
gpgpu_status gpgpuLaunchKernel(gpgpu_device *dev,
				const gpgpu_launch_info *info, gpgpu_job *job);
gpgpu_status gpgpuWait(gpgpu_device *dev, gpgpu_job job, uint64_t timeout_ns);
gpgpu_status gpgpuDeviceSynchronize(gpgpu_device *dev);
gpgpu_status gpgpuReset(gpgpu_device *dev);
const char *gpgpuStatusString(gpgpu_status status);

/*
 * 同一设备对象可被多个提交线程共享；单个 gpgpu_buffer 在释放后不可再使用。
 * gpgpuClose 是所有使用该 device/buffer 的线程结束后的最终操作，不能并发调用。
 */

#endif /* GPGPU_RUNTIME_H */

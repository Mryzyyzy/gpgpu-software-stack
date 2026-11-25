// SPDX-License-Identifier: MIT
/* 最短的 UAPI 协商验证：不依赖 mmap、DMA 或 runtime。 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "linux/gpgpu.h"

/*
 * main - 打开 /dev/gpgpu0 并调用 GET_INFO。
 * ioctl() 把请求结构体交给内核；驱动校验 size/uapi_version 后回填能力字段。
 * 这是最短的驱动活性检查，不依赖 BO、mmap、DMA 或 UMD。
 */
int main(void)
{
	/* GET_INFO 是最短的驱动活性检查，不依赖 BO、mmap、DMA 或 UMD。 */
	struct gpgpu_ioctl_get_info info = {
		.size = sizeof(info),
		.uapi_version = GPGPU_UAPI_VERSION,
	};
	int fd = open("/dev/gpgpu0", O_RDWR);

	if (fd < 0 || ioctl(fd, GPGPU_IOCTL_GET_INFO, &info) < 0) {
		perror("GET_INFO");
		if (fd >= 0)
			close(fd);
		return EXIT_FAILURE;
	}
	printf("UAPI=%u 设备ABI=%u.%u caps=%#x VRAM=%llu MiB ring=%u args=%u B\n",
	       info.uapi_version, info.device_abi >> 16, info.device_abi & 0xffff,
	       info.caps, (unsigned long long)(info.vram_bytes >> 20),
	       info.queue_entries, info.kernel_args_bytes);
	close(fd);
	return EXIT_SUCCESS;
}

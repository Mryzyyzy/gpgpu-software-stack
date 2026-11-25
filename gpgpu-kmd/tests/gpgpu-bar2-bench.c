// SPDX-License-Identifier: MIT
/*
 * BAR2 IO-backed mmap 与 command-ring DMA 的基线测量。
 *
 * 这不是通过/失败型回归：QEMU/宿主负载会影响绝对数值。输出用于比较 IO-backed
 * 与未来独立分支中的 RAM-backed BAR2，所有尺寸和方法保持不变。
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "linux/gpgpu.h"

#define VRAM_BYTES (64U * 1024U * 1024U)
#define VRAM_GUARD_BYTES (64U * 1024U)
/* 单 ring 只有 256 槽；基线用固定块避免极碎 SG 超过一个 job 的 descriptor 上限。 */
#define DMA_CHUNK_BYTES (512U * 1024U)

/* now_ns - 返回单调时钟纳秒数；clock_gettime 不受系统校时影响。 */
static uint64_t now_ns(void)
{
	/* 使用单调时钟，避免系统校时影响吞吐计算。 */
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* wait_and_reap - 无限等待一笔 job 并 REAP；benchmark 不测异步重叠。 */
static int wait_and_reap(int fd, uint64_t job_id)
{
	/* benchmark 不测异步重叠，只测一个 DMA job 的完整端到端耗时。 */
	struct gpgpu_ioctl_wait wait = {
		.size = sizeof(wait), .job_id = job_id, .timeout_ns = -1,
	};
	struct gpgpu_ioctl_reap reap = { .size = sizeof(reap) };

	return ioctl(fd, GPGPU_IOCTL_WAIT, &wait) || wait.status ||
	       ioctl(fd, GPGPU_IOCTL_REAP, &reap) || reap.status ||
	       reap.job_id != job_id ? -1 : 0;
}

/* dma_copy - 提交一个指定 BO 区间的 DMA，并同步等到终态。 */
static int dma_copy(int fd, uint32_t direction, uint32_t handle,
		    uint64_t bo_offset, void *ptr, uint64_t bytes)
{
	/* 提交一个指定 BO 区间的 DMA，并同步等它完成。 */
	struct gpgpu_ioctl_memcpy copy = {
		.size = sizeof(copy), .direction = direction, .handle = handle,
		.bo_offset = bo_offset, .user_ptr = (uintptr_t)ptr, .bytes = bytes,
	};

	return ioctl(fd, GPGPU_IOCTL_MEMCPY, &copy) ||
	       wait_and_reap(fd, copy.job_id);
}

/*
 * dma_copy_batched - 把大传输拆成 512 KiB 的小 job。
 * 单个 job 的 SG 描述符可能超过 256 槽 ring 的容量；分块保证每笔都能
 * 完整预留并发布。计时覆盖所有分块的提交和等待。
 */
static int dma_copy_batched(int fd, uint32_t direction, uint32_t handle,
			    uint8_t *ptr, uint64_t bytes)
{
	/* 大传输拆成 512 KiB，避免单个 job 的 SG descriptor 数超过 ring 容量。 */
	uint64_t offset;

	for (offset = 0; offset < bytes;) {
		uint64_t chunk = bytes - offset;

		if (chunk > DMA_CHUNK_BYTES)
			chunk = DMA_CHUNK_BYTES;
		if (dma_copy(fd, direction, handle, offset, ptr + offset, chunk))
			return -1;
		offset += chunk;
	}
	return 0;
}

/* print_result - 把字节数和纳秒耗时换算成 MiB/s 并打印。 */
static void print_result(const char *name, uint64_t bytes, uint64_t elapsed_ns)
{
	/* 统一把时间和字节数换算成便于比较的 MiB/s。 */
	double mib_per_s = elapsed_ns ? (double)bytes * 1000000000.0 /
		(double)elapsed_ns / (1024.0 * 1024.0) : 0.0;

	printf("%-12s %8llu KiB %10llu us %9.2f MiB/s\n", name,
	       (unsigned long long)(bytes >> 10),
	       (unsigned long long)(elapsed_ns / 1000), mib_per_s);
}

/*
 * run_size - 对一种尺寸依次测 BAR2 CPU 读写、DMA H2D 和 DMA D2H。
 * mmap() 返回的指针让 CPU 直接走 BAR2；DMA 路径则通过 ioctl(MEMCPY)。
 * 两条路径的吞吐差异用于决定“小数据 CPU 访问、大数据 DMA”的策略。
 */
static int run_size(int fd, uint64_t bytes)
{
	/* 对一种大小依次测 BAR2 CPU 访问、DMA H2D 和 DMA D2H。 */
	struct gpgpu_ioctl_bo_create create = {
		.size = sizeof(create), .bytes = bytes,
	};
	struct gpgpu_ioctl_bo_destroy destroy;
	volatile uint64_t *map = MAP_FAILED;
	uint8_t *host = NULL;
	volatile uint64_t checksum = 0;
	uint64_t begin;
	uint64_t i;
	int ret = -1;

	if (ioctl(fd, GPGPU_IOCTL_BO_CREATE, &create) < 0)
		return -1;
	map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		   create.mmap_offset);
	host = malloc(bytes);
	if (map == MAP_FAILED || !host)
		goto out;
	memset(host, 0x5a, bytes);
	begin = now_ns();
	/* IO-backed BAR2 的直接写/读是基线，不代表推荐的大数据路径。 */
	for (i = 0; i < bytes / sizeof(*map); i++)
		map[i] = i;
	print_result("BAR2 写", bytes, now_ns() - begin);
	begin = now_ns();
	for (i = 0; i < bytes / sizeof(*map); i++)
		checksum ^= map[i];
	print_result("BAR2 读", bytes, now_ns() - begin);
	/* 防止编译器把上面的 volatile 读循环当作无意义工作移除。 */
	printf("  BAR2 校验值：%llu\n", (unsigned long long)checksum);
	begin = now_ns();
	if (dma_copy_batched(fd, GPGPU_MEMCPY_H2D, create.handle, host, bytes))
		goto out;
	print_result("DMA H2D", bytes, now_ns() - begin);
	memset(host, 0, bytes);
	begin = now_ns();
	if (dma_copy_batched(fd, GPGPU_MEMCPY_D2H, create.handle, host, bytes))
		goto out;
	print_result("DMA D2H", bytes, now_ns() - begin);
	ret = 0;
out:
	free(host);
	if (map != MAP_FAILED)
		munmap((void *)map, bytes);
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = create.handle,
	};
	(void)ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
	return ret;
}

/* main - 对 4 KiB/64 KiB/1 MiB/约 64 MiB 四档尺寸跑 BAR2 与 DMA 基线。 */
int main(void)
{
	/* 同时覆盖小块、中等块和接近全部可用 VRAM 的传输。 */
	static const uint32_t sizes[] = {
		4U * 1024U, 64U * 1024U, 1U * 1024U * 1024U,
		VRAM_BYTES - VRAM_GUARD_BYTES,
	};
	int fd = open("/dev/gpgpu0", O_RDWR);
	unsigned int i;

	if (fd < 0) {
		perror("open /dev/gpgpu0");
		return EXIT_FAILURE;
	}
	puts("路径              大小       延迟       吞吐");
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		printf("\n=== %u KiB ===\n", sizes[i] >> 10);
		if (run_size(fd, sizes[i])) {
			perror("BAR2/DMA benchmark");
			close(fd);
			return EXIT_FAILURE;
		}
	}
	close(fd);
	return EXIT_SUCCESS;
}

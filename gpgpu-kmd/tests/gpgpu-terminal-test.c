// SPDX-License-Identifier: MIT
/* 单一 DMA job 的提交边界：验证恰好一次 doorbell 和一次 Linux 终态 IRQ。 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "linux/gpgpu.h"

struct stats {
	long long submitted;
	long long completed;
	long long doorbells;
	long long interrupts;
};

/*
 * read_stats - 从 debugfs 读取四个累计计数。
 * fopen/fscanf 只是普通文件读取；debugfs 节点由驱动在 probe 时创建，
 * 内容是驱动当时的只读快照，不改变设备状态。
 */
static int read_stats(struct stats *stats)
{
	/* debugfs 是只读快照；这里只提取本测试关心的四个计数器。 */
	char key[32];
	long long value;
	FILE *file = fopen("/sys/kernel/debug/gpgpu0/stats", "r");

	if (!file)
		return -1;
	memset(stats, 0, sizeof(*stats));
	while (fscanf(file, "%31[^:]: %lld\n", key, &value) == 2) {
		if (!strcmp(key, "submitted_jobs"))
			stats->submitted = value;
		else if (!strcmp(key, "completed_jobs"))
			stats->completed = value;
		else if (!strcmp(key, "doorbells"))
			stats->doorbells = value;
		else if (!strcmp(key, "interrupts"))
			stats->interrupts = value;
	}
	fclose(file);
	return 0;
}

/*
 * main - 验证单笔 DMA job 的发布与终态边界。
 * 提交一笔 4 KiB H2D，WAIT/REAP 后比较前后 stats：
 * submitted/completed/doorbells/interrupts 应各增加 1。
 * 测试要在设备空闲时单独运行，避免其他进程的提交混入计数。
 */
int main(void)
{
	/* 用一个 H2D job 比较提交前后的统计，验证“一 job 一 doorbell/终态 IRQ”。 */
	struct gpgpu_ioctl_bo_create create = { .size = sizeof(create), .bytes = 4096 };
	struct gpgpu_ioctl_bo_destroy destroy;
	struct gpgpu_ioctl_memcpy copy;
	struct gpgpu_ioctl_wait wait;
	struct gpgpu_ioctl_reap reap;
	struct stats before, after;
	uint8_t data[4096];
	int fd;

	fd = open("/dev/gpgpu0", O_RDWR);
	if (fd < 0 || read_stats(&before) || ioctl(fd, GPGPU_IOCTL_BO_CREATE, &create) < 0)
		goto fail;
	memset(data, 0x5a, sizeof(data));
	copy = (struct gpgpu_ioctl_memcpy) {
		.size = sizeof(copy), .direction = GPGPU_MEMCPY_H2D,
		.handle = create.handle, .user_ptr = (uintptr_t)data, .bytes = sizeof(data),
	};
	if (ioctl(fd, GPGPU_IOCTL_MEMCPY, &copy) < 0)
		goto destroy;
	wait = (struct gpgpu_ioctl_wait) {
		.size = sizeof(wait), .job_id = copy.job_id, .timeout_ns = 1000000000LL,
	};
	reap = (struct gpgpu_ioctl_reap) { .size = sizeof(reap) };
	if (ioctl(fd, GPGPU_IOCTL_WAIT, &wait) < 0 || wait.status ||
	    ioctl(fd, GPGPU_IOCTL_REAP, &reap) < 0 || reap.status ||
	    read_stats(&after))
		goto destroy;
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = create.handle,
	};
	(void)ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
	close(fd);
	if (after.submitted != before.submitted + 1 ||
	    after.completed != before.completed + 1 ||
	    after.doorbells != before.doorbells + 1 ||
	    after.interrupts != before.interrupts + 1) {
		fprintf(stderr, "计数错误：submit %lld->%lld，complete %lld->%lld，"
			"doorbell %lld->%lld，irq %lld->%lld\n",
			before.submitted, after.submitted, before.completed, after.completed,
			before.doorbells, after.doorbells, before.interrupts, after.interrupts);
		return EXIT_FAILURE;
	}
	puts("单 job 的 doorbell 与终态 IRQ 均为一次");
	return EXIT_SUCCESS;
destroy:
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = create.handle,
	};
	(void)ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
	close(fd);
fail:
	perror("单 job 终态路径");
	return EXIT_FAILURE;
}

// SPDX-License-Identifier: MIT
/*
 * 阶段 2 最小压力/隔离回归。
 *
 * 这不是吞吐 benchmark：它刻意选择小数据、多进程和可重复的同步点，用来验证
 * file-private handle、共享硬件 ring、异常 close 的资源回收边界。
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "linux/gpgpu.h"

#define TRANSFER_BYTES 8192
#define ROUNDS 8
#define VRAM_BYTES (64U * 1024U * 1024U)
#define VRAM_GUARD_BYTES (64U * 1024U)

static int wait_and_reap(int fd, uint64_t job_id)
{
	/* 压力测试中的 DMA 仍用 WAIT 后 REAP，确保 job 软件对象不泄漏。 */
	struct gpgpu_ioctl_wait wait = {
		.size = sizeof(wait), .job_id = job_id, .timeout_ns = 1000000000LL,
	};
	struct gpgpu_ioctl_reap reap = { .size = sizeof(reap) };

	if (ioctl(fd, GPGPU_IOCTL_WAIT, &wait) < 0 || wait.status ||
	    ioctl(fd, GPGPU_IOCTL_REAP, &reap) < 0 || reap.job_id != job_id ||
	    reap.status) {
		perror("WAIT/REAP");
		return -1;
	}
	return 0;
}

static int submit_copy(int fd, uint32_t direction, uint32_t handle,
		       void *buffer, uint64_t bytes)
{
	/* 提交一段用户内存并等待完成，调用者随后可以检查数据内容。 */
	struct gpgpu_ioctl_memcpy copy = {
		.size = sizeof(copy), .direction = direction, .handle = handle,
		.user_ptr = (uintptr_t)buffer, .bytes = bytes,
	};

	if (ioctl(fd, GPGPU_IOCTL_MEMCPY, &copy) < 0)
		return -1;
	return wait_and_reap(fd, copy.job_id);
}

/* 每个进程使用各自 file/BO 做 H2D+D2H；数据不同才能发现串扰。 */
static int dma_worker(unsigned int seed)
{
	/* 每个 worker 使用不同数据模式，能发现两个 file 的 VRAM 串扰。 */
	struct gpgpu_ioctl_bo_create create = {
		.size = sizeof(create), .bytes = TRANSFER_BYTES,
	};
	struct gpgpu_ioctl_bo_destroy destroy;
	uint8_t *source = NULL, *result = NULL;
	int fd = -1, ret = -1;
	unsigned int round, i;

	fd = open("/dev/gpgpu0", O_RDWR);
	if (fd < 0 || ioctl(fd, GPGPU_IOCTL_BO_CREATE, &create) < 0) {
		perror("worker open/BO_CREATE");
		goto out;
	}
	source = malloc(TRANSFER_BYTES);
	result = malloc(TRANSFER_BYTES);
	if (!source || !result)
		goto out_destroy;
	for (round = 0; round < ROUNDS; round++) {
		for (i = 0; i < TRANSFER_BYTES; i++)
			source[i] = (uint8_t)(seed + round * 13 + i * 7);
		memset(result, 0, TRANSFER_BYTES);
		if (submit_copy(fd, GPGPU_MEMCPY_H2D, create.handle, source,
				TRANSFER_BYTES) ||
		    submit_copy(fd, GPGPU_MEMCPY_D2H, create.handle, result,
				TRANSFER_BYTES) || memcmp(source, result, TRANSFER_BYTES)) {
			fprintf(stderr, "worker %u 的第 %u 轮 DMA 数据不一致\n", seed, round);
			goto out_destroy;
		}
	}
	ret = 0;
out_destroy:
	free(result);
	free(source);
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = create.handle,
	};
	(void)ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
out:
	if (fd >= 0)
		close(fd);
	return ret;
}

static int test_handle_and_mmap_isolation(void)
{
	/* fork 后新 open 得到新的 file context，父进程的 handle/token 应全部失效。 */
	struct gpgpu_ioctl_bo_create create = {
		.size = sizeof(create), .bytes = TRANSFER_BYTES,
	};
	struct gpgpu_ioctl_bo_destroy destroy;
	pid_t child;
	int fd, status;

	fd = open("/dev/gpgpu0", O_RDWR);
	if (fd < 0 || ioctl(fd, GPGPU_IOCTL_BO_CREATE, &create) < 0)
		return -1;
	child = fork();
	if (child == 0) {
		struct gpgpu_ioctl_bo_destroy foreign = {
			.size = sizeof(foreign), .handle = create.handle,
		};
		int child_fd = open("/dev/gpgpu0", O_RDWR);
		void *map;

		if (child_fd < 0)
			_exit(1);
		errno = 0;
		if (ioctl(child_fd, GPGPU_IOCTL_BO_DESTROY, &foreign) != -1 ||
		    errno != ENOENT)
			_exit(2);
		/* mmap token 也是 file-private，猜到父进程 token 仍不能映射。 */
		map = mmap(NULL, TRANSFER_BYTES, PROT_READ, MAP_SHARED, child_fd,
			  create.mmap_offset);
		if (map != MAP_FAILED)
			_exit(3);
		close(child_fd);
		_exit(0);
	}
	if (child < 0 || waitpid(child, &status, 0) < 0 || !WIFEXITED(status) ||
	    WEXITSTATUS(status)) {
		fprintf(stderr, "跨进程 handle/mmap 隔离失败\n");
		close(fd);
		return -1;
	}
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = create.handle,
	};
	(void)ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
	close(fd);
	return 0;
}

/* child 持有全部可用 VRAM 后被 SIGKILL；其 file release 必须归还该 BO。 */
static int test_sigkill_releases_bo(void)
{
	/* 子进程占满 VRAM 后被杀死，验证 release 路径能回收 file 私有 BO。 */
	int ready[2];
	pid_t child;
	int fd, status;
	char byte;
	struct gpgpu_ioctl_bo_create small = {
		.size = sizeof(small), .bytes = 4096,
	};
	struct gpgpu_ioctl_bo_destroy destroy;

	if (pipe(ready) < 0)
		return -1;
	child = fork();
	if (child == 0) {
		struct gpgpu_ioctl_bo_create all = {
			.size = sizeof(all), .bytes = VRAM_BYTES - VRAM_GUARD_BYTES,
		};
		int child_fd = open("/dev/gpgpu0", O_RDWR);

		if (child_fd < 0 || ioctl(child_fd, GPGPU_IOCTL_BO_CREATE, &all) < 0)
			_exit(1);
		if (write(ready[1], "R", 1) != 1)
			_exit(2);
		for (;;)
			pause();
	}
	close(ready[1]);
	if (child < 0 || read(ready[0], &byte, 1) != 1)
		return -1;
	fd = open("/dev/gpgpu0", O_RDWR);
	if (fd < 0)
		return -1;
	errno = 0;
	if (ioctl(fd, GPGPU_IOCTL_BO_CREATE, &small) != -1 || errno != ENOSPC) {
		fprintf(stderr, "子进程占满 VRAM 时分配没有返回 ENOSPC\n");
		close(fd);
		return -1;
	}
	if (kill(child, SIGKILL) < 0 || waitpid(child, &status, 0) < 0 ||
	    !WIFSIGNALED(status)) {
		close(fd);
		return -1;
	}
	if (ioctl(fd, GPGPU_IOCTL_BO_CREATE, &small) < 0) {
		perror("SIGKILL 后 BO_CREATE");
		close(fd);
		return -1;
	}
	destroy = (struct gpgpu_ioctl_bo_destroy) {
		.size = sizeof(destroy), .handle = small.handle,
	};
	(void)ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy);
	close(fd);
	return 0;
}

/* 提交 COMPUTE 后立即 close，驱动必须等待或收尾而不能留下 pending job。 */
static int test_close_after_submit(void)
{
	/* 子进程提交 COMPUTE 后立即 close，验证驱动不会留下 pending job。 */
	pid_t child = fork();
	int status;

	if (child == 0) {
		struct gpgpu_ioctl_bo_create create = {
			.size = sizeof(create), .bytes = 4096,
		};
		struct gpgpu_ioctl_submit submit;
		uint32_t *kernel;
		int fd = open("/dev/gpgpu0", O_RDWR);

		if (fd < 0 || ioctl(fd, GPGPU_IOCTL_BO_CREATE, &create) < 0)
			_exit(1);
		kernel = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
			      create.mmap_offset);
		if (kernel == MAP_FAILED)
			_exit(2);
		*kernel = 0x00100073; /* RV32 ebreak：一个确定会结束的 kernel。 */
		submit = (struct gpgpu_ioctl_submit) {
			.size = sizeof(submit), .kernel_handle = create.handle,
			.grid = { 1, 1, 1 }, .block = { 1, 1, 1 },
		};
		if (ioctl(fd, GPGPU_IOCTL_SUBMIT, &submit) < 0)
			_exit(3);
		close(fd);
		_exit(0);
	}
	return child < 0 || waitpid(child, &status, 0) < 0 || !WIFEXITED(status) ||
	       WEXITSTATUS(status) ? -1 : 0;
}

int main(void)
{
	/* 先做隔离和异常退出，再启动两个同时提交 DMA 的进程。 */
	int start[2];
	pid_t child;
	int status;
	char byte;

	if (test_handle_and_mmap_isolation() || test_sigkill_releases_bo() ||
	    test_close_after_submit())
		return EXIT_FAILURE;
	if (pipe(start) < 0)
		return EXIT_FAILURE;
	child = fork();
	if (child == 0) {
		close(start[1]);
		if (read(start[0], &byte, 1) != 1)
			_exit(1);
		_exit(dma_worker(0x41) ? 1 : 0);
	}
	close(start[0]);
	if (child < 0 || write(start[1], "S", 1) != 1 || dma_worker(0x92) ||
	    waitpid(child, &status, 0) < 0 || !WIFEXITED(status) ||
	    WEXITSTATUS(status)) {
		fprintf(stderr, "双进程并发 DMA 回归失败\n");
		return EXIT_FAILURE;
	}
	puts("阶段 2 隔离/并发/SIGKILL/close 回归通过");
	return EXIT_SUCCESS;
}

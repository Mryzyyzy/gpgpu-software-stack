// SPDX-License-Identifier: MIT
/* 阶段 2B guest 回归：私有 BO、mmap token、非页对齐 H2D/D2H。 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "linux/gpgpu.h"

#define TRANSFER_BYTES 8192

/*
 * submit_copy - 提交一笔异步 H2D/D2H，并返回内核分配的 job_id。
 * ioctl(MEMCPY) 只负责“发布”；数据搬运是否成功要用 WAIT/REAP 查询。
 */
static int submit_copy(int fd, uint32_t direction, uint32_t handle,
		       uint64_t user_ptr, uint64_t bytes, uint64_t *job_id)
{
	/* 把用户缓冲区提交为异步 H2D/D2H job，并返回内核生成的 job ID。 */
	struct gpgpu_ioctl_memcpy args = {
		.size = sizeof(args),
		.direction = direction,
		.handle = handle,
		.user_ptr = user_ptr,
		.bytes = bytes,
	};

	int ret = ioctl(fd, GPGPU_IOCTL_MEMCPY, &args);

	if (!ret)
		*job_id = args.job_id;
	return ret;
}

/*
 * wait_and_reap - 验证 WAIT、poll、REAP 的职责边界。
 * WAIT 只查询指定 job；poll 报告完成 FIFO 是否可读；REAP 取走队首并释放记录。
 */
static int wait_and_reap(int fd, uint64_t expected_job_id)
{
	/* 验证 WAIT、poll 和 REAP 三个接口之间的职责边界。 */
	struct gpgpu_ioctl_wait wait = {
		.size = sizeof(wait),
		.job_id = expected_job_id,
		.timeout_ns = 1000000000LL,
	};
	struct gpgpu_ioctl_reap reap = { .size = sizeof(reap) };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int ret;

	if (ioctl(fd, GPGPU_IOCTL_WAIT, &wait) < 0 || wait.status) {
		perror("WAIT");
		return -1;
	}
	/* job 已完成但还未 REAP，所以 poll 必须报告可读。 */
	ret = poll(&pfd, 1, 0);
	if (ret != 1 || !(pfd.revents & POLLIN)) {
		fprintf(stderr, "poll 没有报告已完成的 job：ret=%d revents=%#x\n",
			ret, pfd.revents);
		return -1;
	}
	if (ioctl(fd, GPGPU_IOCTL_REAP, &reap) < 0 ||
	    reap.job_id != expected_job_id || reap.status) {
		fprintf(stderr, "REAP 结果错误：id=%llu status=%d\n",
			(unsigned long long)reap.job_id, reap.status);
		return -1;
	}
	return 0;
}

/*
 * expect_submit_errno - 断言非法 SUBMIT 在发布 doorbell 前失败。
 * ioctl 失败时返回 -1，具体原因从 errno 读取；成功则不产生新 job。
 */
static int expect_submit_errno(int fd, struct gpgpu_ioctl_submit *submit,
			       int expected_errno, const char *name)
{
	/* 错误提交必须在进入硬件 ring 前失败，故不会产生新的 job。 */
	errno = 0;
	if (ioctl(fd, GPGPU_IOCTL_SUBMIT, submit) != -1 || errno != expected_errno) {
		fprintf(stderr, "%s 没有返回预期 errno=%d，实际 errno=%d\n", name,
			expected_errno, errno);
		return -1;
	}
	return 0;
}

/*
 * main - 阶段 2B/2C 用户态回归。
 * 覆盖 BO_CREATE → mmap → 非页对齐 H2D/D2H → 最小 COMPUTE → WAIT/poll/REAP，
 * 以及 grid/handle/offset/args_size 的负向校验和完成 FIFO 清空语义。
 * mmap() 的最后一个参数是 BO_CREATE 返回的 mmap_offset（token），不是物理地址。
 */
int main(void)
{
	/* 本测试覆盖：创建/映射 BO、非页对齐 DMA、COMPUTE，以及基本错误码。 */
	struct gpgpu_ioctl_bo_create create = {
		.size = sizeof(create),
		.bytes = TRANSFER_BYTES,
	};
	struct gpgpu_ioctl_bo_destroy destroy;
	uint8_t *source, *result;
	void *vram;
	uint64_t h2d_job_id = 0, d2h_job_id = 0;
	int fd, ret = EXIT_FAILURE;
	size_t i;

	fd = open("/dev/gpgpu0", O_RDWR);
	if (fd < 0) {
		perror("open /dev/gpgpu0");
		return EXIT_FAILURE;
	}
	if (ioctl(fd, GPGPU_IOCTL_BO_CREATE, &create) < 0) {
		perror("BO_CREATE");
		goto out_close;
	}
	/*
	 * fd 来自 /dev/gpgpu0，内核把这次 mmap 分发给 gpgpu_drv.c 的 gpgpu_mmap()。
	 * gpgpu_bo_mmap() 根据 create.mmap_offset 查找 BO，并把对应的 BAR2 页映射给进程。
	 */
	vram = mmap(NULL, TRANSFER_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
		    fd, create.mmap_offset);
	if (vram == MAP_FAILED) {
		perror("mmap BO");
		goto out_destroy;
	}

	/* 故意偏移 3/5 字节，覆盖首尾非页对齐和跨页 SG。 */
	source = malloc(TRANSFER_BYTES + 3);
	result = malloc(TRANSFER_BYTES + 5);
	if (!source || !result) {
		perror("malloc");
		goto out_unmap;
	}
	for (i = 0; i < TRANSFER_BYTES; i++)
		source[3 + i] = (uint8_t)(i * 17 + 3);
	memset(result, 0, TRANSFER_BYTES + 5);

	/* H2D 把普通用户内存搬到 BAR2 对应的 VRAM BO。 */
	if (submit_copy(fd, GPGPU_MEMCPY_H2D, create.handle,
			(uint64_t)(uintptr_t)(source + 3), TRANSFER_BYTES,
			&h2d_job_id) < 0) {
		perror("H2D");
		goto out_buffers;
	}
	if (wait_and_reap(fd, h2d_job_id))
		goto out_buffers;
	if (memcmp(vram, source + 3, TRANSFER_BYTES)) {
		fprintf(stderr, "H2D 数据不匹配\n");
		goto out_buffers;
	}
	/* D2H 再把同一 BO 搬回另一个非页对齐的用户缓冲区。 */
	if (submit_copy(fd, GPGPU_MEMCPY_D2H, create.handle,
			(uint64_t)(uintptr_t)(result + 5), TRANSFER_BYTES,
			&d2h_job_id) < 0) {
		perror("D2H");
		goto out_buffers;
	}
	if (wait_and_reap(fd, d2h_job_id))
		goto out_buffers;
	if (memcmp(result + 5, source + 3, TRANSFER_BYTES)) {
		fprintf(stderr, "D2H 数据不匹配\n");
		goto out_buffers;
	}
	/* 最小 RV32 kernel：ebreak 会结束唯一 active lane 并触发 COMPUTE MSI-X。 */
	*(uint32_t *)vram = 0x00100073;
	{
		struct gpgpu_ioctl_submit submit = {
			.size = sizeof(submit),
			.kernel_handle = create.handle,
			.grid = { 1, 1, 1 },
			.block = { 1, 1, 1 },
		};
		struct gpgpu_ioctl_submit invalid = submit;
		struct gpgpu_ioctl_reap empty_reap = { .size = sizeof(empty_reap) };
		struct pollfd empty_pfd = { .fd = fd, .events = POLLIN };

		invalid.grid[0] = 0;
		if (expect_submit_errno(fd, &invalid, EINVAL, "零 grid 维度"))
			goto out_buffers;
		invalid = submit;
		invalid.kernel_handle++;
		if (expect_submit_errno(fd, &invalid, ENOENT, "非法 kernel handle"))
			goto out_buffers;
		invalid = submit;
		invalid.kernel_offset = TRANSFER_BYTES;
		if (expect_submit_errno(fd, &invalid, EINVAL, "越界 kernel offset"))
			goto out_buffers;
		invalid = submit;
		invalid.args_size = 4;
		if (expect_submit_errno(fd, &invalid, EINVAL, "非法 args size"))
			goto out_buffers;
		if (ioctl(fd, GPGPU_IOCTL_SUBMIT, &submit) < 0) {
			perror("SUBMIT");
			goto out_buffers;
		}
		if (wait_and_reap(fd, submit.job_id))
			goto out_buffers;
		/* 全部 REAP 后不再可读，额外 REAP 应告诉用户“暂时没有完成 job”。 */
		if (poll(&empty_pfd, 1, 0) != 0 ||
		    ioctl(fd, GPGPU_IOCTL_REAP, &empty_reap) != -1 || errno != EAGAIN) {
			fprintf(stderr, "完成队列清空后的 poll/REAP 语义错误\n");
			goto out_buffers;
		}
	}

	ret = EXIT_SUCCESS;
	puts("阶段 2B/2C BO/mmap/DMA/COMPUTE/WAIT/REAP 测试通过");
out_buffers:
	free(result);
	free(source);
out_unmap:
	munmap(vram, TRANSFER_BYTES);
out_destroy:
	destroy.size = sizeof(destroy);
	destroy.handle = create.handle;
	destroy.reserved0 = 0;
	if (ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy) < 0)
		perror("BO_DESTROY");
	else if (ioctl(fd, GPGPU_IOCTL_BO_DESTROY, &destroy) != -1 || errno != ENOENT)
		fprintf(stderr, "重复 BO_DESTROY 没有返回 ENOENT\n");
out_close:
	close(fd);
	return ret;
}

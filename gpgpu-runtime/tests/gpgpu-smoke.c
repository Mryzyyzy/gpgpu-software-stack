// SPDX-License-Identifier: MIT
/* 阶段 2D guest smoke：UMD -> KMD -> ring -> RV32 kernel，并逐元素比对 CPU reference。 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "gpgpu.h"

#define N_VECTOR 97
#define N_RELU 67
#define GEMM_DIM 8

static uint32_t rv_i(uint32_t opcode, uint32_t rd, uint32_t funct3,
		     uint32_t rs1, int32_t imm)
{
	/* 编码 RV32I 的 I-type 指令，例如 lw、addi、andi 和移位立即数。 */
	return ((uint32_t)imm & 0xfff) << 20 | rs1 << 15 | funct3 << 12 |
	       rd << 7 | opcode;
}

static uint32_t rv_r(uint32_t funct7, uint32_t rs2, uint32_t rs1,
		     uint32_t funct3, uint32_t rd, uint32_t opcode)
{
	/* 编码两个寄存器参与运算的 R-type 指令，例如 add、sub、mul。 */
	return funct7 << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 |
	       rd << 7 | opcode;
}

static uint32_t rv_s(uint32_t opcode, uint32_t funct3, uint32_t rs1,
		     uint32_t rs2, int32_t imm)
{
	/* 编码 S-type 存储指令，把 12 位立即数拆到两个字段。 */
	uint32_t bits = imm & 0xfff;

	return (bits >> 5) << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 |
	       (bits & 0x1f) << 7 | opcode;
}

static uint32_t rv_b(uint32_t funct3, uint32_t rs1, uint32_t rs2, int32_t imm)
{
	/* 编码 B-type 条件分支；RISC-V 的分支立即数不是连续位域。 */
	uint32_t bits = imm & 0x1fff;

	return ((bits >> 12) & 1) << 31 | ((bits >> 5) & 0x3f) << 25 |
	       rs2 << 20 | rs1 << 15 | funct3 << 12 |
	       ((bits >> 1) & 0xf) << 8 | ((bits >> 11) & 1) << 7 | 0x63;
}

static uint32_t rv_j(uint32_t rd, int32_t imm)
{
	/* 编码 JAL，用于 kernel 内部跳过尾部 lane 或实现循环。 */
	uint32_t bits = imm & 0x1fffff;

	return ((bits >> 20) & 1) << 31 | ((bits >> 1) & 0x3ff) << 21 |
	       ((bits >> 11) & 1) << 20 | ((bits >> 12) & 0xff) << 12 |
	       rd << 7 | 0x6f;
}

static uint32_t rv_f(uint32_t funct7, uint32_t rs2, uint32_t rs1,
		     uint32_t funct3, uint32_t rd)
{
	/* 编码 RV32F 基础浮点指令，opcode 固定为 0x53。 */
	return rv_r(funct7, rs2, rs1, funct3, rd, 0x53);
}

static uint32_t rv_fmadd(uint32_t rs3, uint32_t rs2, uint32_t rs1,
			 uint32_t rm, uint32_t rd)
{
	/* 编码四操作数的 fmadd.s：rs1 * rs2 + rs3。 */
	return rs3 << 27 | rs2 << 20 | rs1 << 15 | rm << 12 | rd << 7 | 0x43;
}

static uint32_t rv_csrrs(uint32_t rd, uint32_t csr)
{
	/* 读取 SIMT 内建 CSR，例如当前 thread id。 */
	return csr << 20 | 0x2 << 12 | rd << 7 | 0x73;
}

static uint32_t f32_bits(float value)
{
	/* 只转换位表示，不执行数值转换，便于把 float 放入 kernel 参数或 VRAM。 */
	uint32_t bits;

	memcpy(&bits, &value, sizeof(bits));
	return bits;
}

static int check(gpgpu_status status, const char *what)
{
	/* 统一把 runtime 状态转成测试失败信息，调用点保持简洁。 */
	if (status == GPGPU_STATUS_OK)
		return 0;
	fprintf(stderr, "%s: %s\n", what, gpgpuStatusString(status));
	return -1;
}

/* 每次 H2D 都在后续依赖它的 COMPUTE 前完成，避免参数 BO 的写入与地址 patch 竞争。 */
static int upload_wait(gpgpu_device *dev, gpgpu_buffer *buffer,
		       const void *data, size_t bytes)
{
	gpgpu_job job;

	return check(gpgpuMemcpyH2D(buffer, 0, data, bytes, &job), "H2D") ||
	       check(gpgpuWait(dev, job, UINT64_MAX), "等待 H2D");
}

static int download_wait(gpgpu_device *dev, void *data, gpgpu_buffer *buffer,
			 size_t bytes)
{
	gpgpu_job job;

	return check(gpgpuMemcpyD2H(data, buffer, 0, bytes, &job), "D2H") ||
	       check(gpgpuWait(dev, job, UINT64_MAX), "等待 D2H");
}

/*
 * KMD 的 REAP 是 FIFO；这个测试故意先等待第二个 DMA job，再等待第一个。
 * runtime 必须缓存提前 REAP 的第一个 job，不能让它的完成状态消失。
 */
static int run_reverse_wait(gpgpu_device *dev)
{
	uint32_t first_in[16], second_in[16], first_out[16], second_out[16];
	gpgpu_buffer *buffer = NULL;
	gpgpu_job first, second;
	unsigned int i;
	int ret = -1;

	for (i = 0; i < 16; i++) {
		first_in[i] = 0x11110000U + i;
		second_in[i] = 0x22220000U + i;
	}
	if (check(gpgpuMalloc(dev, 8192, &buffer), "分配乱序等待 BO") ||
	    check(gpgpuMemcpyH2D(buffer, 0, first_in, sizeof(first_in), &first),
		  "提交第一个 H2D") ||
	    check(gpgpuMemcpyH2D(buffer, 4096, second_in, sizeof(second_in), &second),
		  "提交第二个 H2D"))
		goto out;
	if (check(gpgpuWait(dev, second, UINT64_MAX), "先等待第二个 job") ||
	    check(gpgpuWait(dev, first, UINT64_MAX), "再等待第一个 job") ||
	    download_wait(dev, first_out, buffer, sizeof(first_out)) ||
	    check(gpgpuMemcpyD2H(second_out, buffer, 4096, sizeof(second_out), &second),
		  "读取第二段") ||
	    check(gpgpuWait(dev, second, UINT64_MAX), "等待第二段读取"))
		goto out;
	if (memcmp(first_in, first_out, sizeof(first_in)) ||
	    memcmp(second_in, second_out, sizeof(second_in))) {
		fprintf(stderr, "乱序等待后的 DMA 数据不匹配\n");
		goto out;
	}
	ret = 0;
out:
	gpgpuFree(buffer);
	return ret;
}

static int launch_wait(gpgpu_device *dev, const gpgpu_launch_info *info)
{
	gpgpu_job job;

	/* 每个算子都遵循同一提交模型：Launch 返回 job，Wait 才保证其结果已写入输出 BO。 */
	return check(gpgpuLaunchKernel(dev, info, &job), "提交 COMPUTE") ||
	       check(gpgpuWait(dev, job, UINT64_MAX), "等待 COMPUTE");
}

/* 97元素故意不是warp/block整倍数，GPU逐元素结果与CPU相加比较；
 * 覆盖参数重定位、多个block和尾部lane，而不只验证一条算术指令。 */
static int run_vector_add(gpgpu_device *dev)
{
	/* 用 RV32I load/add/store 实现 C[i] = A[i] + B[i]，N=97 专门覆盖尾部 lane。 */
	uint32_t kernel[48] = { 0 }, input_a[N_VECTOR], input_b[N_VECTOR];
	uint32_t output[N_VECTOR], expected[N_VECTOR];
	uint64_t args[8] = { 0, 0, 0, N_VECTOR, 64, 0, 0, 0 };
	gpgpu_buffer *code = NULL, *arg_bo = NULL, *a = NULL, *b = NULL, *c = NULL;
	gpgpu_launch_info launch = { 0 };
	unsigned int n = 0, tail_branch, exit_index, i;
	int ret = -1;

	/*
	 * 这段 RV32F 程序来自阶段 1B 已通过的 vector-add QTest。
	 * 参数槽依次为 A、B、C 的地址，元素个数 N，以及每个 block 的线性线程跨度。
	 * 每个 lane 从 mhartid 取出自己的线性 tid；tid >= N 时跳到 ebreak，避免尾部越界。
	 */
	kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0);
	kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);
	kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16);
	kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);
	kernel[n++] = rv_i(0x03, 15, 0x2, 10, 32);
	kernel[n++] = rv_csrrs(16, 0xf14);
	kernel[n++] = rv_i(0x13, 17, 0x7, 16, 31);
	kernel[n++] = rv_i(0x13, 18, 0x5, 16, 5);
	kernel[n++] = rv_i(0x13, 18, 0x7, 18, 0xff);
	kernel[n++] = rv_i(0x13, 18, 0x1, 18, 5);
	kernel[n++] = rv_r(0x00, 18, 17, 0, 17, 0x33);
	kernel[n++] = rv_i(0x13, 18, 0x5, 16, 13);
	kernel[n++] = rv_r(0x01, 15, 18, 0, 18, 0x33);
	kernel[n++] = rv_r(0x00, 18, 17, 0, 17, 0x33);
	tail_branch = n++;
	kernel[n++] = rv_i(0x13, 18, 0x1, 17, 2);
	kernel[n++] = rv_r(0x00, 18, 11, 0, 19, 0x33);
	kernel[n++] = rv_i(0x07, 1, 0x2, 19, 0);
	kernel[n++] = rv_r(0x00, 18, 12, 0, 20, 0x33);
	kernel[n++] = rv_i(0x07, 2, 0x2, 20, 0);
	kernel[n++] = rv_r(0x00, 18, 13, 0, 21, 0x33);
	kernel[n++] = rv_f(0x00, 2, 1, 0, 3);
	kernel[n++] = rv_s(0x27, 0x2, 21, 3, 0);
	exit_index = n;
	kernel[n++] = 0x00100073;
	kernel[tail_branch] = rv_b(0x7, 17, 14, (exit_index - tail_branch) * 4);
	for (i = 0; i < N_VECTOR; i++) {
		float av = ((int)(i % 13) - 6) * 0.25f;
		float bv = ((int)(i % 7) - 3) * 0.5f;

		input_a[i] = f32_bits(av);
		input_b[i] = f32_bits(bv);
		expected[i] = f32_bits(av + bv);
	}
	if (check(gpgpuMalloc(dev, n * sizeof(*kernel), &code), "分配 vector kernel") ||
	    check(gpgpuMalloc(dev, sizeof(args), &arg_bo), "分配 vector args") ||
	    check(gpgpuMalloc(dev, sizeof(input_a), &a), "分配 vector A") ||
	    check(gpgpuMalloc(dev, sizeof(input_b), &b), "分配 vector B") ||
	    check(gpgpuMalloc(dev, sizeof(output), &c), "分配 vector C"))
		goto out;
	if (upload_wait(dev, code, kernel, n * sizeof(*kernel)) ||
	    upload_wait(dev, arg_bo, args, sizeof(args)) ||
	    upload_wait(dev, a, input_a, sizeof(input_a)) ||
	    upload_wait(dev, b, input_b, sizeof(input_b)))
		goto out;
	/* 2 个 block x 64 lane = 128 个逻辑线程，故意大于 N=97 来覆盖尾部屏蔽。 */
	launch = (gpgpu_launch_info) {
		.kernel = code, .args = arg_bo, .args_size = sizeof(args),
		.grid = { 2, 1, 1 }, .block = { 64, 1, 1 }, .address_arg_mask = 0x07,
		.arg_bindings = { [0] = { a, 0 }, [1] = { b, 0 }, [2] = { c, 0 } },
	};
	if (launch_wait(dev, &launch) || download_wait(dev, output, c, sizeof(output)))
		goto out;
	for (i = 0; i < N_VECTOR; i++) {
		if (output[i] != expected[i]) {
			fprintf(stderr, "vector add[%u] 不匹配：%#x != %#x\n", i, output[i], expected[i]);
			goto out;
		}
	}
	ret = 0;
out:
	gpgpuFree(c); gpgpuFree(b); gpgpuFree(a); gpgpuFree(arg_bo); gpgpuFree(code);
	return ret;
}

/* 输出非零哨兵及尾部guard同时抓漏写/越界；零初始化不能证明本应为0的
 * 元素真的执行过。grid按N向上取整，不让67元素只启动64线程。 */
static int run_relu(gpgpu_device *dev)
{
	/*
	 * 用整数比较和分支实现 max(input[i], 0)，验证负数路径。
	 * 这里以 IEEE-754 位模式加载输入，再以 fmv/fcmp 选择原值或正零，因此也覆盖 -0.0。
	 */
    uint32_t kernel[48] = { 0 }, input[N_RELU], output[N_RELU + 5], expected[N_RELU];
	uint64_t args[8] = { 0, 0, N_RELU, 32, 0, 0, 0, 0 };
	gpgpu_buffer *code = NULL, *arg_bo = NULL, *in = NULL, *out = NULL;
	gpgpu_launch_info launch = { 0 };
	unsigned int n = 0, tail, zero, jump, zero_index, exit_index, i;
	int ret = -1;

	/* 先从 a0 指向的参数块加载 input、output、N、每 block 线程数。 */
	kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0); kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);
	kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16); kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);
	kernel[n++] = rv_csrrs(15, 0xf14); kernel[n++] = rv_i(0x13, 16, 0x7, 15, 31);
	kernel[n++] = rv_i(0x13, 17, 0x5, 15, 13); kernel[n++] = rv_r(0x01, 14, 17, 0, 17, 0x33);
	kernel[n++] = rv_r(0x00, 17, 16, 0, 16, 0x33); tail = n++;
	kernel[n++] = rv_i(0x13, 17, 0x1, 16, 2); kernel[n++] = rv_r(0x00, 17, 11, 0, 18, 0x33);
	kernel[n++] = rv_i(0x07, 1, 0x2, 18, 0); kernel[n++] = rv_r(0x00, 17, 12, 0, 19, 0x33);
	kernel[n++] = rv_f(0x78, 0, 0, 0, 2); kernel[n++] = rv_f(0x50, 1, 2, 0x1, 20);
	zero = n++; kernel[n++] = rv_s(0x27, 0x2, 19, 1, 0); jump = n++;
	zero_index = n; kernel[n++] = rv_s(0x27, 0x2, 19, 2, 0); exit_index = n;
	kernel[n++] = 0x00100073;
	kernel[tail] = rv_b(0x7, 16, 13, (exit_index - tail) * 4);
	kernel[zero] = rv_b(0x0, 20, 0, (zero_index - zero) * 4);
	kernel[jump] = rv_j(0, (exit_index - jump) * 4);
	for (i = 0; i < N_RELU; i++) {
		float value = i % 5 == 0 ? -0.0f : ((int)(i % 9) - 4) * 0.5f;

		input[i] = f32_bits(value);
		expected[i] = f32_bits(value > 0.0f ? value : 0.0f);
	}
    /* 非零哨兵同时发现“漏执行负数尾部”和“尾部 lane 越界写”，不靠 BO 初始零碰巧通过。 */
    for (i = 0; i < N_RELU + 5; i++) output[i] = 0xdeadbeef;
	if (check(gpgpuMalloc(dev, n * sizeof(*kernel), &code), "分配 relu kernel") ||
	    check(gpgpuMalloc(dev, sizeof(args), &arg_bo), "分配 relu args") ||
	    check(gpgpuMalloc(dev, sizeof(input), &in), "分配 relu input") ||
	    check(gpgpuMalloc(dev, sizeof(output), &out), "分配 relu output"))
		goto out_free;
	if (upload_wait(dev, code, kernel, n * sizeof(*kernel)) || upload_wait(dev, arg_bo, args, sizeof(args)) ||
        upload_wait(dev, in, input, sizeof(input)) || upload_wait(dev, out, output, sizeof(output)))
		goto out_free;
	launch = (gpgpu_launch_info) {
        .kernel = code, .args = arg_bo, .args_size = sizeof(args), .grid = { (N_RELU + 31) / 32, 1, 1 },
		.block = { 32, 1, 1 }, .address_arg_mask = 0x03,
		.arg_bindings = { [0] = { in, 0 }, [1] = { out, 0 } },
	};
	if (launch_wait(dev, &launch) || download_wait(dev, output, out, sizeof(output)))
		goto out_free;
	for (i = 0; i < N_RELU; i++) if (output[i] != expected[i]) {
		fprintf(stderr, "ReLU[%u] 不匹配\n", i); goto out_free;
	}
	for (; i < N_RELU + 5; i++) if (output[i] != 0xdeadbeef) {
		fprintf(stderr, "ReLU 尾部越界写\n"); goto out_free;
	}
	ret = 0;
out_free:
	gpgpuFree(out); gpgpuFree(in); gpgpuFree(arg_bo); gpgpuFree(code);
	return ret;
}

/* 8x8矩阵乘累加，以CPU三重循环作reference；覆盖寻址、循环、load/store
 * 与浮点计算的组合，不把单条浮点指令通过当成完整算子通过。 */
static int run_gemm(gpgpu_device *dev)
{
	/*
	 * 运行 8x8 浮点 GEMM，并把结果和 CPU reference 逐元素比较。
	 * 线程块二维坐标映射到 C[row][col]；每个 lane 在 k 循环中以 fmadd.s 累加，
	 * 因而同时覆盖二维 grid/block、循环跳转、flw/fsw 和融合乘加。
	 */
	uint32_t kernel[64] = { 0 }, a_data[64], b_data[64], output[64], expected[64];
	uint64_t args[8] = { 0, 0, 0, GEMM_DIM, GEMM_DIM, GEMM_DIM, 0, 0 };
	gpgpu_buffer *code = NULL, *arg_bo = NULL, *a = NULL, *b = NULL, *c = NULL;
	gpgpu_launch_info launch = { 0 };
	unsigned int n = 0, row_exit, col_exit, loop, loop_done, loop_jump, exit_index;
	unsigned int row, col, k;
	int ret = -1;

	/* 参数槽为 A、B、C 的地址及矩阵 M/N/K；测试固定为 8，kernel 本身仍按参数计算。 */
	kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0); kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);
	kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16); kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);
	kernel[n++] = rv_i(0x03, 15, 0x2, 10, 32); kernel[n++] = rv_i(0x03, 16, 0x2, 10, 40);
	kernel[n++] = rv_csrrs(17, 0xf14); kernel[n++] = rv_i(0x13, 18, 0x7, 17, 31);
	kernel[n++] = rv_i(0x13, 19, 0x5, 17, 13); row_exit = n++; col_exit = n++;
	kernel[n++] = rv_f(0x78, 0, 0, 0, 0); kernel[n++] = rv_i(0x13, 20, 0, 0, 0);
	loop = n; loop_done = n++;
	kernel[n++] = rv_r(0x01, 16, 19, 0, 21, 0x33); kernel[n++] = rv_r(0x00, 20, 21, 0, 21, 0x33);
	kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2); kernel[n++] = rv_r(0x00, 21, 11, 0, 22, 0x33);
	kernel[n++] = rv_i(0x07, 1, 0x2, 22, 0); kernel[n++] = rv_r(0x01, 15, 20, 0, 21, 0x33);
	kernel[n++] = rv_r(0x00, 18, 21, 0, 21, 0x33); kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);
	kernel[n++] = rv_r(0x00, 21, 12, 0, 22, 0x33); kernel[n++] = rv_i(0x07, 2, 0x2, 22, 0);
	kernel[n++] = rv_fmadd(0, 2, 1, 0, 0); kernel[n++] = rv_i(0x13, 20, 0, 20, 1);
	loop_jump = n++; kernel[n++] = rv_r(0x01, 15, 19, 0, 21, 0x33);
	kernel[n++] = rv_r(0x00, 18, 21, 0, 21, 0x33); kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);
	kernel[n++] = rv_r(0x00, 21, 13, 0, 22, 0x33); kernel[n++] = rv_s(0x27, 0x2, 22, 0, 0);
	exit_index = n; kernel[n++] = 0x00100073;
	kernel[row_exit] = rv_b(0x7, 19, 14, (exit_index - row_exit) * 4);
	kernel[col_exit] = rv_b(0x7, 18, 15, (exit_index - col_exit) * 4);
	kernel[loop_done] = rv_b(0x7, 20, 16, ((loop_jump + 1) - loop_done) * 4);
	kernel[loop_jump] = rv_j(0, (loop - loop_jump) * 4);
	/* CPU reference 是判定标准，不能拿 GPU 输出反过来验证自身。 */
	for (row = 0; row < GEMM_DIM; row++) for (col = 0; col < GEMM_DIM; col++) {
		a_data[row * GEMM_DIM + col] = f32_bits((float)(row - col));
		b_data[row * GEMM_DIM + col] = f32_bits((float)(row + col - 5));
	}
	for (row = 0; row < GEMM_DIM; row++) for (col = 0; col < GEMM_DIM; col++) {
		float sum = 0.0f;

		for (k = 0; k < GEMM_DIM; k++) sum += (float)(row - k) * (float)(k + col - 5);
		expected[row * GEMM_DIM + col] = f32_bits(sum);
	}
	if (check(gpgpuMalloc(dev, n * sizeof(*kernel), &code), "分配 gemm kernel") ||
	    check(gpgpuMalloc(dev, sizeof(args), &arg_bo), "分配 gemm args") ||
	    check(gpgpuMalloc(dev, sizeof(a_data), &a), "分配 gemm A") ||
	    check(gpgpuMalloc(dev, sizeof(b_data), &b), "分配 gemm B") ||
	    check(gpgpuMalloc(dev, sizeof(output), &c), "分配 gemm C")) goto out_free;
	if (upload_wait(dev, code, kernel, n * sizeof(*kernel)) || upload_wait(dev, arg_bo, args, sizeof(args)) ||
	    upload_wait(dev, a, a_data, sizeof(a_data)) || upload_wait(dev, b, b_data, sizeof(b_data))) goto out_free;
	launch = (gpgpu_launch_info) {
		.kernel = code, .args = arg_bo, .args_size = sizeof(args), .grid = { GEMM_DIM, 1, 1 },
		.block = { GEMM_DIM, 1, 1 }, .address_arg_mask = 0x07,
		.arg_bindings = { [0] = { a, 0 }, [1] = { b, 0 }, [2] = { c, 0 } },
	};
	if (launch_wait(dev, &launch) || download_wait(dev, output, c, sizeof(output))) goto out_free;
	for (row = 0; row < 64; row++) if (output[row] != expected[row]) {
		fprintf(stderr, "GEMM[%u] 不匹配\n", row); goto out_free;
	}
	ret = 0;
out_free:
	gpgpuFree(c); gpgpuFree(b); gpgpuFree(a); gpgpuFree(arg_bo); gpgpuFree(code);
	return ret;
}

#ifndef GPGPU_RUNTIME_LEGACY
struct launch_thread {
    gpgpu_device *dev;
    gpgpu_launch_info info;
    gpgpu_job job;
    gpgpu_status status;
};

static void *launch_thread_main(void *p)
{
    struct launch_thread *t = p;
    t->status = gpgpuLaunchKernel(t->dev, &t->info, &t->job);
    return NULL;
}

/* 两个host线程共用device/原始args，重定位到不同输出；随后一次Synchronize
 * 必须收尾所有D2H且不消费状态，逆序Wait仍返回正确。不是承诺两个kernel并行执行。 */
static int run_concurrent(gpgpu_device *dev)
{
    /* 共享原始 args，但两个 launch 各自重定位到不同输出，原始参数不能被覆盖。 */
    uint32_t code[] = { rv_i(0x03, 5, 2, 10, 0), rv_i(0x03, 6, 2, 10, 8),
                        rv_s(0x23, 2, 5, 6, 0), 0x00100073 }; /* 教学 ABI 用 ebreak 结束，不支持 ecall syscall。 */
    uint64_t args[8] = {0, 0x12345678};
    uint32_t values[2] = {0};
    uint64_t args_after[8];
    gpgpu_buffer *kernel = NULL, *arg = NULL, *out[2] = {0};
    struct launch_thread tasks[2] = {0};
    pthread_t threads[2];
    unsigned started = 0;
    gpgpu_job copies[3];
    int ret = -1;

    if (check(gpgpuMalloc(dev, sizeof(code), &kernel), "并发 kernel") ||
        check(gpgpuMalloc(dev, sizeof(args), &arg), "共享 args") ||
        upload_wait(dev, kernel, code, sizeof(code)) || upload_wait(dev, arg, args, sizeof(args))) goto done;
    for (unsigned i = 0; i < 2; i++) {
        if (check(gpgpuMalloc(dev, 4, &out[i]), "并发输出")) goto join;
        tasks[i].dev = dev;
        tasks[i].info = (gpgpu_launch_info) { .kernel = kernel, .args = arg,
            .args_size = 64, .grid = {1,1,1}, .block = {1,1,1}, .address_arg_mask = 1 };
        tasks[i].info.arg_bindings[0].buffer = out[i];
        if (pthread_create(&threads[i], NULL, launch_thread_main, &tasks[i])) goto join;
        started++;
    }
join:
    for (unsigned i = 0; i < started; i++) pthread_join(threads[i], NULL);
    if (started != 2) goto done;
    for (unsigned i = 0; i < 2; i++)
        if (check(tasks[i].status, "并发 launch") ||
            check(gpgpuMemcpyD2H(&values[i], out[i], 0, 4, &copies[i]), "排队 D2H")) goto done;
    if (check(gpgpuMemcpyD2H(args_after, arg, 0, sizeof(args_after), &copies[2]), "读回原始参数") ||
        check(gpgpuDeviceSynchronize(dev), "全部 D2H CPU 收尾")) goto done;
    if (values[0] != args[1] || values[1] != args[1] || memcmp(args, args_after, sizeof(args))) {
        fprintf(stderr, "独立 args 或 D2H 收尾失败\n"); goto done;
    }
    /* Synchronize 不消费各 job 状态，之后仍可逆序 Wait。 */
    for (int i = 2; i >= 0; i--) if (check(gpgpuWait(dev, copies[i], UINT64_MAX), "收取 D2H")) goto done;
    for (int i = 1; i >= 0; i--) if (check(gpgpuWait(dev, tasks[i].job, UINT64_MAX), "收取 launch")) goto done;
    ret = 0;
done:
    gpgpuFree(out[0]); gpgpuFree(out[1]); gpgpuFree(arg); gpgpuFree(kernel);
    return ret;
}
#endif

#ifdef GPGPU_RUNTIME_LEGACY
static int run_timeout_reset(gpgpu_device *dev)
{
	/* 先提交无限循环触发 timeout，再 reset 并验证设备可以恢复提交。 */
	uint32_t loop = 0x0000006f; /* jal x0, 0：无限循环，交给 max_cycles 和 error/reset 路径处理。 */
	uint64_t args[8] = { 0 };
	gpgpu_buffer *code = NULL, *arg_bo = NULL;
	gpgpu_launch_info launch = { 0 };
	gpgpu_job job;
	gpgpu_status status;
	int ret = -1;

	if (check(gpgpuMalloc(dev, sizeof(loop), &code), "分配 timeout kernel") ||
	    check(gpgpuMalloc(dev, sizeof(args), &arg_bo), "分配 timeout args") ||
	    upload_wait(dev, code, &loop, sizeof(loop)) || upload_wait(dev, arg_bo, args, sizeof(args)))
		goto out;
	launch = (gpgpu_launch_info) {
		.kernel = code, .args = arg_bo, .args_size = sizeof(args),
		.grid = { 1, 1, 1 }, .block = { 1, 1, 1 }, .max_cycles = 64,
	};
	if (check(gpgpuLaunchKernel(dev, &launch, &job), "提交 timeout kernel")) goto out;
	status = gpgpuWait(dev, job, UINT64_MAX);
	if (status != GPGPU_STATUS_TIMEOUT) {
		fprintf(stderr, "timeout job 返回 %s，不是 TIMEOUT\n", gpgpuStatusString(status));
		goto out;
	}
	/* timeout 会由 KMD 的 error IRQ 路径触发恢复；此处再请求 reset 验证接口幂等可用。 */
	if (check(gpgpuReset(dev), "等待自动 reset 或执行受控 reset")) goto out;
	ret = 0;
out:
	gpgpuFree(arg_bo); gpgpuFree(code);
	return ret;
}

#endif

static uint64_t bench_ns(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t)) abort();
    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}

int main(int argc, char **argv)
{
	/* smoke 的顺序是：打开/协商、乱序 wait、三个算子、错误恢复、资源释放。 */
	gpgpu_device *dev = NULL;
	int ret = EXIT_FAILURE;

	if (check(gpgpuOpen(&dev), "gpgpuOpen")) return EXIT_FAILURE;
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        /* 端到端算子：包含分配、上传、launch、wait、下载、CPU reference及释放。
         * 不是纯kernel时延，不能与真实GPU的设备计时器结果直接比较。 */
        int (*ops[])(gpgpu_device *) = {run_vector_add, run_relu, run_gemm};
        const char *names[] = {"vector97", "relu67", "gemm8"};
        for (unsigned op = 0; op < 3; op++) {
            for (int sample = -3; sample < 21; sample++) {
                uint64_t start = bench_ns(CLOCK_MONOTONIC);
                uint64_t cpu = bench_ns(CLOCK_PROCESS_CPUTIME_ID);
                if (ops[op](dev)) goto out;
                cpu = bench_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;
                if (sample >= 0) printf("OPBENCH,%s,%d,%llu,%llu\n", names[op], sample,
                    (unsigned long long)(bench_ns(CLOCK_MONOTONIC) - start),
                    (unsigned long long)cpu);
            }
        }
        ret = EXIT_SUCCESS;
        goto out;
    }
	/* timeout/reset 后再次运行 vector add，确认不是“报错后永远失效”的一次性设备。 */
    if (run_reverse_wait(dev) || run_vector_add(dev) || run_relu(dev) || run_gemm(dev))
		goto out;
#ifdef GPGPU_RUNTIME_LEGACY
    if (run_timeout_reset(dev) || run_vector_add(dev)) goto out;
	puts("阶段 2D UMD smoke 通过：乱序 wait、vector-add、ReLU、GEMM、timeout/reset 与恢复提交");
#else
    if (run_concurrent(dev)) goto out;
    puts("阶段 3E accel smoke 通过：乱序 wait、vector-add 97、ReLU 67、8x8 GEMM");
#endif
	ret = EXIT_SUCCESS;
out:
	gpgpuClose(dev);
	return ret;
}

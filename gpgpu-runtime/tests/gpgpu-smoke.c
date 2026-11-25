// SPDX-License-Identifier: MIT
/*
 * 阶段 2D/3E guest smoke：
 * 通过公开 UMD API 完成分配、上传、launch、等待、下载和释放，
 * 用 CPU reference 逐元素验证 vector-add、ReLU 和 8x8 GEMM，
 * 并覆盖乱序 Wait、并发 launch 以及 timeout/reset 恢复。
 *
 * 阅读顺序：
 *   1. RV32 指令编码器
 *   2. 通用等待与校验辅助函数
 *   3. 三个算子：vector-add、ReLU、GEMM
 *   4. 并发 launch 与 timeout/reset（按运行时类型二选一）
 *   5. main：普通回归和 --bench 计时
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gpgpu.h"

/* 三个算子的元素数量；N_VECTOR 和 N_RELU 故意不是 32 的倍数，覆盖尾部 lane。 */
#define N_VECTOR 97
#define N_RELU   67
#define GEMM_DIM 8

/* SIMT 内建 CSR 和 ebreak 编码，避免在 kernel 数组里反复出现裸数字。 */
#define RV_CSR_MHARTID 0xf14U
#define RV_EBREAK      0x00100073U

/* ------------------------------------------------------------------------- */
/* RV32 指令编码器                                                           */
/* ------------------------------------------------------------------------- */

/*
 * 编码 RV32I 的 I-type 指令，例如 lw、addi、andi、slli 和 srli。
 * imm 取低 12 位，其余字段按 RISC-V 格式拼接。
 */
static uint32_t rv_i(uint32_t opcode, uint32_t rd, uint32_t funct3,
                     uint32_t rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xfff) << 20 | rs1 << 15 | funct3 << 12 |
           rd << 7 | opcode;
}

/* 编码 R-type 寄存器运算，例如 add、sub 和 mul。 */
static uint32_t rv_r(uint32_t funct7, uint32_t rs2, uint32_t rs1,
                     uint32_t funct3, uint32_t rd, uint32_t opcode)
{
    return funct7 << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 |
           rd << 7 | opcode;
}

/* 编码 S-type 存储指令；12 位立即数被拆到两个不连续字段。 */
static uint32_t rv_s(uint32_t opcode, uint32_t funct3, uint32_t rs1,
                     uint32_t rs2, int32_t imm)
{
    uint32_t bits = imm & 0xfff;

    return (bits >> 5) << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 |
           (bits & 0x1f) << 7 | opcode;
}

/* 编码 B-type 条件分支；分支立即数同样不是连续位域。 */
static uint32_t rv_b(uint32_t funct3, uint32_t rs1, uint32_t rs2,
                     int32_t imm)
{
    uint32_t bits = imm & 0x1fff;

    return ((bits >> 12) & 1) << 31 | ((bits >> 5) & 0x3f) << 25 |
           rs2 << 20 | rs1 << 15 | funct3 << 12 |
           ((bits >> 1) & 0xf) << 8 | ((bits >> 11) & 1) << 7 | 0x63;
}

/* 编码 JAL；kernel 用它跳过尾部 lane 或实现循环。 */
static uint32_t rv_j(uint32_t rd, int32_t imm)
{
    uint32_t bits = imm & 0x1fffff;

    return ((bits >> 20) & 1) << 31 | ((bits >> 1) & 0x3ff) << 21 |
           ((bits >> 11) & 1) << 20 | ((bits >> 12) & 0xff) << 12 |
           rd << 7 | 0x6f;
}

/* 编码 RV32F 基础浮点指令；opcode 固定为 0x53。 */
static uint32_t rv_f(uint32_t funct7, uint32_t rs2, uint32_t rs1,
                     uint32_t funct3, uint32_t rd)
{
    return rv_r(funct7, rs2, rs1, funct3, rd, 0x53);
}

/* 编码四操作数 fmadd.s：rs1 * rs2 + rs3。 */
static uint32_t rv_fmadd(uint32_t rs3, uint32_t rs2, uint32_t rs1,
                         uint32_t rm, uint32_t rd)
{
    return rs3 << 27 | rs2 << 20 | rs1 << 15 | rm << 12 | rd << 7 | 0x43;
}

/* 读取 SIMT 内建 CSR，例如当前硬件线程 id（mhartid）。 */
static uint32_t rv_csrrs(uint32_t rd, uint32_t csr)
{
    return csr << 20 | 0x2 << 12 | rd << 7 | 0x73;
}

/* 只复制 float 的位模式，不执行数值转换。 */
static uint32_t f32_bits(float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

/* ------------------------------------------------------------------------- */
/* 通用辅助函数                                                              */
/* ------------------------------------------------------------------------- */

/* 把 runtime 状态转成统一的测试失败输出；成功返回 0。 */
static int check(gpgpu_status status, const char *what)
{
    if (status == GPGPU_STATUS_OK)
        return 0;

    fprintf(stderr, "%s: %s\n", what, gpgpuStatusString(status));
    return -1;
}

/*
 * 上传后立即等待完成。
 * 后续依赖这段数据的 COMPUTE 或地址 patch 不会与 H2D 竞争。
 */
static int upload_wait(gpgpu_device *dev, gpgpu_buffer *buffer,
                       const void *data, size_t bytes)
{
    gpgpu_job job;

    return check(gpgpuMemcpyH2D(buffer, 0, data, bytes, &job), "H2D") ||
           check(gpgpuWait(dev, job, UINT64_MAX), "等待 H2D");
}

/* 下载后立即等待完成，保证 data 可以被 CPU 读取。 */
static int download_wait(gpgpu_device *dev, void *data, gpgpu_buffer *buffer,
                         size_t bytes)
{
    gpgpu_job job;

    return check(gpgpuMemcpyD2H(data, buffer, 0, bytes, &job), "D2H") ||
           check(gpgpuWait(dev, job, UINT64_MAX), "等待 D2H");
}

/*
 * 验证乱序等待。
 * KMD 的 REAP 是 FIFO；这里先 Wait 第二个 job，再 Wait 第一个，
 * runtime 必须缓存提前 REAP 的第一个 job，不能让它的状态丢失。
 */
static int run_reverse_wait(gpgpu_device *dev)
{
    uint32_t first_in[16], second_in[16];
    uint32_t first_out[16], second_out[16];
    gpgpu_buffer *buffer = NULL;
    gpgpu_job first, second;
    unsigned int i;
    int ret = -1;

    for (i = 0; i < 16; i++) {
        first_in[i] = 0x11110000U + i;
        second_in[i] = 0x22220000U + i;
    }

    /* 同一个 8 KiB BO 的两个 64 B 区间，避免额外分配干扰等待顺序。 */
    if (check(gpgpuMalloc(dev, 8192, &buffer), "分配乱序等待 BO") ||
        check(gpgpuMemcpyH2D(buffer, 0, first_in, sizeof(first_in), &first),
              "提交第一个 H2D") ||
        check(gpgpuMemcpyH2D(buffer, 4096, second_in, sizeof(second_in), &second),
              "提交第二个 H2D"))
        goto out;

    /* 故意逆序等待；随后分别下载两段并逐字节比较。 */
    if (check(gpgpuWait(dev, second, UINT64_MAX), "先等待第二个 job") ||
        check(gpgpuWait(dev, first, UINT64_MAX), "再等待第一个 job") ||
        download_wait(dev, first_out, buffer, sizeof(first_out)) ||
        check(gpgpuMemcpyD2H(second_out, buffer, 4096,
                             sizeof(second_out), &second),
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

/* 提交一次 COMPUTE 并等待终态；只有 Wait 成功才保证输出 BO 已写好。 */
static int launch_wait(gpgpu_device *dev, const gpgpu_launch_info *info)
{
    gpgpu_job job;

    return check(gpgpuLaunchKernel(dev, info, &job), "提交 COMPUTE") ||
           check(gpgpuWait(dev, job, UINT64_MAX), "等待 COMPUTE");
}

/* ------------------------------------------------------------------------- */
/* 算子 1：vector-add                                                        */
/* ------------------------------------------------------------------------- */

/*
 * C[i] = A[i] + B[i]，N=97。
 * 使用 2 个 block、每个 64 lane，共 128 个逻辑线程；超出 N 的 lane
 * 在 kernel 里跳到 ebreak，覆盖尾部屏蔽和跨 block 寻址。
 */
static int run_vector_add(gpgpu_device *dev)
{
    uint32_t kernel[48] = { 0 };
    uint32_t input_a[N_VECTOR], input_b[N_VECTOR];
    uint32_t output[N_VECTOR], expected[N_VECTOR];
    uint64_t args[8] = { 0, 0, 0, N_VECTOR, 64, 0, 0, 0 };
    gpgpu_buffer *code = NULL, *arg_bo = NULL;
    gpgpu_buffer *a = NULL, *b = NULL, *c = NULL;
    gpgpu_launch_info launch = { 0 };
    unsigned int n = 0, tail_branch, exit_index, i;
    int ret = -1;

    /*
     * 参数块由 a0 指向：
     *   0(a0)=A, 8(a0)=B, 16(a0)=C, 24(a0)=N, 32(a0)=block_stride。
     * x17 保存线性 tid；x17 >= N 时跳到 ebreak。
     */
    kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0);   /* lw a1, 0(a0) */
    kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);   /* lw a2, 8(a0) */
    kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16);  /* lw a3, 16(a0) */
    kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);  /* lw a4, 24(a0) */
    kernel[n++] = rv_i(0x03, 15, 0x2, 10, 32);  /* lw a5, 32(a0) */

    /* 从 mhartid 拆出 lane 和 block/warp，再合成线性 tid。 */
    kernel[n++] = rv_csrrs(16, RV_CSR_MHARTID); /* csrrs t0, mhartid, x0 */
    kernel[n++] = rv_i(0x13, 17, 0x7, 16, 31);  /* andi a7, t0, 31 */
    kernel[n++] = rv_i(0x13, 18, 0x5, 16, 5);   /* srli s2, t0, 5 */
    kernel[n++] = rv_i(0x13, 18, 0x7, 18, 0xff);/* andi s2, s2, 0xff */
    kernel[n++] = rv_i(0x13, 18, 0x1, 18, 5);   /* slli s2, s2, 5 */
    kernel[n++] = rv_r(0x00, 18, 17, 0, 17, 0x33); /* add a7, a7, s2 */
    kernel[n++] = rv_i(0x13, 18, 0x5, 16, 13);  /* srli s2, t0, 13 */
    kernel[n++] = rv_r(0x01, 15, 18, 0, 18, 0x33); /* mul s2, a5, s2 */
    kernel[n++] = rv_r(0x00, 18, 17, 0, 17, 0x33); /* add a7, a7, s2 */

    /* x17 >= N 时跳过本 lane 的 load/add/store。 */
    tail_branch = n++;
    kernel[n++] = rv_i(0x13, 18, 0x1, 17, 2);   /* slli s2, a7, 2 */
    kernel[n++] = rv_r(0x00, 18, 11, 0, 19, 0x33); /* add s3, a1, s2 */
    kernel[n++] = rv_i(0x07, 1, 0x2, 19, 0);    /* flw f1, 0(s3) */
    kernel[n++] = rv_r(0x00, 18, 12, 0, 20, 0x33); /* add s4, a2, s2 */
    kernel[n++] = rv_i(0x07, 2, 0x2, 20, 0);    /* flw f2, 0(s4) */
    kernel[n++] = rv_r(0x00, 18, 13, 0, 21, 0x33); /* add s5, a3, s2 */
    kernel[n++] = rv_f(0x00, 2, 1, 0, 3);       /* fadd.s f3, f1, f2 */
    kernel[n++] = rv_s(0x27, 0x2, 21, 3, 0);    /* fsw f3, 0(s5) */

    exit_index = n;
    kernel[n++] = RV_EBREAK;
    kernel[tail_branch] = rv_b(0x7, 17, 14,
                               (exit_index - tail_branch) * 4);

    /* 输入和 CPU reference 都使用固定模式，便于失败时定位元素。 */
    for (i = 0; i < N_VECTOR; i++) {
        float av = ((int)(i % 13) - 6) * 0.25f;
        float bv = ((int)(i % 7) - 3) * 0.5f;

        input_a[i] = f32_bits(av);
        input_b[i] = f32_bits(bv);
        expected[i] = f32_bits(av + bv);
    }

    /* code / args / A / B / C 五个 BO。 */
    if (check(gpgpuMalloc(dev, n * sizeof(*kernel), &code),
              "分配 vector kernel") ||
        check(gpgpuMalloc(dev, sizeof(args), &arg_bo),
              "分配 vector args") ||
        check(gpgpuMalloc(dev, sizeof(input_a), &a), "分配 vector A") ||
        check(gpgpuMalloc(dev, sizeof(input_b), &b), "分配 vector B") ||
        check(gpgpuMalloc(dev, sizeof(output), &c), "分配 vector C"))
        goto out;

    if (upload_wait(dev, code, kernel, n * sizeof(*kernel)) ||
        upload_wait(dev, arg_bo, args, sizeof(args)) ||
        upload_wait(dev, a, input_a, sizeof(input_a)) ||
        upload_wait(dev, b, input_b, sizeof(input_b)))
        goto out;

    /* 前三个参数槽是地址，由 KMD 改写成 A/B/C 的 VRAM 偏移。 */
    launch = (gpgpu_launch_info) {
        .kernel = code,
        .args = arg_bo,
        .args_size = sizeof(args),
        .grid = { 2, 1, 1 },
        .block = { 64, 1, 1 },
        .address_arg_mask = 0x07,
        .arg_bindings = {
            [0] = { a, 0 },
            [1] = { b, 0 },
            [2] = { c, 0 },
        },
    };

    if (launch_wait(dev, &launch) ||
        download_wait(dev, output, c, sizeof(output)))
        goto out;

    for (i = 0; i < N_VECTOR; i++) {
        if (output[i] != expected[i]) {
            fprintf(stderr, "vector add[%u] 不匹配：%#x != %#x\n",
                    i, output[i], expected[i]);
            goto out;
        }
    }

    ret = 0;
out:
    gpgpuFree(c);
    gpgpuFree(b);
    gpgpuFree(a);
    gpgpuFree(arg_bo);
    gpgpuFree(code);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* 算子 2：ReLU                                                              */
/* ------------------------------------------------------------------------- */

/*
 * 输出 max(input[i], 0)，N=67，使用 3 个 block、每个 32 lane。
 * 输出数组多留 5 个元素并预填 0xdeadbeef：
 *   - 有效区逐项和 CPU reference 比较；
 *   - 尾部哨兵必须保持不变，发现越界写；
 *   - 有效区的非零哨兵能发现本应写 0 的 lane 漏写。
 */
static int run_relu(gpgpu_device *dev)
{
    uint32_t kernel[48] = { 0 };
    uint32_t input[N_RELU], output[N_RELU + 5], expected[N_RELU];
    uint64_t args[8] = { 0, 0, N_RELU, 32, 0, 0, 0, 0 };
    gpgpu_buffer *code = NULL, *arg_bo = NULL;
    gpgpu_buffer *in = NULL, *out = NULL;
    gpgpu_launch_info launch = { 0 };
    unsigned int n = 0, tail, zero, jump, zero_index, exit_index, i;
    int ret = -1;

    /*
     * 参数块由 a0 指向：
     *   0(a0)=input, 8(a0)=output, 16(a0)=N, 24(a0)=block_stride。
     * x16 是线性 tid；x16 >= N 时跳到 ebreak。
     */
    kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0);   /* lw a1, 0(a0) */
    kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);   /* lw a2, 8(a0) */
    kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16);  /* lw a3, 16(a0) */
    kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);  /* lw a4, 24(a0) */

    kernel[n++] = rv_csrrs(15, RV_CSR_MHARTID); /* csrrs a5, mhartid, x0 */
    kernel[n++] = rv_i(0x13, 16, 0x7, 15, 31);  /* andi a6, a5, 31 */
    kernel[n++] = rv_i(0x13, 17, 0x5, 15, 13);  /* srli a7, a5, 13 */
    kernel[n++] = rv_r(0x01, 14, 17, 0, 17, 0x33); /* mul a7, a4, a7 */
    kernel[n++] = rv_r(0x00, 17, 16, 0, 16, 0x33); /* add a6, a6, a7 */

    tail = n++;
    kernel[n++] = rv_i(0x13, 17, 0x1, 16, 2);   /* slli a7, a6, 2 */
    kernel[n++] = rv_r(0x00, 17, 11, 0, 18, 0x33); /* add s2, a1, a7 */
    kernel[n++] = rv_i(0x07, 1, 0x2, 18, 0);    /* flw f1, 0(s2) */
    kernel[n++] = rv_r(0x00, 17, 12, 0, 19, 0x33); /* add s3, a2, a7 */
    kernel[n++] = rv_f(0x78, 0, 0, 0, 2);       /* fmv.w.x f2, x0 */
    kernel[n++] = rv_f(0x50, 1, 2, 0x1, 20);    /* fle.s x20, f2, f1 */

    /* x20 == 0 表示 0 <= input 不成立，走写零分支。 */
    zero = n++;
    kernel[n++] = rv_s(0x27, 0x2, 19, 1, 0);    /* fsw f1, 0(s3) */
    jump = n++;
    zero_index = n;
    kernel[n++] = rv_s(0x27, 0x2, 19, 2, 0);    /* fsw f2, 0(s3) */

    exit_index = n;
    kernel[n++] = RV_EBREAK;
    kernel[tail] = rv_b(0x7, 16, 13, (exit_index - tail) * 4);
    kernel[zero] = rv_b(0x0, 20, 0, (zero_index - zero) * 4);
    kernel[jump] = rv_j(0, (exit_index - jump) * 4);

    /* 输入包含正数、负数和 -0.0，覆盖浮点比较的两条路径。 */
    for (i = 0; i < N_RELU; i++) {
        float value = i % 5 == 0 ? -0.0f : ((int)(i % 9) - 4) * 0.5f;

        input[i] = f32_bits(value);
        expected[i] = f32_bits(value > 0.0f ? value : 0.0f);
    }

    /* 非零哨兵同时检查漏写和越界写，避免依赖 BO 的初始零值。 */
    for (i = 0; i < N_RELU + 5; i++)
        output[i] = 0xdeadbeefU;

    if (check(gpgpuMalloc(dev, n * sizeof(*kernel), &code),
              "分配 relu kernel") ||
        check(gpgpuMalloc(dev, sizeof(args), &arg_bo),
              "分配 relu args") ||
        check(gpgpuMalloc(dev, sizeof(input), &in), "分配 relu input") ||
        check(gpgpuMalloc(dev, sizeof(output), &out), "分配 relu output"))
        goto out_free;

    /* output 也要先上传，CPU 预填的哨兵才能被设备看到。 */
    if (upload_wait(dev, code, kernel, n * sizeof(*kernel)) ||
        upload_wait(dev, arg_bo, args, sizeof(args)) ||
        upload_wait(dev, in, input, sizeof(input)) ||
        upload_wait(dev, out, output, sizeof(output)))
        goto out_free;

    launch = (gpgpu_launch_info) {
        .kernel = code,
        .args = arg_bo,
        .args_size = sizeof(args),
        .grid = { (N_RELU + 31) / 32, 1, 1 },
        .block = { 32, 1, 1 },
        .address_arg_mask = 0x03,
        .arg_bindings = {
            [0] = { in, 0 },
            [1] = { out, 0 },
        },
    };

    if (launch_wait(dev, &launch) ||
        download_wait(dev, output, out, sizeof(output)))
        goto out_free;

    for (i = 0; i < N_RELU; i++) {
        if (output[i] != expected[i]) {
            fprintf(stderr, "ReLU[%u] 不匹配\n", i);
            goto out_free;
        }
    }
    for (; i < N_RELU + 5; i++) {
        if (output[i] != 0xdeadbeefU) {
            fprintf(stderr, "ReLU 尾部越界写\n");
            goto out_free;
        }
    }

    ret = 0;
out_free:
    gpgpuFree(out);
    gpgpuFree(in);
    gpgpuFree(arg_bo);
    gpgpuFree(code);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* 算子 3：8x8 GEMM                                                          */
/* ------------------------------------------------------------------------- */

/*
 * C = A * B，固定 8x8，二维 grid/block 枚举输出行列。
 * 每个输出元素在 kernel 内用 k 循环和 fmadd.s 累加；
 * CPU 三重循环给出 reference，不能拿 GPU 输出反过来验证自身。
 */
static int run_gemm(gpgpu_device *dev)
{
    uint32_t kernel[64] = { 0 };
    uint32_t a_data[64], b_data[64], output[64], expected[64];
    uint64_t args[8] = { 0, 0, 0, GEMM_DIM, GEMM_DIM, GEMM_DIM, 0, 0 };
    gpgpu_buffer *code = NULL, *arg_bo = NULL;
    gpgpu_buffer *a = NULL, *b = NULL, *c = NULL;
    gpgpu_launch_info launch = { 0 };
    unsigned int n = 0, row_exit, col_exit;
    unsigned int loop, loop_done, loop_jump, exit_index;
    unsigned int row, col, k;
    int ret = -1;

    /*
     * 参数块由 a0 指向：
     *   0(a0)=A, 8(a0)=B, 16(a0)=C, 24(a0)=M, 32(a0)=N, 40(a0)=K。
     * x19 是行号，x18 是列号；越界时跳到 ebreak。
     */
    kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0);   /* lw a1, 0(a0) */
    kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);   /* lw a2, 8(a0) */
    kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16);  /* lw a3, 16(a0) */
    kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);  /* lw a4, 24(a0) */
    kernel[n++] = rv_i(0x03, 15, 0x2, 10, 32);  /* lw a5, 32(a0) */
    kernel[n++] = rv_i(0x03, 16, 0x2, 10, 40);  /* lw a6, 40(a0) */

    kernel[n++] = rv_csrrs(17, RV_CSR_MHARTID); /* csrrs a7, mhartid, x0 */
    kernel[n++] = rv_i(0x13, 18, 0x7, 17, 31);  /* andi s2, a7, 31 */
    kernel[n++] = rv_i(0x13, 19, 0x5, 17, 13);  /* srli s3, a7, 13 */

    row_exit = n++;
    col_exit = n++;
    kernel[n++] = rv_f(0x78, 0, 0, 0, 0);       /* fmv.w.x f0, x0 */
    kernel[n++] = rv_i(0x13, 20, 0, 0, 0);      /* addi s4, x0, 0 (k=0) */

    /* k 循环：C[row][col] += A[row][k] * B[k][col]。 */
    loop = n;
    loop_done = n++;
    kernel[n++] = rv_r(0x01, 16, 19, 0, 21, 0x33); /* mul s5, s3, a6 */
    kernel[n++] = rv_r(0x00, 20, 21, 0, 21, 0x33); /* add s5, s4, s5 */
    kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);   /* slli s5, s5, 2 */
    kernel[n++] = rv_r(0x00, 21, 11, 0, 22, 0x33); /* add s6, a1, s5 */
    kernel[n++] = rv_i(0x07, 1, 0x2, 22, 0);    /* flw f1, 0(s6) */
    kernel[n++] = rv_r(0x01, 15, 20, 0, 21, 0x33); /* mul s5, a5, s4 */
    kernel[n++] = rv_r(0x00, 18, 21, 0, 21, 0x33); /* add s5, s2, s5 */
    kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);   /* slli s5, s5, 2 */
    kernel[n++] = rv_r(0x00, 21, 12, 0, 22, 0x33); /* add s6, a2, s5 */
    kernel[n++] = rv_i(0x07, 2, 0x2, 22, 0);    /* flw f2, 0(s6) */
    kernel[n++] = rv_fmadd(0, 2, 1, 0, 0);      /* fmadd.s f0, f1, f2, f0 */
    kernel[n++] = rv_i(0x13, 20, 0, 20, 1);     /* addi s4, s4, 1 */

    /* 循环回跳；k == K 时从 loop_done 跳到 store。 */
    loop_jump = n++;
    kernel[n++] = rv_r(0x01, 15, 19, 0, 21, 0x33); /* mul s5, s3, a5 */
    kernel[n++] = rv_r(0x00, 18, 21, 0, 21, 0x33); /* add s5, s2, s5 */
    kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);   /* slli s5, s5, 2 */
    kernel[n++] = rv_r(0x00, 21, 13, 0, 22, 0x33); /* add s6, a3, s5 */
    kernel[n++] = rv_s(0x27, 0x2, 22, 0, 0);    /* fsw f0, 0(s6) */

    exit_index = n;
    kernel[n++] = RV_EBREAK;
    kernel[row_exit] = rv_b(0x7, 19, 14,
                            (exit_index - row_exit) * 4);
    kernel[col_exit] = rv_b(0x7, 18, 15,
                            (exit_index - col_exit) * 4);
    kernel[loop_done] = rv_b(0x7, 20, 16,
                             ((loop_jump + 1) - loop_done) * 4);
    kernel[loop_jump] = rv_j(0, (loop - loop_jump) * 4);

    /* CPU reference：A[row][col] = row - col，B[row][col] = row + col - 5。 */
    for (row = 0; row < GEMM_DIM; row++) {
        for (col = 0; col < GEMM_DIM; col++) {
            a_data[row * GEMM_DIM + col] =
                f32_bits((float)(row - col));
            b_data[row * GEMM_DIM + col] =
                f32_bits((float)(row + col - 5));
        }
    }
    for (row = 0; row < GEMM_DIM; row++) {
        for (col = 0; col < GEMM_DIM; col++) {
            float sum = 0.0f;

            for (k = 0; k < GEMM_DIM; k++)
                sum += (float)(row - k) * (float)(k + col - 5);
            expected[row * GEMM_DIM + col] = f32_bits(sum);
        }
    }

    if (check(gpgpuMalloc(dev, n * sizeof(*kernel), &code),
              "分配 gemm kernel") ||
        check(gpgpuMalloc(dev, sizeof(args), &arg_bo),
              "分配 gemm args") ||
        check(gpgpuMalloc(dev, sizeof(a_data), &a), "分配 gemm A") ||
        check(gpgpuMalloc(dev, sizeof(b_data), &b), "分配 gemm B") ||
        check(gpgpuMalloc(dev, sizeof(output), &c), "分配 gemm C"))
        goto out_free;

    if (upload_wait(dev, code, kernel, n * sizeof(*kernel)) ||
        upload_wait(dev, arg_bo, args, sizeof(args)) ||
        upload_wait(dev, a, a_data, sizeof(a_data)) ||
        upload_wait(dev, b, b_data, sizeof(b_data)))
        goto out_free;

    launch = (gpgpu_launch_info) {
        .kernel = code,
        .args = arg_bo,
        .args_size = sizeof(args),
        .grid = { GEMM_DIM, 1, 1 },
        .block = { GEMM_DIM, 1, 1 },
        .address_arg_mask = 0x07,
        .arg_bindings = {
            [0] = { a, 0 },
            [1] = { b, 0 },
            [2] = { c, 0 },
        },
    };

    if (launch_wait(dev, &launch) ||
        download_wait(dev, output, c, sizeof(output)))
        goto out_free;

    for (row = 0; row < 64; row++) {
        if (output[row] != expected[row]) {
            fprintf(stderr, "GEMM[%u] 不匹配\n", row);
            goto out_free;
        }
    }

    ret = 0;
out_free:
    gpgpuFree(c);
    gpgpuFree(b);
    gpgpuFree(a);
    gpgpuFree(arg_bo);
    gpgpuFree(code);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* accel 分支：两个 host 线程并发 launch                                      */
/* ------------------------------------------------------------------------- */

#ifndef GPGPU_RUNTIME_LEGACY

struct launch_thread {
    gpgpu_device *dev;
    gpgpu_launch_info info;
    gpgpu_job job;
    gpgpu_status status;
};

/* pthread 入口：只调用 launch，把状态留给主线程检查。 */
static void *launch_thread_main(void *p)
{
    struct launch_thread *t = p;

    t->status = gpgpuLaunchKernel(t->dev, &t->info, &t->job);
    return NULL;
}

/*
 * 两个 host 线程共用 device、kernel 和原始 args，但把输出地址绑定到
 * 不同的 BO；随后一次 DeviceSynchronize 收尾所有 D2H，状态仍可逆序 Wait。
 * 这不是在承诺两个 kernel 一定并行执行。
 */
static int run_concurrent(gpgpu_device *dev)
{
    uint32_t code[] = {
        rv_i(0x03, 5, 2, 10, 0),   /* lw t0, 0(a0) */
        rv_i(0x03, 6, 2, 10, 8),   /* lw t1, 8(a0) */
        rv_s(0x23, 2, 5, 6, 0),    /* sw t1, 0(t0) */
        RV_EBREAK,
    };
    uint64_t args[8] = { 0, 0x12345678 };
    uint64_t args_after[8];
    uint32_t values[2] = { 0 };
    gpgpu_buffer *kernel = NULL, *arg = NULL;
    gpgpu_buffer *out[2] = { NULL, NULL };
    struct launch_thread tasks[2] = { 0 };
    pthread_t threads[2];
    gpgpu_job copies[3];
    unsigned int started = 0;
    unsigned int i;
    int j;
    int ret = -1;

    if (check(gpgpuMalloc(dev, sizeof(code), &kernel), "并发 kernel") ||
        check(gpgpuMalloc(dev, sizeof(args), &arg), "共享 args") ||
        upload_wait(dev, kernel, code, sizeof(code)) ||
        upload_wait(dev, arg, args, sizeof(args)))
        goto done;

    /* 每个线程使用同一份 code/args，只替换 arg_bindings[0] 的输出 BO。 */
    for (i = 0; i < 2; i++) {
        if (check(gpgpuMalloc(dev, 4, &out[i]), "并发输出"))
            goto join;

        tasks[i].dev = dev;
        tasks[i].info = (gpgpu_launch_info) {
            .kernel = kernel,
            .args = arg,
            .args_size = 64,
            .grid = { 1, 1, 1 },
            .block = { 1, 1, 1 },
            .address_arg_mask = 1,
        };
        tasks[i].info.arg_bindings[0].buffer = out[i];

        if (pthread_create(&threads[i], NULL, launch_thread_main, &tasks[i]))
            goto join;
        started++;
    }

join:
    for (i = 0; i < started; i++)
        pthread_join(threads[i], NULL);
    if (started != 2)
        goto done;

    /* 两个 D2H 和一次原始参数读回都排入同一提交链。 */
    for (i = 0; i < 2; i++) {
        if (check(tasks[i].status, "并发 launch") ||
            check(gpgpuMemcpyD2H(&values[i], out[i], 0, 4, &copies[i]),
                  "排队 D2H"))
            goto done;
    }
    if (check(gpgpuMemcpyD2H(args_after, arg, 0,
                             sizeof(args_after), &copies[2]),
              "读回原始参数") ||
        check(gpgpuDeviceSynchronize(dev), "全部 D2H CPU 收尾"))
        goto done;

    if (values[0] != args[1] || values[1] != args[1] ||
        memcmp(args, args_after, sizeof(args))) {
        fprintf(stderr, "独立 args 或 D2H 收尾失败\n");
        goto done;
    }

    /* Synchronize 只收尾，不消费状态；之后仍可逆序 Wait。 */
    for (j = 2; j >= 0; j--) {
        if (check(gpgpuWait(dev, copies[j], UINT64_MAX), "收取 D2H"))
            goto done;
    }
    for (j = 1; j >= 0; j--) {
        if (check(gpgpuWait(dev, tasks[j].job, UINT64_MAX),
                  "收取 launch"))
            goto done;
    }

    ret = 0;
done:
    gpgpuFree(out[0]);
    gpgpuFree(out[1]);
    gpgpuFree(arg);
    gpgpuFree(kernel);
    return ret;
}

#endif /* GPGPU_RUNTIME_LEGACY */

/* ------------------------------------------------------------------------- */
/* legacy 分支：timeout 和 reset 恢复                                        */
/* ------------------------------------------------------------------------- */

#ifdef GPGPU_RUNTIME_LEGACY

/*
 * 上传 jal x0, 0 自循环，把 max_cycles 设成 64 触发设备超时；
 * 等待 TIMEOUT 后请求 reset，并确认设备仍可接受后续提交。
 */
static int run_timeout_reset(gpgpu_device *dev)
{
    uint32_t loop = 0x0000006fU; /* jal x0, 0 */
    uint64_t args[8] = { 0 };
    gpgpu_buffer *code = NULL, *arg_bo = NULL;
    gpgpu_launch_info launch = { 0 };
    gpgpu_job job;
    gpgpu_status status;
    int ret = -1;

    if (check(gpgpuMalloc(dev, sizeof(loop), &code),
              "分配 timeout kernel") ||
        check(gpgpuMalloc(dev, sizeof(args), &arg_bo),
              "分配 timeout args") ||
        upload_wait(dev, code, &loop, sizeof(loop)) ||
        upload_wait(dev, arg_bo, args, sizeof(args)))
        goto out;

    launch = (gpgpu_launch_info) {
        .kernel = code,
        .args = arg_bo,
        .args_size = sizeof(args),
        .grid = { 1, 1, 1 },
        .block = { 1, 1, 1 },
        .max_cycles = 64,
    };

    if (check(gpgpuLaunchKernel(dev, &launch, &job),
              "提交 timeout kernel"))
        goto out;

    status = gpgpuWait(dev, job, UINT64_MAX);
    if (status != GPGPU_STATUS_TIMEOUT) {
        fprintf(stderr, "timeout job 返回 %s，不是 TIMEOUT\n",
                gpgpuStatusString(status));
        goto out;
    }

    /* error IRQ 会触发自动恢复；这里再请求一次 reset，验证接口可重复调用。 */
    if (check(gpgpuReset(dev), "等待自动 reset 或执行受控 reset"))
        goto out;

    ret = 0;
out:
    gpgpuFree(arg_bo);
    gpgpuFree(code);
    return ret;
}

#endif /* GPGPU_RUNTIME_LEGACY */

/* ------------------------------------------------------------------------- */
/* 计时和 main                                                               */
/* ------------------------------------------------------------------------- */

/* 返回指定时钟的纳秒值；clock_gettime 失败属于环境错误，直接 abort。 */
static uint64_t bench_ns(clockid_t clock)
{
    struct timespec t;

    if (clock_gettime(clock, &t))
        abort();

    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}

/*
 * 普通模式：乱序等待 → vector-add → ReLU → GEMM →（legacy 再跑 timeout/reset）。
 * --bench 模式：三个算子各预热 3 次、采样 21 次，输出 OPBENCH 行。
 */
int main(int argc, char **argv)
{
    gpgpu_device *dev = NULL;
    int ret = EXIT_FAILURE;

    if (check(gpgpuOpen(&dev), "gpgpuOpen"))
        return EXIT_FAILURE;

    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        int (*ops[])(gpgpu_device *) = {
            run_vector_add,
            run_relu,
            run_gemm,
        };
        const char *names[] = { "vector97", "relu67", "gemm8" };
        unsigned int op;
        int sample;

        /*
         * 计时包含分配、上传、launch、等待、下载、CPU reference 和释放，
         * 不是纯 kernel 时延，不能直接和真实 GPU 的设备计时器比较。
         */
        for (op = 0; op < 3; op++) {
            for (sample = -3; sample < 21; sample++) {
                uint64_t start = bench_ns(CLOCK_MONOTONIC);
                uint64_t cpu = bench_ns(CLOCK_PROCESS_CPUTIME_ID);

                if (ops[op](dev))
                    goto out;

                cpu = bench_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;
                if (sample >= 0) {
                    printf("OPBENCH,%s,%d,%llu,%llu\n", names[op], sample,
                           (unsigned long long)(bench_ns(CLOCK_MONOTONIC) -
                                                start),
                           (unsigned long long)cpu);
                }
            }
        }

        ret = EXIT_SUCCESS;
        goto out;
    }

    if (run_reverse_wait(dev) ||
        run_vector_add(dev) ||
        run_relu(dev) ||
        run_gemm(dev))
        goto out;

#ifdef GPGPU_RUNTIME_LEGACY
    /* timeout/reset 后再次运行 vector-add，确认设备不是一次性失效。 */
    if (run_timeout_reset(dev) || run_vector_add(dev))
        goto out;
    puts("阶段 2D UMD smoke 通过：乱序 wait、vector-add、ReLU、GEMM、"
         "timeout/reset 与恢复提交");
#else
    if (run_concurrent(dev))
        goto out;
    puts("阶段 3E accel smoke 通过：乱序 wait、vector-add 97、"
         "ReLU 67、8x8 GEMM");
#endif

    ret = EXIT_SUCCESS;
out:
    gpgpuClose(dev);
    return ret;
}

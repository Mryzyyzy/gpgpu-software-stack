/* SPDX-License-Identifier: MIT */
/* A[M,K]、B[K,N]、C[M,N]连续行主序，M/N/K在slot3/4/5。
 * GEMV复用本体但schema要求N=1。一个线程按row/column/K串行归约，
 * fmul再fadd均RNE，明确不融合，以便与fast的SoftFloat逐位比较。
 * 无递归/调用/栈；5A-3首先验证执行/恢复，分块矩阵优化留到5A-6。 */
.option norvc
.option norelax
.text
.globl _start
_start:
    lw s0, 0(a0)
    lw s1, 8(a0)
    lw s2, 16(a0)
    lw s3, 24(a0)
    lw s4, 32(a0)
    lw s5, 40(a0)
    li t0, 0
1:
    li t1, 0
2:
    mul t2, t0, s5
    slli t2, t2, 2
    add t2, s0, t2
    slli t3, t1, 2
    add t3, s1, t3
    li t4, 0
    fmv.w.x ft2, zero
3:
    flw ft0, 0(t2)
    flw ft1, 0(t3)
    fmul.s ft0, ft0, ft1, rne
    fadd.s ft2, ft2, ft0, rne
    addi t2, t2, 4
    slli t5, s4, 2
    add t3, t3, t5
    addi t4, t4, 1
    bltu t4, s5, 3b
    fsw ft2, 0(s2)
    addi s2, s2, 4
    addi t1, t1, 1
    bltu t1, s4, 2b
    addi t0, t0, 1
    bltu t0, s3, 1b
    ebreak

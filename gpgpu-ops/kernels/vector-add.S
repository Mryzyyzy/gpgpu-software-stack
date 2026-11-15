/* SPDX-License-Identifier: MIT */
/* 单线程参考包：a0指向八槽参数，A/B/C/n，剩余槽为零。
 * 只使用RV32IMF、不用栈。每个输出只写一次；设备fast必须遵守同一语义。 */
.option norvc
.option norelax
.text
.globl _start
_start:
    lw t0, 0(a0)
    lw t1, 8(a0)
    lw t2, 16(a0)
    lw t3, 24(a0)
1:
    flw ft0, 0(t0)
    flw ft1, 0(t1)
    fadd.s ft0, ft0, ft1, rne
    fsw ft0, 0(t2)
    addi t0, t0, 4
    addi t1, t1, 4
    addi t2, t2, 4
    addi t3, t3, -1
    bnez t3, 1b
    ebreak

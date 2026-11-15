/* SPDX-License-Identifier: MIT */
/* 单线程调用栈由参数显式提供，包不借用宿主栈地址。 */
.option norvc
.option norelax
.section .text.entry,"ax"
.globl _start
_start:
    lw sp, 16(a0)
    li t0, 4096
    add sp, sp, t0
    call math_main
    ebreak

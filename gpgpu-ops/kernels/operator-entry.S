/* SPDX-License-Identifier: MIT */
/* 新算子的统一RV32入口。slot7是独立guest栈顶，向下最多4KiB；
 * 指针由runtime重定位，不借用宿主C栈。包头的jal先跳到这里。 */
.option norvc
.option norelax
.section .text.entry,"ax"
.globl _start
_start:
    lw sp, 56(a0)
    call operator_main
    ebreak

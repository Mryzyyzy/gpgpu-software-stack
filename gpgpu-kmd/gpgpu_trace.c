// SPDX-License-Identifier: GPL-2.0-only
/* 在且仅在这个编译单元生成 gpgpu_trace.h 的 tracepoint 定义。 */
/*
 * gpgpu_trace.c - tracepoint 的唯一定义单元。
 * CREATE_TRACE_POINTS 让 <trace/define_trace.h> 在这里生成事件实体和
 * trace_gpgpu_*() 函数；其他编译单元只包含头文件，拿到声明而不会重复定义。
 */
#define CREATE_TRACE_POINTS
#include "gpgpu_trace.h"

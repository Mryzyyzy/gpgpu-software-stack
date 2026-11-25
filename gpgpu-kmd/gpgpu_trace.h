/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 阶段 2 的低开销追踪点。
 *
 * 这些事件只记录已经发生的边界，不改变提交、DMA 或 reset 的控制流。可用
 * trace-cmd、perf 或 tracefs 的 events/gpgpu 目录观察它们。
 *
 * 机制说明：
 *   TRACE_EVENT() 会生成 trace_gpgpu_xxx() 调用函数和 ftrace 记录逻辑；
 *   TP_PROTO/TP_ARGS 声明参数，TP_STRUCT__entry/TP_fast_assign 定义记录字段，
 *   TP_printk 定义读 trace 时的文本格式。
 *   gpgpu_trace.c 定义 CREATE_TRACE_POINTS 后包含本文件，负责生成唯一一份事件实体；
 *   TRACE_HEADER_MULTI_READ 允许该头被内核构建系统重复包含。
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM gpgpu

#if !defined(_TRACE_GPGPU_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_GPGPU_H

#include <linux/tracepoint.h>

/* gpgpu_submit - 一个 job 写完 doorbell 后记录：job ID、首尾 seqno、描述符数。 */
TRACE_EVENT(gpgpu_submit,
	TP_PROTO(u64 job_id, u64 first_seqno, u64 terminal_seqno, u32 descriptors),
	TP_ARGS(job_id, first_seqno, terminal_seqno, descriptors),
	TP_STRUCT__entry(
		__field(u64, job_id)
		__field(u64, first_seqno)
		__field(u64, terminal_seqno)
		__field(u32, descriptors)
	),
	TP_fast_assign(
		__entry->job_id = job_id;
		__entry->first_seqno = first_seqno;
		__entry->terminal_seqno = terminal_seqno;
		__entry->descriptors = descriptors;
	),
	TP_printk("job=%llu first=%llu terminal=%llu desc=%u",
		  __entry->job_id, __entry->first_seqno, __entry->terminal_seqno,
		  __entry->descriptors)
);

/* gpgpu_complete - job 进入终态时记录：状态和从发布到收尾的延迟。 */
TRACE_EVENT(gpgpu_complete,
	TP_PROTO(u64 job_id, s32 status, u64 latency_ns),
	TP_ARGS(job_id, status, latency_ns),
	TP_STRUCT__entry(
		__field(u64, job_id)
		__field(s32, status)
		__field(u64, latency_ns)
	),
	TP_fast_assign(
		__entry->job_id = job_id;
		__entry->status = status;
		__entry->latency_ns = latency_ns;
	),
	TP_printk("job=%llu status=%d latency_ns=%llu", __entry->job_id,
		  __entry->status, __entry->latency_ns)
);

/* gpgpu_dma_map - DMA 提交后记录字节数、固定页数、DMA 段数和生成的描述符数。 */
TRACE_EVENT(gpgpu_dma_map,
	TP_PROTO(u64 bytes, u32 pages, u32 mapped_segments, u32 descriptors),
	TP_ARGS(bytes, pages, mapped_segments, descriptors),
	TP_STRUCT__entry(
		__field(u64, bytes)
		__field(u32, pages)
		__field(u32, mapped_segments)
		__field(u32, descriptors)
	),
	TP_fast_assign(
		__entry->bytes = bytes;
		__entry->pages = pages;
		__entry->mapped_segments = mapped_segments;
		__entry->descriptors = descriptors;
	),
	TP_printk("bytes=%llu pages=%u sg=%u desc=%u", __entry->bytes,
		  __entry->pages, __entry->mapped_segments, __entry->descriptors)
);

/* gpgpu_reset - 一轮设备复位结束后记录原因和新的 generation。 */
TRACE_EVENT(gpgpu_reset,
	TP_PROTO(s32 reason, u64 generation),
	TP_ARGS(reason, generation),
	TP_STRUCT__entry(
		__field(s32, reason)
		__field(u64, generation)
	),
	TP_fast_assign(
		__entry->reason = reason;
		__entry->generation = generation;
	),
	TP_printk("reason=%d generation=%llu", __entry->reason,
		  __entry->generation)
);

#endif /* _TRACE_GPGPU_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE gpgpu_trace

#include <trace/define_trace.h>

/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 阶段 2 的低开销追踪点。
 *
 * 这些事件只记录已经发生的边界，不改变提交、DMA 或 reset 的控制流。可用
 * trace-cmd、perf 或 tracefs 的 events/gpgpu 目录观察它们。
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM gpgpu

#if !defined(_TRACE_GPGPU_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_GPGPU_H

#include <linux/tracepoint.h>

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

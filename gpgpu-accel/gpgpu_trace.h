/* SPDX-License-Identifier: GPL-2.0-only */
/* 只追踪边界事实，不打印DMA地址/页表根；通过tracefs按需开启，默认无日志洪泛。 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM gpgpu_accel
#if !defined(_TRACE_GPGPU_ACCEL_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_GPGPU_ACCEL_H
#include <linux/tracepoint.h>
TRACE_EVENT(gpgpu_accel_event,
    TP_PROTO(u32 device, u32 phase, u64 context, u64 epoch, u64 seqno, u64 gpuva, s32 status, u64 ns),
    TP_ARGS(device, phase, context, epoch, seqno, gpuva, status, ns),
    TP_STRUCT__entry(__field(u32, device) __field(u32, phase) __field(u64, context)
        __field(u64, epoch) __field(u64, seqno) __field(u64, gpuva)
        __field(s32, status) __field(u64, ns)),
    TP_fast_assign(__entry->device=device; __entry->phase=phase; __entry->context=context;
        __entry->epoch=epoch; __entry->seqno=seqno; __entry->gpuva=gpuva;
        __entry->status=status; __entry->ns=ns;),
    TP_printk("devfn=%x phase=%u ctx=%llu epoch=%llu seq=%llu gpuva=%llx status=%d ns=%llu",
        __entry->device, __entry->phase, __entry->context, __entry->epoch,
        __entry->seqno, __entry->gpuva, __entry->status, __entry->ns)
);
#endif
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE gpgpu_trace
#include <trace/define_trace.h>

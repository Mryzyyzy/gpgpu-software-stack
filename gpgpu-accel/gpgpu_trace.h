/* SPDX-License-Identifier: GPL-2.0-only */
/* 本文件定义gpgpu_accel的两个trace事件：任务边界与内存边界。
 * tracepoint在调用点拷贝数值，不持驱动锁、不延长对象生命周期。
 * 只追踪边界事实，不打印DMA地址/页表根；通过tracefs按需开启，默认无日志洪泛。 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM gpgpu_accel
#if !defined(_TRACE_GPGPU_ACCEL_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_GPGPU_ACCEL_H
#include <linux/tracepoint.h>
/* phase：1发布、2运行、3硬件完成、4回收、5reset；以device/context/epoch/
 * seqno关联，不能只把相邻两行当同一job。依赖失败可能没有run/complete事件。
 * status为0或负errno，ns只在调用点有明确时长含义时填写。 */
TRACE_EVENT(gpgpu_accel_event,
    TP_PROTO(u32 device, u32 phase, u64 context, u64 epoch, u64 seqno, u64 gpuva,
             s32 status, u64 ns),
    TP_ARGS(device, phase, context, epoch, seqno, gpuva, status, ns),
    TP_STRUCT__entry(
        __field(u32, device)
        __field(u32, phase)
        __field(u64, context)
        __field(u64, epoch)
        __field(u64, seqno)
        __field(u64, gpuva)
        __field(s32, status)
        __field(u64, ns)
    ),
    TP_fast_assign(
        __entry->device = device;
        __entry->phase = phase;
        __entry->context = context;
        __entry->epoch = epoch;
        __entry->seqno = seqno;
        __entry->gpuva = gpuva;
        __entry->status = status;
        __entry->ns = ns;
    ),
    TP_printk("devfn=%x phase=%u ctx=%llu epoch=%llu seq=%llu gpuva=%llx status=%d ns=%llu",
        __entry->device, __entry->phase, __entry->context, __entry->epoch,
        __entry->seqno, __entry->gpuva, __entry->status, __entry->ns)
);
/* 内存边界事件独立于旧任务事件，旧trace消费者不必修改原型。
 * ctx为逻辑file context，epoch为reset epoch；gen在普通租期事件是注册代次，
 * MIGRATE中是PRIVATE槽代次。CPU独立迁移没有GPU job，ctx/seq/token明确为0。
 * 只记录授权VA和身份，不打印PFN、DMA地址或页表根。tracefs默认关闭。 */
/* 以下宏是gpgpu_accel_memory的phase取值，标识内存生命周期阶段。 */
#define GPGPU_TRACE_MEM_FAULT   1U
#define GPGPU_TRACE_MEM_INSTALL 2U
#define GPGPU_TRACE_MEM_REVOKE  3U
#define GPGPU_TRACE_MEM_RELEASE 4U
#define GPGPU_TRACE_MEM_RESUME  5U
#define GPGPU_TRACE_MEM_MIGRATE 6U
#define GPGPU_TRACE_MEM_STOP    7U
#define GPGPU_TRACE_MEM_UNMAP   8U
TRACE_EVENT(gpgpu_accel_memory,
    TP_PROTO(u32 device, u32 phase, u64 context, u64 epoch, u64 seqno, u64 token,
             u64 generation, u64 gpuva, s32 status),
    TP_ARGS(device, phase, context, epoch, seqno, token, generation, gpuva, status),
    TP_STRUCT__entry(
        __field(u32, device)
        __field(u32, phase)
        __field(u64, context)
        __field(u64, epoch)
        __field(u64, seqno)
        __field(u64, token)
        __field(u64, generation)
        __field(u64, gpuva)
        __field(s32, status)
    ),
    TP_fast_assign(
        __entry->device = device;
        __entry->phase = phase;
        __entry->context = context;
        __entry->epoch = epoch;
        __entry->seqno = seqno;
        __entry->token = token;
        __entry->generation = generation;
        __entry->gpuva = gpuva;
        __entry->status = status;
    ),
    TP_printk(
        "devfn=%x phase=%u ctx=%llu epoch=%llu seq=%llu token=%llu gen=%llu gpuva=%llx status=%d",
        __entry->device, __entry->phase, __entry->context, __entry->epoch,
        __entry->seqno, __entry->token, __entry->generation, __entry->gpuva,
        __entry->status)
);

#endif
/* 让define_trace.h按TRACE_INCLUDE_FILE重新包含本文件。 */
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE gpgpu_trace
#include <trace/define_trace.h>

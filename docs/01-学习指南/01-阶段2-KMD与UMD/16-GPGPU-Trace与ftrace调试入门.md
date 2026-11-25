# GPGPU Trace 与 ftrace 调试入门

[学习指南目录](README.md) · [阶段 2 KMD 调用树](13-阶段2-KMD架构与函数调用详解.md)

**`gpgpu_trace.h` 定义驱动要记录的事件，ftrace 的事件追踪功能负责采集这些事件，tracefs 提供开关和查看入口。** 你敲的 `echo 1 > .../events/gpgpu/enable` 就是在使用 Linux 的 ftrace 事件追踪。即使 `current_tracer` 显示 `nop`，也能收到已经启用的 GPGPU 事件。 [Linux 事件追踪文档](https://docs.kernel.org/trace/events.html)

本文以阶段 2 的 `gpgpu-kmd` 为例。Guest 用的是 `/gpgpu.ko` 和 `/dev/gpgpu0`，事件组名为 `gpgpu`。后续 DRM/accel 驱动有自己的 `gpgpu_accel` 事件组。 [阶段 2 事件定义](../../../gpgpu-kmd/gpgpu_trace.h) · [accel 事件定义](../../../gpgpu-accel/gpgpu_trace.h)

## 目录

1. [这些名词各是什么意思](#1-这些名词各是什么意思)
2. [驱动怎么定义并接入事件](#2-驱动怎么定义并接入事件)
3. [四个事件分别在哪里触发](#3-四个事件分别在哪里触发)
4. [在 Guest 里抓一笔 DMA](#4-在-guest-里抓一笔-dma)
5. [用事件定位超时和复位](#5-用事件定位超时和复位)
6. [什么时候用函数追踪](#6-什么时候用函数追踪)

## 1. 这些名词各是什么意思

| 名词 | 在这个项目里的用法 |
| --- | --- |
| **tracepoint** | 驱动埋在代码里的钩子。例如敲完 doorbell 后调用 `trace_gpgpu_submit()`，给感兴趣的内核回调一个观察机会。 |
| **trace event** | 钩子的记录规则。例如 `gpgpu:gpgpu_submit` 定义哪些值要保存、保存成什么类型、读取时怎么显示。 |
| **ftrace** | Linux 内核的追踪设施。这里用它的事件追踪。它还提供 `function` 和 `function_graph` 等函数追踪器，具体取决于内核配置。 |
| **tracefs** | ftrace 的虚拟文件系统入口。用 `echo` 修改事件开关，用 `cat` 读追踪数据。通常挂在 `/sys/kernel/tracing`，老脚本也会走 `/sys/kernel/debug/tracing`。 |
| **`trace-cmd`** | 可选的用户态命令行工具。它可以通过内核追踪接口启用事件、采集数据、生成报告。Buildroot 有 `sh` 和 `cat` 就能做本文的基本实验。 |
| **debugfs** | 用 `cat /sys/kernel/debug/gpgpu0/stats` 时，KMD 当场生成计数快照。要查某笔任务什么时候提交和完成，去 tracefs 读事件记录。 |

两边都用到了「ring buffer」这个概念。**GPGPU 命令 ring** 装设备即将执行的 DMA、COMPUTE、FENCE 描述符。**ftrace 缓冲区**装 CPU 侧按时间记下来的追踪事件。下面清空 `$T/trace` 只会丢掉旧追踪记录。

## 2. 驱动怎么定义并接入事件

### 编译时生成调用函数和记录逻辑

以 `TRACE_EVENT(gpgpu_submit, ...)` 为例，阅读顺序如下。

| 源码 | 作用 |
| --- | --- |
| `#define TRACE_SYSTEM gpgpu` | 设置事件分组。因此事件的完整名字写作 `gpgpu:gpgpu_submit`，虚拟文件路径是 `events/gpgpu/gpgpu_submit/`。 |
| `TRACE_EVENT(gpgpu_submit, ...)` | 声明这个事件。内核宏会生成供驱动调用的 `trace_gpgpu_submit()`，以及追踪核心使用的记录和输出逻辑。 |
| `TP_PROTO(u64 job_id, ...)` | 描述调用参数的类型和次序。 |
| `TP_ARGS(job_id, ...)` | 将这些参数按原顺序传进宏生成的代码。 |
| `TP_STRUCT__entry(__field(u64, job_id), ...)` | 描述每条记录里存哪些字段以及各字段的类型。 |
| `TP_fast_assign(__entry->job_id = job_id; ...)` | 事件触发后，把函数实参填到当前记录里。 |
| `TP_printk("job=%llu ...", ...)` | 定义事件的文本显示格式。例如记录字段叫 `job_id`，输出中显示成 `job=1`。内核先写结构化数据，读 `trace` 时才格式化文本。 |

`gpgpu_trace.c` 先定义 `CREATE_TRACE_POINTS`，再包含 `gpgpu_trace.h`。头文件末尾的 `<trace/define_trace.h>` 会借助 `TRACE_INCLUDE_PATH`、`TRACE_INCLUDE_FILE` 和 `TRACE_HEADER_MULTI_READ` 重新展开头文件，生成事件实体和记录代码。整个模块只有这个编译单元定义 `CREATE_TRACE_POINTS`。Kbuild 的 `ccflags-y += -I$(src)` 让这次重新包含能找到模块自己的头文件，最后 `gpgpu_trace.o` 链接进 `gpgpu.ko`。所以你在驱动目录里搜得到 `trace_gpgpu_submit(...)` 的调用，也能找到 `TRACE_EVENT(gpgpu_submit, ...)`，函数体在内核宏展开后才出现。 [事件头文件](../../../gpgpu-kmd/gpgpu_trace.h) · [生成事件的编译单元](../../../gpgpu-kmd/gpgpu_trace.c) · [模块构建规则](../../../gpgpu-kmd/Makefile)

### 运行时由 ftrace 注册记录回调

```text
insmod /gpgpu.ko
└─ Linux 追踪核心发现模块事件 → tracefs 下出现 events/gpgpu/

echo 1 > events/gpgpu/gpgpu_submit/enable
└─ 追踪核心向该 tracepoint 注册记录回调

驱动调用 trace_gpgpu_submit(job_id, first_seqno, terminal_seqno, descriptors)
└─ tracepoint 检查开关并调用已注册的回调
   ├─ trace_event_buffer_reserve() 为本次记录预留缓冲区空间
   ├─ TP_fast_assign 把数据填到 entry
   └─ trace_event_buffer_commit() 提交记录

cat trace
└─ 追踪核心读取记录，按 TP_printk 的格式输出
```

这条链路由内核宏和追踪核心接好。源码位置可以沿 Linux 的 `include/linux/tracepoint.h` → `include/trace/define_trace.h` → `include/trace/trace_events.h` → `kernel/trace/trace_events.c` 读。最后一个文件里的 `trace_event_reg()` 在启用事件时调用 `tracepoint_probe_register()`。驱动一般只定义事件并调用 `trace_事件名()`。未注册观察者时，tracepoint 通过静态分支快速跳过回调。若实参本身需要额外计算，可以用生成的 `trace_事件名_enabled()` 保护这段计算。

## 3. 四个事件分别在哪里触发

| 驱动调用 | 触发位置 | 读输出时怎么看 |
| --- | --- | --- |
| `trace_gpgpu_submit(job_id, first_seqno, terminal_seqno, descriptors)` | `gpgpu_queue_submit_dma_job()` 和 `gpgpu_queue_submit_compute_job()` 写完 BAR4 doorbell 后。 | `first` 和 `terminal` 是这个 job 的首尾描述符序号。此版本的 DMA job 通常是若干 DMA 描述符加 1 条 FENCE，COMPUTE job 是 1 条 COMPUTE 描述符。 [提交源码](../../../gpgpu-kmd/gpgpu_queue.c#L448) |
| `trace_gpgpu_dma_map(bytes, pages, mapped_segments, descriptors)` | `gpgpu_dma_submit()` 在映射成功且队列发布成功后。 | `pages` 是固定的用户页数量，`sg` 是 DMA API 映射后的段数，`desc` 是驱动进一步合并相邻 DMA 地址后生成的 DMA 命令数，表尾 FENCE 另算。因为代码先发布队列再打这条事件，所以 **trace 上常看到 submit 在 dma_map 前面**。实际 DMA 映射在发布之前就完成了。 [DMA 提交源码](../../../gpgpu-kmd/gpgpu_dma.c#L188) |
| `trace_gpgpu_complete(job_id, status, latency_ns)` | `gpgpu_job_complete()` 成功收尾，或 `gpgpu_abort_all_jobs()` 把在途任务记为失败。 | `status=0` 成功，负值是 Linux errno。`latency_ns` 从驱动准备敲 doorbell 前计时，到驱动处理终态且释放本次 DMA 等资源后取差，包含 Guest 和设备侧等待。 [完成源码](../../../gpgpu-kmd/gpgpu_dma.c#L325) |
| `trace_gpgpu_reset(reason, generation)` | `gpgpu_finish_reset()` 处理完本轮设备级复位。 | `reason` 是本轮复位原因，`generation` 只在队列成功重建后递增。复位后描述符序号从 1 重新起步。 [复位源码](../../../gpgpu-kmd/gpgpu_drv.c#L106) |

`job_id` 是每次打开设备的 fd 私有编号，回收后可复用。`gpgpu_complete` 也可能打印在 IRQ 线程或复位工作线程名下。第一轮实验只跑一个测试进程，用事件时间和命令序号辅助关联。 [任务编号分配](../../../gpgpu-kmd/gpgpu_dma.c#L73) · [IRQ 线程入口](../../../gpgpu-kmd/gpgpu_irq.c#L41)

## 4. 在 Guest 里抓一笔 DMA

在 **QEMU 内的 Buildroot 串口，以 root 登录后**执行。根盘里的测试程序位于 `/`，所以用 `/gpgpu-terminal-test`，从 debugfs 目录也能启动。下面新建一个 trace 实例，用它自己的缓冲区和事件开关做实验。 [阶段 2 启动方法](../02-GPGPU环境版本与启动速查.md#阶段-012-的基础环境) · [单 DMA 测试](../../../gpgpu-kmd/tests/gpgpu-terminal-test.c#L55)

```sh
# 确保阶段 2 设备节点已经出现。已加载模块时跳过 insmod。
[ -c /dev/gpgpu0 ] || insmod /gpgpu.ko

# 测试程序会自己读取 debugfs 计数，先把 debugfs 挂好。
# grep 在 /proc/mounts 找到现有挂载时，跳过后面的 mount。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug

# tracefs 提供事件开关和追踪记录。已经挂载时直接复用。
grep -qs ' /sys/kernel/tracing tracefs ' /proc/mounts ||
    mount -t tracefs none /sys/kernel/tracing

# 在 tracefs 的 instances/ 下 mkdir 会创建一个独立的追踪实例。
# 如果上一次实验已经创建了它，继续使用同一个即可。
T=/sys/kernel/tracing/instances/gpgpu-stage2
[ -d "$T" ] || mkdir "$T"

# 暂停记录并清空这个实例的历史。选 global 时钟方便跨 CPU 对照事件。
echo 0 > "$T/tracing_on"
: > "$T/trace"
echo global > "$T/trace_clock"

# 看事件目录，用 format 对照源码里的字段名和打印格式。
ls "$T/events/gpgpu"
cat "$T/events/gpgpu/gpgpu_submit/format"

# 1 个事件单独开，用 events/gpgpu/事件名/enable。
# 这里开启整个 gpgpu 分组，然后启动追踪缓冲区的写入。
echo 1 > "$T/events/gpgpu/enable"
echo 1 > "$T/tracing_on"

# 绝对路径可以从任意目录运行。这个程序做一笔 4096 字节的 H2D DMA。
/gpgpu-terminal-test

# 停止记录，关闭事件开关。读 trace 可以重复查看同一批记录。
echo 0 > "$T/tracing_on"
echo 0 > "$T/events/gpgpu/enable"
cat "$T/trace"
```

一次实测输出如下。左边是任务名、CPU 号和时间戳，右边是事件名和字段。

```text
# tracer: nop
gpgpu-terminal--135 [000] ..... 4.339102: gpgpu_submit: job=1 first=4 terminal=6 desc=3
irq/29-gpgpu-dm-126 [000] ..... 4.342199: gpgpu_complete: job=1 status=0 latency_ns=4122222
gpgpu-terminal--135 [000] ..... 4.342829: gpgpu_dma_map: bytes=4096 pages=0 sg=2 desc=2
```

同一个 `job=1` 已经成功完成，3 条描述符对应 2 条 DMA 命令和 1 条 FENCE。本例的 `/gpgpu-terminal-test` 还用 debugfs 验证了提交、完成、doorbell 和中断计数各增加 1。注意这里 `gpgpu_complete` 比 `gpgpu_dma_map` 先出现。QEMU 执行很快，Guest IRQ 线程已经归还 DMA 资源，释放函数把 `job->npages` 清成了 0，提交线程之后才读取该字段打点。所以这版 `dma_map` 的 `pages`、`sg` 只能辅助观察，尤其不能用 `pages=0` 判断驱动没有固定过用户页。 [DMA 资源释放](../../../gpgpu-kmd/gpgpu_dma.c#L22) · [DMA 打点位置](../../../gpgpu-kmd/gpgpu_dma.c#L188)

要实时看，用另一个 Guest 终端运行 `cat /sys/kernel/tracing/instances/gpgpu-stage2/trace_pipe`。它会阻塞等待更新，读过的记录会被消费。保存本轮结果时，通常先停止记录，再用 `cat "$T/trace" > /tmp/gpgpu-stage2.trace`。

## 5. 用事件定位超时和复位

继续用上一步的 `T` 和 trace 实例。阶段 2 的 `/gpgpu-smoke` 含超时和复位后重新提交的测试。下面用字段过滤器只保留失败的完成事件，同时保留提交和复位记录。

```sh
# 清空上轮记录，只选这次要观察的事件。
echo 0 > "$T/tracing_on"
: > "$T/trace"
echo 'status < 0' > "$T/events/gpgpu/gpgpu_complete/filter"
echo 1 > "$T/events/gpgpu/gpgpu_submit/enable"
echo 1 > "$T/events/gpgpu/gpgpu_complete/enable"
echo 1 > "$T/events/gpgpu/gpgpu_reset/enable"
echo 1 > "$T/tracing_on"

# 运行包含超时、复位和恢复后计算的测试。
/gpgpu-smoke

# 保存本轮快照，清除过滤器，下次便能看到成功的 complete。
echo 0 > "$T/tracing_on"
echo 0 > "$T/events/gpgpu/enable"
echo 0 > "$T/events/gpgpu/gpgpu_complete/filter"
cat "$T/trace" > /tmp/gpgpu-stage2-timeout.trace
grep -E 'gpgpu_complete:|gpgpu_reset:' /tmp/gpgpu-stage2-timeout.trace

# 交叉检查最近一次错误、复位次数和是否仍有任务未结束。
cat /sys/kernel/debug/gpgpu0/last_error
cat /sys/kernel/debug/gpgpu0/jobs
grep '^resets:' /sys/kernel/debug/gpgpu0/stats
```

从干净启动的 Guest 试跑，`gpgpu_complete` 给出 `status=-110`（`-ETIMEDOUT`），随后 `gpgpu_reset` 给出 `reason=-110 generation=1`。smoke 还会发一次显式 RESET 请求。如果自动复位已结束，该请求可能再做一次复位，实测会多出一条 `reason=-5 generation=2`，`last_error` 最后显示 `-5`。这时看前面的 `-110` 找超时原因，用无过滤的 `gpgpu_complete status=0` 或 smoke 的通过结果验证后续任务已恢复。 [smoke 的复位请求](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L737) · [RESET ioctl 实现](../../../gpgpu-kmd/gpgpu_drv.c#L415)

| 如果看到 | 可以这样排查 |
| --- | --- |
| 找不到 `events/gpgpu` | 用 `lspci -nnk -s 00:04.0` 确认当前绑的是 `gpgpu`，再用 `grep '^gpgpu:' /sys/kernel/tracing/available_events` 查已注册事件。运行 accel 时改查 `gpgpu_accel:`。 |
| 事件存在，缓冲区里没有内容 | 在跑测试前查 `tracing_on`、对应事件的 `enable` 和 `filter`，并确认开关和读取用了同一个 `$T`。 |
| 有 submit，等不到 complete | 看 debugfs 的 `ring` 和 `jobs`，再用 `grep gpgpu /proc/interrupts` 对照 MSI-X 计数，结合 `dmesg` 查队列错误。采集时间太短或缓冲区覆盖也会造成记录不完整。 |
| 过滤条件被拒绝 | 先读事件的 `format`。过滤用实际字段名，例如 `job_id == 1`，屏幕上打印的名称可以是 `job=1`。 |

## 6. 什么时候用函数追踪

想看「哪个 job 完成了、用了多久」时，开 `events/gpgpu/.../enable`。想看「某个内核函数是否被调用」时，可以选 `function` 追踪器，再用 `set_ftrace_filter` 筛选函数名。想看「`gpgpu_queue_submit_dma_job()` 内部调了哪些函数、每层做了多久」时，可以用 `function_graph`，它靠函数入口和返回的插桩生成调用树。支持该功能的内核可以在 tracefs 根目录的 `set_graph_function` 里指定调用树的根函数。

先查 Guest 支持哪些追踪器。本次阶段 2 实测只列出 `nop`，但前两轮 GPGPU 事件都成功采集到了。若以后换了内核，函数追踪可用时，再用下面两处文件检查能否追目标函数。

```sh
# 实例支持的 tracer。只有 nop 时，就用前面的事件追踪。
cat "$T/available_tracers"

# 开了动态函数追踪时，检查这个模块函数是否在可追踪列表中。
F=/sys/kernel/tracing/available_filter_functions
if [ -r "$F" ]; then
    grep -w gpgpu_queue_submit_dma_job "$F" || true
fi

# 实验结束后删除专用实例。如果还在读 trace_pipe，先按 Ctrl+C 退出。
rmdir "$T"
```

手工读 tracefs 就能完成这套实验。如果另装了 `trace-cmd`，同一事件组也可以用 `trace-cmd record -e 'gpgpu:*' /gpgpu-terminal-test` 采集，接着用 `trace-cmd report` 读结果。以上事件在 Guest 内核触发，能看到 KMD 给 QEMU 发 doorbell 和 Guest 收到完成后的两个边界。要跟 QEMU 设备内部执行，继续在宿主侧检查 QEMU 的设备模型。 [trace-cmd record 手册](https://trace-cmd.org/Documentation/trace-cmd/trace-cmd-record.1.html)

Linux 源码树里的 `Documentation/trace/tracepoints.rst`、`events.rst`、`ftrace.rst` 可以继续查宏、事件过滤表达式和 `function_graph` 的用法。 [Linux ftrace 文档](https://docs.kernel.org/trace/ftrace.html)

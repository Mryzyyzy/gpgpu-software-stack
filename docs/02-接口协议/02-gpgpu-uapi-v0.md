# GPGPU UAPI v0

[返回分类索引](README.md) · [返回文档总目录](../README.md)

本文写的是**阶段 2 应用如何调用 `/dev/gpgpu0`**。应用用 `ioctl(fd, 命令, &参数结构体)`
把请求交给 KMD。KMD 校验请求，再按设备 ABI 生成描述符、操作 ring 和寄存器。
阶段 3 起的 DRM/accel 驱动有独立的用户态接口。 [阶段 2 UAPI 头文件](../../gpgpu-kmd/include/uapi/linux/gpgpu.h) · [设备 ABI v1](01-gpgpu-abi-v1.md) · [DRM/accel UAPI](03-gpgpu-accel-uapi-v1.md)

- [先跟一笔上传](#1-先跟一笔上传)
- [接口速查与公共规则](#2-接口速查与公共规则)
- [查询设备与管理显存](#3-查询设备与管理显存)
- [提交搬运与计算](#4-提交搬运与计算)
- [等待、回收与复位](#5-等待回收与复位)
- [错误码与 Guest 验证](#6-错误码与-guest-验证)

## 1. 先跟一笔上传

假设应用要把 `src` 的 4096 字节上传到显存，然后释放缓冲区。
下方的函数和命令由应用调用，箭头右侧是应用拿到的结果。

```text
open("/dev/gpgpu0")                         → fd
  ├─ GET_INFO                               → 能力、显存大小、ring 容量
  ├─ BO_CREATE(bytes=4096)                  → handle、mmap_offset
  ├─ MEMCPY(H2D, handle, offset=0, src, 4096) → job_id
  ├─ WAIT(job_id)                           → 指定 job 的 status、terminal_seqno
  ├─ REAP                                   → 从完成队列取走一条记录
  ├─ BO_DESTROY(handle)                      → 注销这块 BO 的编号与映射凭据
  └─ close(fd)
```

| 名称 | 应用拿它做什么 | 例子 |
| --- | --- | --- |
| `fd` | 指定这次打开的设备文件 | 传给 `ioctl()`、`mmap()` 和 `poll()` |
| `handle` | 标识显存里的一个缓冲对象（BO） | `MEMCPY` 用它找显存中的源或目标 |
| `mmap_offset` | 让驱动在 `mmap()` 时找到对应 BO | 传给 `mmap()` 的最后一个参数，得到 CPU 可用的虚拟地址 |
| `job_id` | 找到一次异步请求 | 传给 `WAIT` |
| `terminal_seqno` | 对照这个 job 最后一条设备命令的编号 | DMA job 展开为多条命令时，通常是末尾 FENCE 的序号 |

每次独立 `open()` 建立一套自己的 BO、映射和任务表，`dup()` 得到的 fd 仍共享原来的打开实例。
驱动只在对应的表里查编号。设备只有一条共享 ring，KMD 用 `submit_lock` 串行发布各文件的命令。
[打开设备](../../gpgpu-kmd/gpgpu_drv.c#L202) · [提交锁](../../gpgpu-kmd/gpgpu_drv.c#L274)

## 2. 接口速查与公共规则

命令名前缀统一为 `GPGPU_IOCTL_`。编号是头文件中 `_IOW` 或 `_IOWR` 的第二个参数。

| 编号 | 命令 | 参数结构体 | 应用主要填写 | 成功后拿到 |
| --- | --- | --- | --- | --- |
| `0x00` | [GET_INFO](#get_info-查设备) | `gpgpu_ioctl_get_info` | `uapi_version` | 设备能力与容量 |
| `0x01` | [BO_CREATE](#bo_create-申请显存) | `gpgpu_ioctl_bo_create` | `bytes` | `handle`、`mmap_offset` |
| `0x02` | [BO_DESTROY](#bo_destroy-释放显存) | `gpgpu_ioctl_bo_destroy` | `handle` | 调用结果 |
| `0x03` | [MEMCPY](#memcpy-异步搬运) | `gpgpu_ioctl_memcpy` | 方向、BO、用户缓冲区和长度 | `job_id` |
| `0x04` | [SUBMIT](#submit-异步计算) | `gpgpu_ioctl_submit` | kernel、参数和启动维度 | `job_id` |
| `0x05` | [WAIT](#wait-按编号等任务) | `gpgpu_ioctl_wait` | `job_id`、`timeout_ns` | `status`、`terminal_seqno` |
| `0x06` | [REAP](#reap-取走完成记录) | `gpgpu_ioctl_reap` | 公共字段 | 完成队列头部的 `job_id`、`status`、`terminal_seqno` |
| `0x07` | [RESET](#reset-重配设备队列) | `gpgpu_ioctl_reset` | 公共字段 | `generation` |

所有 ioctl 请求先清零，再填 `size = sizeof(请求结构体)` 和该命令要求的输入。出现
`flags` 或 `reserved*` 时保持为 `0`。结构体使用 Guest CPU 本机字节序，设备描述符使用小端序。
`MEMCPY.user_ptr` 是用户虚拟地址，应用可用 `(uintptr_t)ptr` 转换后填写。驱动先
`copy_from_user()` 再校验，成功时由带输出字段的命令通过 `copy_to_user()` 回填。
[ioctl 分发入口](../../gpgpu-kmd/gpgpu_drv.c#L297)

## 3. 查询设备与管理显存

### GET_INFO 查设备

将 `uapi_version` 填为 `GPGPU_UAPI_VERSION`（`0`）。驱动校验后原样带回这个字段，并回填下表。

| 输出字段 | 含义 |
| --- | --- |
| `device_abi` | KMD 使用的设备 ABI 版本，阶段 2 返回 `0x00010000`（1.0） |
| `caps` | 从 BAR0 读取的能力位图 |
| `vram_bytes` | 设备总显存容量 |
| `queue_entries` | ring 总槽位数，阶段 2 为 256 |
| `kernel_args_bytes` | COMPUTE 参数块大小，阶段 2 为 64 字节 |

`/gpgpu-info` 可以直接验证这条 ioctl。 [GET_INFO 实现](../../gpgpu-kmd/gpgpu_drv.c#L324)

### BO_CREATE 申请显存

`bytes` 必须大于 0、按 Guest 页大小对齐，且不超过 `U32_MAX`。驱动从 VRAM 池分配
区间，低 64 KiB 留给设备。成功后应用拿到 `handle` 和 `mmap_offset`。如需 CPU
直接访问 BO，把 `mmap_offset` 原样传给同一次打开实例的 `mmap()`。映射从 BO
起点开始，覆盖整个 BO 或一段前缀。KMD 把对应 BAR2 页映射到用户空间，采用
write-combine 属性。大块搬运走 `MEMCPY`。 [创建 BO](../../gpgpu-kmd/gpgpu_bo.c#L114) · [mmap 实现](../../gpgpu-kmd/gpgpu_bo.c#L250)

### BO_DESTROY 释放显存

传入 `handle`。驱动撤销该 BO 的 `handle` 和 `mmap_offset`。已存在的映射
和在途 job 继续持有 BO 引用，最后一份引用释放后，显存区间才回到分配池。
[BO 销毁](../../gpgpu-kmd/gpgpu_bo.c#L196)

## 4. 提交搬运与计算

### MEMCPY 异步搬运

| 字段 | 怎么填 |
| --- | --- |
| `direction` | `GPGPU_MEMCPY_H2D`（1）从用户缓冲区上传到 BO。 `GPGPU_MEMCPY_D2H`（2）从 BO 下载到用户缓冲区 |
| `handle` / `bo_offset` | 选中显存 BO 和它内部的字节起点。H2D 时它是目的地，D2H 时它是源 |
| `user_ptr` / `bytes` | 用户缓冲区地址和搬运字节数，可从页中间开始。D2H 的缓冲区须可写 |
| `job_id` | 成功提交时回填。后续用 `WAIT` 等待该 job 的结果 |

驱动临时固定用户页，建立散布聚集表（SG），然后做 DMA 映射。相邻 DMA 地址段可合并。
驱动将 DMA 描述符和末尾 FENCE 一次发布给 ring，并用 FENCE 的序号判断整个 job 完成。
一次 job 的全部描述符必须能放进 ring，否则返回 `E2BIG`。任务到达终态后，驱动解除
DMA 映射和用户页固定。应用按
异步操作管理缓冲区，H2D 源数据保持稳定，D2H 结果等任务成功后再读。
[映射用户页](../../gpgpu-kmd/gpgpu_dma.c#L102) · [描述符发布](../../gpgpu-kmd/gpgpu_queue.c#L375)

### SUBMIT 异步计算

| 字段 | 怎么填 |
| --- | --- |
| `kernel_handle` / `kernel_offset` | RV32 kernel 所在 BO 和入口偏移，入口按 4 字节对齐 |
| `args_handle` / `args_offset` / `args_size` | 参数块所在 BO 和位置，位置按 8 字节对齐，大小为 64 字节。无参数时三项都填 0 |
| `grid[3]` / `block[3]` | X/Y/Z 方向的网格块数和块内线程数，各维非零 |
| `max_cycles` | 每个线程束的执行预算。填 0 时由设备使用队列默认预算 |
| `address_arg_mask` / `bindings[8]` | 声明参数块中哪些槽位是地址，见下方例子 |
| `job_id` | 成功提交时回填，可用于 `WAIT` |

#### gpgpu_ioctl_arg_binding 地址参数

每个 `bindings[i]` 是一个 `gpgpu_ioctl_arg_binding`。它用 `handle` 指定 BO，
用 `offset` 指定 BO 内的字节位置，`reserved0` 填 0。

参数块由 8 个小端序 `u64` 槽组成。比如 `arg[0]` 指向输入 BO，`arg[1]`
是元素个数，就在 `address_arg_mask` 置第 0 位，用 `bindings[0].handle`
和 `bindings[0].offset` 指定 BO 及其内偏移。其他绑定槽保持为 0，元素个数直接
写入参数块的 `arg[1]`。驱动查表并把 `arg[0]` 改写为实际 VRAM 偏移，同时持有
该 BO 的引用直到 job 终态。无参数时，`address_arg_mask` 填 0。
[校验与改写地址参数](../../gpgpu-kmd/gpgpu_dma.c#L213)

## 5. 等待、回收与复位

### WAIT 按编号等任务

| 字段 | 方向 | 含义 |
| --- | --- | --- |
| `job_id` | 输入 | `MEMCPY` 或 `SUBMIT` 返回的任务编号 |
| `timeout_ns` | 输入 | `-1` 无限等，`0` 立即查询，正数按纳秒指定超时 |
| `status` | 输出 | job 的结果。0 成功，负值为任务错误码 |
| `terminal_seqno` | 输出 | 该 job 最后一条设备命令的序号 |

**先检查 ioctl 的返回值，再检查 `wait.status`。** 用户态 `ioctl()` 返回
`-1` 时，通过 `errno` 看调用错误。比如 `timeout_ns=0` 且 job 尚未完成，
`errno` 为 `ETIMEDOUT`。当 `ioctl()` 返回 0 时，结果已写回，仍要看
`wait.status` 才能判断 job 是否成功。WAIT 完成后，记录仍留在完成队列。
[WAIT 实现](../../gpgpu-kmd/gpgpu_dma.c#L413)

```c
/* copy 是 MEMCPY 成功返回后的结构体，fd 是提交时使用的文件描述符。 */
struct gpgpu_ioctl_wait wait = {
    .size = sizeof(wait),
    .job_id = copy.job_id,
    .timeout_ns = 1000000000, /* 最多等 1 秒。 */
};

if (ioctl(fd, GPGPU_IOCTL_WAIT, &wait) < 0)
    perror("WAIT");
else if (wait.status)
    fprintf(stderr, "job failed: %d\n", wait.status);
```

### REAP 取走完成记录

`poll()` 报告 `POLLIN` 时，当前打开实例至少有一个完成记录可取。随后用
`REAP` 按完成 FIFO 取走最早的一条。REAP 的 `job_id` 是**输出**，即使刚才 WAIT
的是后面的任务，REAP 也先返回队首。完成队列为空时返回 `EAGAIN`。
取走后，记录被释放，编号可被后续 job 复用。旧 UMD 会暂存提前取走的结果，
支持应用按自己的顺序等待。 [REAP 实现](../../gpgpu-kmd/gpgpu_dma.c#L455) · [旧 UMD 等待逻辑](../../gpgpu-runtime/gpgpu_runtime_legacy.c#L106)

### RESET 重配设备队列

RESET 作用于设备共享的 ring。驱动停止新提交，将在途 job 标为错误终态并重配 ring。
成功后回填重配后的 `generation`，供上层区分恢复前后的运行状态。错误终态的记录也可
用 REAP 取走。 [RESET 入口](../../gpgpu-kmd/gpgpu_drv.c#L415) · [复位流程](../../gpgpu-kmd/gpgpu_drv.c#L106)

## 6. 错误码与 Guest 验证

| 用户态 `errno` | 常见原因 |
| --- | --- |
| `EINVAL` | 结构大小、保留字段、方向、范围、对齐或启动维度不合规 |
| `ENOENT` | 当前打开实例中查不到该 BO、mmap token 或 job |
| `ENOSPC` / `E2BIG` | 显存池无足够连续区间 / 这次 DMA 展开的描述符超过 ring 容量 |
| `ETIMEDOUT` | WAIT 未及时取得终态，或提交阶段等待 ring 空间超时 |
| `EAGAIN` | 暂时不能提交，或 REAP 暂无完成项 |
| `EFAULT` | 用户内存访问或参数复制失败 |
| `ENOTTY` | 驱动不识别 ioctl 命令 |
| `ESHUTDOWN` | 当前打开实例正在关闭，提交被拒绝 |

任务已进入终态且设备执行出错时，通过 `status` 返回 `-EIO` 或
`-ETIMEDOUT` 等结果。应用最终应取走完成记录，并在停止使用 fd 后关闭它。

```sh
# 在已加载阶段 2 驱动的 Guest 里查询 UAPI 和设备能力。
/gpgpu-info

# 验证 BO、mmap、双向搬运、计算及 WAIT/REAP。
/gpgpu-2b-test

# 已挂载 debugfs 时，读取设备的队列位置与累计计数。
cat /sys/kernel/debug/gpgpu0/ring
cat /sys/kernel/debug/gpgpu0/stats
```

安装和启动见测试指南。要看命令发布、DMA 映射和完成的先后关系，可以跟踪
`gpgpu_submit`、`gpgpu_dma_map`、`gpgpu_complete`、`gpgpu_reset`。
[运行阶段 2 测试](../01-学习指南/01-阶段2-KMD与UMD/21-阶段2-KMD测试逐项详解.md#7-从编译到运行) · [在 Guest 里抓一笔 DMA](../01-学习指南/01-阶段2-KMD与UMD/16-GPGPU-Trace与ftrace调试入门.md#4-在-guest-里抓一笔-dma)

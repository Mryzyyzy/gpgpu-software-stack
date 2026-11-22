# GPGPU UAPI v0

[返回分类索引](README.md) · [返回文档总目录](../README.md)

最后更新：2026-09-22

本文定义阶段 2 的临时用户态接口。公开头文件是
`../gpgpu-kmd/include/uapi/linux/gpgpu.h`；它服务于教学 cdev KMD，阶段 3 迁移到
DRM/accel 后会由 GEM、VM_BIND、fence/syncobj 替代，不能承诺为长期稳定 ABI。

## 目录

- [1. 设计边界](#1-设计边界)
- [2. 公共规则](#2-公共规则)
- [3. 能力协商](#3-能力协商)
- [4. BO 与 mmap](#4-bo-与-mmap)
- [5. 异步 DMA](#5-异步-dma)
- [6. COMPUTE 与参数绑定](#6-compute-与参数绑定)
- [7. 完成、回收与 reset](#7-完成回收与-reset)
- [8. 错误码与并发](#8-错误码与并发)
- [9. 可观察性](#9-可观察性)

## 1. 设计边界

应用只表达“操作哪个自己拥有的 BO”，不能表达硬件地址。KMD 独占以下内容：

- BAR0、BAR2、BAR4 和 MSI-X；
- command ring、doorbell、设备 seqno；
- 用户页的 pin、DMA map 和 IOVA；
- 全局 VRAM offset。

每个 `open("/dev/gpgpu0")` 是一个 file context。BO handle、mmap token、job ID 都只在
该 context 内有效；另一个进程即使猜中数字，也会得到 `-ENOENT`。

## 2. 公共规则

- 当前版本是 `GPGPU_UAPI_VERSION == 0`，所有请求结构第一个字段均为 `size`。
- v0 必须传入完整的 `sizeof(struct)`；未知 flags、非零 `reserved*` 均返回 `-EINVAL`。
- UAPI 结构是 guest CPU 本机字节序；只有 KMD 写入设备 command descriptor 时才转为
  little-endian。
- 用户指针用 `__u64 user_ptr` 表示，内核转换为 `u64_to_user_ptr()`；禁止向 ioctl 传递
  内核指针。
- 所有 handle、mmap token 和 job ID 都是不透明 capability，不是硬件地址。
- `offset + bytes` 由 KMD 溢出检查；调用者也应先自行检查自身数组边界。

## 3. 能力协商

调用 `GPGPU_IOCTL_GET_INFO` 前设置：

```c
struct gpgpu_ioctl_get_info info = {
    .size = sizeof(info),
    .uapi_version = GPGPU_UAPI_VERSION,
};
ioctl(fd, GPGPU_IOCTL_GET_INFO, &info);
```

成功后：

| 字段 | 含义 |
|---|---|
| `uapi_version` | 当前 cdev UAPI 版本，v0 为 `0` |
| `device_abi` | 设备 ABI，编码为 `major << 16 | minor` |
| `caps` | QEMU 设备 capability 位图 |
| `vram_bytes` | 设备总 VRAM 容量，不等于单文件可分配量 |
| `queue_entries` | KMD 独占硬件 ring 的 descriptor 槽位数，当前为 `256` |
| `kernel_args_bytes` | COMPUTE 参数块大小，当前固定 `64` 字节 |

Guest 可运行 `/gpgpu-info` 做不依赖 UMD 的最短验证。`gpgpuOpen()` 也会自动调用
`GET_INFO` 并拒绝未知 UAPI 版本。

## 4. BO 与 mmap

### `GPGPU_IOCTL_BO_CREATE`

输入 `bytes` 必须非零、4 KiB 对齐。成功时返回当前 file 私有的 `handle` 和
`mmap_offset`。KMD 用 4 KiB best-fit `gen_pool` 分配；低 64 KiB 是保留区。

### `GPGPU_IOCTL_BO_DESTROY`

输入当前 file 的 `handle`。它立即移除用户可见 capability，但 VMA 或已发布 job 还持有
引用时，VRAM 会在最后一个引用结束后才释放。因此销毁已提交 BO 不会造成硬件 use-after-free。

### `mmap`

调用 `mmap(fd, ..., mmap_offset)` 只能映射该 token 对应的完整或前缀 BO 范围。KMD 使用
write-combine、`VM_IO | VM_DONTEXPAND | VM_DONTDUMP`，并拒绝 token 为 0、未知 token、越过
BO 末尾的映射。不要用 mmap 当大数据传输通道：当前 BAR2 为 IO-backed，批量数据应使用 DMA。

## 5. 异步 DMA

`GPGPU_IOCTL_MEMCPY` 参数：

| 字段 | 含义 |
|---|---|
| `direction` | `GPGPU_MEMCPY_H2D` 或 `GPGPU_MEMCPY_D2H` |
| `handle`、`bo_offset` | 当前 file 的 BO capability 与相对位置 |
| `user_ptr`、`bytes` | 普通 guest 用户内存地址与长度 |
| `job_id` | 成功后返回的异步作业编号 |

KMD 短期 pin 用户页，建立并 DMA-map SG；连续 IOVA 段会在线性扫描中合并，随后写入多个
DMA descriptor 和最后一个 FENCE。整个 job 只写一次 BAR4 doorbell，最终 descriptor 才触发
完成通知。完成、reset、remove、`close()` 都走同一条 unmap/unpin 反向清理路径。

单个 job 必须能容纳于 256 槽 ring。极碎的大用户缓冲区可能返回 `-E2BIG`，应用应切为较小
块提交；`/gpgpu-bar2-bench` 使用 512 KiB 块测量 64 MiB 总传输，正是这个边界的可复现示例。

## 6. COMPUTE 与参数绑定

`GPGPU_IOCTL_SUBMIT` 接收：kernel BO/相对 offset、可选 args BO/相对 offset、`grid[3]`、
`block[3]`、`max_cycles`。kernel offset 必须 4 字节对齐；每个维度必须非零。

存在参数时，args block 必须是 8 字节对齐的固定 64 B，即 8 个 little-endian `u64` 槽位。
标量槽位由 UMD 自己写入 args BO；地址槽位不能填原始 VRAM offset：

1. 在 `address_arg_mask` 中置对应位；
2. 在同槽 `bindings[i]` 填当前 file 的 `handle + offset`；
3. KMD 验证 capability 和范围，写入仅供设备使用的 VRAM offset；
4. job 持有该 BO 引用直至终态。

这保留阶段 1 的 RV32 kernel 参数 ABI，同时避免 UMD 越权伪造地址。

## 7. 完成、回收与 reset

- `WAIT(job_id, timeout_ns)`：只查看指定 job；`0` 是立即查询，`-1` 是无限等待，正数为纳秒。
- `poll(fd, POLLIN)`：当前 file 存在已完成但未回收 job 时返回可读。
- `REAP`：按该 file 的完成 FIFO 返回 job ID、status、terminal seqno，并销毁 job；队列为空时
  返回 `-EAGAIN`。
- `RESET`：受控设备级恢复。KMD 阻止新 doorbell、中止 pending job、重建 ring，成功后返回新
  generation。

同一 file 的 runtime 使用 FIFO REAP；若直接使用 ioctl，应用也必须最终 REAP 每个完成 job，
否则 job 元数据仍会留在该 file 的完成队列中。

## 8. 错误码与并发

| 错误码 | 常见原因 |
|---|---|
| `-EINVAL` | size/flags/reserved、方向、对齐、维度或范围不合法 |
| `-ENOENT` | handle、mmap token 或 job 不属于当前 file |
| `-ENOSPC` | VRAM allocator 没有足够连续 4 KiB 区间 |
| `-E2BIG` | 一个 DMA job 展开后的 descriptor 数超过 ring 容量 |
| `-ETIMEDOUT` | WAIT 超时或设备执行超时 |
| `-EIO` | 设备报告错误、remove 或 reset 中止 job |
| `-EAGAIN` | reset 窗口内暂不接受提交，或 REAP 暂无完成项 |
| `-ESHUTDOWN` | file 已开始 close，不再接受新提交 |

硬件只有一个 queue，KMD 用 `submit_lock` 串行发布；不同 file 的 BO/job 表仍完全隔离。
`libgpgpu` 可并发提交，但 `gpgpuClose()` 是该 device 及其 buffer 全部停止使用后的最终操作，
不应与其他 API 调用并发。

## 9. 可观察性

debugfs 挂载后，在加载模块**之前**执行：

```sh
# 创建挂载点并挂载 debugfs；它只用于观察，不参与正常功能。
mkdir -p /sys/kernel/debug
mount -t debugfs none /sys/kernel/debug

# 加载驱动后读取只读快照。
cat /sys/kernel/debug/gpgpu0/ring
cat /sys/kernel/debug/gpgpu0/stats
```

目录包含 `ring`、`jobs`、`bos`、`stats`、`last_error`。`stats` 记录提交/完成/失败 job、DMA
字节和段数、descriptor、doorbell、Linux IRQ 顶半部次数、ring 等待、reset、错误等总数。并发
job 的 MSI-X 可以被 Linux 合并，因此全局 IRQ 次数不必等于 job 数；`/gpgpu-terminal-test`
用单 job 前后快照验证“一次 doorbell、一次 terminal IRQ”的接口语义。

tracepoint 位于 `events/gpgpu/`：`gpgpu_submit`、`gpgpu_complete`、`gpgpu_dma_map`、
`gpgpu_reset`。例如先 `echo 1 > /sys/kernel/debug/tracing/events/gpgpu/enable`，再执行测试，
最后 `cat /sys/kernel/debug/tracing/trace`。它们是性能/时序观察工具，不是应用同步机制。

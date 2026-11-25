# GPGPU 代码阅读入门

[返回分类索引](README.md) · [返回文档总目录](../../README.md)

本文面向第一次读本项目的人。先认识第 3 节的关键词，再看第 4 节的两条最短调用链；之后用 [13](13-阶段2-KMD架构与函数调用详解.md) 跟完整调用树，用 [30](30-阶段2-KMD内存与DMA地址详解.md#bo-alloc) 分清地址和 BO 分配。

## 目录

- [1. 先看整体结构](#1-先看整体结构)
- [2. 一次请求经过哪些层](#2-一次请求经过哪些层)
- [3. 关键词科普](#3-关键词科普)
- [4. 两条重要调用链](#4-两条重要调用链)
- [5. 推荐源码阅读路线](#5-推荐源码阅读路线)
- [6. 快速验证](#6-快速验证)
- [7. 容易混淆的概念](#7-容易混淆的概念)

## 1. 先看整体结构

项目由两个仓库配合完成：

```text
用户程序 / gpgpu-runtime
          |
          | ioctl、mmap、poll
          v
Linux KMD：gpgpu-kmd/gpgpu_*.c
          |
          | PCIe BAR0/BAR4、DMA、MSI-X
          v
QEMU GPGPU 设备：hw/gpgpu/gpgpu.c
          |
          | command ring 中的 descriptor
          v
QEMU 内置 GPU 核心：hw/gpgpu/gpgpu_core.c
          |
          v
RV32 指令解释器、SIMT thread/warp 执行
```

| 层 | 代码位置 | 主要职责 |
|---|---|---|
| 用户态 runtime | `gpgpu-runtime/` | 把 C API 翻译成 ioctl |
| UAPI | `gpgpu-kmd/include/uapi/linux/gpgpu.h` | 规定用户态和内核态共同理解的结构体 |
| Linux KMD | `gpgpu-kmd/` | 权限检查、内存管理、命令组装、同步和错误恢复 |
| PCIe/QEMU 设备 | `qemu.../hw/gpgpu/gpgpu.c` | 模拟 BAR、doorbell、DMA、队列和中断 |
| GPU 核心 | `qemu.../hw/gpgpu/gpgpu_core.c` | 执行 RV32 指令和 SIMT kernel |

最重要的边界是：**用户态不知道真实 VRAM 地址，KMD 负责把用户句柄翻译成设备地址。** UMD 只是把应用参数打包成 ioctl，不能直接访问 PCIe 设备。

## 2. 一次请求经过哪些层

以“把数据复制到 VRAM，再执行 kernel”为例：

1. 应用调用 `gpgpuMalloc()`，runtime 发出 `BO_CREATE`；KMD 在 VRAM 池中分配区间，返回 `handle` 和 `mmap_offset`。
2. 应用调用 `gpgpuMemcpyH2D()`，runtime 发出 `MEMCPY`。
3. KMD pin 用户页，建立 DMA 映射，计算设备可用的 DMA 地址。
4. KMD 在 ring 中写入 DMA descriptor，末尾追加 FENCE。
5. KMD 写 BAR4 doorbell，发布新的 tail。
6. QEMU 按 ring 的 DMA 地址读取 descriptor，执行 H2D/D2H/VRAM 复制或 RV32 计算。
7. QEMU 推进 head 和完成序号，发送 MSI-X。
8. KMD 的 IRQ 线程按完成序号收尾 job，放入当前 file 的完成队列。
9. 应用通过 `WAIT`、`poll()` 或 `REAP` 得到最终状态。

COMPUTE 的前半段相同，只是 descriptor 类型变为 COMPUTE，QEMU 随后进入 `gpgpu_core_exec_kernel()`。完整函数级调用树见 [13 第 5、6 节](13-阶段2-KMD架构与函数调用详解.md#5-跟一次-memcpy-走完整条链)。

## 3. 关键词科普

### 3.1 UAPI 是什么

UAPI 是用户态和内核态之间的二进制接口，本项目中主要是 ioctl 编号和参数结构体：

```c
struct gpgpu_ioctl_bo_create {
    __u32 size;
    __u32 flags;
    __u64 bytes;
    __u32 handle;
    __u32 reserved;
    __u64 mmap_offset;
};
```

双方必须约定结构体大小、字节序、reserved 字段和错误码。规则见 [阶段 2 UAPI](../../02-接口协议/02-gpgpu-uapi-v0.md)，公共头文件见 [`gpgpu.h`](../../../gpgpu-kmd/include/uapi/linux/gpgpu.h)。

### 3.2 KMD 和 UMD

- **KMD**：内核态驱动 `gpgpu-kmd`，能访问 BAR、处理中断、pin 用户页和建立 DMA 映射。
- **UMD**：用户态运行时 `gpgpu-runtime`，只能通过 `/dev/gpgpu0` 的 ioctl 请求 KMD 工作。

UMD 负责把 `gpgpuLaunchKernel()` 翻译成结构体，KMD 才是有权限的执行者。

### 3.3 BO 是什么

BO（Buffer Object）是一段由 KMD 管理的 VRAM 空间。应用拿到的是当前进程私有的整数 `handle`，不是 VRAM 地址：

```text
用户程序：buffer handle = 7
                  |
                  v
KMD file context：handle 7 -> gpgpu_bo -> VRAM offset 0x20000
```

这样用户无法伪造 VRAM 地址，不同进程的 handle 也互相隔离。BO 被 job、VMA 或 handle 同时使用时，通过引用计数延迟释放。分配和编号细节见 [30 第 5.1 节](30-阶段2-KMD内存与DMA地址详解.md#bo-values)。

### 3.4 command descriptor 是什么

descriptor 是 KMD 和 QEMU 共同遵守的固定格式硬件命令，本项目支持 NOP、FENCE、DMA、COMPUTE：

```text
opcode     命令类型
flags      命令选项
seqno      完成顺序号
payload    DMA 地址、VRAM 地址、长度或 kernel 参数
reserved   ABI 扩展保留，当前必须为 0
```

KMD 按小端写，QEMU 用 `ldl_le_p()`、`ldq_le_p()` 读。UAPI 结构体和 descriptor 是两套不同的 ABI。

### 3.5 queue、ring、head、tail

- **queue**：逻辑命令队列；
- **ring**：队列在内存中的环形数组实现；
- **descriptor**：ring 中的一个 64 字节槽位。

```text
ring[0] ring[1] ring[2] ... ring[255]
   ^                         ^
  head                      tail
  设备已消费                 驱动已发布
```

驱动和设备使用单调递增计数器，数组下标和已用槽位这样算：

```text
数组下标 = counter & (ring_entries - 1)
已用槽位 = tail - head
```

ring 大小是 2 的幂时，按位与就能回绕，例如 `256 & 255 == 0`。ring 本体在 guest 系统 RAM，不在 BAR0；详见 [30 第 3 节](30-阶段2-KMD内存与DMA地址详解.md#3-ring-本体16-kib-的-coherent-缓冲区)。

### 3.6 doorbell 是什么

doorbell 是设备的一个 MMIO 通知寄存器。驱动填完 descriptor 后执行：

```c
writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
```

它只携带新的 tail，不携带完整命令。QEMU 的处理函数是 `gpgpu_doorbell_write()`。

### 3.7 BAR0、BAR2、BAR4

| BAR | 用途 | 访问内容 |
|---|---|---|
| BAR0 | 控制寄存器 | capability、状态、queue 配置、IRQ 状态 |
| BAR2 | VRAM 窗口 | 模拟显存的 CPU 访问窗口 |
| BAR4 | doorbell | 32 位 queue tail 通知 |

BAR 是 PCIe 地址空间，不是普通 RAM。BAR0/BAR4 用 `readl()`、`writel()`；BAR2 是 IO-backed 窗口，批量数据优先走 DMA。三种内存和三个 BAR 的完整关系见 [30 第 2 节](30-阶段2-KMD内存与DMA地址详解.md#2-三种内存和三个-bar)。

### 3.8 DMA 是什么

DMA 是设备直接读写 guest 系统 RAM 的方式。这里有两种设备可见地址：

- **DMA 地址**：指向 guest 系统 RAM，来自 `dma_map_sgtable()` 或 `dma_alloc_coherent()`；
- **VRAM 偏移**：指向模拟显存，来自 `bo->offset`。

`dma_alloc_coherent()` 分配设备和 CPU 都能稳定看到的 command ring；用户数据则通过 pin 用户页、SG 和 DMA map 建立临时访问。两类地址不要和用户 VA、CPU 物理地址混用，完整对照见 [30 第 6 节](30-阶段2-KMD内存与DMA地址详解.md#6-地址总表)。

### 3.9 MSI-X、IRQ、seqno 和 FENCE

- **MSI-X**：PCIe 设备向 guest 发送消息中断，本项目有 kernel、DMA、error 三个向量。
- **seqno**：单调递增的完成序号，用来判断某个命令是否执行到。
- **FENCE**：放在一组命令末尾的完成标记。设备消费 FENCE 后更新 completed seqno 并产生完成中断。

中断只是提醒，`completed_seqno` 才是完成事实。IRQ 被屏蔽时，驱动仍可读寄存器轮询恢复。

### 3.10 debugfs、sysfs、procfs 和 `/dev`

| 位置 | 作用 | 本项目中的例子 |
|---|---|---|
| `/dev` | 用户程序打开和 ioctl 的设备节点 | `/dev/gpgpu0` |
| `/sys` | Linux 设备模型和驱动属性 | `/sys/bus/pci/devices/0000:00:04.0/` |
| `/proc` | 内核运行状态和进程信息 | `/proc/interrupts` |
| debugfs | 面向调试的非稳定接口 | `/sys/kernel/debug/gpgpu0/stats` |

一句话记忆：`/dev` 用来工作，`/sys` 看设备模型，`/proc` 看系统状态，debugfs 看驱动内部细节。

## 4. 两条重要调用链

### 4.1 DMA 调用链

```text
gpgpuMemcpyH2D()
  -> ioctl(GPGPU_IOCTL_MEMCPY)
  -> gpgpu_dma_submit()
  -> pin_user_pages_fast / dma_map_sgtable
  -> gpgpu_queue_submit_dma_job()
  -> 填写 DMA descriptor + FENCE
  -> writel(tail, BAR4 doorbell)
  -> QEMU gpgpu_queue_bh()
  -> gpgpu_queue_execute_dma()
  -> pci_dma_read() / pci_dma_write()
  -> 更新 completed_seqno
  -> msix_notify()
  -> KMD IRQ handler
  -> WAIT / poll / REAP
```

建议按这个顺序看：runtime 的 `gpgpuMemcpyH2D()` → KMD 的 `MEMCPY` 分支 → `gpgpu_dma.c` → `gpgpu_queue_submit_dma_job()` → QEMU 的 `gpgpu_queue_bh()` → `gpgpu_irq.c`。函数级细节见 [13 第 5 节](13-阶段2-KMD架构与函数调用详解.md#5-跟一次-memcpy-走完整条链)。

### 4.2 COMPUTE 调用链

`gpgpuLaunchKernel()` → `SUBMIT` → KMD 查 kernel/args BO → `gpgpu_queue_submit_compute_job()` → QEMU `gpgpu_queue_execute_compute()` → `gpgpu_core_exec_kernel()` → RV32 指令 → 完成通知 → WAIT/REAP。它不会直接调用 GPU 核心，中间隔着 KMD、ring、descriptor 和 PCIe 设备模型。完整版本见 [13 第 6 节](13-阶段2-KMD架构与函数调用详解.md#6-submit-怎样启动-gpu-kernel)。

## 5. 推荐源码阅读路线

不要从最大的 `gpgpu.c` 第一行开始读。按下面 8 步走，每一步带一个小问题。

1. **协议**：读 [UAPI](../../02-接口协议/02-gpgpu-uapi-v0.md) 和 [设备 ABI](../../02-接口协议/01-gpgpu-abi-v1.md)。一个 BO 如何标识？descriptor 有多大？doorbell 写什么？
2. **公共头文件**：读 [`gpgpu.h`](../../../gpgpu-kmd/include/uapi/linux/gpgpu.h) 和 [`gpgpu_hw.h`](../../../gpgpu-kmd/gpgpu_hw.h)，先记结构体和寄存器组名，不追每个 flags。
3. **runtime**：按 `gpgpuOpen` → `gpgpuMalloc` → `gpgpuMemcpyH2D` → `gpgpuLaunchKernel` → `gpgpuWait` 看。哪些信息故意没暴露给应用？详见 [14](14-阶段2-UMD架构与函数调用详解.md)。
4. **KMD 入口**：读 [`gpgpu_drv.c`](../../../gpgpu-kmd/gpgpu_drv.c) 的 probe、open、release、ioctl、poll 和 reset。
5. **BO/DMA/queue**：依次读 [`gpgpu_bo.c`](../../../gpgpu-kmd/gpgpu_bo.c)、[`gpgpu_dma.c`](../../../gpgpu-kmd/gpgpu_dma.c)、[`gpgpu_queue.c`](../../../gpgpu-kmd/gpgpu_queue.c)，画出 `file → handle → BO → job → descriptor → seqno`。
6. **QEMU 设备**：按 BAR 创建 → BAR0 寄存器 → `gpgpu_doorbell_write()` → `gpgpu_queue_bh()` → `gpgpu_queue_execute_desc()` → DMA/COMPUTE → `gpgpu_raise_irq()` 的顺序看 [`gpgpu.c`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c)。
7. **GPU 核心**：读 [`gpgpu_core.c`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c) 的 `gpgpu_core_exec_kernel()`、`gpgpu_core_init_warp()`、`gpgpu_core_exec_warp()`，第一次只跟 `addi`、`lw/sw`、`mul`、`fmadd.s`。
8. **测试**：顺序跑 `gpgpu-info` → `gpgpu-2b-test` → `gpgpu-terminal-test` → `gpgpu-smoke` → `gpgpu-stress-test`。每项怎么断言见 [21](21-阶段2-KMD测试逐项详解.md)。

## 6. 快速验证

在 Buildroot Guest 中执行。完整部署、五项测试和失败定位见 [21 第 7、8 节](21-阶段2-KMD测试逐项详解.md#7-从编译到运行)。

```sh
# 驱动绑定、设备节点和三路 MSI-X。
lspci -nnk -s 00:04.0
ls -l /dev/gpgpu0
grep gpgpu /proc/interrupts

# 挂载 debugfs 后读 ring 和累计统计。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
cat /sys/kernel/debug/gpgpu0/ring
cat /sys/kernel/debug/gpgpu0/stats

# 先查询，再跑 BO/DMA/COMPUTE 闭环。
/gpgpu-info
/gpgpu-2b-test
```

如果提交后不完成，先看 `ring` 的 head/tail 和 `completed_seqno`，再看 `/proc/interrupts` 与 `dmesg`。抓提交、完成和复位事件用 tracefs，命令和字段说明见 [16](16-GPGPU-Trace与ftrace调试入门.md)。

## 7. 容易混淆的概念

### UAPI 和 ABI

- UAPI：应用和 Linux KMD 之间的接口，例如 ioctl、handle、job_id。
- 设备 ABI：KMD 和 QEMU 设备之间的接口，例如 descriptor 布局、BAR 寄存器和 doorbell。

### BO 和 ring

- BO：存放 kernel、参数或数据的显存对象。
- ring：存放 descriptor 的命令队列。

一个 BO 可以被 DMA 或 COMPUTE 使用，但它不是命令；ring 里的 descriptor 才是命令。

### handle、VRAM offset、DMA 地址

- handle：用户态看到的能力编号，例如 `7`。
- VRAM offset：模拟显存数组中的偏移，例如 `0x20000`。
- DMA 地址：设备访问 guest 系统 RAM 时使用的地址。

三者都可能是 64 位整数，但语义完全不同。详见 [30 第 8 节](30-阶段2-KMD内存与DMA地址详解.md#8-常见混淆)。

### WAIT、poll 和 REAP

- `WAIT`：查询或等待指定 job，不销毁 job 元数据。
- `poll`：告诉用户态“当前有完成 job 可以取了”。
- `REAP`：从完成 FIFO 取出结果，并释放该 job。

规范流程是：提交 → WAIT 或 poll → REAP。

### QEMU 的“模拟”

QEMU 设备最终在宿主机进程中执行 C 函数，但仍模拟 guest 可观察的硬件边界：PCI 配置空间、BAR、guest RAM DMA、queue head/tail、MSI-X 和错误状态。阅读时始终问：“这是 guest 驱动看到的设备行为，还是 QEMU 内部实现细节？”

## 下一步

先读 [13](13-阶段2-KMD架构与函数调用详解.md) 跟一笔完整 DMA；遇到地址或 BO 分配问题时读 [30](30-阶段2-KMD内存与DMA地址详解.md#bo-alloc)；需要查内核 API 语义时读 [07](07-KMD内核子系统与API详解.md)。

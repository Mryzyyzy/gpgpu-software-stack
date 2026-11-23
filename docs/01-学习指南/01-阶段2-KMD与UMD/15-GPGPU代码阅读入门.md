# GPGPU 代码阅读入门

[返回分类索引](README.md) · [返回文档总目录](../../README.md)

本文从阶段 2 的 `/dev/gpgpu0` 入手。可以先用第 3 节熟悉 BO、ring 和 DMA，再读 KMD 详解里的 `MEMCPY`。查当前 DRM/accel 和版本演进时，打开项目学习手册。 [阶段 2 KMD 详解](13-阶段2-KMD架构与函数调用详解.md) · [项目学习手册](../01-GPGPU项目学习与掌握手册.md)

这份文档面向刚开始阅读本项目代码的同学。你不需要先掌握真实 NVIDIA/AMD 驱动的全部知识，只要先理解一次请求怎样从用户程序走到 QEMU 设备，就能逐步读懂其余代码。

## 目录

- [1. 先看整体结构](#1-先看整体结构)
- [2. 一次请求经过哪些层](#2-一次请求经过哪些层)
- [3. 关键词科普](#3-关键词科普)
- [4. 两条重要调用链](#4-两条重要调用链)
- [5. 推荐源码阅读路线](#5-推荐源码阅读路线)
- [6. 调试和验证路线](#6-调试和验证路线)
- [7. 容易混淆的概念](#7-容易混淆的概念)

## 1. 先看整体结构

本项目由两个仓库配合完成：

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

各层职责先这样记：

| 层 | 代码位置 | 主要职责 |
|---|---|---|
| 用户态 runtime | `gpgpu-runtime/` | 把易用的 C API 翻译成 ioctl |
| UAPI | `gpgpu-kmd/include/uapi/linux/gpgpu.h` | 规定用户态和内核态共同理解的数据结构 |
| Linux KMD | `gpgpu-kmd/` | 权限检查、内存管理、命令组装、同步和错误恢复 |
| PCIe/QEMU 设备 | `qemu.../hw/gpgpu/gpgpu.c` | 模拟 BAR、doorbell、DMA、队列和中断 |
| GPU 核心 | `qemu.../hw/gpgpu/gpgpu_core.c` | 执行 RV32 指令和 SIMT kernel |

最重要的边界是：**用户态不知道真实 VRAM 地址，QEMU 不信任用户态直接写入的地址，KMD 负责把两者隔开。**

## 2. 一次请求经过哪些层

以用户程序执行“把数据复制到 VRAM，再执行 kernel”为例：

1. 用户程序调用 `gpgpuMalloc()`，runtime 发出 `GPGPU_IOCTL_BO_CREATE`。
2. KMD 在自己的 VRAM allocator 中分配空间，返回一个 `handle`。
3. 用户程序调用 `gpgpuMemcpyH2D()`，runtime 发出 `GPGPU_IOCTL_MEMCPY`。
4. KMD 短暂 pin 用户页，把用户内存映射成设备可访问的 DMA 地址。
5. KMD 在 command ring 中写入 DMA descriptor，最后写 FENCE descriptor。
6. KMD 写 BAR4 doorbell，告诉 QEMU：“新的 tail 到这里”。
7. QEMU 通过 `pci_dma_read()` 从 guest RAM 读取 descriptor。
8. QEMU 执行 H2D、D2H 或 VRAM-to-VRAM 复制。
9. QEMU 更新 head/seqno，并调用 `msix_notify()`。
10. Linux 中断处理函数读取完成边界，唤醒等待线程。
11. 用户程序通过 `WAIT`、`poll()` 或 `REAP` 得到最终状态。

COMPUTE 请求的前半段相同，只是 descriptor 类型变为 COMPUTE；QEMU 随后进入 `gpgpu_core_exec_kernel()`，让每个 warp 执行 RV32 指令。

## 3. 关键词科普

### 3.1 UAPI 是什么

UAPI 是 **User API，用户态和内核态之间的二进制接口**。本项目中，它主要由 ioctl 结构体和 ioctl 编号组成：

```c
// 用户态填写这个结构体，内核态读取并回填结果。
struct gpgpu_ioctl_bo_create {
    __u32 size;
    __u32 flags;
    __u64 bytes;
    __u32 handle;
    __u32 reserved;
    __u64 mmap_offset;
};
```

UAPI 不是普通内部函数接口，因为用户程序和内核模块是两个独立编译的对象。双方必须约定结构体大小、字节序、reserved 字段、错误码以及 handle 的权限范围。

本项目的 UAPI 规则写在 [`../02-接口协议/02-gpgpu-uapi-v0.md`](../../02-接口协议/02-gpgpu-uapi-v0.md)，公共头文件在 [`gpgpu.h`](../../../gpgpu-kmd/include/uapi/linux/gpgpu.h)。阅读代码时先看这两个文件，能避免把 UAPI 字段误认为硬件寄存器。

### 3.2 KMD 和 UMD

- **KMD**：Kernel Mode Driver，内核态驱动，也就是 `gpgpu-kmd`。它可以访问 PCI BAR、处理中断、pin 用户页和建立 DMA 映射。
- **UMD**：User Mode Driver，用户态驱动，也就是 `gpgpu-runtime`。它不能直接操作 PCIe 设备，只能通过 `/dev/gpgpu0` 的 ioctl 请求 KMD 工作。

可以把 UMD 想成“翻译员”，把 `gpgpuLaunchKernel()` 翻译成内核看得懂的结构体；KMD 才是“有权限的执行者”。

### 3.3 BO 是什么

BO 是 **Buffer Object，缓冲对象**。在本项目中，一个 BO 表示一段由 KMD 管理的 VRAM 空间。

用户态拿到的不是 VRAM 地址，而是当前进程私有的整数 `handle`：

```text
用户程序：buffer handle = 7
                  |
                  v
KMD file context：handle 7 -> gpgpu_bo -> VRAM offset 0x20000
```

这样做可以防止用户态伪造任意 VRAM 地址，也能让不同进程的 handle 互相隔离。BO 被 job、VMA 或 handle 同时使用时，通过引用计数延迟释放。

重点文件是 [`gpgpu_bo.c`](../../../gpgpu-kmd/gpgpu_bo.c)，重点关注 `gpgpu_bo_create()`、`gpgpu_bo_lookup()`、`gpgpu_bo_destroy()` 和 close 路径。

### 3.4 command descriptor 是什么

descriptor 是一条固定格式的硬件命令记录。它不是普通业务对象，而是 KMD 和 QEMU 设备共同遵守的“设备语言”。本项目支持 NOP、FENCE、DMA、COMPUTE 等命令。

```text
opcode     命令类型
flags      命令选项
seqno      完成顺序号
payload    DMA 地址、VRAM 地址、长度或 kernel 参数
reserved   为 ABI 扩展保留，当前必须为 0
```

KMD 写 descriptor 时使用 little-endian；QEMU 读取时使用 `ldl_le_p()`、`ldq_le_p()`。所以要把 UAPI 结构体的字节序和设备 descriptor 的字节序分开理解。

### 3.5 queue、ring、head、tail

在本项目中：

- **queue** 是一条逻辑命令队列；
- **ring** 是这条队列在内存中的环形数组实现；
- **descriptor** 是 ring 中的一个槽位。

```text
ring[0] ring[1] ring[2] ... ring[255]
   ^                         ^
  head                      tail
  设备已经消费的位置          驱动已经发布的位置
```

驱动和设备使用单调递增计数器，真正的数组下标是：

```text
数组下标 = counter & (ring_entries - 1)
已用槽位 = tail - head
```

ring 大小是 2 的幂时，按位与就能完成回绕，例如 `256 & 255 == 0`。

KMD ring 初始化和提交主要在 [`gpgpu_queue.c`](../../../gpgpu-kmd/gpgpu_queue.c)，QEMU 消费 ring 的代码在 [`gpgpu.c`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c) 的 `gpgpu_queue_bh()`。

### 3.6 doorbell 是什么

doorbell 是设备的一个 MMIO 通知寄存器。驱动把 descriptor 写进 guest RAM 后，最后执行：

```c
writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
```

这相当于敲门告诉设备：“新的命令已经准备好了，请读取到新的 tail”。doorbell 通常不携带完整命令，只携带 tail 或队列编号。QEMU 的处理函数是 `gpgpu_doorbell_write()`。

### 3.7 BAR0、BAR2、BAR4

PCIe 设备通过 BAR 暴露地址空间：

| BAR | 用途 | 访问内容 |
|---|---|---|
| BAR0 | 控制寄存器 | capability、状态、queue 配置、IRQ 状态 |
| BAR2 | VRAM 窗口 | 教学版本的 64 MiB VRAM 访问窗口 |
| BAR4 | doorbell | 32 位 queue tail 通知 |

BAR 是 PCIe 地址空间，不等于普通 RAM。访问 BAR0/BAR4 通常是 `readl()`、`writel()`；BAR2 在本项目中是 IO-backed 显存窗口，批量数据传输优先走 DMA。

### 3.8 DMA 是什么

DMA 是设备直接读写 guest RAM 的方式，CPU 不需要逐字节搬运。这里有两种地址：

- guest 系统内存地址：给 QEMU 的 `pci_dma_read()` / `pci_dma_write()` 使用；
- VRAM offset：QEMU 的 `s->vram_ptr + offset` 使用。

KMD 中的 `dma_alloc_coherent()` 用于分配设备和 CPU 都能稳定看到的 command ring；用户数据则通过 pin 用户页、SG 和 DMA map 建立临时访问。

### 3.9 MSI-X、IRQ、seqno 和 FENCE

- **MSI-X**：PCIe 设备向 guest 发送消息中断，本项目有 kernel、DMA、error 三个向量。
- **seqno**：单调递增的完成序号，用来判断某个命令是否已经执行到。
- **FENCE**：放在一组命令末尾的完成标记。设备消费 FENCE 后更新 completed seqno，并产生完成中断。

中断不是唯一的完成判断方式。即使 IRQ 被屏蔽，驱动仍然可以读取 completed seqno 轮询恢复；这就是“中断通知 + seqno 状态”的组合设计。

### 3.10 debugfs、sysfs、procfs 和 `/dev`

| 位置 | 作用 | 本项目中的例子 |
|---|---|---|
| `/dev` | 用户程序打开和 ioctl 的设备节点 | `/dev/gpgpu0` |
| `/sys` | Linux 设备模型和驱动属性 | `/sys/bus/pci/devices/0000:00:04.0/` |
| `/proc` | 内核运行状态和进程信息 | `/proc/interrupts` |
| debugfs | 面向调试的非稳定接口 | `/sys/kernel/debug/gpgpu0/stats` |

一句话记忆：`/dev` 用来工作，`/sys` 用来看设备模型，`/proc` 用来看系统状态，debugfs 用来看驱动内部细节。

## 4. 两条重要调用链

### 4.1 DMA 调用链

```text
gpgpuMemcpyH2D()
  -> ioctl(GPGPU_IOCTL_MEMCPY)
  -> gpgpu_dma_submit()
  -> pin_user_pages / dma_map_sg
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

建议按这个顺序看：runtime 的 `gpgpuMemcpyH2D()` -> KMD 的 `GPGPU_IOCTL_MEMCPY` 分支 -> `gpgpu_dma.c` -> `gpgpu_queue_submit_dma_job()` -> QEMU 的 `gpgpu_queue_bh()` 和 `gpgpu_queue_execute_dma()` -> `gpgpu_irq.c`。

### 4.2 COMPUTE 调用链

```text
gpgpuLaunchKernel()
  -> ioctl(GPGPU_IOCTL_SUBMIT)
  -> KMD 查找 kernel/args BO 并校验参数
  -> gpgpu_queue_submit_compute_job()
  -> QEMU 消费 COMPUTE descriptor
  -> gpgpu_queue_execute_compute()
  -> backend_ops->submit_compute()
  -> gpgpu_core_exec_kernel()
  -> gpgpu_core_exec_warp()
  -> RV32I/RV32M/RV32F 指令执行
  -> FENCE、IRQ、WAIT/REAP
```

这里要特别注意：`gpgpuLaunchKernel()` 不是直接调用 `gpgpu_core_exec_kernel()`。用户态和 QEMU 之间隔着 KMD、ring、descriptor 和 PCIe 设备模型，这正是本项目要练习的完整软件栈。

## 5. 推荐源码阅读路线

不要从最大的 `gpgpu.c` 第一行开始读。建议按下面 8 步走，每一步都配一个小问题。

### 第 1 步：先读两个协议文档

先读 [`../02-接口协议/02-gpgpu-uapi-v0.md`](../../02-接口协议/02-gpgpu-uapi-v0.md) 和 [`../02-接口协议/01-gpgpu-abi-v1.md`](../../02-接口协议/01-gpgpu-abi-v1.md)。读完后应该能回答：一个 BO 如何标识？一个 job 如何等待？一个 descriptor 有多大？doorbell 写什么？

### 第 2 步：只看公共头文件

阅读 [`gpgpu.h`](../../../gpgpu-kmd/include/uapi/linux/gpgpu.h) 和 [`gpgpu_hw.h`](../../../gpgpu-kmd/gpgpu_hw.h)。先记住 `gpgpu_ioctl_*`、`gpgpu_command_descriptor`、`GPGPU_REG_*`、`GPGPU_CMD_*`、`GPGPU_QUEUE_*`，暂时不要追每一个 flags。

### 第 3 步：看 runtime

按 `gpgpuOpen()` -> `gpgpuMalloc()` / `gpgpuFree()` -> `gpgpuMemcpyH2D()` / `gpgpuMemcpyD2H()` -> `gpgpuLaunchKernel()` -> `gpgpuWait()` / `gpgpuDeviceSynchronize()` 的顺序阅读。

这一阶段只问：runtime 保存了哪些信息，哪些信息故意没有暴露给应用？

### 第 4 步：看 KMD 入口和生命周期

阅读 [`gpgpu_drv.c`](../../../gpgpu-kmd/gpgpu_drv.c) 中的 `probe`、`open`、`release`、`unlocked_ioctl`、`poll` 和 reset 路径。

重点理解：一个进程打开 `/dev/gpgpu0` 时创建什么上下文；ioctl 如何分发；完成 job 怎样让 `poll()` 变为可读。

### 第 5 步：分别看 BO、DMA、queue

依次阅读 [`gpgpu_bo.c`](../../../gpgpu-kmd/gpgpu_bo.c)、[`gpgpu_dma.c`](../../../gpgpu-kmd/gpgpu_dma.c)、[`gpgpu_queue.c`](../../../gpgpu-kmd/gpgpu_queue.c)。这一阶段画出自己的图：`file context -> BO handle -> job -> descriptor -> seqno`。

### 第 6 步：看 QEMU 设备模型

先看 [`gpgpu.h`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.h) 的状态结构，再按 BAR 创建 -> BAR0 寄存器 -> `gpgpu_doorbell_write()` -> `gpgpu_queue_bh()` -> `gpgpu_queue_execute_desc()` -> DMA/COMPUTE -> `gpgpu_raise_irq()` -> reset 的顺序看 [`gpgpu.c`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c)。

### 第 7 步：最后看 GPU 核心

阅读 [`gpgpu_core.c`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c) 中的 `gpgpu_core_exec_kernel()`、`gpgpu_core_init_warp()`、`gpgpu_core_exec_warp()` 和 backend ops。第一次只跟踪 `addi`、`lw/sw`、`mul`、`fmadd.s`，不要一开始理解全部 RV32F。

### 第 8 步：用测试反向验证理解

推荐顺序：`gpgpu-info` -> `gpgpu-2b-test` -> `gpgpu-terminal-test` -> `gpgpu-smoke` -> `gpgpu-stress-test`。前者是单点功能，后者逐步增加 runtime、并发、进程隔离和错误恢复。

## 6. 调试和验证路线

下面的命令在 Buildroot guest 中执行，命令后的注释说明用途。

```sh
# 查看 PCIe 设备是否存在，1234:1337 是本项目设备 ID。
lspci -nn -d 1234:1337

# 查看 BAR、MSI-X 和当前绑定的内核驱动。
lspci -vv -s 00:04.0

# 查看设备是否已经绑定 gpgpu 驱动。
lspci -k -s 00:04.0

# 查看 PCIe sysfs 中的 BAR 起止地址和属性。
cat /sys/bus/pci/devices/0000:00:04.0/resource

# 查看设备节点是否创建成功。
ls -l /dev/gpgpu0

# 查看三个 MSI-X 向量是否有中断计数。
cat /proc/interrupts | grep gpgpu

# 挂载 debugfs；驱动的 ring、job、BO 和统计信息在这里。
mkdir -p /sys/kernel/debug
mount -t debugfs none /sys/kernel/debug

# 查看 ring 的 head、tail、seqno 和状态。
cat /sys/kernel/debug/gpgpu0/ring

# 查看提交、完成、DMA、doorbell、IRQ、reset 和错误计数。
cat /sys/kernel/debug/gpgpu0/stats

# 查看当前仍存在的 job 和 BO。
cat /sys/kernel/debug/gpgpu0/jobs
cat /sys/kernel/debug/gpgpu0/bos

# 查看最近一次设备错误。
cat /sys/kernel/debug/gpgpu0/last_error
```

遇到问题时按现象定位：

| 现象 | 先看什么 | 常见原因 |
|---|---|---|
| `lspci` 看不到设备 | `lspci -nn`、QEMU 启动参数 | QEMU 没挂 `-device gpgpu` |
| 设备在但 `/dev/gpgpu0` 没有 | `dmesg`、`lspci -k` | 模块没加载或 probe 失败 |
| submit 后不完成 | `ring`、`stats`、`/proc/interrupts` | doorbell、DMA 地址或设备队列状态异常 |
| IRQ 不增长但 seqno 增长 | `lspci -vv`、`ring` | MSI-X 被屏蔽，轮询路径仍可能正常 |
| BO 创建失败 | `bos`、`last_error` | VRAM 不足、大小未对齐或 handle 已失效 |
| QEMU 报非法 descriptor | ABI 文档、descriptor reserved 字段 | 字节序、偏移、opcode 或 reserved 错误 |

```sh
# 查看本次启动以来的内核日志，重点关注 gpgpu 前缀。
dmesg | grep gpgpu

# 实时跟踪新产生的驱动日志。
dmesg -w

# 打开 GPGPU tracepoint，观察提交、完成、DMA 和 reset。
echo 1 > /sys/kernel/debug/tracing/events/gpgpu/enable

# 运行一个测试程序，让它产生事件。
/gpgpu-2b-test

# 查看事件时间线。
cat /sys/kernel/debug/tracing/trace

# 关闭 tracepoint，避免后续日志过多。
echo 0 > /sys/kernel/debug/tracing/events/gpgpu/enable
```

## 7. 容易混淆的概念

### UAPI 和 ABI

- UAPI：应用和 Linux KMD 之间的接口，例如 `ioctl`、`handle`、`job_id`。
- 设备 ABI：KMD 和 QEMU PCIe 设备之间的接口，例如 descriptor 字节布局、BAR 寄存器和 doorbell。

### BO 和 ring

- BO：存放 kernel、args 或数据的内存对象。
- ring：存放命令 descriptor 的共享命令队列。

一个 BO 可以被 DMA 或 COMPUTE 使用，但不等于一条命令；ring 里的 descriptor 才是命令。

### handle、VRAM offset、DMA 地址

- handle：用户态看到的 capability 编号，例如 `7`。
- VRAM offset：QEMU 显存数组中的偏移，例如 `0x20000`。
- DMA 地址：设备访问 guest RAM 时使用的地址。

它们都可能用 64 位整数表示，但语义完全不同，不能互相替换。

### WAIT、poll 和 REAP

- `WAIT`：查询或等待指定 job，不负责销毁 job 元数据。
- `poll`：告诉用户态“当前有完成 job 可以取了”。
- `REAP`：从完成 FIFO 取出结果，并释放该 job。

规范流程是：提交 -> WAIT 或 poll -> REAP。

### QEMU 的“模拟”

QEMU 设备虽然最终在宿主机进程中执行 C 函数，但它仍然模拟 guest 可观察的硬件边界：PCI 配置空间、BAR、guest RAM DMA、queue head/tail、MSI-X 和错误状态。阅读时要始终问：“这是 guest 驱动看到的设备行为，还是 QEMU 内部实现细节？”

## 最后给你的学习建议

第一次阅读时，先只追一条最短路径：

```text
gpgpu-info
  -> GET_INFO
  -> KMD ioctl 分发
  -> PCI 设备信息寄存器
```

然后追一条 DMA 路径，再追一条 COMPUTE 路径。每读完一个函数，只写一句“输入是什么、改变了什么状态、下一步通知谁”。这样比从头到尾通读所有文件更容易建立整体模型。

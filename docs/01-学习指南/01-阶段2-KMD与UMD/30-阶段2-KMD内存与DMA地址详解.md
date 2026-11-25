# 阶段 2 KMD 内存与 DMA 地址详解

阶段 2 的 `gpgpu.ko` 同时碰到 guest 系统 RAM、模拟 VRAM 和 PCI BAR 三块空间。读代码时最容易卡住的问题是：**ring 到底在哪？BAR0 和 BAR2 分别放什么？一个 DMA 请求里到底有几种地址？**

这篇文档只回答这一类问题。范围是 [`gpgpu-kmd/`](../../../gpgpu-kmd/) 构建的 `gpgpu.ko`、`/dev/gpgpu0`，以及 QEMU 的 [`hw/gpgpu/gpgpu.c`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c)。

- [1. 先看结论](#1-先看结论)
- [2. 三种内存和三个 BAR](#2-三种内存和三个-bar)
- [3. ring 本体：16 KiB 的 coherent 缓冲区](#3-ring-本体16-kib-的-coherent-缓冲区)
- [4. BAR0：队列寄存器和 ring 的 DMA 地址](#4-bar0队列寄存器和-ring-的-dma-地址)
- [5. BAR2：VRAM 窗口、BO 与分配器](#5-bar2vram-窗口bo-与分配器)
  - [5.1 一块 BO 的三个值](#bo-values)
  - [5.2 gen_pool 怎么分显存](#gen-pool)
  - [5.3 IDA 与 XArray 怎么编号和查表](#ida-xarray)
  - [5.4 跟完 BO_CREATE](#bo-create)
  - [5.5 DMA 和 mmap 怎么找到同一个 BO](#bo-lookup)
  - [5.6 销毁、引用计数和失败清理](#bo-release)
  - [5.7 观察 BO 的创建和回收](#bo-observe)
  - [5.8 多个打开实例如何共享一个 vram_pool](#vram-pool)
- [6. 地址总表](#6-地址总表)
  - [6.1 两层地址：取命令 vs 搬数据](#61-两层地址取命令-vs-搬数据)
- [7. 六条数据路径](#7-六条数据路径)
- [8. 常见混淆](#8-常见混淆)
- [9. 一页速查](#9-一页速查)
- [10. 相关文档与源码](#10-相关文档与源码)

## 1. 先看结论

| 问题 | 结论 |
| --- | --- |
| ring 本体在哪 | **guest 系统 RAM** 中一块 16 KiB 的 coherent 缓冲区 |
| 一块 descriptor 多大 | 64 字节；ring 有 256 个槽位，共 `64 × 256 = 16 KiB` |
| BAR0 放什么 | 控制/状态/queue 寄存器；其中 `QUEUE_BASE_LO/HI` 存 **ring 的 DMA 地址**，不是 ring 本体 |
| BAR2 放什么 | **模拟 VRAM 窗口**；BO 的数据在这里，不在 ring 里 |
| BAR4 放什么 | doorbell；写新的 tail 通知设备取命令 |
| CPU 怎么写 descriptor | 用 `ring->cpu`（内核虚拟地址） |
| 设备怎么读 descriptor | 用 `ring->dma`（DMA 地址），通过 PCI DMA 读 guest RAM |
| BO 的 CPU 访问 | `gdev->bar2 + offset`（内核 MMIO），或用户 `mmap()` 后的用户 VA |
| 设备访问 BO 用的地址 | `bo->offset + bo_offset`，这是 **VRAM 偏移**，写进 descriptor 的 VRAM 侧 |
| 设备访问用户页用的地址 | `sg_dma_address(sg)`，这是用户页的 **DMA 地址**，写进 descriptor 的 SYSTEM 侧 |

**这两个地址都属于 descriptor 内部，不是 ring 的 `ring->dma`。** 一笔 DMA 有两层地址：

1. 设备先按 `ring->dma`（来自 BAR0 `QUEUE_BASE`）取回 descriptor 本身；
2. 再按 descriptor 里的 `src_addr`/`dst_addr` 访问用户页或 VRAM。

`sg_dma_address()` 属于第 2 层，写在 descriptor 的 SYSTEM 侧；`bo->offset + bo_offset` 写在 VRAM 侧。详细展开见 [6.1](#61-两层地址取命令-vs-搬数据)。

一句话：

> **ring 和用户页在 guest 系统 RAM，设备用 DMA 地址访问；BO 在模拟 VRAM，设备用 VRAM 偏移访问；BAR0/BAR2/BAR4 是 CPU 看设备的三个 MMIO 窗口。**

## 2. 三种内存和三个 BAR

### 2.1 guest 系统 RAM

guest Linux 的普通内存，内核对象、ring、用户 `source/result` 都在这里。

- 内核对象用 `kzalloc_obj()`、`kvmalloc_array()` 分配；
- ring 用 `dma_alloc_coherent()` 分配；
- 用户页由 `pin_user_pages_fast()` 固定，再由 `dma_map_sgtable()` 映射成设备可用的 DMA 地址。

这类内存的地址有三种常见视图：用户 VA、内核 VA、DMA 地址。

### 2.2 模拟 VRAM

QEMU 设备私有的显存数组 `s->vram_ptr`，大小 `vram_size`（默认 64 MiB）。它不在 guest 的系统 RAM 里，guest 只能通过 BAR2 窗口访问。

当前 QEMU 用 `memory_region_init_io()` 注册 BAR2（[gpgpu.c:1488](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1488)），所以 BAR2 是 **IO-backed MMIO 窗口**，读写回调最终访问 `s->vram_ptr`。不要把它当成一块普通 RAM。

BO 的 `bo->offset` 就是这段 VRAM 里的字节偏移。设备执行 DMA/COMPUTE 时直接使用这个偏移，QEMU 侧对应 `s->vram_ptr + offset`。

### 2.3 三个 BAR

| BAR | 默认大小 | 用途 | 驱动中的映射 |
| --- | ---: | --- | --- |
| BAR0 | 1 MiB | 设备标识、全局控制、IRQ、queue 寄存器 | `gdev->bar0` |
| BAR2 | 64 MiB | 模拟 VRAM 窗口 | `gdev->bar2` |
| BAR4 | 64 KiB | queue 0 doorbell | `gdev->bar4` |

```text
guest 系统 RAM
├─ 内核对象：gdev / gfile / bo / job
├─ 16 KiB descriptor ring（dma_alloc_coherent）
│    ├─ ring->cpu  内核 VA，CPU 写 descriptor
│    └─ ring->dma  DMA 地址，设备读 descriptor
└─ 用户缓冲区 source / result
     ├─ user_ptr              用户 VA
     ├─ pin → struct page *   页对象
     ├─ SG 表                 CPU 视角的页段
     └─ dma_map_sgtable → sg_dma_address()  DMA 地址

QEMU 模拟显存（宿主内存 s->vram_ptr）
└─ BO 区间 [bo->offset, bo->offset + bo->size)
     ├─ descriptor 的 VRAM 侧：bo->offset + bo_offset
     ├─ CPU MMIO：gdev->bar2 + offset，或用户 mmap 后的 VA
     └─ 设备内部：s->vram_ptr + offset

PCI BAR 窗口
├─ BAR0 1 MiB：控制/状态/queue 寄存器
├─ BAR2 64 MiB：VRAM 窗口
└─ BAR4 64 KiB：doorbell
```

## 3. ring 本体：16 KiB 的 coherent 缓冲区

[`gpgpu_queue_init()`](../../../gpgpu-kmd/gpgpu_queue.c#L95) 负责分配 ring：

```c
size_t bytes = sizeof(*ring->cpu) * GPGPU_QUEUE_ENTRIES; /* 64 × 256 = 16 KiB */
ring->cpu = dma_alloc_coherent(&gdev->pdev->dev, bytes, &ring->dma,
                               DMA_BIDIRECTIONAL);
```

- `sizeof(struct gpgpu_command_desc)` 由 `BUILD_BUG_ON()` 固定为 64 字节；
- `GPGPU_QUEUE_ENTRIES` 是 256；
- 所以 ring 是 **256 条 64 字节 descriptor**，共 16 KiB。

`dma_alloc_coherent()` 返回同一块内存的两个地址：

| 成员 | 地址类型 | 谁用 | 用途 |
| --- | --- | --- | --- |
| `ring->cpu` | 内核虚拟地址 | CPU | `memset()`、填 descriptor 字段 |
| `ring->dma` | DMA 地址 | 设备 | 写进 BAR0 `QUEUE_BASE_LO/HI`，设备据此读 ring |

注意：`struct gpgpu_ring` 里的 `head_shadow`、`tail_shadow`、`next_seqno`、`completed_seqno`、`lock` 等是**管理信息**，位于 `gdev` 的内核内存中，不在这 16 KiB 里。16 KiB 里只有 256 条 descriptor。

coherent 的含义是 CPU 和设备看到的数据在缓存一致性上由 DMA API 处理，但**发布顺序仍要自己保证**：

```c
/* 先写完 descriptor，再挂 pending job，最后发布 tail */
dma_wmb();
writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
```

`dma_wmb()` 保证 descriptor 的普通内存写先于 doorbell 对设备可见。没有它，设备可能看到新的 tail，却读到旧 descriptor 或半写入的 descriptor。

**代码阅读提示：** `dma_alloc_coherent()` 的第四个参数是 `gfp_t` 分配标志，代码里传的 `DMA_BIDIRECTIONAL` 当前值为 0，等价于“零分配标志”。真正的 DMA 方向在 `gpgpu_dma_submit()` 里设置，经 `job->direction` 传给 `dma_map_sgtable()` 和 `dma_unmap_sgtable()`。

源码：[queue 初始化](../../../gpgpu-kmd/gpgpu_queue.c#L95) · [写 descriptor 头](../../../gpgpu-kmd/gpgpu_queue.c#L190) · [提交 DMA job](../../../gpgpu-kmd/gpgpu_queue.c#L375) · [descriptor 结构](../../../gpgpu-kmd/gpgpu_hw.h#L162)

## 4. BAR0：队列寄存器和 ring 的 DMA 地址

BAR0 是控制寄存器窗口。queue 相关寄存器从 `0x0500` 开始：

| BAR0 偏移 | 寄存器 | 作用 |
| ---: | --- | --- |
| `0x0500` | `QUEUE_CONTEXT` | context，阶段 2 固定为 0 |
| `0x0504/0x0508` | `QUEUE_BASE_LO/HI` | **ring 的 DMA 地址**，即 `ring->dma` |
| `0x050c` | `QUEUE_SIZE` | ring 总槽位数，256 |
| `0x0510` | `QUEUE_HEAD` | 设备已消费到的逻辑位置 |
| `0x0514` | `QUEUE_TAIL` | doorbell 最近发布的 tail |
| `0x0518` | `QUEUE_CTRL` | enable / stop / reset |
| `0x051c` | `QUEUE_STATUS` | idle / running / stopped / error |
| `0x0520/0x0524` | `COMPLETED_SEQ_LO/HI` | 最近完成序号 |
| `0x0528` | `QUEUE_ERROR` | 错误位，W1C |
| `0x052c` | `QUEUE_TIMEOUT` | 执行预算 |

[`gpgpu_queue_program_locked()`](../../../gpgpu-kmd/gpgpu_queue.c#L57) 的建队顺序：

```c
gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_RESET);
gpgpu_writel(gdev, GPGPU_REG_QUEUE_CONTEXT, 0);
gpgpu_writel(gdev, GPGPU_REG_QUEUE_BASE_LO, lower_32_bits(ring->dma));
gpgpu_writel(gdev, GPGPU_REG_QUEUE_BASE_HI, upper_32_bits(ring->dma));
gpgpu_writel(gdev, GPGPU_REG_QUEUE_SIZE, ring->entries);
...
gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_ENABLE);
```

QEMU 侧消费时，从 `QUEUE_BASE` 取出 ring 的 DMA 地址，按 `head & (size - 1)` 算出槽位，再用 `pci_dma_read()` 从 guest RAM 读 64 字节 descriptor（[gpgpu.c:565](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L565)）。

**所以 BAR0 里放的是“ring 在哪里”，不是 ring 本身。** 把 ring 放进 BAR0 会让每一次 descriptor 写都变成 MMIO 写，设备还要读自己的 BAR，没有必要；把 ring 放进 VRAM 又会占用显存，而且 ring 属于控制面数据。现在的设计让 ring 留在 guest RAM，正好利用 PCIe 设备的 Bus Master DMA 能力。

源码：[建队](../../../gpgpu-kmd/gpgpu_queue.c#L57) · [QEMU 读 descriptor](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L565) · [QEMU doorbell](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1373)

<a id="bo-alloc"></a>

## 5. BAR2：VRAM 窗口、BO 与分配器

BAR2 是模拟 VRAM 窗口。设备对象 `gdev` 上有一个共享的 `vram_pool`；每次独立 `open()` 建立自己的 `gfile`，里面各有编号分配器和查找表。不同打开实例可以各有一个 `handle=1`，两个 BO 从同一个显存池分得各自的区间。

<a id="bo-values"></a>

### 5.1 一块 BO 的三个值

`struct gpgpu_bo` 记录一段 VRAM：`offset` 是区间起点，`size` 是长度。假设设备空闲，应用打开 `/dev/gpgpu0` 后创建第一个 4 KiB BO：

| 数值 | 谁产生 | 谁用 |
| --- | --- | --- |
| `bo->offset = 0x10000` | `gen_pool_alloc_algo()` | KMD 定位 VRAM 区间 |
| `handle = 1` | `ida_alloc_min(&gfile->handles, ...)` | 应用在 `MEMCPY`、`SUBMIT`、`BO_DESTROY` 传回 |
| `token = 1` | `ida_alloc_min(&gfile->mmap_ids, ...)` | 驱动用 `token << PAGE_SHIFT` 生成 `mmap_offset = 0x1000` |

**为什么 `bo->offset` 是 `0x10000`，不是 0？** 低 64 KiB 被 [`GPGPU_VRAM_GUARD_BYTES`](../../../gpgpu-kmd/gpgpu_bo.c#L15) 保留给设备自检和保留区，`gen_pool` 的可分配 chunk 从 `0x10000` 开始（[池初始化](../../../gpgpu-kmd/gpgpu_bo.c#L56)），所以池里第一次 4 KiB 分配返回 `0x10000`。另一个原因是 `gen_pool_alloc_algo()` 返回 0 表示失败，池从 0 开始会让“第一个合法区间”和“分配失败”混淆。

**为什么 `mmap_offset` 是 `0x1000`，不是 `0x10000`？** `mmap_offset` 不是 VRAM 偏移，而是 `token << PAGE_SHIFT`（[编码位置](../../../gpgpu-kmd/gpgpu_bo.c#L177)）。`mmap()` 的 offset 参数以字节为单位，内核却把 `vma->vm_pgoff = offset >> PAGE_SHIFT` 当作页号；token 是页号形式的查表键，所以要左移 12 位换成字节：

| token | `mmap_offset = token << 12` | 内核得到的 `vm_pgoff` |
| ---: | ---: | ---: |
| 1 | `0x1000` | 1 |
| 2 | `0x2000` | 2 |

如果直接返回 token=1，`mmap()` 收到的是 1 字节偏移，既可能因未页对齐返回 `EINVAL`，右移后也会变成 `vm_pgoff=0`，查不到 token 1。也不能直接返回 `bo->offset=0x10000`：那会把 VRAM 偏移暴露成用户可猜的映射键，绕过 per-file 的 token 隔离。完整的查表路径见 [5.5](#bo-lookup)。

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 900
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart LR
    H["ioctl 传入 handle = 1"] --> A["bos[1]"]
    U["mmap 传入偏移 0x1000"] --> T["vm_pgoff = 1"]
    T --> B["mmap_tokens[1]"]
    A --> BO["同一个 BO"]
    B --> BO
    BO --> R["VRAM 区间<br/>offset = 0x10000<br/>size = 4096 B"]
```

[BO 与打开实例的结构体](../../../gpgpu-kmd/gpgpu_drv.h#L62) · [open 初始化表](../../../gpgpu-kmd/gpgpu_drv.c#L226)

<a id="gen-pool"></a>

### 5.2 gen_pool 怎么分显存

`gen_pool` 是内核的通用区间分配器。驱动先提供一段可管理的地址范围，池再用位图记录哪些小块已经分出。头文件是 `<linux/genalloc.h>`，实现主要在 `lib/genalloc.c`。这里提供的是从 `0x10000` 开始的 VRAM 偏移区间，前 64 KiB 留给设备自检等用途。 [Linux genalloc 文档](https://docs.kernel.org/core-api/genalloc.html) · [本项目的池初始化](../../../gpgpu-kmd/gpgpu_bo.c#L56)

| API | 参数怎么填 | 返回值及后续处理 |
| --- | --- | --- |
| `gen_pool_create(min_alloc_order, nid)` | 最小分配粒度为 `1UL << min_alloc_order`；`nid` 是池元数据的 NUMA 节点，`-1` 交给内核。驱动传 `PAGE_SHIFT, -1`。 | 成功得到空池指针，失败返回 `NULL`。 |
| `gen_pool_add(pool, addr, size, nid)` | 池、区间起点、区间字节数、NUMA 节点。驱动传起点 `0x10000` 和到 VRAM 末尾的可用字节数。 | 成功返回 0，失败返回负 errno；本驱动失败时销毁空池。 |
| `gen_pool_alloc_algo(pool, size, algo, data)` | 从池取 `size` 字节；`algo` 是找空闲区间的回调，`data` 是附加参数。本项目用 `gen_pool_best_fit` 和 `NULL`。 | 成功返回区间起点，作为 `bo->offset`；返回 0 表示失败，驱动报 `-ENOSPC`。 |
| `gen_pool_free(pool, addr, size)` | 原池、原起点、分配长度。驱动用 `bo->offset`、`bo->size`。 | 返回 void，把区间标为空闲。 |
| `gen_pool_destroy(pool)` | 指定池；调用前应归还所有区间。 | 返回 void；设备对象最终释放时销毁。 |

`gen_pool_create(PAGE_SHIFT, -1)` 对 4 KiB 页等价于 `gen_pool_create(12, -1)`：一个 bit 对应 4096 字节。`BO_CREATE` 入口要求 `bytes` 非零且按页对齐，BO 层再检查 `bytes <= U32_MAX`。 [大小校验与分配](../../../gpgpu-kmd/gpgpu_bo.c#L114)

`gen_pool_alloc_algo()` 先把请求字节数换算成需要的**连续 bit 数**：`nbits = ceil(bytes / (1 << order))`。申请 8 KiB、order=12 时 `nbits=2`。每个 bit 代表一个 4 KiB 分配单元，`0` 空闲、`1` 已用：

| 位图下标 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| bit | 0 | 0 | 0 | 1 | 0 | 0 | 1 | 1 |
| 含义 | 空闲 | 空闲 | 空闲 | 已用 | 空闲 | 空闲 | 已用 | 已用 |

连续空闲区间是下标 0–2（3 页）和下标 4–5（2 页）。

这张位图不是把显存预先切成固定块再逐块发出去。`gen_pool_add()` 按 `nbits = size >> order` 给 chunk 分配一个位图并清零；分配时把对应 bit 置 1，释放时清 0。bit 下标 `i` 对应地址 `chunk->start_addr + (i << order)`。池里可以有多块 chunk，每块有自己的位图；本项目只有一个 chunk，所以看起来像一张覆盖整个 VRAM 的位图。

空池时所有 bit 为 0，第一次分配落在 bit 0，也就是 `0x10000`；之后没有释放时，下一次会落在紧接其后的 bit。若中间释放过 BO，best-fit 会优先复用刚好够大的空洞，所以“下一次分配”不一定紧接上一次。

从下标 0 开始的空洞有 3 页，从下标 4 开始的空洞有 2 页。`gen_pool_best_fit()` 先找第一个长度至少为 `nr` 的空闲区，再找它后面第一个已用 bit，得到这个空洞的长度；继续向后扫描，保留最短的够用空洞，遇到恰好 `nr` 的直接返回。这里它选择两页空洞，返回**位图下标 4**。接下来分配器把第 4、5 位标为已用，再计算区间起点：

```text
区间起点 = chunk 起点 + (位图下标 << PAGE_SHIFT)
         = 0x10000    + (4 << 12)
         = 0x14000
```

回调在**一个 chunk 的位图内**找能放下请求的最小空洞。项目只向池添加了一个 chunk，所以搜索范围就是整个可用显存。best-fit 可能扫描多个空洞，遇到恰好等大的区间会提前返回；总空闲字节够但连续空洞不够时，仍可能分配失败。

`gen_pool_best_fit(map, size, start, nr, data, pool, start_addr)` 的参数：`map` 是当前 chunk 的位图；`size` 是搜索范围结束下标（bit）；`start` 是起始 bit；`nr` 是需要连续找到的空闲 bit 数；`data` 是分配附加参数；`pool` 是所属池；`start_addr` 是 chunk 起始地址。这个实现只使用前四个参数，找到时返回起始 bit，下标等于 `size` 表示没找到。

<a id="ida-xarray"></a>

### 5.3 IDA 与 XArray 怎么编号和查表

IDA 是整数 ID 分配器。`gfile->handles` 记录 BO handle，`gfile->mmap_ids` 记录 token，`gfile->job_ids` 记录 job ID。每份 IDA 都能从 1 开始发号。头文件是 `<linux/idr.h>`。 [初始化两份 IDA](../../../gpgpu-kmd/gpgpu_drv.c#L228) · [Linux IDA 文档](https://docs.kernel.org/core-api/idr.html#ida-usage)

| API | 参数怎么填 | 返回值及后续处理 |
| --- | --- | --- |
| `ida_init(ida)` | `struct ida *`；open 时初始化。 | 返回 void。 |
| `ida_alloc_min(ida, min, gfp)` | `min` 是包含在范围内的最小值；可睡眠路径用 `GFP_KERNEL`。 | 成功返回非负 int；负值是错误，如 `-ENOSPC`、`-ENOMEM`。 |
| `ida_free(ida, id)` | 归还原 IDA 的编号。 | 返回 void，之后可复用。 |
| `ida_destroy(ida)` | 清理整份 IDA。 | 返回 void，文件释放时调用。 |

在空 IDA 上连续两次 `ida_alloc_min(ida, 1, GFP_KERNEL)` 会拿到 1 和 2；归还 1 后，下次可能重新拿到 1。所以 handle 只在所属打开实例和对象生命周期内有效。IDA 用 bit 记录编号占用，内部用 XArray 存位图，并跳到有空闲编号的分组；`ida_alloc_min()` 直接走 `ida_alloc_range()`。

XArray 可以当成按整数下标访问的指针表。`bos[1] = bo` 表示编号 1 对应这个对象。头文件是 `<linux/xarray.h>`。内核用按需分配节点的树实现，查找时沿下标的二进制位走路径。 [Linux XArray 文档](https://docs.kernel.org/core-api/xarray.html#overview)

| API | 参数怎么填 | 返回值及后续处理 |
| --- | --- | --- |
| `xa_init(xa)` | `struct xarray *`。 | 返回 void，得到空表。 |
| `xa_store(xa, index, entry, gfp)` | 表、整数下标、指针、分配标志。例：`&gfile->bos, id, bo, GFP_KERNEL`。 | 成功返回旧表项；失败返回编码错误，用 `xa_err()` 取负 errno。 |
| `xa_load(xa, index)` | 表、整数下标。 | 返回指针，查不到返回 `NULL`。 |
| `xa_erase(xa, index)` | 表、下标。 | 摘除并返回原指针；空项返回 `NULL`。 |
| `xa_destroy(xa)` | 表。 | 返回 void，释放表自身存储；表项所指对象由驱动负责。 |

```c
/* 登记 BO。先领编号，再在 object_lock 下写表。 */
ret = xa_err(xa_store(&gfile->bos, id, bo, GFP_KERNEL));

/* 查询 BO。handle 就是表的下标。 */
bo = xa_load(&gfile->bos, handle);
```

`xa_store()` 支持覆盖旧表项。驱动先用 IDA 领空闲编号，再持 `object_lock` 登记；查表也在锁下进行，查到指针后先 `gpgpu_bo_get()` 再解锁。`xa_store(..., GFP_KERNEL)` 只能出现在可睡眠路径，不能放进硬中断。 [发放 handle 和 token](../../../gpgpu-kmd/gpgpu_bo.c#L147) · [驱动查表并取引用](../../../gpgpu-kmd/gpgpu_bo.c#L93)

### 5.4 跟完 BO_CREATE

<a id="bo-create"></a>

入口是 `gpgpu_ioctl()` 的 `GPGPU_IOCTL_BO_CREATE` 分支。它把应用结构体复制进内核，检查 `size`、`flags`、`reserved0` 和 `bytes`，再调用 `gpgpu_bo_create(gfile, args.bytes, &args.handle, &args.mmap_offset)`。 [ioctl 入口](../../../gpgpu-kmd/gpgpu_drv.c#L304)

| 顺序 | 源码做了什么 | 前述 4 KiB 示例的结果 |
| --- | --- | --- |
| 1 | `kzalloc_obj()` 建 BO 记录，`gen_pool_alloc_algo()` 从池选区间 | `offset=0x10000`、`size=4096` |
| 2 | `kref_init()` 建第一份引用，并取设备引用 | 引用交给 handle 表；设备引用保证还区间时池仍有效 |
| 3 | 持 `object_lock`，两次 `ida_alloc_min()` | `id=1`、`token=1` |
| 4 | 先 `xa_store()` 登记 `bos`，再取一份引用登记 `mmap_tokens` | 两张表指向同一个 BO，各持一份引用 |
| 5 | 解锁，填输出参数，ioctl 复制回应用 | `handle=1`、`mmap_offset=0x1000` |

`gpgpu_bo_create()` 返回 0 表示成功，两个编号通过输出指针传给上层：`*handle = id`、`*mmap_offset = (u64)token << PAGE_SHIFT`。 [创建函数](../../../gpgpu-kmd/gpgpu_bo.c#L114) · [输出参数](../../../gpgpu-kmd/gpgpu_bo.c#L176)

<a id="bo-lookup"></a>

### 5.5 DMA 和 mmap 怎么找到同一个 BO

**DMA 走 handle 表。** H2D 时应用把 `handle=1`、`bo_offset=0` 和字节数交给 `MEMCPY`。驱动检查 `bo_offset + bytes` 是否溢出，用 `gpgpu_bo_lookup()` 查 `gfile->bos[1]`，再用 `bo->size` 校验范围。descriptor 的 VRAM 目的地从 `bo->offset + bo_offset = 0x10000` 起；用户缓冲区一侧经过 pin 和 DMA 映射，生成 SYSTEM 侧 DMA 地址。`SUBMIT` 也用这张表查 kernel BO、args BO 和地址绑定。 [DMA 查 BO](../../../gpgpu-kmd/gpgpu_dma.c#L102) · [描述符填充](../../../gpgpu-kmd/gpgpu_queue.c#L344)

**CPU 映射走 token 表。** 应用调用 `mmap(..., fd, 0x1000)`，内核把最后一个参数按页换算，驱动收到 `vma->vm_pgoff = 1`，用 `xa_load(&gfile->mmap_tokens, 1)` 找回 BO。假设 BAR2 物理基址是 `0xf8000000`，驱动算 `0xf8000000 + 0x10000 = 0xf8010000`，再用 `remap_pfn_range()` 映射。 [用户态 mmap 调用](../../../gpgpu-kmd/tests/gpgpu-2b-test.c#L127) · [内核查 token](../../../gpgpu-kmd/gpgpu_bo.c#L250)

| 值 | 当作什么用 |
| --- | --- |
| `mmap_offset = 0x1000` | 用户态传回的映射参数，单位字节 |
| `vm_pgoff = 1` | 查 `mmap_tokens` 的下标 |
| `bo->offset = 0x10000` | BO 在 VRAM 内的位置 |
| `0xf8010000` | 这个例子里 BO 对应的 Guest 物理地址 |

**job ID 也走 IDA + XArray。** `gpgpu_job_register()` 用 `job_ids` 分配编号，把 job 放进 `jobs[job_id]`；`WAIT` 按编号查表，`REAP` 从完成队列摘除 job、清表项、归还 ID 并释放对象。 [登记 job](../../../gpgpu-kmd/gpgpu_dma.c#L73) · [WAIT](../../../gpgpu-kmd/gpgpu_dma.c#L413) · [REAP](../../../gpgpu-kmd/gpgpu_dma.c#L455)

<a id="bo-release"></a>

### 5.6 销毁、引用计数和失败清理

**删除表项、归还编号、释放显存是三个动作。** `BO_DESTROY` 先在锁下用 `xa_erase()` 摘掉 handle 和 token 入口，再用 `ida_free()` 归还编号；解锁后分别归还两张表持有的引用。最后一个引用消失时，`gpgpu_bo_release()` 才调用 `gen_pool_free()`。 [销毁处理](../../../gpgpu-kmd/gpgpu_bo.c#L196) · [最后一份引用释放](../../../gpgpu-kmd/gpgpu_bo.c#L22)

假设先销毁 handle、后解除映射，忽略其他线程：

| 时刻 | 仍持有 BO 的引用 | 计数 |
| --- | --- | ---: |
| BO 创建成功 | handle 表、token 表 | 2 |
| mmap 成功 | 两张表、VMA | 3 |
| BO_DESTROY 返回 | VMA | 1 |
| munmap 完成 | 最后一份引用归还，显存回池 | 0 |

映射期间还有一次短暂的查表引用：映射成功后驱动给 VMA 建自己的引用，再归还查表那份；失败时直接归还临时引用。异步 job 也持有 BO，任务进入终态时归还。 [VMA 引用回调](../../../gpgpu-kmd/gpgpu_bo.c#L222) · [映射成功与失败路径](../../../gpgpu-kmd/gpgpu_bo.c#L295)

创建失败时看 `err_free_token`、`err_free_handle`、`err_unlock_put`：第二张表登记失败，就归还为它设置的引用，摘掉已登记的第一条表项，再还 token、handle 和 BO 初始引用。创建成功但 `copy_to_user()` 回填失败时，上层 ioctl 调 `gpgpu_bo_destroy()` 走同样流程。 [创建失败回收](../../../gpgpu-kmd/gpgpu_bo.c#L180) · [回填失败清理](../../../gpgpu-kmd/gpgpu_drv.c#L319)

<a id="bo-observe"></a>

### 5.7 观察 BO 的创建和回收

在 Guest 里跑 `/gpgpu-2b-test` 前后各读一次 `/sys/kernel/debug/gpgpu0/bos`，比较 `active_bos`、`allocated_vram_bytes` 和 `vram_bytes`，确认测试自己的 BO 已回收。测试使用 **8192 字节**的 BO；上文用 **4096 字节**是为了手算。完整测试步骤见 [21 第 7 节](21-阶段2-KMD测试逐项详解.md#7-从编译到运行)。

要验证打开实例隔离，可以看 `gpgpu-stress-test` 中子进程重新打开设备，再用父进程 handle 或 mmap token 访问的测试。 [BO 统计实现](../../../gpgpu-kmd/gpgpu_debugfs.c#L49) · [隔离测试源码](../../../gpgpu-kmd/tests/gpgpu-stress-test.c#L128)

<a id="vram-pool"></a>

### 5.8 多个打开实例如何共享一个 vram_pool

“共享”靠指针指向同一个设备对象，不是每个 `gfile` 复制一份池。

```text
gpgpu_device（每台 PCI 设备一个，kref 管理生命周期）
├── vram_pool ──► gen_pool，管理 [0x10000, vram_size)
└── ...

gfile A ── gdev 指针 ──► 同一个 gpgpu_device
    └── bos[1] ──► BO A [0x10000, 0x11000)
gfile B ── gdev 指针 ──► 同一个 gpgpu_device
    └── bos[1] ──► BO B [0x11000, 0x12000)
```

代码路径：

1. **probe 建池一次。** [`gpgpu_bo_init(gdev)`](../../../gpgpu-kmd/gpgpu_bo.c#L56) 里 `gdev->vram_pool = gen_pool_create(...)`，再把 `[0x10000, vram_size)` 加入池；调用点在 [gpgpu_drv.c:584](../../../gpgpu-kmd/gpgpu_drv.c#L584)。
2. **open 建 file，不建池。** [`gpgpu_open()`](../../../gpgpu-kmd/gpgpu_drv.c#L202) 从 `miscdevice` 找到 `gdev`，[`gpgpu_device_get(gdev)`](../../../gpgpu-kmd/gpgpu_drv.c#L215) 取引用，新建 `gfile` 后只保存 [`gfile->gdev = gdev`](../../../gpgpu-kmd/gpgpu_drv.c#L224)。
3. **BO 从同一池分配。** [`gpgpu_bo_create()`](../../../gpgpu-kmd/gpgpu_bo.c#L130) 用 `gen_pool_alloc_algo(gfile->gdev->vram_pool, ...)`；所有打开实例都走这一个指针。
4. **BO 归还到同一池。** [`gpgpu_bo_release()`](../../../gpgpu-kmd/gpgpu_bo.c#L22) 调 `gen_pool_free(bo->gdev->vram_pool, ...)`，然后 `gpgpu_device_put(bo->gdev)`。

生命周期：每个 `gfile` 和每个 BO 都持有 `gdev` 引用，所以即使 PCI 设备被 remove，只要还有 fd 或 BO，`gdev` 和 `vram_pool` 就不会释放；最后一个引用消失时，[`gpgpu_device_release()`](../../../gpgpu-kmd/gpgpu_drv.c#L25) 才调 [`gpgpu_bo_fini()`](../../../gpgpu-kmd/gpgpu_bo.c#L80) 销毁池。

并发：`gen_pool` 内部有 `spinlock_t lock`，`gen_pool_alloc_algo()`/`gen_pool_free()` 自己串行化对池的修改；驱动的 `object_lock` 保护的是每个 `gfile` 的 IDA/XArray，不是池。

隔离：池共享，编号表私有。A 和 B 都可以有 `handle=1`，但查表用各自的 `gfile->bos`，两个 handle 指向不同 BO。

一句话：**共享的是池，隔离的是每个 file 的 handle/token 表。**

## 6. 地址总表

| 值或表达式 | 属于什么地址空间 | 谁产生 | 谁使用 |
| --- | --- | --- | --- |
| `user_ptr` | 用户虚拟地址 | 应用 | `access_ok()`、pin |
| `page_start = user_ptr & PAGE_MASK` | 用户 VA，页对齐 | KMD | `pin_user_pages_fast()` |
| `job->pages[]` | `struct page *` 数组 | pin | `sg_alloc_table_from_pages()` |
| `job->sgt` | CPU 视角 SG 表 | SG API | `dma_map_sgtable()` |
| `sg_dma_address(sg)` / `pending_dma` | **DMA 地址** | DMA API | descriptor 的 SYSTEM 侧；不是 ring 的 `ring->dma` |
| `sg_dma_len(sg)` / `pending_len` | 段长度 | DMA API | descriptor 的 `length` |
| `ring->cpu` | 内核虚拟地址 | `dma_alloc_coherent()` | CPU 写 descriptor |
| `ring->dma` | **DMA 地址** | `dma_alloc_coherent()` | BAR0 `QUEUE_BASE_LO/HI`；设备读 ring |
| `bo->offset` | **VRAM 偏移** | `gen_pool_alloc_algo()` | descriptor 的 VRAM 侧；`phys` 计算 |
| `bo->offset + bo_offset` | **VRAM 偏移** | KMD | descriptor 的 VRAM 侧 |
| `pci_resource_start(pdev, 2)` | **CPU 物理地址**（BAR2 基址） | PCI core | `phys = base + bo->offset` |
| `gdev->bar2 + offset` | 内核 `__iomem` VA | `pcim_iomap_regions()` | CPU 通过 BAR2 读写 VRAM |
| `gdev->bar0 + reg` | 内核 `__iomem` VA | `pcim_iomap_regions()` | 读写寄存器 |
| `gdev->bar4 + 0` | 内核 `__iomem` VA | `pcim_iomap_regions()` | 写 doorbell |
| `mmap_offset` | **token**，不是地址 | `BO_CREATE` | 应用传给 `mmap()` |
| `vma->vm_pgoff` | **token** | 内核 mmap | 查 `mmap_tokens` |
| `vram`（mmap 返回值） | 用户虚拟地址 | `mmap()` | 应用读写 BAR2 |
| `handle` / `job_id` | 编号 / capability | IDA | 查表 |
| `head/tail/seqno` | 计数器 | 驱动/设备 | 队列管理，不是地址 |

### 6.1 两层地址：取命令 vs 搬数据

理解地址表的关键，是把一笔 DMA 拆成两层。

**第一层：设备先取命令。** BAR0 的 `QUEUE_BASE_LO/HI` 里存的是 `ring->dma`。设备用这个 DMA 地址从 guest 系统 RAM 取回 64 字节 descriptor。

**第二层：设备再按 descriptor 里的地址搬数据。** descriptor 的 `src_addr`/`dst_addr` 不是固定含义，要看 `src_space`/`dst_space`：

- space = SYSTEM(0)：这个字段是 **DMA 地址**，指向 guest 系统 RAM；
- space = VRAM(1)：这个字段是 **VRAM 偏移**，指向模拟显存。

一笔 H2D 的地址关系：

```text
第 1 层：取命令
  BAR0 QUEUE_BASE_LO/HI = ring->dma
  设备：pci_dma_read(ring->dma + slot*64) → descriptor

第 2 层：搬数据
  descriptor:
    src_addr  = sg_dma_address(sg)       用户页的 DMA 地址，src_space = SYSTEM(0)
    dst_addr  = bo->offset + bo_offset    VRAM 偏移，      dst_space = VRAM(1)
  设备：pci_dma_read(src_addr) → 临时缓冲 → s->vram_ptr + dst_addr
```

三个地址的职责：

| 地址 | 是谁的地址 | 放在哪里 | 设备拿它做什么 |
| --- | --- | --- | --- |
| `ring->dma` | ring（descriptor 数组）本身 | BAR0 `QUEUE_BASE_LO/HI` | 取 descriptor |
| `sg_dma_address(sg)` | 用户页数据 | descriptor 的 SYSTEM 侧 | 搬用户数据 |
| `bo->offset + bo_offset` | VRAM 里的 BO | descriptor 的 VRAM 侧 | 访问显存 |

**“用户页的设备访问”是什么意思？** 它是“设备访问用户页时使用的地址”。用户页是应用 `malloc()` 出来的 `source`/`result`，属于 guest 系统 RAM。应用给 KMD 的是 `user_ptr`（用户虚拟地址），设备看不懂；KMD 先 pin 页，再用 `dma_map_sgtable()` 建立 DMA 映射，得到的 `sg_dma_address()` 才是设备可见的地址。

**为什么不能直接用 `user_ptr`？** 因为它是进程虚拟地址，只有当前进程的 CPU 页表能解释；设备没有页表，而且用户页可能不连续、可迁移、可回收。pin + DMA map 解决“页在传输期间不被回收”和“设备拿到合法可达地址”两件事。

D2H 只是把两侧对调：

```text
src_addr  = bo->offset + bo_offset   src_space = VRAM(1)
dst_addr  = sg_dma_address(sg)       dst_space = SYSTEM(0)
```

VRAM→VRAM 自检两边都是 VRAM 偏移，没有用户页，也没有 `sg_dma_address`。COMPUTE 的 kernel/args 也都是 VRAM 偏移。

一个类比：

- `ring->dma`：取件单放在哪个柜子；
- `sg_dma_address()`：取件单上写的货物地址；
- `bo->offset`：取件单上写的仓库地址。

三者是三个不同位置。**`sg_dma_address()` 属于 descriptor 里的数据地址，不是 ring 的 `ring->dma`。**

从用户页 pin、SG 建表到 ring 描述符写入的完整过程见 [31](31-阶段2-KMD-DMA建表与Ring描述符匹配详解.md)。

## 7. 六条数据路径

### 7.1 ring 发布

CPU 写 `ring->cpu[tail & mask]`，推进 `tail_shadow`，`dma_wmb()` 后写 BAR4 doorbell；QEMU 用 `ring->dma + slot*64` 读 descriptor 并更新 HEAD/COMPLETED_SEQ。完整调用树见 [13 第 5 节](13-阶段2-KMD架构与函数调用详解.md#5-跟一次-memcpy-走完整条链)。

对应源码：[写 descriptor](../../../gpgpu-kmd/gpgpu_queue.c#L190) · [发布 DMA job](../../../gpgpu-kmd/gpgpu_queue.c#L375)

### 7.2 H2D

以 `source + 3` 上传 8192 字节到 BO 为例：

```text
user_ptr = source + 3                      用户 VA
  → page_offset = 3，page_start = user_ptr & PAGE_MASK
  → pin_user_pages_fast()                  job->pages[]
  → sg_alloc_table_from_pages(page_offset, bytes)
  → dma_map_sgtable(DMA_TO_DEVICE)
  → sg_dma_address(sg)                     SYSTEM DMA 地址
       → descriptor.src_addr，src_space = SYSTEM(0)

bo->offset + bo_offset                     VRAM 偏移
  → descriptor.dst_addr，dst_space = VRAM(1)
```

地址的两层关系见 [6.1](#61-两层地址取命令-vs-搬数据)：`ring->dma` 用来取 descriptor，`sg_dma_address()` 是 descriptor 里的数据地址。

驱动先合并相邻 DMA 地址，再写 `N` 条 DMA descriptor 和 1 条 FENCE，最后敲一次 doorbell。QEMU 执行时：

```text
pci_dma_read(SYSTEM DMA 地址) → 临时缓冲 → memcpy 到 s->vram_ptr + VRAM 偏移
```

对应源码：[DMA 提交](../../../gpgpu-kmd/gpgpu_dma.c#L102) · [pin 用户页](../../../gpgpu-kmd/gpgpu_dma.c#L160) · [SG](../../../gpgpu-kmd/gpgpu_dma.c#L171) · [DMA map](../../../gpgpu-kmd/gpgpu_dma.c#L177) · [descriptor 填充](../../../gpgpu-kmd/gpgpu_queue.c#L344) · [QEMU DMA 执行](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L141)

### 7.3 D2H

地址类型不变，方向反过来：

```text
pin 时带 FOLL_WRITE（设备要写这些页）
dma_map_sgtable(DMA_FROM_DEVICE)
descriptor.src_addr = VRAM 偏移，src_space = VRAM
descriptor.dst_addr = SYSTEM DMA 地址，dst_space = SYSTEM
完成后 dma_unmap_sgtable()
再用 unpin_user_pages_dirty_lock(..., true) 标记用户页已脏
```

对应源码：[释放资源](../../../gpgpu-kmd/gpgpu_dma.c#L22)

### 7.4 VRAM → VRAM 自检

probe 自检不碰用户页，只测 VRAM 内部搬运：

```text
source = 0x1000，destination = 0x2000   （低 64 KiB 保留区）
descriptor.src_space = VRAM，dst_space = VRAM
CPU：writel(pattern, gdev->bar2 + 0x1000)
设备：memmove(s->vram_ptr + 0x2000, s->vram_ptr + 0x1000, 4)
CPU：readl(gdev->bar2 + 0x2000) 校验
```

对应源码：[自检](../../../gpgpu-kmd/gpgpu_queue.c#L282)

### 7.5 COMPUTE 的 args 改写

`SUBMIT` 的 kernel/args 也是 BO。KMD 校验绑定后，会把地址参数槽改写成 VRAM 偏移：

```c
memcpy_toio(job->gdev->bar2 + job->args_bo->offset +
            job->args_offset + i * sizeof(value), &value, sizeof(value));
```

`memcpy_toio()` 是 **CPU 通过 BAR2 MMIO 直接写 VRAM**，不是 DMA。写入的 `value` 是 `bound->offset + bindings[i].offset`，也就是另一个 BO 的 VRAM 偏移。设备执行 COMPUTE 时从 `s->vram_ptr + kernel_addr` 取指令、从 `s->vram_ptr + kernel_args` 取参数。

对应源码：[COMPUTE 提交](../../../gpgpu-kmd/gpgpu_dma.c#L213) · [参数改写](../../../gpgpu-kmd/gpgpu_dma.c#L296)

### 7.6 用户 mmap

应用把 `mmap_offset` 传给 `mmap()`；内核换算成 token，查 `mmap_tokens` 找到 BO，再用 `pci_resource_start(BAR2) + bo->offset` 得到 CPU 物理地址，交给 `remap_pfn_range()`。`phys` 不是 DMA 地址，`mmap_offset` 也不是 VRAM 偏移。完整例子见 [5.5](#bo-lookup)。

对应源码：[BO mmap](../../../gpgpu-kmd/gpgpu_bo.c#L250)

## 8. 常见混淆

1. **`ring->cpu` ≠ `ring->dma`**
   同一块 16 KiB，两种视图。CPU 用 `cpu` 填，设备用 `dma` 读。

2. **`bo->offset` ≠ `mmap_offset`**
   `bo->offset` 是 VRAM 内部偏移；`mmap_offset` 是 `token << PAGE_SHIFT` 的 file 私有凭据。

3. **`pci_resource_start()` 是 CPU 物理地址，不是 DMA 地址**
   它只用于 `remap_pfn_range()`，不能写进 descriptor。

4. **`sg_dma_address()` 是用户数据的 SYSTEM DMA 地址**
   它写在 descriptor 里，不是 ring 的 `ring->dma`；`ring->dma` 只用于取 descriptor。不要用 `virt_to_phys()`、`page_to_phys()` 或 `user_ptr` 代替。IOMMU 下它可能是 IOVA。

5. **BAR2 是 IO-backed 窗口**
   QEMU 用 `memory_region_init_io()` 注册，背后是 `s->vram_ptr`；guest 的 BAR2 不是 guest RAM，`gdev->bar2` 是内核 `__iomem` 映射，不能当普通指针解引用。

6. **`dma_map_sgtable()` 之后 SG 段数可能变少**
   DMA API 可能合并页面；驱动再按相邻 DMA 地址合并一次。`npages`、`sgt.nents`、`descriptor_count` 是三个不同的数。

7. **`handle`、`token`、`job_id` 都不是地址**
   它们是当前 file 内的编号/capability，只在查表时使用。

8. **`head`、`tail`、`seqno` 不是地址**
   它们是队列计数器和完成序号；`QUEUE_BASE` 才是地址。

9. **BAR0 的 `QUEUE_BASE_LO/HI` 存的是 ring 的 DMA 地址**
   不是 ring 数据本身，也不是 VRAM 偏移，更不是 CPU 虚拟地址。

## 9. 一页速查

```text
ring/descriptor：guest RAM 的 16 KiB，CPU 用 ring->cpu 写，设备用 ring->dma 读
BAR0：队列寄存器；BAR2：VRAM 窗口；BAR4：doorbell
取命令：ring->dma；搬数据：sg_dma_address（SYSTEM 侧）和 bo->offset（VRAM 侧）
DMA 地址 = 设备看 guest RAM；VRAM 偏移 = 设备看显存；CPU 物理地址 = CPU 看 BAR
token/handle/job_id、head/tail/seqno 都不是地址
```

## 10. 相关文档与源码

- 调用树与一笔 DMA 的完整流程：[阶段 2 KMD 架构与函数调用详解](13-阶段2-KMD架构与函数调用详解.md)
- 用户页 pin、SG 建表、DMA 段合并到 ring 描述符：[DMA 建表与 Ring 描述符匹配详解](31-阶段2-KMD-DMA建表与Ring描述符匹配详解.md)
- 关键词与整体分层：[GPGPU 代码阅读入门](15-GPGPU代码阅读入门.md)
- 应用需求到驱动接口：[阶段 2 从应用需求到 KMD 实现](18-阶段2-从应用需求到KMD实现.md)
- 对象关系、ring 和 job 生命周期：[阶段 2 KMD 架构与函数调用详解](13-阶段2-KMD架构与函数调用详解.md#2-四种对象和三种编号)
- 内核分配器与 API 语义：[KMD 内核子系统与 API 详解](07-KMD内核子系统与API详解.md#kmd-bo)
- 内核 DMA API 语义：[KMD 内核子系统与 API 详解](07-KMD内核子系统与API详解.md)
- UAPI：[阶段 2 UAPI v0](../../02-接口协议/02-gpgpu-uapi-v0.md)
- 设备 ABI：[GPGPU 设备 ABI v1](../../02-接口协议/01-gpgpu-abi-v1.md)
- 驱动源码：[gpgpu_queue.c](../../../gpgpu-kmd/gpgpu_queue.c) · [gpgpu_dma.c](../../../gpgpu-kmd/gpgpu_dma.c) · [gpgpu_bo.c](../../../gpgpu-kmd/gpgpu_bo.c) · [gpgpu_drv.h](../../../gpgpu-kmd/gpgpu_drv.h)
- QEMU 设备：[gpgpu.c](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c)

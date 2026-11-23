# GPGPU 显存管理专题

这篇手册沿当前 `gpgpu-runtime`、`gpgpu-accel` 和 QEMU 设备模型讲解显存管理。先追一块普通 BO 从分配到回收，再看同一套 GPU 地址空间如何支持共享、缺页迁移和超过 4 GiB 的存储。

## 目录

- [0. 框架与地址地图](#0-框架与地址地图)
- [1. BO 分配与配额](#1-bo-分配与配额)
- [2. 两级 GPU 页表](#2-两级-gpu-页表)
- [3. VM_BIND、隔离与 TLB](#3-vm_bind隔离与-tlb)
- [4. DMA、CPU cache 与跨设备共享](#4-dmacpu-cache-与跨设备共享)
- [5. 引用计数与延迟回收](#5-引用计数与延迟回收)
- [6. 用户页缺页与真实迁移](#6-用户页缺页与真实迁移)
- [7. 大显存与小映射窗口](#7-大显存与小映射窗口)
- [8. 源码阅读与动手验证](#8-源码阅读与动手验证)

## 0. 框架与地址地图

先把三个问题分开。**BO**（Buffer Object）记录数据放在哪里。**GPUVM** 记录设备用哪个地址访问哪段数据以及访问权限。**fence 和引用计数**决定何时允许 CPU 接管、旧映射何时失效、底层内存何时可以复用。一次 `gpgpuMalloc()` 会经过前两层，一次任务完成和释放会经过第三层。

```mermaid
flowchart TB
    subgraph Guest[Guest Linux]
        App[应用或算子]
        UMD[UMD 申请 BO 和 GPUVA 并提交任务]
        GEM[KMD GEM 管 BO 和 backing]
        VM[KMD GPUVM 管映射和页表]
        Sched[KMD scheduler 和 fence 管提交顺序与寿命]
        RAM[Guest RAM 存 SYSTEM BO 和 GPU 页表]
        App --> UMD
        UMD -->|BO_CREATE| GEM
        UMD -->|VM_BIND| VM
        UMD -->|COPY 或 SUBMIT| Sched
        GEM --> RAM
        VM --> RAM
        Sched --> VM
    end
    subgraph Host[宿主 QEMU 进程]
        Dev[模拟 PCI GPGPU]
        TLB[设备 TLB 和页表遍历逻辑]
        VRAM[模拟 VRAM 的宿主 backing]
        Dev --> TLB
        TLB -->|VRAM PTE| VRAM
    end
    Sched -->|command ring 和 doorbell| Dev
    TLB -->|PCI DMA 取页表和 SYSTEM 数据| RAM
    GEM -->|VRAM BO 记录区间和 BAR2 映射| VRAM
```

| 名字 | 谁在用 | 在代码中代表什么 |
| --- | --- | --- |
| BO handle | 用户态和 DRM ioctl | 当前打开的 DRM file 内用于找 GEM 对象的整数名字。 |
| DRM mmap offset | 用户态 `mmap()` 和 DRM | mmap 请求定位 BO 用的编号，驱动随后决定映射哪种 backing。 |
| CPU VA | Guest CPU | `malloc()` 或 `mmap()` 返回给应用的指针，由 Guest CPU 页表翻译。 |
| BAR2 基址 | Guest PCI 和 CPU | CPU 物理地址空间中的显存窗口。VRAM BO 的 mmap 会定位到 `BAR2 基址 + BO 的 VRAM 偏移 + BO 内偏移`。 |
| DMA 地址 | PCI GPGPU | Linux DMA API 为某设备建立的访问地址。启用 vIOMMU 时可能是 IOVA，由设备 DMA 路径继续翻译。 |
| GPUVA | kernel、COPY 和 GPU 页表 | 计算任务里使用的设备虚拟地址，含义由当前 context 和页表根决定。 |
| VRAM offset | KMD 和 QEMU | 从模拟显存起点算的字节偏移，设备根据它定位宿主进程中的显存 backing。 |

因此，同一块 VRAM 可以有两条访问路径。CPU 可以通过 mmap 和 BAR2 访问它，设备也可以用 GPUVA 经 GPU 页表定位它。SYSTEM BO 则落在 Guest RAM，设备用 DMA 地址访问。GPU 页表本身也在 Guest RAM，不过它保存的是翻译信息。`DEVICE_PRIVATE` 页还有供 Linux MM 追踪归属的 PFN，第 6 节再讲它如何关联到实际 VRAM 字节。 [UAPI 定义](../../../include/uapi/drm/gpgpu_accel.h) · [PCI 初始化及 DMA mask](../../../gpgpu-accel/gpgpu_drv.c#L344) · [设备地址翻译](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71)

## 1. BO 分配与配额

### 1.1 从 gpgpuMalloc 追到实际内存

```text
gpgpuMalloc()
└─ buffer_new()                             UMD
   ├─ 按页对齐长度，在普通 GPUVA 区域寻找空洞
   ├─ BO_CREATE → gpgpu_bo_create()          KMD
   │  ├─ VRAM → gpgpu_vram_create()
   │  │  ├─ drm_mm_insert_node_generic()    找连续的 VRAM 偏移区间
   │  │  ├─ gpgpu_zero_bo()                 清除旧内容
   │  │  └─ 建立 DRM mmap offset
   │  └─ SYSTEM → drm_gem_shmem_create()
   │     ├─ gpgpu_system_activate()          记录本地 SYSTEM 额度
   │     └─ drm_gem_shmem_get_pages_sgt()    获取供设备使用的 DMA SG 表
   └─ bind_one() → VM_BIND MAP → 等完成 fence
```

`drm_mm` 管理的是显存字节区间。初始化把最前面的 4 KiB 留出来，可分配范围从 4 KiB 开始。VRAM BO 使用 `DRM_MM_INSERT_BEST`，从可容纳请求的空洞里优先选小的，并考虑对齐。一个 BO 获得连续的 VRAM 偏移，PTE 生成可以逐页递增。反复分配不同大小的 BO 仍会产生碎片，例如总共空闲 64 MiB、最大空洞只有 16 MiB 时，申请 32 MiB 仍会失败。 [VRAM 分配](../../../gpgpu-accel/gpgpu_gem.c#L583) · [allocator 初始化](../../../gpgpu-accel/gpgpu_gem.c#L866)

驱动在 `memory_lock` 下找区间并记账，拿到区间后在锁外清零。清零结束才准备 mmap offset 和 GEM handle，防止新 BO 读出前一位使用者的数据，也缩短 allocator 持锁时间。清零或 handle 创建失败时，GEM 的最后一次 `put` 触发销毁并退回区间和计费。直接访问 VRAM 的 CPU mmap 则由 `gpgpu_vram_fault()` 把 BAR2 上对应页装入 CPU 映射，使用 WC 属性。 [清零和创建](../../../gpgpu-accel/gpgpu_gem.c#L527) · [BO_CREATE 入口](../../../gpgpu-accel/gpgpu_gem.c#L668) · [VRAM mmap](../../../gpgpu-accel/gpgpu_gem.c#L468)

SYSTEM BO 由 GEM shmem 管理 Guest RAM 页，底层页可以分散。SG（scatter-gather）表把分散的 DMA 区间描述给驱动，GPUVM 再按页写入 PTE，使程序可用连续 GPUVA 访问。UMD 的 GPUVA 空洞分配和 KMD 的 `drm_mm` 各管一套空间，一块 BO 也可以被多次映射。普通 `gpgpuMalloc()` 选择 VRAM，使用 `buffer_new()` 的分配路径保留 64 MiB 上限，大对象走第 7 节的接口。 [SYSTEM 对象激活](../../../gpgpu-accel/gpgpu_gem.c#L423) · [UMD 分配与绑定](../../../gpgpu-runtime/gpgpu_runtime.c#L251) · [SG 逐页转成设备地址](../../../gpgpu-accel/gpgpu_gem.c#L56)

### 1.2 为什么有多层额度

| 限制 | 保护的资源 | 怎么理解失败 |
| --- | --- | --- |
| 单 BO 上限 | 一次申请的规模 | 基线 64 MiB，启用大显存后允许更大的 VRAM BO。查能力和请求大小。 |
| 每 file 字节数与 handle 数 | 单个客户端占用 | CREATE 和 PRIME 创建 handle 走同一个计费回调，基线字节额度 128 MiB。额度耗尽返回 `EDQUOT`。 |
| 设备本地 SYSTEM backing | Guest RAM 与 DMA 资源 | 设备级上限 256 MiB。导入已有的外部 backing 仍会计 file handle，物理 backing 无需在 importer 再记一份。 |
| VRAM 空洞 | 实际可分配的 VRAM | 保留页、普通 BO、迁移池都会占区间。区间不足通常返回 `ENOSPC`，诊断碎片时要同时考虑可用总量和最大连续空洞。 |
| GPUVA 与页表预算 | GPU 地址范围和 coherent RAM | BO 有空间也可能无法完成绑定，比如没有合适 GPUVA 或候选页表超过预算。 |

这些层分开后，看到某次申请失败，可以区分是**数据放不下、地址映射不下，还是当前客户端超额**。大显存模式的单 VRAM BO 最大值随容量变化，每 file 的字节额度也随之放宽。 [配额宏](../../../gpgpu-accel/gpgpu_drv.h#L16) · [每 file 计费](../../../gpgpu-accel/gpgpu_gem.c#L183) · [容量与配额计算](../../../gpgpu-accel/gpgpu_gem.c#L560)

## 2. 两级 GPU 页表

### 2.1 手算一次 GPUVA

当前设备用 32 位 GPUVA，布局如下。数据页是 4 KiB。每级表有 1024 个 8 字节条目，每张表自身占 8 KiB。一级目录中的每个有效条目指向一张二级表，能覆盖 `1024 × 4 KiB = 4 MiB` 的 GPUVA。

```text
31              22 21              12 11                    0
+-----------------+------------------+-----------------------+
| 一级索引 10 位  | 二级索引 10 位   |   页内偏移 12 位     |
+-----------------+------------------+-----------------------+

GPUVA            0x81234567
一级索引         VA >> 22           = 0x204
二级索引         (VA >> 12) & 0x3ff = 0x234
页内偏移         VA & 0xfff         = 0x567

假定二级叶 PTE 指向 VRAM 页 0x002ab000
实际 VRAM 偏移 = 0x002ab000 + 0x567 = 0x002ab567
```

完整铺开 4 GiB 需要 `8 MiB + 8 KiB` 的表内存。只映射一个 4 MiB 区间中的少量页时，根加一张二级表就够了，共 16 KiB。一级表让稀疏地址空间的成本与实际使用的区间相关。表空间另设设备级 64 MiB 预算，单份 image 最多 256 个映射节点。0 至 64 KiB 的 GPUVA 是保留区，运行时还把普通 BO 和 managed 区间放在不同地址范围。 [GPUVM ABI](../../02-接口协议/04-gpgpu-device-abi-v2.md) · [常量与 image 结构](../../../gpgpu-accel/gpgpu_vm.h#L10)

### 2.2 驱动写表，设备读表

```mermaid
flowchart LR
    VA[GPUVA] --> TLB{TLB 命中吗}
    TLB -->|未命中| L1[从根 DMA 地址读取一级条目]
    L1 --> L2[从二级表 DMA 地址读取叶 PTE]
    L2 --> P{检查权限并判断页类型}
    TLB -->|命中| P
    P -->|VRAM| V[VRAM 页偏移加页内偏移]
    P -->|SYSTEM| S[DMA 页地址加页内偏移]
    P -->|不允许此次访问| F[返回设备地址错误或可恢复缺页]
```

1. `pt_alloc()` 先预留页表预算，再调用 `dma_alloc_coherent()`，拿到 CPU 可写指针和设备可读的 DMA 地址，校验表的对齐并清空。coherent 解决 CPU 与设备对同一份表内存的可见性，发布表与敲 doorbell 的先后仍用内存屏障保证。 [页表分配](../../../gpgpu-accel/gpgpu_vm.c#L25) · [ring 发布](../../../gpgpu-accel/gpgpu_sched.c#L506)
2. `gpgpu_bo_dma_pages()` 遍历 VA 对应的 BO 页，VRAM 用 `node.start + BO 内偏移`，SYSTEM 用已 DMA 映射的 SG 表。SG 区间及数据页各顺向走一遍，生成 PTE 的遍历成本为 `O(S + P)`，`S` 是遍历的 SG 段数，`P` 是写入的页数。 [BO 页地址](../../../gpgpu-accel/gpgpu_gem.c#L56)
3. `emit_pte()` 按需分配二级表，根条目写其 DMA 地址和 `VALID | TABLE`。叶条目写 `VALID`、权限 `R/W/X`、页基址以及可选的 `VRAM` 类型位。设备协议固定小端，驱动显式使用 `cpu_to_le64()`。同样的 `0x002ab000`，在两种叶类型中会走不同的访问路径。 [生成 PTE](../../../gpgpu-accel/gpgpu_vm.c#L310) · [页表字段定义](../../../include/hw/gpgpu_abi_v2.h#L73)
4. QEMU 设备在 TLB miss 时通过 PCI DMA 读根条目和叶条目。叶指向 VRAM 时走设备内部 backing，叶指向 SYSTEM 时再发 PCI DMA 访问数据。跨页的访问分段翻译，设备每段检查权限。 [设备查表及访问](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71)

## 3. VM_BIND、隔离与 TLB

### 3.1 一次绑定为什么要构建快照

KMD 同时维护两种表示。`drm_gpuvm` 保存区间和对象关系，能回答「这段 GPUVA 会不会和旧区间重叠」「这一段映射了哪个 BO 的哪些字节」。设备页表把这些规则转成 QEMU 可以按页索引的 ABI。每个打开的 DRM file 有独立 context，同一个 GPUVA 在两个 file 中可以指向不同的 BO。跨 file 共享 backing 时也各自绑定和设定权限。 [VM 结构](../../../gpgpu-accel/gpgpu_vm.h#L22) · [每 file 初始化](../../../gpgpu-accel/gpgpu_vm.c#L237)

| VM_BIND 操作 | 做什么 |
| --- | --- |
| `MAP` | 把 BO 的一段映射到空闲 GPUVA，校验页对齐、BO 边界和权限。重叠的普通映射或已登记的 userptr 区间会被拒绝。 |
| `UNMAP` | 移除指定 GPUVA 段。拆除旧映射中间一段时，保留两侧及正确的 BO 偏移。 |
| `REMAP` | 在同一批候选树内先撤下目标区间的映射，再放入替换映射。 |

`gpgpu_vm_bind_ioctl()` 复制用户的操作数组，`gpgpu_vm_batch_build()` 从 `ctx->planned` 克隆映射，顺序应用所有操作，再从最终区间树生成 PTE。若第二步失败，例如新 BO 范围越界，第一步的修改也随候选快照丢弃。发布阶段失败也仍可丢弃候选。普通 `VM_BIND` 重建整份页表，代价随映射范围增长，但回滚和旧任务的访问语义容易核对。可选的 `userptr_l2_cow` 优化仅用于无普通映射变更的 userptr 私有克隆，可共享未改动的二级表，在修改对应目录时才复制，该开关默认关闭。 [ioctl 和发布](../../../gpgpu-accel/gpgpu_sched.c#L1338) · [构建候选快照](../../../gpgpu-accel/gpgpu_vm.c#L350) · [二级表共享策略](../../../gpgpu-accel/gpgpu_vm.c#L17)

### 3.2 软件接收计划，设备按任务换根

```mermaid
sequenceDiagram
    participant U as UMD
    participant K as KMD 发布与调度
    participant D as QEMU 设备
    U->>K: 提交 COPY A，VA 指向原 BO
    U->>K: VM_BIND REMAP，VA 改指新 BO
    Note over K: REMAP 发布后更新 planned，任务保留各自的快照
    U->>K: 提交 COPY B，引用更新后的 planned
    K->>D: 安装或复用旧根，执行 COPY A
    D-->>K: A 完成
    K->>D: 同 context 用 REPLACE 安装新根
    Note over D: 更新设备页表代次并使旧 TLB 条目失效
    D-->>K: BIND 对应的 fence 完成，可释放退休根引用
    K->>D: 使用新根执行 COPY B
    D-->>K: B 完成
```

`gpgpu_job_publish()` 在同一 file 上串起 VM fence，收集显式 syncobj 和 BO 的 `dma_resv` 依赖，并把已经接受的 BIND 更新到 `planned`。下一次 ioctl 可以按新计划校验和保存快照。等 `gpgpu_run_job()` 真正拿到硬件队列，`gpgpu_vm_install()` 才选择安装方式。`active_image` 是驱动跟踪硬件提交的状态，替换前的引用会转入当前 job，并等待完成或确认停止后归还。 [提交点](../../../gpgpu-accel/gpgpu_sched.c#L1049) · [运行和发布 ring](../../../gpgpu-accel/gpgpu_sched.c#L506) · [安装页表](../../../gpgpu-accel/gpgpu_vm.c#L526)

| 情况 | 设备侧处理 | 用意 |
| --- | --- | --- |
| 同 context、同一份快照 | 默认允许用 `NOP` 复用表根和 TLB。 | 连续 COPY 或 kernel 能省掉换根和重新读 PTE。 |
| 同 context、新快照 | ring 发 `REPLACE`。设备推进代次并使该 context 的旧翻译失效。 | 即使 GPUVA 数值没变，也会查到新 BO 或新权限。 |
| 切换 context | 驱动在队列停止后经 BAR0 建立对应设备 context，再发布 `PUBLISH`。 | 把不同 file 的映射和权限隔开。 |

设备 TLB 是 256 项直接映射表，命中要同时匹配 context、页表代次和 GPUVA 页号，命中后仍检查权限。驱动会预先验证已知访问区间，设备还能逐次检查 kernel 动态算出来的地址。COPY 还有一层别名检查，`gpgpu_vm_copy_overlap()` 根据共享 reservation 和 backing 区间识别不同 GPUVA 对同一段数据的重叠。 [QEMU 换根](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L334) · [TLB 命中路径](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71) · [范围与别名检查](../../../gpgpu-accel/gpgpu_vm.c#L481)

## 4. DMA、CPU cache 与跨设备共享

### 4.1 普通上传和下载经过 SYSTEM 暂存

```mermaid
flowchart LR
    subgraph H2D[H2D 上传]
        A[应用输入] -->|CPU PREP 加 memcpy 加 FINI| B[SYSTEM staging BO]
        B -->|设备 COPY| C[目的 BO]
    end
    subgraph D2H[D2H 下载]
        X[源 BO] -->|设备 COPY| Y[SYSTEM staging BO]
        Y -->|等 fence 后 CPU PREP 加 memcpy 加 FINI| Z[应用输出]
    end
```

`transfer()` 给每笔普通传输准备 staging。H2D 在 API 返回前把应用源数据快照到 staging，应用随后可以改自己的源数组。D2H 由设备先写 staging，`finish_job()` 等 fence 成功再写回应用数组，调用者要让目的地址一直有效。这种方式把任意应用指针和异步 DMA 的寿命解耦。它有一段 CPU 拷贝，传输路径和数据在设备端存放的位置可以分别分析。 [传输入口](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [D2H 完成](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

### 4.2 fence、缓存同步和内存屏障

| 机制 | 在本项目解决的问题 |
| --- | --- |
| `dma_resv` 和 fence | 谁还在读写 BO。CPU 读需要等前序写者，CPU 写需要等先前的读者和写者。 |
| `CPU_PREP/FINI` | CPU 何时接过访问、何时交回。SYSTEM 走 DMA SG 缓存同步，导入对象通过 dma-buf 的 CPU access 回调，VRAM 的 WC 映射使用相应读写屏障。 |
| `dma_wmb()` 等屏障 | 保证访问顺序，例如页表或描述符先就绪，再把设备入口公布出去。 |

以下载为例，fence 成功代表设备完成了写入，随后 PREP 负责让 CPU 在相应 DMA 路径中看到设备写入的数据，CPU 才执行 `memcpy()`。DMA 方向以设备为视角，设备写到 RAM 对应 `DMA_FROM_DEVICE`，设备从 RAM 取数据对应 `DMA_TO_DEVICE`。复用的 BO 映射可以用 `DMA_BIDIRECTIONAL`，其 CPU 访问同步仍遵守驱动及 exporter 的约定。应用间并发改同一批数据仍需要各方约定写入和交接顺序。 [PREP/FINI 入口](../../../gpgpu-accel/gpgpu_gem.c#L765) · [DMA 方向与 file 状态](../../../gpgpu-accel/gpgpu_gem.c#L176) · [设备提交](../../../gpgpu-accel/gpgpu_sched.c#L506)

### 4.3 PRIME/dma-buf 共享的是什么

这一节先看共享在显存管理中的位置。跨进程传 fd、每设备 DMA 映射、fence 和缓存同步的实现可继续查专题。 [GPGPU DMA-BUF 共享专题](25-GPGPU-DMA-BUF共享专题.md)

```text
exporter file 的 handle ────┐
                           ├─ 同一份 SYSTEM backing + 共享 dma_resv
dma-buf fd / importer BO ──┘                   │
                           ┌───────────────────┴───────────────────┐
                      设备 A 的 DMA 映射                      设备 B 的 DMA 映射
                           │                                       │
                      file A 的 GPUVA                         file B 的 GPUVA
```

`gpgpu_prime_import()` 和 `gpgpu_dmabuf_map()` 处理导入、设备 attachment 和 SG DMA 映射。同一设备自导入可以复用对象，跨设备导入使用 importer 的 DMA 地址。两个 file 分别做 `VM_BIND`，GPUVA 可以不同。共享 `dma_resv` 让两端针对同一 backing 建立隐式依赖，避免各自维护一个看不见对方写入的 fence 列表。当前 PRIME 导出面向 SYSTEM BO。跨 file 或设备交接同一 backing 的环节可避免数据复制，普通 H2D/D2H 仍遵循前面的 staging 路径。 [attachment 的 DMA 映射](../../../gpgpu-accel/gpgpu_prime.c#L83) · [导入与自导入](../../../gpgpu-accel/gpgpu_prime.c#L279) · [VRAM 对象能力边界](../../../gpgpu-accel/gpgpu_gem.c#L509)

## 5. 引用计数与延迟回收

```mermaid
flowchart LR
    H[GEM handle] --> B[GEM BO 和 backing]
    M[CPU VMA] --> B
    X[dma-buf 或 importer attachment] --> B
    J[在途 job] --> B
    I[页表快照的映射节点] --> B
    Plan[ctx planned] --> I
    Active[设备 active 或待退休的 root] --> I
    J --> I
    I --> PT[根表和二级表]
```

1. **关 handle。** `gpgpu_handle_close()` 撤销这个 file 的名字并退掉该 handle 的配额。只要 CPU VMA、dma-buf、GPUVA 映射或在途 job 仍有引用，BO 就继续存在。VRAM 区间最终在 `gpgpu_vram_free()` 中退给 `drm_mm`。 [handle close](../../../gpgpu-accel/gpgpu_gem.c#L269) · [最终释放](../../../gpgpu-accel/gpgpu_gem.c#L448)
2. **撤映射或换根。** `gpgpu_vm_get()` 和 `gpgpu_vm_put()` 管理整份快照的引用。旧根可能正在被设备遍历，驱动把旧 active 引用转给接任的 job，等设备完成或停止确认后再释放。最后一个 image 引用消失时，`image_release()` 移除映射并归还 GEM 引用，随后销毁基于 DMA coherent 的根表和二级表。共享二级表还有独立引用计数。 [析构与引用](../../../gpgpu-accel/gpgpu_vm.c#L62) · [旧根转交](../../../gpgpu-accel/gpgpu_vm.c#L526)
3. **完成与清理。** `gpgpu_job_free()` 先收尾 userptr 短期映射，再 signal 对外 fence，然后放普通 BO 和 image 引用。这个顺序能避免对象最后一次释放触发 exporter 等待同一个尚未 signal 的 reservation fence。收到完成信号后立即读 debugfs，可能仍能看到清理路径尚未放掉的普通引用。 [job 的释放顺序](../../../gpgpu-accel/gpgpu_sched.c#L658)
4. **复用 GPUVA。** UMD 的 `buffer_delete()` 等 UNMAP 完成才允许用回这一段 VA。若撤映射失败，运行时将设备标为 `LOST`，由关闭 fd 收尾。这样即便旧映射可能还存在，也不会把同一个地址发给新对象。 [UMD 回收](../../../gpgpu-runtime/gpgpu_runtime.c#L287)

可以用三个时刻检查自己的理解。关 handle 后，新 ioctl 失去这个对象名字。UNMAP 并换根完成后，新任务失去旧 GPUVA 的入口。最后一个引用释放后，allocator 才能把同一块 backing 交给下一位使用者。

## 6. 用户页缺页与真实迁移

### 6.1 用户指针如何变成设备可用的地址

managed 分配或登记让 GPU 使用和已登记 CPU 指针相同的**地址数值**，但保留独立的 CPU/GPU 页表。CPU MM 负责告诉 KMD 这段地址目前指向什么、有没有写权限、是否正被修改。KMD 再按当前任务租期把已验证的页放进设备页表。普通 UMD BO 在 GPUVA 高半区，登记范围位于低半区的合法区间内，两条路径更容易独立管理。当前登记支持匿名私有 VMA 的基础页，每段最多 1 MiB，登记时必须有读权限，可选写权限。 [登记与限制](../../../gpgpu-accel/gpgpu_userptr.c#L319) · [USERPTR UAPI](../../../include/uapi/drm/gpgpu_accel.h#L185)

登记时关联所属 `mm`、地址区间和 `mmu_interval_notifier`，留到实际任务访问时取页。`gpgpu_userptr_prepare()` 建立 job 私有 image，预分配可能用到的二级表并留下无效叶。这个 image 不进入普通 `planned`。预留表可以让暂停恢复路径专注于验证页、写 PTE 和确认设备状态。 [登记入口](../../../gpgpu-accel/gpgpu_userptr.c#L319) · [租期准备](../../../gpgpu-accel/gpgpu_userptr.c#L1217) · [构建私有根](../../../gpgpu-accel/gpgpu_vm.c#L571)

```mermaid
sequenceDiagram
    participant D as QEMU GPGPU
    participant K as KMD fault worker
    participant M as Guest Linux MM
    D->>D: 访问无效叶，保存精确暂停点
    D-->>K: fault ring 上报地址、权限及任务身份
    K->>K: 核对 context、reset epoch、seqno 和 token
    K->>M: 查询 HMM 页与权限，复查 notifier 序列
    M-->>K: SYSTEM 页或本设备的 PRIVATE 页
    K->>K: SYSTEM 短期 pin 加 DMA map，或取得 PRIVATE 页引用
    K->>D: 写叶 PTE，屏障后 INSTALL_ROOT
    D-->>K: 换代并失效 TLB，返回 ACK
    K->>D: RESUME 原任务的暂停点
```

`fault_work()` 取 fault record，`gpgpu_userptr_repair()` 先修必需页。`repair_page()` 用 HMM 获取候选 PFN，检查权限与 `mmu_interval_read_retry()`，把当时看到的页和正式获取的引用对上。SYSTEM 页走短期 pin 和 `dma_map_page()`，叶记录返回的 DMA 地址。若 HMM 看到本设备的有效 PRIVATE 页，则持页引用，由 `gpgpu_migrate_page_offset()` 查出真实 VRAM 偏移并写 VRAM 叶。因为 CPU 映射随时可能变，修好一个 GPUVA 所依据的是**当前 MM 证明和租期**。 [故障工作线程](../../../gpgpu-accel/gpgpu_fault.c#L63) · [逐页检查和发布](../../../gpgpu-accel/gpgpu_userptr.c#L831) · [PRIVATE 页转偏移](../../../gpgpu-accel/gpgpu_migrate.c#L628)

失效方向也重要。比如 CPU 对已经被 GPU 使用的页执行 `munmap()` 或 `mprotect()`，notifier 推进区间代次，驱动对已经开始的相关任务先用 `QUIESCE` 暂停并撤销翻译，确认旧映射不可再访问后，再 unmap DMA 并解除 pin 或归还 PRIVATE 页引用。尚未发布的私有根可直接取消。处理不了非阻塞通知时，回调可要求 MM 重试。硬件 ACK 失败时会进入中止或 reset 的停止路径，设备仍可能访问的映射必须保留到确认安全为止。这样避免 GPU 用过期权限，或 DMA 打到已回收页。 [失效回调](../../../gpgpu-accel/gpgpu_userptr.c#L119) · [暂停与撤表](../../../gpgpu-accel/gpgpu_userptr.c#L720) · [释放页和 DMA](../../../gpgpu-accel/gpgpu_userptr.c#L70)

### 6.2 SYSTEM 映射和 DEVICE_PRIVATE 迁移的差别

| 路径 | CPU/GPU 地址关系 | 数据在哪里 |
| --- | --- | --- |
| 普通 BO 加 `VM_BIND` | 应用通常保存独立的 GPUVA。 | 创建时选 VRAM 或 SYSTEM。 |
| managed 缺页，修成 SYSTEM 叶 | 登记范围内使用 CPU 指针数值作 GPUVA。 | 数据留在 Guest RAM，GPU 通过 DMA 访问。 |
| managed 真迁移，修成 PRIVATE 叶 | CPU 指针意义保留，GPUVA 也保留。 | 数据实际搬入 VRAM，CPU 再访问可触发回迁。 |

`gpgpu_migrate_init()` 从同一 `drm_mm` 预留迁移池。`private_migrate` 显式开启后，默认 `migration_pages=2048`，对应 8 MiB VRAM 和等量的应急回迁 RAM 页。`memremap_pages(MEMORY_DEVICE_PRIVATE)` 提供 Linux MM 可辨认的 PFN 和 `struct page`。这个 PFN 表示「这页目前归设备持有」，实际字节位置另由迁移槽关联到 VRAM 偏移。 [迁移池和 PFN](../../../gpgpu-accel/gpgpu_migrate.c#L724) · [PRIVATE offset 解析](../../../gpgpu-accel/gpgpu_migrate.c#L628)

```mermaid
flowchart LR
    A[CPU 页数据在 Guest RAM] --> B[migrate_vma_setup 隔离源页]
    B --> C[选迁移槽，维护通道把数据复制到 VRAM]
    C --> D[migrate_vma_pages 和 finalize 提交迁移]
    D --> E[CPU 页表留 PRIVATE 项，GPU 可绑定对应 VRAM]
    E -->|CPU 再访问| F[to_ram 使用预留 RAM 页回迁]
    F --> A
    B -->|隔离 复制或提交失败| G[按页报告失败，保留原有效 backing]
    C -->|复制失败| G
```

1. `migrate_chunk()` 用 `migrate_vma_setup()` 隔离源页、为可迁移页选槽，调用 `migration_copy_page()` 走独立设备维护通道。DMA 地址对应 Guest RAM，设备另一端使用 64 位 VRAM 偏移。分页完成后用 `migrate_vma_pages()` 和 `migrate_vma_finalize()` 提交位置变化，按页报告最终状态。复制已完成但 Linux MM 尚未接纳时，原位置依然是有效数据来源。 [批迁移](../../../gpgpu-accel/gpgpu_migrate.c#L479) · [单页维护复制](../../../gpgpu-accel/gpgpu_migrate.c#L151)
2. CPU 触碰 PRIVATE 页时，`to_ram()` 走 `migrate_to_ram` 回调，用预留 RAM 页和维护通道取回数据。数据取回和 MM 接纳之后，CPU 继续访问同一 VA。预留页把回迁对通用分配的依赖移出故障关键路径，独立维护通道让回迁不用等待可能已暂停的计算队列。 [CPU 回迁](../../../gpgpu-accel/gpgpu_migrate.c#L236)

### 6.3 三种提高局部性的做法

| 做法 | 什么时候发生 | 省什么，花什么 |
| --- | --- | --- |
| 按需修复及邻页预取 | fault worker 修完必需页后，可继续验证前向邻页，受 1、4 或 16 页窗口和登记/VMA 边界约束。 | 空间局部性好时减少下次暂停。可选页准备失败时停止预取，硬件 ACK 失败则走停止路径。 |
| 启动前准备 | `gpgpu_userptr_prefetch_start()` 在任务依赖满足后、发布硬件根前，准备最多 64 页。 | 有明确的活跃页集时，可减少运行中缺页。要付出提交前的预热时间，叶和引用仍只保留到本任务结束。 |
| 驻留和冷热驱逐 | 显式 `gpgpuManagedPrefetch()` 可请求迁移。可选采样 LRU 会读取并清理设备访问位，按水位有界扫描冷页。 | 反复访问时提高 VRAM 驻留命中。迁移需搬字节，访问位只是近似热度，默认高/低水位 90%/75%，每轮最多扫描 128 个候选。忙页跳过，允许回退的访问可保留在 SYSTEM。 |

排查时可以分别问「这页现在在哪里」和「这个 job 的页表是否已经装了叶」。一个页已驻留 VRAM，新的 job 仍可能要根据 HMM 结果重新建立自己的 PRIVATE 叶。 [按需与启动准备](../../../gpgpu-accel/gpgpu_userptr.c#L1076) · [显式 managed 预取](../../../gpgpu-runtime/gpgpu_runtime.c#L861) · [采样和回收](../../../gpgpu-accel/gpgpu_migrate.c#L351)

## 7. 大显存与小映射窗口

### 7.1 QEMU 容量和宿主 RSS

Linux 宿主上的 QEMU 在设备初始化时按 `vram_size` 预留连续匿名虚拟地址，默认 64 MiB，实验大显存支持 64 MiB 到 16 GiB 的二次幂容量，使用 64 位宿主和 4 KiB 宿主页。容量决定 Guest 能枚举到的 BAR2 大小及设备的逻辑显存边界。宿主这段虚拟地址一开始不预触碰，实写各页时才产生对应的私有物理页。逻辑容量、宿主虚拟地址空间、宿主实际驻留内存和系统 commit 资源各自可观察。容量在启动时决定，`experimental-vram=on` 向 accel 驱动提供大容量查询与稀疏清零协议，设备同时要求打开 replay 和 GPUVM。 [宿主 backing 初始化](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vram.c#L14) · [显存容量协议](../../02-接口协议/06-gpgpu-vram-v1.md)

分配大 BO 仍要保证读到零。设备用 `MADV_DONTNEED` 丢弃匿名页，重新访问相应范围符合零化语义，并避免逐字节写完整个 BO。KMD 的 `gpgpu_zero_bo()` 分 2 MiB 段下发清零请求并核对序号、代次和状态，校验全部通过后才发布 BO。有故障的零化不应让前一位使用者的数据对新 handle 可见。BAR2 保持设备 I/O 回调语义，所以 CPU BAR 访问和设备内部 VRAM 路径都遵守设备边界。 [KMD 清零](../../../gpgpu-accel/gpgpu_gem.c#L527) · [QEMU 零化](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vram.c#L76)

### 7.2 32 位 GPUVA 为什么能取到 VRAM 里 4 GiB 之后的字节

```text
storage 持有的 VRAM BO
BO 偏移 0                             BO 偏移 0x1_0000_0000（4 GiB）
    │                                                │
    ├────────────────────────────────────────────────┼────┬───────────┤
                                                     │4KiB│
                                                     └─┬──┘
                                                       │ VM_BIND MAP
                                                       │ 传 64 位 BO offset
32 位 GPUVA 一侧                                       ▼
                                            示例 VA 0x8001_0000
kernel 访问 VA + 8  →  PTE 取 VRAM 页基址  →  BO 起始 VRAM 偏移 + 4 GiB + 8
```

`gpgpuStorageAlloc()` 只创建大 storage 的 BO，`gpgpuStorageMap()` 选择 `64 位 BO 偏移 + view 长度`，给其中一段安排可用 GPUVA，再调用 `VM_BIND`。页表使用 32 位 VA 索引，叶条目可以保存高位 VRAM 偏移。`gpgpuStorageUnmap()` 排空对 view 的使用并撤映射，storage 保留数据。释放带活跃 view 的 storage 会返回 `BUSY`。所以模型数据可以存得比单次可见窗口大，实际 kernel 仍只能访问当时已经映射的区间。换 view 会产生绑定和 TLB 成本，使用时应把一起消费的数据安排在同一个合适的窗口。 [storage/view 实现](../../../gpgpu-runtime/gpgpu_runtime.c#L908) · [高位偏移测试](../../../gpgpu-accel/tests/gpgpu-vram-test.c#L49)

### 7.3 在 Qwen 权重里怎么用

`gpgpuQwenStoreCreate()` 在自动模式下同时看 VRAM 余量和 file 配额。`resident` 把已打包权重初始化到一块 storage 里。`window()` 检查下一块权重是否已经在 view 内，命中就返回现有 view 和相对偏移，跨窗口才撤旧映射、等待并重新绑定。`stream` 则复用小 BO，消费哪块权重就打包、上传哪块。这是模型层的容量策略，两种模式都走前面讲过的 BO 和设备 COPY 机制。 [窗口复用](../../../gpgpu-llm/qwen_storage.c#L66) · [模式选择与权重上传](../../../gpgpu-llm/qwen_storage.c#L140)

## 8. 源码阅读与动手验证

### 8.1 源码按四遍走

| 遍数 | 实际调用 | 读完能回答什么 |
| --- | --- | --- |
| 第一遍 | `gpgpuMalloc()` → `buffer_new()` → `gpgpu_bo_create()` → `gpgpu_vram_create()` | BO 由谁清零、谁计费、何时可见。 [UMD](../../../gpgpu-runtime/gpgpu_runtime.c#L422) · [KMD](../../../gpgpu-accel/gpgpu_gem.c#L583) |
| 第二遍 | `VM_BIND` → `gpgpu_vm_batch_build()` → `emit_pte()` → `gpgpu_vm_translate()` | VA 如何变成 VRAM offset 或 DMA 地址，旧任务为什么仍读到旧数据。 [驱动](../../../gpgpu-accel/gpgpu_vm.c#L310) · [设备](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71) |
| 第三遍 | `transfer()` → `gpgpu_job_publish()` → `gpgpu_job_free()` | 为什么 wait、缓存同步、对象销毁要分三步。 [传输](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [调度发布](../../../gpgpu-accel/gpgpu_sched.c#L891) · [调度清理](../../../gpgpu-accel/gpgpu_sched.c#L658) |
| 第四遍 | `gpgpu_userptr_prepare()` → `repair_page()` → `migrate_chunk()` / `to_ram()` | 怎么区分补一条 PTE、搬一页数据和把页撤回。 [租期准备](../../../gpgpu-accel/gpgpu_userptr.c#L1217) · [迁移](../../../gpgpu-accel/gpgpu_migrate.c#L479) · [回迁](../../../gpgpu-accel/gpgpu_migrate.c#L236) |

### 8.2 在 Guest 先看窗口、计划和实际活动

以下是已经加载 accel 驱动的 Guest 命令，示例设备在 `0000:00:04.0`。如实际 BDF 不同，用 `lspci -nn -d 1234:1337` 找到对应位置再改 `BDF`。

```sh
# Region 2 是 CPU 侧的显存窗口，Kernel driver in use 显示绑定的驱动。
BDF=0000:00:04.0
lspci -vv -s "$BDF"

# resource 的第 3 行是 BAR2 的起始、结束、标志，首尾地址都计入长度。
sed -n '3p' "/sys/bus/pci/devices/$BDF/resource"

# 已有 debugfs 挂载就直接使用，避免重复挂载报 busy。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D="/sys/kernel/debug/accel/$BDF/gpgpu"

# 查看仍有客户端打开时的 planned 区间，以及页表字节数和累计 TLB 统计。
cat "$D/vm_mappings"
grep -E '^(vram_bytes|system_bytes|pt_bytes|images|vm_reuse|vm_replace|tlb_hits|tlb_misses|pte_reads) ' "$D/stats"

# 查看可恢复缺页、失败位置和当前仍存活的 userptr 引用。
grep -E '^(fault_received|fault_repaired|fault_fatal|last_gpuva|last_reason|userptr_pins|userptr_dma_maps|userptr_private_refs) ' "$D/stats"
```

`vm_mappings` 显示已经接受的计划，查看活跃映射时要留住发起分配的进程和 fd。`pt_bytes`、`images` 和 pin 数是存活量，`pte_reads`、`vm_replace` 与 `fault_repaired` 是累计量。调试同一用例时先取基线，执行后再读差值。软件 `vram_bytes` 表示此处统计的 BO 字节数，PCI BAR2 表示设备窗口容量，宿主 RSS 另看 QEMU 进程。 [debugfs 映射和统计](../../../gpgpu-accel/gpgpu_debugfs.c#L44) · [环境与镜像选择](../02-GPGPU环境版本与启动速查.md)

| 想验证哪条结论 | 现有测试怎么判定 |
| --- | --- |
| 同一 VA 重绑后设备读新 backing，旧 COPY 仍读旧 backing | 3E Guest 的 VM 测试检查旧/新任务各自得到正确数据，同时覆盖映射事务与跨 file 隔离。 [VM 测试](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L120) |
| 共享的是一份数据，DMA 映射仍依设备而异 | BO/PRIME 测试覆盖自导入、跨设备导入和数据可见性。 [测试与运行说明](23-GPGPU-accel测试逐项详解.md) |
| 任务结束后页和映射能回收 | 故障测试核对修复和短租期指标，生命周期测试检查 close、失败和解绑后的收敛。 [测试与观测](23-GPGPU-accel测试逐项详解.md) |
| PRIVATE 页是真搬进 VRAM 且能回迁 | 迁移与计算测试检查驻留、GPU 读写和 CPU 首次访问取回的内容。 [阶段 4 实验记录](../../实验记录/README.md) · [调试命令](23-GPGPU-accel测试逐项详解.md) |
| 32 位 GPUVA 能访问 VRAM 高位 | 5P 测试把 BO 偏移 4 GiB 处的 4 KiB map 出来，让 kernel 把 41 改成 42，再验证重新绑定和新 BO 清零。 [实际用例](../../../gpgpu-accel/tests/gpgpu-vram-test.c#L49) · [验收脚本](../../../gpgpu-accel/scripts/运行阶段5P验收.py) |

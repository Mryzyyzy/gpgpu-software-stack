# GPGPU DMA-BUF 共享专题

一个进程建好一块 SYSTEM BO，另一个进程怎么让另一块 GPU 使用里面的数据？本项目的做法是把这块内存导出成 **dma-buf fd**。接收方拿这个 fd 导入自己的设备，再建立自己的 GPUVA。共享的是**同一份 Guest RAM 数据和同一个 `dma_resv`**，每块设备各管自己的 DMA 映射，每次打开的 DRM 文件各管自己的 GPUVA。

本文沿 `gpgpu-accel/gpgpu_prime.c` 和本地 Linux 7.2 源码讲解。BO、BAR2 和两级页表的背景可以对照上一篇。 [GPGPU 显存管理专题](24-GPGPU显存管理专题.md)

## 目录

- [0. 系统框图与对象地图](#0-系统框图与对象地图)
- [1. 从 GEM handle 导出并传递 fd](#1-从-gem-handle-导出并传递-fd)
- [2. 导入、attach 和 DMA map](#2-导入attach-和-dma-map)
- [3. 从 DMA 地址到 GPUVA](#3-从-dma-地址到-gpuva)
- [4. fence 与 CPU 缓存同步](#4-fence-与-cpu-缓存同步)
- [5. 引用计数、失败和解绑](#5-引用计数失败和解绑)
- [6. 零拷贝的收益与边界](#6-零拷贝的收益与边界)
- [7. 源码阅读与动手验证](#7-源码阅读与动手验证)

## 0. 系统框图与对象地图

假设设备 A 创建了一个 8 KiB SYSTEM BO，两个进程想让 A 和 B 都能使用这块内存。图里实线从应用追到共享对象，虚线对应设备实际访问的数据路径。两块设备都是同一个 QEMU Guest 里的 PCI 设备，跨进程 fd 传递发生在 Guest Linux 内。

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart TB
    P["进程 A<br/>设备 A 的 GEM handle"] -->|PRIME 导出| F["dma-buf fd"]
    F -->|SCM_RIGHTS| Q["进程 B<br/>导入到设备 B"]
    P --> A["设备 A 的 GEM 对象"]
    Q --> B["设备 B 的导入 GEM 对象"]
    A --> S["同一份 SYSTEM backing<br/>共享 dma_resv"]
    B --> S
    A -.-> MA["设备 A 的 DMA 映射 / GPUVA"]
    B -.-> MB["设备 B 的 DMA 映射 / GPUVA"]
    MA -.->|设备 A 访问| S
    MB -.->|设备 B 访问| S
```

| 对象 | 代码里是谁 | 能回答什么 |
| --- | --- | --- |
| GEM BO 和 handle | `drm_gem_object` 和 `drm_file` 的 handle 表 | 当前打开的 DRM 文件能用什么整数查到 BO？另一次 `open()` 有独立的 handle 表。 |
| `dma_buf` 和 dma-buf fd | `struct dma_buf` 和进程的文件描述符表 | 哪个可共享的缓冲对象被传走？fd 数字属于进程，两个进程可以持有指向同一个对象的不同整数。 |
| attachment | `struct dma_buf_attachment` | 哪块设备要访问这个对象？`attach->dev` 记录使用设备。 |
| DMA SG 表 | `sg_table` 和 `sg_dma_address()` | 当前设备怎么访问这些页？映射完成的 DMA 地址只在对应设备的上下文中使用。 |
| GPUVA | GPUVM 的区间和叶 PTE | 某个 GPU context 用哪个虚拟地址、什么权限访问这些页？ |
| `dma_resv` 和 `dma_fence` | 共享 reservation 与任务完成对象 | 前序访问是否已结束？这是设备间隐式依赖的来源。 |
| `sync_file` fd | 可等待的 fence 文件 | 这一笔任务何时到达终态？它和代表整块缓冲区的 dma-buf fd 是不同的文件。 |

**DMA-BUF 是 Linux 共享缓冲区的框架，PRIME 是 DRM 把 GEM 对象接入这个框架的机制。** 用户态的 PRIME ioctl 和 GEM_CLOSE 由 DRM core 分发。项目自己的回调负责选择可导出的 BO、管理 attachment 和 DMA 映射，以及实现 CPU 同步。 [Linux DMA-BUF 说明](../../../../linux-7.2/Documentation/driver-api/dma-buf.rst) · [驱动回调注册](../../../gpgpu-accel/gpgpu_drv.c#L272) · [项目 UAPI](../../02-接口协议/03-gpgpu-accel-uapi-v1.md)

## 1. 从 GEM handle 导出并传递 fd

### 1.1 导出时只交接对象引用

1. 创建 SYSTEM BO 时，`gpgpu_bo_create()` 用 GEM shmem 建对象和本地 DMA SG 表，DRM 返回当前文件的 handle。数据驻留在 Guest RAM，底层页可以分散。 [BO 创建](../../../gpgpu-accel/gpgpu_gem.c#L668)
2. 应用在设备 fd 上执行 `DRM_IOCTL_PRIME_HANDLE_TO_FD`，输入 handle 和 `DRM_CLOEXEC | DRM_RDWR` 等合法标志。DRM 先预留一个 fd，再从当前文件查 handle。已有导出可复用，重新导出已导入的对象也会找到原 dma-buf。失败时归还预留的 fd。 [DRM 导出和 fd 安装](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L431)
3. 第一次导出本地 SYSTEM BO 会到 `gpgpu_prime_export()`。它填写 `.priv = obj`、`.resv = obj->resv`、大小、`THIS_MODULE` 和 `gpgpu_dmabuf_ops`，再叫 `drm_gem_dmabuf_export()`。Linux 创建 dma-buf 文件，保留 exporter 的 GEM 和 DRM 设备引用。随后 `fd_install()` 把文件放进进程的 fd 表。整个导出阶段没有复制 8 KiB 数据。 [GPGPU 导出回调](../../../gpgpu-accel/gpgpu_prime.c#L256) · [Linux 导出 helper](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L239)

### 1.2 fd 怎么跨进程

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant A as 进程 A
    participant K as Guest Linux
    participant B as 进程 B
    A->>K: PRIME_HANDLE_TO_FD<br/>传本地 GEM handle
    K-->>A: 返回 dma-buf fd
    A->>K: sendmsg + SCM_RIGHTS
    B->>K: recvmsg
    K-->>B: 在 B 的 fd 表安装同一文件引用
    B->>K: PRIME_FD_TO_HANDLE<br/>传 B 自己的 DMA-BUF fd
    K-->>B: 返回 B 的 GEM handle
```

例如 A 拿到 fd `7`，B 收到 fd `11`，两个数字仍指向同一个 dma-buf 文件。把字符串 `7` 写进 socket 只能传一个数字，真正的文件引用在 `SCM_RIGHTS` 控制消息中交接。项目测试在 `fork()` 后先让子进程关闭继承的 dma-buf fd，再用 `recvmsg(..., MSG_CMSG_CLOEXEC)` 接收，从而确实验证了传 fd。父进程的原 GEM handle 和设备 fd 在传递前已关闭，dma-buf 本身仍让 backing 存活。 [发送与接收代码](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L328) · [跨进程测试](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L364)

## 2. 导入、attach 和 DMA map

### 2.1 同一个 fd 导入三种情况

| 导入位置 | 对应动作 | 为什么有这一层 |
| --- | --- | --- |
| 同一个 `drm_file` 已见过这个 dma-buf | DRM 查 PRIME 缓存并返回已有 handle。 | 同一文件重复导入免去重复建 handle 和计费，关闭这个 handle 一次即可。 |
| 同一块 DRM 设备，另一个 `drm_file` 第一次导入本驱动的 dma-buf | `gpgpu_prime_import()` 取原 GEM 的引用，DRM 为该文件建立 handle。 | 本来就是同一设备，不必为同一 backing 新建 attachment。文件各自计费和绑定 GPUVA。 |
| 另一块设备或需要走通用导入的外部 exporter | `drm_gem_prime_import_dev()` 建 attachment、做 DMA map，并创建导入 GEM 对象。 | 需使用 importer 的 `struct device` 和 DMA 地址空间。 |

第一个快路径在 DRM core，第二个在 GPGPU。`gpgpu_prime_import()` 显式匹配自定义 `dma_buf_ops` 和 DRM 设备，因为通用 helper 识别自导入时有自己的 exporter 判断。导入入口还检查大小非零、按页对齐且不超过 64 MiB。 [DRM handle 缓存](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L292) · [GPGPU 导入和限制](../../../gpgpu-accel/gpgpu_prime.c#L279) · [大小上限](../../../gpgpu-accel/gpgpu_drv.h#L16)

### 2.2 跨设备通用路径

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart TB
    I["PRIME_FD_TO_HANDLE"] --> H["DRM 从 fd 取得 dma_buf"]
    H --> A["dma_buf_attach<br/>登记使用设备并 pin backing"]
    A --> M["map_attachment<br/>为 importer 建 DMA SG 表"]
    M --> G["gpgpu_prime_import_sg<br/>创建导入 GEM 对象"]
    G --> R["接管 attachment 与 SG 表<br/>沿用共享 dma_resv"]
    R --> F["在 importer 的 DRM 文件<br/>登记 GEM handle"]
```

1. **attach 固定并登记。** `gpgpu_dmabuf_attach()` 在 exporter 中创建私有记录，保存 `attach->dev`，用 `drm_gem_map_attach()` 调用 shmem 的 pin 回调。页有了稳定的生命周期，DMA 地址在下一步生成。 [GPGPU attach](../../../gpgpu-accel/gpgpu_prime.c#L36) · [DRM pin helper](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L601)
2. **map 为特定设备翻译。** `gpgpu_dmabuf_map()` 在 reservation 锁下调用 `drm_gem_map_dma_buf()`。helper 从同一批页构建一张新的 SG 表，再在 `attach->dev` 上做 `dma_map_sgtable()`。通用 PRIME 导入按 `DMA_BIDIRECTIONAL` 建映射，exporter 记录每次映射的 SG 表和方向，后续缓存同步和 unmap 使用同一套参数。 [映射回调](../../../gpgpu-accel/gpgpu_prime.c#L83) · [DMA map helper](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L666)
3. **导入 GEM 接管。** `gpgpu_prime_import_sg()` 把已经映射好的 `sgt` 交给 shmem helper，不再次映射。外层设置 `obj->import_attach`、`obj->resv = dma_buf->resv`。新 handle 按文件额度记账，外部 backing 的字节不会重复算进 importer 的本地 SYSTEM 分配。 [接管导入对象](../../../gpgpu-accel/gpgpu_prime.c#L310) · [通用导入实现](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L968) · [对象计费](../../../gpgpu-accel/gpgpu_gem.c#L423)

一个实际易错点是把 exporter 本地的 `shmem->sgt` 原样交给 importer。那张表已经在设备 A 上映射过。设备 B 可能有另一套 DMA mask、IOMMU 域或 DMA 映射规则，A 的地址即使数值看着合理，B 也不能据此寻址。当前代码为每个附件从原页重新生成**描述表**，原页数据仍然共享。 [本地表与附件表](../../../gpgpu-accel/gpgpu_prime.c#L83)

## 3. 从 DMA 地址到 GPUVA

导入拿到的是一个 GEM handle。若应用想让 GPU kernel 或正式 `COPY` 访问，下一步在 importer 的 DRM 文件中发 `VM_BIND`。驱动从导入 BO 的 DMA SG 表迭代各页，用 `emit_pte()` 写 SYSTEM 叶。QEMU 按当前 context 的 GPUVA 查到 DMA 地址，再发 PCI DMA 到 Guest RAM。IOMMU 开启时可以在 PCI DMA 路径上进一步翻译 IOVA。设备的 GPU 页表翻译和 IOMMU 翻译处在不同环节。 [BO 页迭代](../../../gpgpu-accel/gpgpu_gem.c#L56) · [生成 PTE](../../../gpgpu-accel/gpgpu_vm.c#L310) · [QEMU 查表](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71)

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart TB
    subgraph G["设备 B 的 GPU 路径"]
        B["B 的 GEM handle"] -->|VM_BIND| V["B 的 GPUVA"]
        V -->|GPU 页表 / TLB| P["SYSTEM 叶 · B 的 DMA 地址"]
    end
    subgraph C["进程 B 的 CPU 路径"]
        FD["DMA-BUF fd 或导入 handle"] -->|mmap| VA["B 进程的 CPU VA"]
        VA -->|Guest CPU 页表| PF["同一页的 Guest RAM PFN"]
    end
    P -->|PCI DMA| RAM["共享的 SYSTEM 数据页"]
    PF --> RAM
```

举个地址例子。假设设备 A 的 `GPUVA 0x80010000` 和设备 B 的 `GPUVA 0x80020000` 都绑定到这个 BO 的第二页。A 访问 `0x80010018` 和 B 访问 `0x80020018`，最后都命中 BO 的字节偏移 `0x1018`。即使中间 DMA 地址不同，读写的是同一位置。只读或可写权限由各自文件的 `VM_BIND` 设置。接收方也可以仅做 CPU mmap，完全不走 GPUVM。 [GPUVA 与 BO 偏移映射](../../../gpgpu-accel/gpgpu_vm.c#L350)

CPU mmap 要分清两种偏移。对 dma-buf fd 做 `mmap(..., offset)` 时，offset 是 **BO 内的字节偏移**，由 `gpgpu_dmabuf_mmap()` 检查页范围，再转为 GEM 内部的 fake offset。对设备 fd mmap 导入 BO 时，先用 `BO_MMAP_OFFSET` 拿 fake offset，`gpgpu_system_mmap()` 还原子范围，再交 exporter 建 VMA。这个转换保留从第二页开始映射的行为。CPU 直接读写 mmap 的数据也要遵守第 4 节的同步协议。 [dma-buf mmap](../../../gpgpu-accel/gpgpu_prime.c#L215) · [导入 BO 的 mmap](../../../gpgpu-accel/gpgpu_gem.c#L353) · [子范围测试](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L396)

## 4. fence 与 CPU 缓存同步

### 4.1 两块设备怎么避免同时踩同一块数据

假设设备 A 的任务写共享 BO，设备 B 的任务接着读。即使它们的 GEM 对象、SG 表和 GPUVA 都不同，GEM 对象的 `resv` 指向同一个 reservation。A 发布自己的写 fence 后，B 检查这个 reservation 就能得到 A 的依赖。两端都遵守这个机制时，B 无需知道 A 的 ring、寄存器或 context。 [导入时共享 reservation](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L1002)

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant A as 设备 A 的 KMD
    participant R as 共享 dma_resv
    participant B as 设备 B 的 KMD
    A->>R: 发布任务 A 的 WRITE fence
    B->>R: 读取共享 BO，收集前序写依赖
    R-->>B: 返回任务 A 的 fence
    Note over B: B 可以先入队，等依赖满足再执行
    A->>R: 确认终态，signal 任务 A 的 fence
    R-->>B: 等待依赖结束
    B->>B: scheduler 按状态和依赖继续处理
```

`gpgpu_job_publish()` 用 `drm_exec` 准备 BO 的 reservation。多个 GEM 对象若共用 `resv`，访问权限先求并集，任何一个是写就按写收集冲突依赖。它调用 `drm_sched_job_add_implicit_dependencies()` 加入 BO 依赖，并同时保留显式 syncobj 和上一笔 VM 操作的依赖。发布时用 `dma_resv_add_fence()` 把独立 done fence 按 `READ` 或 `WRITE` 标到对象上。这样共享内存和共享同步使用同一种对象身份，即便发生两个导入包装引用同一 backing，也能按正确的读写模式排序。 [收集隐式依赖和发布 fence](../../../gpgpu-accel/gpgpu_sched.c#L980) · [Linux scheduler helper](../../../../linux-7.2/drivers/gpu/drm/scheduler/sched_main.c#L795)

| 本次访问 | 等待哪些前序访问 | `dma_resv_usage_rw()` 的查找参数 |
| --- | --- | --- |
| 读 | 等前面的写完成，例如 A 仍在写 B 需要的数据。多个读可以共存。 | `DMA_RESV_USAGE_WRITE` |
| 写 | 等前面的读和写都完成，避免覆盖别人还在读的内容。 | `DMA_RESV_USAGE_READ` |

这里的参数选择的是**要查的既有 fence 集合**。查 `READ` 会把 `WRITE` 和更低级的 `KERNEL` fence 也纳入。它与发布时给当前访问加的标签是两个动作。传 dma-buf fd 也不会自动传出某笔 job 的终态和成功结果，应用需要时应另外等待并检查对应 `sync_file`。 [Linux usage 定义](../../../../linux-7.2/include/linux/dma-resv.h#L52) · [隐式查询规则](../../../../linux-7.2/include/linux/dma-resv.h#L119)

### 4.2 CPU `mmap()` 后什么时候能读写

需要同时满足**前序异步访问已结束**和**缓存可见性已完成交接**。在 dma-buf fd 上，成对调用 `DMA_BUF_IOCTL_SYNC START/END`，两个调用带相同的 `READ`、`WRITE` 或 `RW`。在本项目的 GEM handle 上，可以成对使用 `GPGPU_CPU_PREP/FINI`。`mmap()` 建立地址映射，CPU 读写区间由应用在这两个同步点之间安排。应用用消息、fence 或其他协议协调谁先写、什么时候通知对方，`START` 到 `END` 不提供跨进程互斥。 [Linux 同步 ioctl](../../../../linux-7.2/drivers/dma-buf/dma-buf.c#L540) · [项目 CPU 访问入口](../../../gpgpu-accel/gpgpu_gem.c#L765)

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant C as Guest CPU 应用
    participant E as GPGPU exporter
    participant W as 前序设备任务
    C->>E: DMA_BUF_SYNC_START + READ
    E->>E: 先等待相关 reservation fence
    W-->>E: 写任务到达终态
    E->>E: 再同步 CPU cache 与 DMA 映射
    E-->>C: START 返回
    C->>C: 访问 mmap 数据
    C->>E: DMA_BUF_SYNC_END + READ
    E->>E: 按协议把访问交回设备
    E-->>C: END 返回
```

**项目为何在 exporter 回调里先等一次 fence？** 本地 Linux 的 `dma_buf_begin_cpu_access()` 先调用 `.begin_cpu_access`，后做通用隐式等待。如果 exporter 先 invalidate，设备随后才写完，CPU 接管时看到的缓存状态可能仍是旧的。`gpgpu_dmabuf_begin_cpu()` 因此显式先等相关 fence，再进入 `gpgpu_dmabuf_cpu_sync()`。reservation 上的等待只表示任务到了终态，数据是否是成功结果还要读任务 fence 状态。 [Linux BEGIN 顺序](../../../../linux-7.2/drivers/dma-buf/dma-buf.c#L1516) · [GPGPU BEGIN 顺序](../../../gpgpu-accel/gpgpu_prime.c#L194) · [Linux reservation 等待](../../../../linux-7.2/drivers/dma-buf/dma-resv.c#L677)

**`CPU_PREP` 为什么有一条专门的导入分支？** `gpgpu_cpu_access()` 已经按 `timeout_ns` 等过 fence，再走本驱动 exporter 的 cache 阶段，避免在同一个调用里第二次无界等待。外部 exporter 可能在回调中另行准备 backing，它的耗时由自身协议决定。配对记录以文件和 BO 为单位，重复 PREP 返回 `EBUSY`，`FINI` 的访问标志必须和成功的 PREP 匹配。 [有界等待和配对](../../../gpgpu-accel/gpgpu_gem.c#L765) · [导入对象的回调分支](../../../gpgpu-accel/gpgpu_prime.c#L244)

### 4.3 `gpgpu_prime_sync_locked()` 究竟同步哪里

| 同步对象 | 交给 CPU 前 | 交回设备前 |
| --- | --- | --- |
| 已存在的内核 `vmap` 别名 | `invalidate_kernel_vmap_range()`。 | `flush_kernel_vmap_range()`。 |
| exporter 自己的 DMA SG 表 | 用 exporter 的设备做 `dma_sync_sgtable_for_cpu()`。 | 对应 `dma_sync_sgtable_for_device()`。 |
| 每个 attachment 的每份 DMA 映射 | 用 `a->dev`、`map->sgt` 和 `map->direction` 做 CPU 同步。 | 用同一组参数交回设备。 |

`dma_resv` 的锁在遍历时稳定 attachment、map 和 vmap 记录，避免恰好与 unmap 或 vunmap 并发。DRM 的 attachment 映射使用 `DMA_ATTR_SKIP_CPU_SYNC`，按共享对象的 CPU 访问协议做缓存交接。各设备独立的同步参数对非一致性平台尤其重要。在某些平台部分同步操作可能很轻，但 fence、访问方向和 API 配对仍有意义。 [三类同步](../../../gpgpu-accel/gpgpu_prime.c#L142) · [本地 SG 同步](../../../gpgpu-accel/gpgpu_gem.c#L227) · [Linux attachment 映射](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L666)

再记一次 DMA 方向。CPU 要读设备写回的数据，`SYNC_READ` 在这里对应 `DMA_FROM_DEVICE`。CPU 写入数据供设备读，`SYNC_WRITE` 对应 `DMA_TO_DEVICE`。设备可读可写的 attachment 映射通常用 `DMA_BIDIRECTIONAL`，缓存同步按**建这份映射时的方向**配对。 [Linux 标志转换](../../../../linux-7.2/drivers/dma-buf/dma-buf.c#L551)

## 5. 引用计数、失败和解绑

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart TB
    IH["导入 handle / GPUVA / 在途任务"] --> IO["importer GEM"]
    IO --> IA["attachment 与 DMA SG 表"]
    IA --> DB["dma-buf 文件引用"]
    FD["进程持有的 dma-buf fd"] --> DB
    DB --> E["exporter GEM 与 SYSTEM backing"]
    EH["导出侧 GEM handle"] --> E
    V["本驱动 exporter 建立的 CPU VMA"] --> E
```

- **关 handle 只是撤销当前文件的名字。** 仍存活的 dma-buf fd、CPU VMA、GPUVA 快照和任务可以各自延长对象寿命。导入 BO 成功 mmap 后，由 exporter 的 VMA 接管 CPU 映射，所以仍存活的映射甚至可以保留到导入 handle、设备 fd 和接收 dma-buf fd 都关闭之后。 [handle 回收](../../../gpgpu-accel/gpgpu_gem.c#L268) · [导入 VMA 所有权](../../../gpgpu-accel/gpgpu_gem.c#L353) · [测试提前关闭](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L411)
- **导入失败按建立顺序反向回收。** 已做 map、但 `gpgpu_prime_import_sg()` 创建对象失败时，DRM 外层执行 unmap → detach → `dma_buf_put()`。正常释放导入 GEM 时也由 shmem/PRIME helper 配对这套资源。若失败发生在交接前，导入对象不能和外层同时释放同一张 `sgt`。项目特意把故障注入放到 attach/map 之后来验证这条路径。 [错误回滚](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L968) · [正常销毁](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L1105) · [注入测试](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L452)
- **解绑后同步和释放分开处理。** 例如已 PREP 后 exporter 被解绑，再做 FINI 会从 exporter 返回 `ENODEV`。这时缓存交接无法保证，资源清理仍要继续。`gpgpu_dmabuf_unmap()` 按记录的设备和方向解除映射，`gpgpu_dmabuf_detach()` 再配对 unpin。 [解绑同步返回值](../../../gpgpu-accel/gpgpu_prime.c#L176) · [unmap 与 detach](../../../gpgpu-accel/gpgpu_prime.c#L66) · [解绑回归](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L506)
- **先发布终态，再放可能触发 exporter 回收的引用。** `gpgpu_job_free()` 在确认设备停止访问并清理短期 userptr 后 signal 独立 done fence，再放 BO 和 image 引用。若先放最后一个引用，外部 exporter 可能在最终 unmap 中等待 reservation 里同一笔仍未 signal 的 fence，形成自己等自己的依赖。 [job 完成顺序](../../../gpgpu-accel/gpgpu_sched.c#L658)

## 6. 零拷贝的收益与边界

| 场景 | 实际发生什么 | 主要代价 |
| --- | --- | --- |
| `PRIME + SCM_RIGHTS + 导入` | 两端引用同一份 SYSTEM backing。交接过程中没有为了接收方另复制一份数据。 | 建 fd、attachment、SG/DMA 映射和可选 GPUVA，还要做同步。 |
| 导入后，设备直接读取 SYSTEM 叶 | QEMU 走 PCI DMA 读取同一份 Guest RAM。 | GPU 对 SYSTEM 的实际读写仍消耗带宽，DMA 映射也可能有平台相关代价。 |
| 设备把共享 SYSTEM BO 复制到自己的 VRAM | 在已有共享路径上显式提交一个 `COPY`，得到另一份数据。 | 额外的数据搬运和 VRAM 空间，适合有足够复用来摊销复制成本的场景。 |
| 现有 `gpgpuMemcpyH2D/D2H` | runtime 通过 SYSTEM staging 做上传和下载，包含 CPU `memcpy` 和设备 `COPY`。 | 仍是普通拷贝路径。当前公开 `gpgpu.h` 没有 PRIME 导入导出封装，测试直接用 DRM ioctl。 |

因此项目里的「零拷贝」具体指 **传递并导入共享缓冲区时不复制 backing**。它可以节省 CPU 搬运和重复存储。长时间持有附加设备会延长页、SG 和 IOMMU 映射寿命，频繁 attach/map/unmap 也有固定成本。缓存一致性和并发则仍由第 4 节的协议决定。 [项目 PRIME 实现](../../../gpgpu-accel/gpgpu_prime.c) · [普通传输路径](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [runtime 公共头](../../../gpgpu-runtime/include/gpgpu.h)

当前导出只支持 **SYSTEM BO**。分配在模拟 VRAM 上的 BO 走 `gpgpu_vram_export()` 并返回 `EOPNOTSUPP`。项目没有建立 BAR2 显存的 PCIe P2P 导出协议。真实系统里也常用 DMA-BUF 把摄像头、编解码、显示和加速器串起来。每个模块还须约定平面、stride、格式、访问方向和交接顺序，fd 本身不携带这套图像含义。 [VRAM 导出边界](../../../gpgpu-accel/gpgpu_gem.c#L509) · [Linux DMA-BUF 用途](../../../../linux-7.2/Documentation/driver-api/dma-buf.rst)

## 7. 源码阅读与动手验证

### 7.1 按数据共享、设备访问、CPU 接管三遍读

| 目标 | 从哪里进 | 核对通过的证据 |
| --- | --- | --- |
| 证明跨进程和跨设备共用 backing | 3B 的 `prime_test()` | 设备 0 导出，子进程在设备 1 和 2 导入，经一端写 `0x6d`，另一端和父进程读到同样数据。覆盖 fd 传递、第二页 mmap 和提前关 handle。 [测试代码](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L364) |
| 证明 GPU 真经 importer DMA 地址访问 | 3E 的 `imported_gpuva()` | exporter 的 handle、设备 fd 和共享 fd 都关掉后，importer 用自己的 GPUVA 做真实 `COPY`，结果逐字节是 `0x6b`。 [测试代码](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L157) |
| 证明 CPU cache 接管在 GPU 终态之后 | 3F 的 `prime_cpu_order()` | 测试让一笔 COPY 挂起，另一个进程调 dma-buf `START READ`。任务 pending 时 `cpu_syncs` 不变，COPY 以 `-ETIMEDOUT` 到达终态后才增加一次。该用例验证同步顺序。 [测试代码](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L153) |
| 证明失败路径不会漏引用 | 3B 的 `failure_test()`、`unplug_test()` | 在 attach/map 后注入 `ENOMEM`，同一 fd 再次导入可以成功。解绑后 FINI 返回 `ENODEV`，放掉引用后可重新绑定设备。 [失败用例](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L452) · [解绑用例](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L506) |

3B 的 CPU 写读、3E 的真实 GPU COPY、3F 的 fence 顺序各自证明一件事。尤其在 x86 Guest 里，一次读到正确数据不足以证明 cache 同步时序正确。现有串口记录分别保存了这三类通过标记。 [3F 复审日志](../../实验记录/阶段3复审/stage3f-guest.log#L462)

### 7.2 在宿主机运行现有验收

以下从软件栈根目录执行，使用已构建并部署的阶段 3 镜像。脚本为各用例启动独立 Guest，3B 自动配置三块模拟 GPGPU，3E 和 3F 需要 `--gpuvm`。完整 3B 和 3F 会测试解绑和复位，适合在这些独立测试 Guest 中运行。 [镜像与构建步骤](23-GPGPU-accel测试逐项详解.md) · [QEMU 验收脚本](../../../gpgpu-accel/scripts/运行阶段3B验收.py#L374)

```bash
# Host：统一收集独立串口日志，稍后用 grep 找到各阶段的关键通过标记。
LOG=$(mktemp -d /tmp/gpgpu-prime.XXXXXX)
python3 -B gpgpu-accel/scripts/运行阶段3B验收.py --phase 3b --log "$LOG/3b.log"
python3 -B gpgpu-accel/scripts/运行阶段3B验收.py --phase 3e --gpuvm --log "$LOG/3e.log"
python3 -B gpgpu-accel/scripts/运行阶段3B验收.py --phase 3f --gpuvm --log "$LOG/3f.log"

# 依次关注跨进程 fd、真实 GPUVA COPY 和 CPU 接管顺序的测试证据。
grep -nE 'SCM_RIGHTS|跨设备PRIME导入GPUVA|CPU接管严格晚于' "$LOG"/*.log
```

### 7.3 在 Guest 里看 attachment 和文件引用

```sh
# Guest：查 PCI 设备，确认 accel 节点分别对应哪一块设备。
lspci -nn -d 1234:1337
ls -l /sys/class/accel/accel*/device

# 按需挂载 debugfs，先看 exporter 的统计，例如第一块设备 0000:00:04.0。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
grep -E '^(system_bos|attachments|dma_maps|cpu_syncs|peak_attachments|peak_dma_maps) ' "$D/stats"

# 内核有此调试文件时，列出仍存活的 dma-buf、fence 与附加设备。
if [ -r /sys/kernel/debug/dma_buf/bufinfo ]; then
    cat /sys/kernel/debug/dma_buf/bufinfo
fi

# 把 PID 和 FD 换成仍打开 dma-buf 的测试进程及其 fd 号，再取消这两行的注释。
# ls -l /proc/PID/fd/FD
# cat /proc/PID/fdinfo/FD
```

`attachments` 和 `dma_maps` 是当前存活量，`peak_*` 是峰值，`cpu_syncs` 是累计次数。GPGPU exporter 在自己的统计里记录各 attachment，所以排查时从**导出设备**的 BDF 开始。测试中途能看到附加设备，测试结束后引用归零往往正是预期结果。`fdinfo` 的 `exp_name`、`size` 和 `count` 可帮你确认找的是 dma-buf 文件，`count` 是文件引用计数，并非 GEM handle 数。 [GPGPU 统计](../../../gpgpu-accel/gpgpu_debugfs.c#L16) · [Linux fdinfo](../../../../linux-7.2/drivers/dma-buf/dma-buf.c#L595) · [Linux bufinfo](../../../../linux-7.2/drivers/dma-buf/dma-buf.c#L1767)

排查时按 **fd 找对象 → attachment 找设备 → GPUVA 找 PTE → fence 和缓存找时序** 的顺序走。`FD_TO_HANDLE` 成功但 GPU 访问出错，先查绑定范围和权限。导入没问题而 CPU 读了旧值，分别检查生产者是否成功完成、读者是否成对执行 CPU 同步。测试退出后活跃计数仍很高，再逐项查 GEM handle、dma-buf fd、VMA、未撤销的 GPUVA 和未结束的 job。

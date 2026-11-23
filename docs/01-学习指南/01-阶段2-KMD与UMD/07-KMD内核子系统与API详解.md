# GPGPU KMD：内核子系统与 API 详解

[返回分类索引](README.md) · [返回文档总目录](../../README.md)

这份文档从 `gpgpu-kmd/` 的实际实现出发，解释它用到的 Linux 内核子系统、API、
并发模型和资源生命周期。它不是函数参数速查表；目标是理解“为什么要用这个 API、
内核大致怎样实现、什么场景下会选另一种方案、哪里最容易写错”。

阅读前建议先有一个总印象：本 KMD 是一个树外 PCIe 驱动。它向用户态提供
`/dev/gpgpu0`，管理 VRAM Buffer Object（BO），将用户页临时映射为 DMA 地址，
往一条 coherent command ring 写 descriptor，通过 BAR4 doorbell 通知 QEMU，
最后经 MSI-X 中断完成 job 或走 reset 恢复。

## 目录

- [1. 一张全景图](#1-一张全景图)
- [2. 本项目使用的内核子系统总表](#2-本项目使用的内核子系统总表)
- [3. PCI 与 PCIe 驱动模型](#3-pci-与-pcie-驱动模型)
- [4. DMA 子系统：一致性 ring 与流式用户数据](#4-dma-子系统一致性-ring-与流式用户数据)
- [5. MMIO、BAR 与内存可见性](#5-mmiobar-与内存可见性)
- [6. MSI-X、中断上下文与下半部](#6-msi-x中断上下文与下半部)
- [7. 字符设备、file context 与 UAPI](#7-字符设备file-context-与-uapi)
- [8. BO、gen_pool、XArray、IDA 与 capability](#8-bogen_poolxarrayida-与-capability)
- [9. mmap、VMA 与设备内存映射](#9-mmapvma-与设备内存映射)
- [10. 引用计数与对象生命周期](#10-引用计数与对象生命周期)
- [11. 并发：mutex、atomic、READ_ONCE、等待队列与 completion](#11-并发mutexatomicread_once等待队列与-completion)
- [12. command ring、seqno、FENCE 与异步 job](#12-command-ringseqnofence-与异步-job)
- [13. reset、remove 与错误恢复](#13-resetremove-与错误恢复)
- [14. debugfs、tracepoint 与可观测性](#14-debugfstracepoint-与可观测性)
- [15. 本项目未使用但真实驱动常见的 API](#15-本项目未使用但真实驱动常见的-api)
- [16. 推荐源码阅读顺序与动手实验](#16-推荐源码阅读顺序与动手实验)
- [17. 常见错误清单](#17-常见错误清单)

## 1. 一张全景图

一次异步 H2D DMA 的完整路径如下：

```text
用户程序
  |
  | ioctl(GPGPU_IOCTL_MEMCPY)
  v
gpgpu_drv.c
  |  copy_from_user + UAPI 校验 + submit_lock
  v
gpgpu_dma.c
  |  BO handle -> BO 引用
  |  pin_user_pages_fast -> sg_alloc_table_from_pages -> dma_map_sgtable
  |  创建 job，登记到当前 file 的 XArray
  v
gpgpu_queue.c
  |  申请 ring 槽位，写 DMA descriptor 和 FENCE
  |  dma_wmb()
  |  writel(tail, BAR4 doorbell)
  v
QEMU GPGPU
  |  pci_dma_read/write，执行 descriptor
  |  更新 completed_seqno，发送 MSI-X
  v
gpgpu_irq.c
  |  顶半部 ACK，线程化下半部处理完成
  v
gpgpu_dma.c
  |  unmap SG、unpin 用户页、把 job 放入 completed FIFO
  |  wake_up_all(job_wq)
  v
用户程序
  |  WAIT / poll / REAP 得到终态
```

其中最重要的边界有三条：

| 边界 | 不能混淆的对象 |
|---|---|
| 用户态与 KMD | 用户指针、用户传入的 handle 都是不可信输入 |
| KMD 与设备 | descriptor 是硬件 ABI，字段需要小端序和发布顺序 |
| CPU 与 DMA | CPU 虚拟地址、物理地址、DMA 地址不是同一个概念 |

## 2. 本项目使用的内核子系统总表

| 子系统 | 本项目的主要 API | 代码位置 | 解决的问题 |
|---|---|---|---|
| PCI 驱动模型 | `module_pci_driver`、`pci_device_id`、`probe/remove` | `gpgpu_drv.c` | 设备匹配、绑定、拆除 |
| PCI 资源管理 | `pcim_enable_device`、`pcim_iomap_regions` | `gpgpu_drv.c` | 开启 PCI 功能、映射 BAR |
| DMA 掩码 | `dma_set_mask_and_coherent`、`DMA_BIT_MASK` | `gpgpu_drv.c` | 协商设备可见地址宽度 |
| coherent DMA | `dma_alloc_coherent`、`dma_free_coherent` | `gpgpu_queue.c` | command ring 的稳定 DMA 地址 |
| streaming DMA | `dma_map_sgtable`、`dma_unmap_sgtable` | `gpgpu_dma.c` | 用户数据的短期 DMA 映射 |
| 用户页管理 | `pin_user_pages_fast`、`unpin_user_pages_dirty_lock` | `gpgpu_dma.c` | DMA 期间固定用户页 |
| Scatter-Gather | `sg_alloc_table_from_pages`、`for_each_sgtable_dma_sg` | `gpgpu_dma.c`、`gpgpu_queue.c` | 非连续页面组成 DMA 段 |
| MMIO | `readl`、`writel`、`memcpy_toio` | 所有硬件路径 | 读写 BAR 寄存器、VRAM 窗口 |
| 内存屏障 | `dma_wmb`、`READ_ONCE`、`WRITE_ONCE` | `gpgpu_queue.c`、`gpgpu_drv.c` | 正确发布 descriptor 和状态 |
| 中断 | `pci_alloc_irq_vectors`、`request_threaded_irq` | `gpgpu_irq.c` | MSI-X 完成/错误通知 |
| 字符设备 | `misc_register`、`file_operations` | `gpgpu_drv.c` | 提供 `/dev/gpgpu0` |
| 用户内存访问 | `copy_from_user`、`copy_to_user`、`access_ok` | `gpgpu_drv.c`、`gpgpu_dma.c` | 安全处理 ioctl 参数和用户指针 |
| 用户 mmap | `remap_pfn_range`、`vm_operations_struct` | `gpgpu_bo.c` | 将 BAR2 的 BO 映射给用户 |
| 可变大小分配 | `kzalloc`、`kvmalloc_array`、`kvfree` | 多个文件 | 分配元数据、页指针数组 |
| VRAM 子分配 | `gen_pool_*` | `gpgpu_bo.c` | 在有限 VRAM 中分配 BO 区间 |
| 对象表和 ID | `xarray`、`ida` | `gpgpu_bo.c`、`gpgpu_dma.c` | 每个 file 私有 handle、token、job ID |
| 生命周期 | `kref`、`container_of` | `gpgpu_drv.c`、`gpgpu_bo.c` | open/job/VMA 与 remove 并发时延迟释放 |
| 并发同步 | `mutex`、`atomic_t`、`atomic64_t` | 全部核心文件 | 串行状态变化，记录轻量事件 |
| 阻塞等待 | wait queue、`wait_event_*`、`completion` | `gpgpu_dma.c`、`gpgpu_queue.c` | 等待 job、ring 空位和 IRQ |
| 延后执行 | `work_struct`、`schedule_work`、`cancel_work_sync` | `gpgpu_drv.c` | 在可睡眠上下文完成 reset |
| 调试观测 | debugfs、seq_file、tracepoint | `gpgpu_debugfs.c`、`gpgpu_trace.h` | 低侵入观察内部状态 |

## 3. PCI 与 PCIe 驱动模型

### 3.1 `module_pci_driver()`：模块入口不是手写的 `init/exit`

项目末尾定义了：

```c
static struct pci_driver gpgpu_pci_driver = {
    .name = "gpgpu",
    .id_table = gpgpu_pci_ids,
    .probe = gpgpu_probe,
    .remove = gpgpu_remove,
};

module_pci_driver(gpgpu_pci_driver);
```

`module_pci_driver()` 是一个宏，会帮你生成模块加载和卸载入口，并向 PCI core
注册 `struct pci_driver`。PCI core 枚举到 `1234:1337` 时，以 `id_table` 匹配，
然后调用 `probe()`；模块卸载、设备热拔出或解绑时调用 `remove()`。

真实驱动的基本规则：

```text
probe：只在资源全部就绪后让用户可见
remove：先阻止新用户，再停止异步活动，最后释放资源
```

#### 树外模块如何进入内核：Kbuild、`obj-m` 与 `gpgpu-y`

`gpgpu-kmd/Makefile` 中：

```make
obj-m += gpgpu.o
gpgpu-y := gpgpu_drv.o gpgpu_queue.o gpgpu_irq.o gpgpu_bo.o gpgpu_dma.o \
           gpgpu_debugfs.o gpgpu_trace.o
```

这表示最终生成一个名为 `gpgpu.ko` 的模块；它由多个 `.o` 文件链接而成。树外
模块使用：

```sh
# KDIR 指向采用 O=build 后的 Linux 输出目录；模块产物集中写入 gpgpu-kmd/build/。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build
```

Kbuild 会复用内核的编译选项、头文件、配置、符号版本和 `modpost` 检查。它产出的
`.o`、`.cmd`、`gpgpu.mod.c`、`Module.symvers` 都在 `gpgpu-kmd/build/`，是构建中间物，不属于业务源码。

`MODULE_DEVICE_TABLE(pci, gpgpu_pci_ids)` 会为模块生成 PCI modalias 信息。桌面发行
版可据此由 udev 自动加载匹配模块；当前 Buildroot 教学 guest 直接 `insmod /gpgpu.ko`，
所以你会手动触发绑定。

本项目的 `probe()` 顺序值得直接背下来：

```text
设备使能
  -> DMA 地址掩码
  -> Bus Master
  -> BAR 映射
  -> 读取 ABI/capability
  -> 创建 VRAM allocator
  -> 申请 MSI-X
  -> 创建 command ring
  -> ring 自检
  -> misc_register，出现 /dev/gpgpu0
```

这避免了用户在设备半初始化时就打开设备节点。

`pci_set_drvdata(pdev, gdev)` 与 `pci_get_drvdata(pdev)` 是 PCI core 提供的“把你的
私有对象挂到设备对象上”的槽位。probe 放入 `gdev`，remove 再取回；它不是引用计数，
也不自动保证对象有效，因此 remove 最后会清成 `NULL`，对象本身仍由 `kref` 管理。

### 3.2 `pcim_enable_device()` 与 devres

```c
ret = pcim_enable_device(pdev);
```

它是 `pci_enable_device()` 的“受管理版”。成功后 Linux 启用设备的 PCI 资源；
驱动解绑时，devres 会自动调用相应的 disable 清理动作。

`pcim_`/`devm_` 前缀的核心含义是：**资源归属于 `struct device`，设备拆除时由
内核统一回收。** 它减少错误路径漏清理，但不等于所有资源都能自动管理。

例如本项目的 `gdev` 不能单纯 `devm_kzalloc()` 就结束，因为它要活过 `remove()`：
用户仍可能持有打开的 `/dev/gpgpu0` 文件和 VMA。因此 `gdev` 使用 `kref + kfree`
管理，而 PCI enable/BAR 映射使用 `pcim_` 管理。

常见选择：

| 资源 | 常用做法 | 什么时候不够 |
|---|---|---|
| 仅随设备存在的内存 | `devm_kzalloc()` | 对象需要活过 remove 或需要独立引用计数 |
| PCI 设备 enable | `pcim_enable_device()` | 需要手工控制多次 enable/disable 时 |
| BAR 映射 | `pcim_iomap_regions()` 或 `pcim_iomap()` | 需要资源树校验时可用 `devm_ioremap_resource()` |
| IRQ | `devm_request_threaded_irq()` | 本项目需要配合 `pci_free_irq_vectors()` 的精确顺序 |

### 3.3 DMA mask：先问设备“最多看多宽的地址”

```c
ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
if (ret)
    ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
```

这个调用不是分配内存，它是在设置 DMA API 的地址能力约束。

```text
64 位成功：DMA 映射可使用最高 64 位地址范围
64 位失败：回退到 32 位，适配旧设备/平台
都失败：不能安全做 DMA，probe 必须失败
```

不要把它理解为“设备物理上有 64 位地址线”。在有 IOMMU 的机器上，设备看到的
可能是 IOVA；DMA API 会在设备能力、IOMMU、SWIOTLB 和物理内存之间选择可行方案。

### 3.4 `pci_set_master()`：允许设备主动发起 DMA

```c
pci_set_master(pdev);
```

它设置 PCI Command 的 Bus Master 位。没有它，CPU 仍可能访问 BAR，但设备不应
发起正常 DMA。QEMU 对此也有模拟：Bus Master 打开后才开启该 PCI 设备的 DMA 地址
空间。

## 4. DMA 子系统：一致性 ring 与流式用户数据

DMA 是本项目最值得认真理解的部分。它存在两条完全不同的内存路径。

### 4.1 先区分四种地址

| 名称 | 谁使用 | 示例 | 能否直接互换 |
|---|---|---|---|
| 用户虚拟地址 | 用户进程 | `user_ptr` | 不能直接给设备 |
| 内核虚拟地址 | CPU 内核代码 | `ring->cpu` | 不能直接给设备 |
| CPU 物理地址 | CPU/MMU 概念 | 某页的 PFN | 通常不应手工给设备 |
| DMA 地址 / IOVA | 设备 | `ring->dma`、`sg_dma_address()` | 只能通过 DMA API 获得 |

最常见的严重错误是把 `virt_to_phys()` 得到的值当 DMA 地址。它在简单平台上可能
“碰巧可用”，但在 IOMMU、内存加密或 bounce buffer 环境下不成立。

### 4.2 coherent DMA：命令 ring 为什么用 `dma_alloc_coherent()`

```c
ring->cpu = dma_alloc_coherent(&pdev->dev, bytes, &ring->dma,
                               DMA_BIDIRECTIONAL);
```

它返回两样东西：

```text
ring->cpu：CPU 写 descriptor 的内核虚拟地址
ring->dma：设备读取 descriptor 的 DMA 地址
```

coherent 的含义是 CPU 与设备看到的数据在缓存一致性方面由平台/DMA API 处理，
驱动不需要每次提交都显式 `dma_sync_*()`。这很适合长期存在、设备反复读取的 ring。

但 coherent 不等于“不需要顺序控制”。本项目仍然必须：

```c
/* 先完成 descriptor 的普通内存写，再向设备发布 tail。 */
dma_wmb();
writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
```

`dma_wmb()` 约束的是“descriptor 写入必须先于 doorbell 对设备可见”。若交换顺序，
设备可能看到新的 tail，却读到旧 descriptor 或半写入 descriptor。这类 bug 往往
只在高并发、弱内存序架构或真实设备上出现，最难排查。

注意：`dma_alloc_coherent()` 通常提供适合 DMA 的连续 DMA 地址区间，但不要把它
简单等同于“永远连续的 CPU 物理页”。在 IOMMU 下，DMA 连续性可以由 IOVA 提供。
驱动需要依赖 API 的 DMA 语义，而不是猜底层页布局。

释放必须配对：

```c
dma_free_coherent(&pdev->dev, bytes, ring->cpu, ring->dma);
```

并且要先停止设备读取 ring。本项目在 `gpgpu_queue_fini()` 中先 STOP/RESET queue，
再释放 coherent 内存，避免设备 DMA 到已经归还的内存。

### 4.3 streaming DMA：用户数据为什么不能直接 DMA

用户 `malloc()` 出来的缓冲区有三个问题：

1. 用户虚拟地址只对当前进程有效；
2. 缓冲区通常跨多个不连续的物理页；
3. 用户进程可以在 DMA 未结束前解除映射、修改或退出。

因此 H2D/D2H 采用如下链条：

```text
user_ptr
  -> pin_user_pages_fast()
  -> struct page *[]
  -> sg_alloc_table_from_pages()
  -> struct sg_table
  -> dma_map_sgtable()
  -> 设备可用的 DMA 段
```

本项目代码位于 `gpgpu_dma.c:gpgpu_dma_submit()`。

### 4.4 `pin_user_pages_fast()`：pin 不是普通引用

```c
pinned = pin_user_pages_fast(page_start, job->npages,
                             job->dirty ? FOLL_WRITE : 0, job->pages);
```

它将用户虚拟地址对应的页固定在内存中，直到 `unpin_user_pages*()`。DMA 期间页不能
被回收或随意迁移，否则设备会访问错误内存。

方向很重要：

| 操作 | 设备视角 | DMA direction | 是否使用 `FOLL_WRITE` | 为什么 |
|---|---|---|---|---|
| H2D | 设备读取用户内存 | `DMA_TO_DEVICE` | 否 | 用户页只被读取 |
| D2H | 设备写用户内存 | `DMA_FROM_DEVICE` | 是 | 需要写权限并在结束后标脏 |

本项目的 `job->dirty` 在 D2H 时为真，终态清理走：

```c
unpin_user_pages_dirty_lock(job->pages, job->npages, true);
```

这是为了告诉内核：设备已经写过这些页，文件映射/回写路径不能把它们当成干净页。

不要把长期 pin 当成普通方案。长期 pin 会妨碍内存回收、页迁移和 COW；高性能真实
GPU 通常会实现更复杂的用户内存注册、HMM、SVM 或 dma-buf 策略。当前项目只在 job
生命周期内短期 pin，边界清晰，适合教学和小型 DMA。

### 4.5 SG 表与 `dma_map_sgtable()`

`sg_alloc_table_from_pages()` 先把页列表和首尾偏移组织成 CPU 视角的 SG 表；
`dma_map_sgtable()` 再把它映射给设备。

```c
ret = dma_map_sgtable(&pdev->dev, &job->sgt, job->direction, 0);
```

DMA 映射后必须遍历 DMA 视角的段：

```c
for_each_sgtable_dma_sg(&job->sgt, sg, i) {
    dma_addr_t addr = sg_dma_address(sg);
    u32 len = sg_dma_len(sg);
}
```

不要在映射后继续假定原始页数等于 DMA 段数。IOMMU 或 DMA API 可能合并、拆分或
bounce 映射段。项目在提交前进一步合并相邻的 DMA 段，减少 descriptor 数量；这是一
个小但真实的性能优化。

清理顺序必须反向：

```text
DMA 完成/失败
  -> dma_unmap_sgtable
  -> sg_free_table
  -> unpin_user_pages[_dirty_lock]
  -> kvfree(page array)
  -> bo_put
```

遗漏 `dma_unmap_sgtable()` 会泄漏 IOMMU 映射或同步状态；先 unpin 再 DMA unmap 则可能
让设备继续访问已经失效的页面。

### 4.6 `kzalloc`、`kvmalloc` 与 GFP：普通内核内存该怎么选

项目里有两类普通内存分配：

```c
job = kzalloc_obj(*job, GFP_KERNEL);      /* 固定且很小的 job 元数据 */
job->pages = kvmalloc_array(npages, sizeof(*job->pages), GFP_KERNEL);
                                             /* 页指针数组，大小可能很大 */
```

`kzalloc_obj()` 是内核提供的零初始化对象分配辅助宏，效果可理解为“按对象大小做
`kzalloc`”。`kzalloc` 来自 slab/slub 分配器：返回 CPU 虚拟地址，内容清零，通常需要
一段连续的普通内存，适合小对象、锁、job、file context 等。

`kvmalloc_array()` 的策略是：先尝试 `kmalloc`，大或碎片严重时可回退到 `vmalloc`。
它保证虚拟地址连续，但回退后的页不要求物理连续。项目的 `struct page *` 数组只由 CPU
遍历，不直接交给设备，所以这是合适选择；释放必须用 `kvfree()`，不能只用 `kfree()`。

| 需求 | 常用 API | 关键限制 |
|---|---|---|
| 小型普通内核对象，清零 | `kzalloc` / `kzalloc_obj` | 不把返回值直接当 DMA buffer |
| 小型普通内核对象，不需清零 | `kmalloc` | 未初始化内容必须自己写全 |
| 大数组，只需虚拟连续 | `kvmalloc_array` | 可能非物理连续，`kvfree` 配对 |
| 大虚拟连续区 | `vmalloc` | 映射开销更高，不适合作为直接 DMA 地址 |
| 设备长期 DMA ring | `dma_alloc_coherent` | 用 DMA 地址而不是 CPU 地址 |

`GFP_KERNEL` 表示分配允许睡眠、回收和必要时触发内存回收，适合 ioctl、probe、线程化
IRQ 和 worker。硬中断、持有 spinlock 或其它不可睡眠上下文不能使用它；那类极少数场景
才考虑 `GFP_ATOMIC`，但 `GFP_ATOMIC` 不是解决内存泄漏或错误锁设计的万能开关。

## 5. MMIO、BAR 与内存可见性

### 5.1 BAR 映射后得到的是 `__iomem`，不是普通指针

```c
void __iomem *bar0;
void __iomem *bar2;
void __iomem *bar4;
```

`__iomem` 是 sparse 静态检查标记，提醒开发者这片地址属于 I/O 内存。它可能是 PCIe
MMIO 窗口，不遵从普通 RAM 的缓存、访问宽度和排序语义。

本项目的约定：

| 区域 | 常用 API | 内容 |
|---|---|---|
| BAR0 | `readl()`、`writel()` | 寄存器、状态、queue 配置、IRQ |
| BAR2 | `readl()`、`writel()`、`memcpy_toio()` | VRAM 窗口 |
| BAR4 | `writel()` | doorbell |

不要用普通解引用 `*ptr` 访问 `__iomem`。内核提供 `readb/readw/readl/readq`、
`writeb/writew/writel/writeq` 和 `memcpy_toio/fromio`，以表达宽度、端序和 I/O
访问语义。

### 5.2 `readl/writel`、`memcpy_toio` 的不同场景

```c
u32 status = readl(gdev->bar0 + GPGPU_REG_QUEUE_STATUS);
writel(GPGPU_IRQ_ALL, gdev->bar0 + GPGPU_REG_IRQ_ACK);
memcpy_toio(gdev->bar2 + offset, &value, sizeof(value));
```

- `readl/writel` 适合固定 32 位寄存器；
- `memcpy_toio` 适合把连续字节写入设备窗口，本项目用它改写 kernel 参数块的
  little-endian VRAM offset；
- 访问宽度必须和设备 ABI 一致。对某些硬件，错误的 8 位或 64 位 MMIO 会触发
  bus error、读副作用或写丢失。

### 5.3 64 位寄存器撕裂读取

设备把 `completed_seqno` 拆成高/低两个 32 位寄存器。直接读一次 high、一次 low
可能跨越设备更新时刻，形成不真实的组合值。

项目使用：

```text
读 high_before -> 读 low -> 再读 high_after
若两个 high 不同，重试
```

这是软件读“非原子 64 位硬件寄存器”的常见模式。另一种硬件设计是提供 latch 寄存器、
read-clear 语义或单次 64 位访问；驱动必须以硬件手册为准。

## 6. MSI-X、中断上下文与下半部

### 6.1 向量分配

本项目只接受完整的三路 MSI-X：

```c
pci_alloc_irq_vectors(pdev, 3, 3, PCI_IRQ_MSIX);
```

随后用 `pci_irq_vector()` 取得 Linux IRQ 号，并分别注册：

```text
gpgpu-kernel：kernel 完成
gpgpu-dma：DMA 完成
gpgpu-error：错误
```

`pci_alloc_irq_vectors()` 屏蔽了传统 MSI、MSI-X 和平台 IRQ 编号的大量细节。真实
驱动如果能接受降级，可能传入 `PCI_IRQ_MSIX | PCI_IRQ_MSI`，并接受少于期望数量的
vector；本项目刻意要求 3 条，以保持 ABI 和测试语义明确。

### 6.2 为什么用 `request_threaded_irq()`

```c
request_threaded_irq(irq, gpgpu_irq_top, gpgpu_irq_thread,
                     IRQF_ONESHOT, name, gdev);
```

中断处理有两个上下文：

| 部分 | 能做什么 | 本项目做什么 |
|---|---|---|
| 顶半部 `gpgpu_irq_top` | 不能睡眠，必须快 | 读状态、ACK、原子记录原因 |
| 线程化下半部 `gpgpu_irq_thread` | 可睡眠，可拿 mutex | 收割 job、唤醒用户、调度 reset |

`IRQF_ONESHOT` 的含义是线程化 handler 未完成时不重复放行同一条中断线程，减少重入。
它不是“只触发一次中断”。

顶半部的顺序为：

```text
检查设备是否 ONLINE
  -> 读 IRQ_STATUS
  -> 写 IRQ_ACK（W1C）
  -> atomic_or 到 pending_irq_bits
  -> 返回 IRQ_WAKE_THREAD
```

先 ACK 是为了避免同一 pending 原因导致反复进入中断。`atomic_or + atomic_xchg` 把
多个快速到来的原因合并：下半部不一定一比一地处理每一次物理中断，而是处理“目前
所有已经到达的原因集合”。这对完成类中断是正常设计。

### 6.3 中断不是唯一正确性来源

项目在 `gpgpu_queue_wait_seqno()` 中采用：

```text
中断快速唤醒 + 定期读取 completed_seqno 轮询确认
```

原因是中断可能丢失、合并、早于寄存器更新被观察到，或被暂时屏蔽。真正的完成事实是
设备的 completed seqno，不是“收到过一次 IRQ”。这是 GPU、NVMe 和网络驱动都常见的
思路：中断通知“建议你检查”，状态寄存器/队列指针决定“是否真的完成”。

## 7. 字符设备、file context 与 UAPI

### 7.1 为什么用 `miscdevice`

```c
gdev->miscdev.minor = MISC_DYNAMIC_MINOR;
gdev->miscdev.name = "gpgpu0";
gdev->miscdev.fops = &gpgpu_fops;
misc_register(&gdev->miscdev);
```

`miscdevice` 适合小型控制类字符设备：不必手动申请 major/minor、注册 cdev、创建
class/device。它帮项目建立 `/dev/gpgpu0`。

真实 GPU 主驱动往往需要多个节点、render node、权限模型和 DRM 生态，因此会用 DRM
子系统而不是 miscdevice；当前教学驱动的接口面较小，miscdevice 是合适的选择。

### 7.2 一个 `open()` 对应一个 `gpgpu_file`

`miscdevice` 在进入 `.open` 前会把 `file->private_data` 指向 `miscdevice`。项目从中
找到 `gpgpu_device`，然后创建新的 `gpgpu_file` 并覆盖 `file->private_data`。

```text
每个 fd
  -> 一个 gpgpu_file
  -> 一套私有 BO handle 表、mmap token 表、job ID 表和完成 FIFO
```

这不是硬件 context；当前所有 file 仍共享一条硬件 ring。但它已经实现了对象命名空间
隔离：进程 A 的 handle 7 不等于进程 B 的 handle 7。

### 7.3 `file_operations` 是系统调用分发表

| 回调 | 用户动作 | 项目语义 |
|---|---|---|
| `.open` | `open("/dev/gpgpu0")` | 创建 file 私有上下文 |
| `.release` | `close(fd)` | 阻止新提交、等待或 reset、回收 job/BO |
| `.unlocked_ioctl` | `ioctl(fd, ...)` | UAPI 操作总入口 |
| `.mmap` | `mmap()` | 映射当前 file 的 BO token |
| `.poll` | `poll/epoll` | 有完成但未 REAP 的 job 时可读 |
| `.llseek = noop_llseek` | `lseek()` | 禁止无意义的文件偏移访问 |

### 7.4 UAPI 校验不是形式主义

每个 ioctl 都先：

```text
copy_from_user
  -> 检查 size / flags / reserved
  -> 校验 handle、offset、长度、对齐和状态
  -> 执行
  -> copy_to_user 返回结果
```

原因是用户态可以传任意位模式：不可信指针、溢出长度、旧版结构体、伪造 handle、未
初始化 reserved 字段都必须被视作常规输入。

项目中的安全边界是：用户只传 `handle + offset`，KMD 查表后才得到内部 VRAM offset
或 DMA 地址。用户从不直接提交硬件 descriptor 和设备可见地址。

常用返回值：

| errno | 当前语义示例 |
|---|---|
| `-EINVAL` | flags/reserved/对齐/范围不合法 |
| `-EFAULT` | 用户指针不可访问，或 copy 失败 |
| `-ENOENT` | 当前 file 没有该 handle/job |
| `-EAGAIN` | 暂无 completed job 可 REAP |
| `-ETIMEDOUT` | queue/job 等待超时 |
| `-ESHUTDOWN` | file 已关闭，拒绝新提交 |
| `-ENODEV` | 设备不在线或已移除 |

未来若 UAPI 需要兼容不同大小结构体，可考虑 `copy_struct_from_user()`、显式的
`struct_size` 协商和 `.compat_ioctl`；当前 v0 故意要求 `size == sizeof(struct)`，
接口简单但不追求向前兼容。

## 8. BO、gen_pool、XArray、IDA 与 capability

### 8.1 `gen_pool`：把 VRAM 当成可分配地址区间

BAR2 是设备 VRAM 窗口，不是内核普通页。项目读取 VRAM 大小后建立：

```c
gdev->vram_pool = gen_pool_create(PAGE_SHIFT, -1);
gen_pool_add(gdev->vram_pool, GPGPU_VRAM_GUARD_BYTES, usable, -1);
```

`gen_pool` 是通用地址区间分配器，适合片上 SRAM、设备内存、固定 I/O 窗口等“有地址
但不是由页分配器管理”的资源。这里分配出来的是 VRAM **offset**，不是 CPU 指针。

项目使用 `gen_pool_best_fit`，优先填补小空洞以降低反复创建/销毁 BO 后的碎片。
代价是分配路径可能比 first-fit 更复杂；对 64 MiB 教学 VRAM 是合理折中。

### 8.2 为什么 BO 需要 handle 和 mmap token 两套 ID

```text
handle      用于 ioctl 中引用 BO
mmap token  用于 mmap 的 vm_pgoff
```

两者都只在当前 `gpgpu_file` 的表内有效。用户无法通过猜测一个全局 VRAM offset
直接映射别人的 BO。

这是一种 capability 风格的设计：一个不透明整数只有在持有它的 file context 中才
有权限。真实 DRM 驱动会进一步引入 GEM handle、全局对象名、dma-buf FD 等多种命名
空间；当前设计保持“每 fd 私有”的最小安全模型。

### 8.3 XArray 与 IDA：一个存对象，一个发编号

| API | 本质 | 项目用途 |
|---|---|---|
| `struct ida` | 分配/回收无符号整数 ID | BO handle、mmap token、job ID |
| `struct xarray` | key -> pointer 的可扩展映射 | handle -> BO、job ID -> job |

典型操作：

```c
id = ida_alloc_min(&gfile->handles, 1, GFP_KERNEL);
xa_store(&gfile->bos, id, bo, GFP_KERNEL);

bo = xa_load(&gfile->bos, handle);
xa_erase(&gfile->bos, handle);
ida_free(&gfile->handles, handle);
```

XArray 内部带有自己的同步机制，但项目依然用 `object_lock` 包住多步事务。例如创建
BO 时必须原子地完成“申请 handle、申请 token、写两个表”；只靠单次 `xa_store()` 不足
以表达整个对象状态的一致性。

在可睡眠路径中 `xa_store(..., GFP_KERNEL)` 可以分配节点；绝不能把这种调用放进硬
中断上下文。硬中断只做 `atomic_or`，把复杂对象处理延后到线程化中断。

### 8.4 链表：pending 与 completed 是两种不同顺序

每个 job 有两个 `list_head`：

```text
pending_node    连接在 gdev->pending_jobs，按设备完成边界收割
completed_node  连接在 gfile->completed_jobs，按用户 REAP FIFO 返回
```

一个对象可以拥有多个链表节点，但同一个节点同一时刻只能在一个链表内。项目用
`list_move_tail()` 将 terminal seqno 已达到的 job 从 pending 批量移到临时列表，再放入
所属 file 的 completed FIFO，降低持锁时间。

## 9. mmap、VMA 与设备内存映射

### 9.1 `mmap()` 的 `vm_pgoff` 不是物理地址

用户态传入：

```c
mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mmap_offset);
```

内核看到 `vma->vm_pgoff = mmap_offset >> PAGE_SHIFT`。项目把它解释为 file 私有
token，而不是 PFN：

```text
vm_pgoff
  -> mmap_tokens XArray
  -> BO
  -> BAR2 base + bo->offset
  -> remap_pfn_range()
```

这一步避免用户把任意物理页号塞进 offset 后映射系统内存。

### 9.2 `remap_pfn_range()`：映射设备 PFN，不是复制数据

```c
remap_pfn_range(vma, vma->vm_start, phys >> PAGE_SHIFT,
                length, vma->vm_page_prot);
```

它把设备物理地址范围直接映射到用户 VMA。用户访问该映射时会走 BAR2/MMIO，而不是
获得普通匿名页副本。

项目设置：

```c
vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
```

| 设置 | 意义 |
|---|---|
| `pgprot_writecombine` | 适合顺序写设备显存，减少逐次写入的阻塞；不保证普通 RAM 读写语义 |
| `VM_IO` | 标记这是 I/O 映射，不是普通匿名页 |
| `VM_DONTEXPAND` | 禁止 `mremap` 等扩展这片映射 |
| `VM_DONTDUMP` | core dump 不把设备内存内容写进转储 |

实际显卡上，直接 CPU 映射 VRAM 往往速度较慢或受 aperture 限制；本项目的 BAR2
基准也说明大块数据应优先 DMA。mmap 更适合小数据观察、调试、参数准备或 CPU 可见
内存路径。

### 9.3 VMA 生命周期为什么也要引用 BO

用户即使已经 `BO_DESTROY` 或 `close(fd)`，映射的 VMA 可能仍然存在。于是：

```text
创建 BO：handle 表和 token 表分别持有引用
mmap 成功：VMA 再持有引用
job 提交：job 也持有引用
最后一个引用消失：才真正释放 VRAM 区间
```

`vm_operations_struct.open/close` 处理 VMA 的打开、fork 复制和关闭。没有这些引用，
用户仍访问映射时 BO 已被重新分配给别人，就是典型 use-after-free / 信息泄漏。

## 10. 引用计数与对象生命周期

### 10.1 `kref` 解决的是“活多久”，不是“谁能同时修改”

本项目对 `gpgpu_device` 和 `gpgpu_bo` 使用 `struct kref`：

```c
kref_get(&obj->refcount);
kref_put(&obj->refcount, release_callback);
```

当计数归零，release callback 才会执行 `kfree` 或 `gen_pool_free`。

它解决的典型竞态是：

```text
线程 A：仍持有 fd / job / VMA
线程 B：remove 或 BO_DESTROY
```

只要 A 持有引用，B 就不能真正释放对象。

但 `kref` 不保护字段并发修改。若两个线程都修改 `bo->offset` 或同一张 XArray，仍需要
mutex 或其它同步。记忆法：

```text
引用计数：对象还活着吗？
锁：对象内容能同时改吗？
```

### 10.2 设备对象为什么要活过 `remove()`

`remove()` 必须让硬件停止、撤销 `/dev` 的新 open，并清理 DMA ring；但已经打开的 fd
可能晚一点才 close。项目在 `.open` 中 `gpgpu_device_get()`，在 `.release` 中
`gpgpu_device_put()`；`remove()` 自己也放掉初始引用。

因此设备状态可以是 `REMOVING/DEAD`，对象却暂时仍留在内存中，供旧 fd 安全地返回
`-ENODEV`、`EPOLLHUP` 并完成最后清理。

## 11. 并发：mutex、atomic、READ_ONCE、等待队列与 completion

### 11.1 三把 mutex 的职责

| 锁 | 保护什么 | 为什么要分开 |
|---|---|---|
| `lifecycle_lock` | 设备状态、reset generation、open/remove 转换 | 状态机必须串行 |
| `submit_lock` | descriptor 写入、doorbell 与 reset 的互斥 | 防止 reset 清 ring 时仍发布命令 |
| `object_lock` | 某个 file 的 BO/job/XArray/FIFO | 避免不同 fd 互相阻塞 |
| `ring.lock` | head/tail/seqno 与 ring 内存 | 多个 submit 和 IRQ 共同访问 |
| `pending_lock` | 全局 pending job 链表 | 完成/abort 与提交并发 |

这些锁都是 `mutex`，因为它们所在路径会睡眠、会做内存分配或会等待硬件。不能在硬
中断顶半部持有 mutex，这正是项目把复杂工作放到线程化 IRQ 的原因。

锁顺序尤其重要。当前重要的规则是：reset 先拿 `submit_lock`，阻止新 doorbell；
ring 提交时在适当时机再拿 `pending_lock` 登记 job。若未来扩展代码需要同时拿多把
锁，应先写清全局锁顺序，否则两条路径反向加锁会死锁。

### 11.2 `atomic_t/atomic64_t`：小状态与统计，不替代复杂事务

本项目使用：

```text
pending_irq_bits：中断原因位集合，atomic_or / atomic_xchg
last_error：最近错误码
各种 submitted_jobs、doorbells、interrupts 计数器
```

原子变量适合独立整数读改写；不适合维护“XArray 插入 + list 加入 + 引用计数”这类多
对象不变量。后者必须在 mutex 临界区完成。

### 11.3 `READ_ONCE/WRITE_ONCE`：避免编译器把状态读写折叠

`gdev->state` 被 open、poll、IRQ、reset、remove 等路径读取。项目使用：

```c
WRITE_ONCE(gdev->state, GPGPU_STATE_RESETTING);
if (READ_ONCE(gdev->state) != GPGPU_STATE_ONLINE)
    return -ENODEV;
```

它保证单次访问不会被编译器拆分、合并或缓存到寄存器，但它不是完整的锁，也不自动
让多个字段组成原子快照。状态转换仍在 `lifecycle_lock` 内完成；无锁读只用于快速
判断和避免明显的竞态。

### 11.4 wait queue：等待“条件成立”

`wait_queue_head_t job_wq` 用于 WAIT、poll 和 close。模式是：

```text
消费者：检查 completed FIFO 是否非空
不满足：睡眠等待 job_wq
生产者：把 job 放入 completed FIFO 后 wake_up_all(job_wq)
醒来后：重新检查条件
```

`wait_event_interruptible_timeout()` 可能因为信号、超时或唤醒返回；因此必须在循环中
重新检查 job 是否完成，不能把“被唤醒”直接等同于“目标 job 完成”。

### 11.5 completion：等待“一次事件”

ring 的 `irq_completion` 用来等一次 IRQ 提示，reset 的 `reset_done` 用来让非 owner
等待 reset owner 完成。

| 机制 | 更像什么 | 本项目例子 |
|---|---|---|
| wait queue | 条件变量，可反复等不同条件 | job completed、ring 有空位 |
| completion | 一次性信号量/事件 | 某次 IRQ、一次 reset 结束 |

项目的 ring 等待仍每轮读取 completed seqno，因为 completion 只说明“可能有进展”。
在再次等待前用 `reinit_completion()`；若担心事件丢失，必须由可查询的状态寄存器或
序号提供最终判定，这正是当前设计的原因。

### 11.6 workqueue：把 reset 移出 IRQ

错误 IRQ 中不能直接做 reset，因为 reset 会拿 mutex、终止 job、重配 MMIO queue，
都可能睡眠。项目使用：

```c
INIT_WORK(&gdev->reset_work, gpgpu_reset_workfn);
schedule_work(&gdev->reset_work);
```

`schedule_work()` 将任务放到内核工作队列线程中。remove/error path 使用
`cancel_work_sync()`，保证 work 不会在对象释放后继续访问 `gdev`。

## 12. command ring、seqno、FENCE 与异步 job

### 12.1 ring 的数学模型

ring 有 256 个槽位，`head_shadow` 与 `tail_shadow` 用单调递增计数器表示：

```text
数组下标 = counter & (entries - 1)
已使用槽位 = tail - head
空闲条件 = used + needed <= entries
```

`entries` 必须是 2 的幂，项目用 `BUILD_BUG_ON()` 在编译期强制检查。采用单调计数器
而不是只保存回绕后的下标，能区分 empty 和 full，也能简化跨越回绕的已用槽位计算。

### 12.2 为什么一个 DMA job 可能有多个 descriptor

用户缓冲区可能对应多个 DMA SG 段，所以一个 DMA job 是：

```text
DMA desc 0 -> DMA desc 1 -> ... -> DMA desc N -> FENCE
```

项目先扫描并合并相邻 DMA 地址，再计算 `needed`，然后一次性等到 ring 有足够空间。
这样不会出现“前半个 job 已写入 ring，后半个没空间”的半提交状态。

这是驱动设计的一个亮点：**先预留完整资源，再发布整笔事务。** 真实队列驱动中，
命令批次、doorbell 和 fence 也通常要按事务边界设计。

### 12.3 seqno 与 FENCE

每个 descriptor 都有单调递增 `seqno`。job 保存：

```text
first_seqno     第一条 descriptor 的序号
terminal_seqno  表示整个 job 完成边界的序号
```

DMA job 的 `terminal_seqno` 是最后 FENCE 的序号；COMPUTE job 当前一条 descriptor
本身就是终态边界。完成路径读取 device `completed_seqno`，凡是：

```text
job->terminal_seqno <= completed_seqno
```

的 job 都完成。

这个模型能自然处理一次 IRQ 完成多个 job，也能在 IRQ 合并时保证顺序正确。它比“中断
来了就认为最新 job 完成”可靠得多。

### 12.4 WAIT、poll、REAP 为什么拆开

| 接口 | 含义 | 是否销毁 job |
|---|---|---|
| `WAIT` | 查询指定 job 是否终态 | 否 |
| `poll/epoll` | 有任一完成 job 时可读 | 否 |
| `REAP` | 按 file 的 completed FIFO 取一个结果 | 是 |

拆开后，用户可以先 `poll()`，再选择 `WAIT(job_id)` 或连续 `REAP`；close 则能把所有
已完成 job 统一 REAP。真实 GPU 中类似概念常以 fence、eventfd、sync_file 或 DRM
timeline 的形式出现。

## 13. reset、remove 与错误恢复

### 13.1 状态机

```text
PROBING -> ONLINE -> RESETTING -> ONLINE
                     |             
                     v
                    DEAD

ONLINE -> REMOVING -> DEAD
```

`gpgpu_begin_reset()` 只允许一个调用者从 ONLINE 进入 RESETTING；第一个调用者是
reset owner，后续调用者等待 `reset_done`。这避免多个 error IRQ 或多个 ioctl RESET
同时重置同一条 ring。

### 13.2 reset 的顺序

```text
拿 submit_lock，阻止新提交
  -> 屏蔽设备 IRQ
  -> abort 所有 pending job，并唤醒用户
  -> 重置并重新编程 queue
  -> 增加 reset generation，回到 ONLINE 或 DEAD
  -> complete_all(reset_done)
```

pending job 不能直接 `kfree`，必须先走 `gpgpu_job_release_resources()`，归还 DMA map、
SG、用户页 pin 和 BO 引用。这样即使设备错误或用户进程被杀，也不会把页面 pin 或
IOMMU 映射遗留在系统中。

### 13.3 remove 的顺序为什么不同于普通释放

设备 remove 时，硬件随时可能不再可靠，因此先后关系是：

```text
state = REMOVING，阻止新 open/submit
  -> misc_deregister，移除 /dev 新入口
  -> 删除 debugfs
  -> cancel_work_sync，停止 reset worker
  -> abort pending job
  -> 关闭设备 IRQ，free IRQ vectors
  -> 停止 queue，释放 coherent ring
  -> pci_clear_master
  -> 放掉设备初始引用
```

很多驱动 bug 都来自“先释放 ring，后来才同步 IRQ/workqueue”。任何晚到的中断或 work
一旦访问已释放内存，就是 use-after-free。

## 14. debugfs、tracepoint 与可观测性

### 14.1 debugfs：不稳定但很适合调试

项目创建只读目录：

```text
/sys/kernel/debug/gpgpu0/
  ring
  jobs
  bos
  stats
  last_error
```

它们通过 `seq_file` 输出快照。`single_open + seq_read + seq_lseek + single_release`
是单页或简单内容 debugfs 文件的典型组合。

debugfs 不应该承担稳定 ABI：发行版可能不挂载、权限/格式可变、生产系统可能关闭。
因此项目把它定位为只读观察窗，测试和正式 UAPI 不依赖写 debugfs 改变设备状态。

### 14.2 tracepoint：记录时间线而不是只看最终计数

`gpgpu_trace.h` 定义：

```text
gpgpu_submit
gpgpu_complete
gpgpu_dma_map
gpgpu_reset
```

tracepoint 的优势是可由 ftrace、perf、trace-cmd 等工具按时间顺序抓取，通常比散落的
`pr_debug()` 更低侵入、更容易过滤。项目把它放在提交、完成、DMA map、reset 的边界，
不把 trace 当成控制逻辑的一部分。

常用 guest 命令：

```sh
# 挂载 debugfs；若系统已自动挂载，这条命令会失败，可忽略。
mount -t debugfs none /sys/kernel/debug

# 读取驱动内部统计快照。
cat /sys/kernel/debug/gpgpu0/stats

# 启用本驱动 tracepoint。
echo 1 > /sys/kernel/debug/tracing/events/gpgpu/enable

# 运行一个 DMA/COMPUTE 测试后查看事件时间线。
cat /sys/kernel/debug/tracing/trace
```

## 15. 本项目未使用但真实驱动常见的 API

下面这些不是“当前代码缺失”，而是根据规模、硬件能力或生态需求才需要引入。

| API/子系统 | 典型场景 | 与当前项目的关系 |
|---|---|---|
| DRM/GEM | 图形显示、render node、标准 BO 生命周期 | 当前用 miscdevice + 自定义 BO，教学更直接 |
| `dma_buf_export/import` | 跨进程、跨设备共享 buffer | 当前 BO 严格 file 私有，尚不共享 |
| `dma_fence` / `sync_file` | GPU/NPU/V4L2 间同步 | 当前用私有 seqno + WAIT/REAP |
| IOMMU/SVA/HMM | 共享虚拟地址、大规模用户内存、页错误恢复 | 当前使用短期 pin + SG DMA |
| `dma_pool_create` | 很多小而固定对齐的 DMA 描述符 | 当前只有一块固定 coherent ring |
| `devm_kzalloc` | 仅随设备存在的对象 | 当前 gdev 要跨 remove/fd 生命周期，不能直接替代 |
| `spinlock_t` | 硬 IRQ、softirq、极短不可睡眠临界区 | 当前顶半部只用 atomic，复杂操作放线程化 IRQ |
| `hrtimer` / delayed work | 微秒级 timeout、延迟重试 | 当前 timeout 用 jiffies + wait queue 足够 |
| runtime PM | 空闲时挂起 PCIe/GPU 节能 | QEMU 教学设备尚无电源状态机 |
| PCIe AER | 真实 PCIe 链路/事务错误恢复 | 当前用设备级 error IRQ 模拟错误 |
| `regmap` | 大量寄存器、缓存和访问策略统一 | 当前 BAR0 寄存器少且时序显式，直接 `readl/writel` 更清楚 |
| `request_firmware` | 加载 GPU firmware/microcode | QEMU 内置 RV32 后端，无外部固件 |
| NAPI | 高吞吐网络收包的预算轮询 | 不适合当前低频命令完成路径 |

尤其需要区分 `dma_buf` 和本项目 BO：

```text
当前 BO：每个 file 私有 capability，不能跨进程直接共享
DMA-BUF：导出为文件描述符，可通过 Unix socket 传递给其他进程/设备
```

真实 GPU 驱动若要与显示、视频编解码、AI 加速器互操作，DMA-BUF 往往是关键接口；
但它会带来 attachment、scatter-gather、cache 同步、fence 和权限管理等更复杂问题。

## 16. 推荐源码阅读顺序与动手实验

### 16.1 第一次阅读：先建立边界

1. [`include/uapi/linux/gpgpu.h`](../../../gpgpu-kmd/include/uapi/linux/gpgpu.h)：用户能调用什么。
2. [`gpgpu_drv.h`](../../../gpgpu-kmd/gpgpu_drv.h)：核心对象有哪些字段。
3. [`gpgpu_drv.c`](../../../gpgpu-kmd/gpgpu_drv.c)：probe、open、ioctl、release、remove。
4. [`gpgpu_hw.h`](../../../gpgpu-kmd/gpgpu_hw.h)：BAR 和 descriptor 的硬件 ABI。

### 16.2 第二次阅读：顺着一条 H2D DMA 走

```text
gpgpu_ioctl(GPGPU_IOCTL_MEMCPY)
  -> gpgpu_dma_submit()
  -> gpgpu_queue_submit_dma_job()
  -> gpgpu_irq_top()/gpgpu_irq_thread()
  -> gpgpu_job_complete()
  -> gpgpu_job_wait()/gpgpu_job_reap()
```

阅读时每一步问自己：

```text
当前 job 谁持有？
用户页是否已 pin？
SG 是否已 map？
descriptor 是否已发布？
完成后谁负责 unmap/unpin？
```

### 16.3 第三次阅读：看 BO 和 `mmap`

```text
gpgpu_bo_create()
  -> gen_pool 分配 VRAM offset
  -> IDA 分配 handle/token
  -> XArray 建立 capability
  -> gpgpu_bo_mmap()
  -> remap_pfn_range()
  -> VMA open/close 引用计数
```

### 16.4 可直接运行的观察实验

```sh
# 1. 加载驱动后确认 PCI 绑定、Bus Master 与 MSI-X。
lspci -k -vv -s 00:04.0

# 2. 观察三条 MSI-X 的名字和中断计数。
cat /proc/interrupts | grep gpgpu

# 3. 观察 ring、job、BO 与累计统计。
cat /sys/kernel/debug/gpgpu0/ring
cat /sys/kernel/debug/gpgpu0/jobs
cat /sys/kernel/debug/gpgpu0/bos
cat /sys/kernel/debug/gpgpu0/stats

# 4. 运行 DMA/COMPUTE 回归，再次读取统计，比较 doorbell、descriptor、interrupts。
/gpgpu-2b-test
/gpgpu-smoke
cat /sys/kernel/debug/gpgpu0/stats
```

## 17. 常见错误清单

| 错误做法 | 为什么错 | 当前项目如何避免 |
|---|---|---|
| 把用户虚拟地址直接写入 descriptor | 设备无法理解进程页表 | pin 页 + SG + DMA map |
| 把 CPU 物理地址当 DMA 地址 | IOMMU/bounce 场景会错误 | 只用 `dma_addr_t` 和 `sg_dma_address()` |
| 只分配 coherent ring，不做 `dma_wmb()` | doorbell 可先于 descriptor 被设备观察到 | 发布前 `dma_wmb()` |
| 在硬中断里拿 mutex 或等待 | 中断上下文不能睡眠 | 顶半部 ACK，线程化下半部处理 |
| 用 IRQ 次数判断完成 | IRQ 会合并、丢失或早到 | 用 completed seqno 作为事实来源 |
| BO_DESTROY 后立刻释放 VRAM | VMA/job 可能仍在用 BO | kref 延迟释放 |
| close(fd) 就直接 free 所有 job | 硬件可能仍 DMA 到用户页 | 等待、必要时 reset，再释放资源 |
| 先 free ring 再关中断 | 晚到 IRQ 可能访问已释放对象 | 先屏蔽/sync IRQ，再释放 ring |
| `mmap` offset 当物理页号 | 用户可映射任意资源 | token -> XArray -> 当前 file 私有 BO |
| 把 debugfs 当稳定 ABI | debugfs 可缺失且格式可变 | 正常功能只依赖 ioctl，debugfs 只读观测 |

## 结语

这个 KMD 的核心不是某一个 API，而是三条工程原则：

```text
对象要有清晰的所有权和终态释放路径。
硬件命令要先准备完整，再用 doorbell 一次性发布。
中断只负责通知，设备状态和 seqno 才决定事实。
```

把 PCI、DMA、BO、ring 和 IRQ 放在同一张生命周期图里理解，你就能自然推导出大部分
API 为什么出现在这里，也能更容易阅读真实 GPU、NPU、NVMe 或高性能网卡驱动。

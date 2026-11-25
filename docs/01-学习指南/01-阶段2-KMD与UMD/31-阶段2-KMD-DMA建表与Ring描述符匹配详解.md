# 阶段 2 KMD DMA 建表与 Ring 描述符匹配详解

阶段 2 的 [`gpgpu_dma.c`](../../../gpgpu-kmd/gpgpu_dma.c) 和 [`gpgpu_queue.c`](../../../gpgpu-kmd/gpgpu_queue.c) 共同完成一笔 DMA：前者把用户页变成设备可访问的 DMA 段，后者把这些段写成 ring 里的 64 字节描述符。读这两个文件最容易卡住的两个问题是：

1. `pin_user_pages_fast()`、`sg_alloc_table_from_pages()`、`dma_map_sgtable()` 到底各做了什么？
2. Linux 的 SG 段和 ring 里的 DMA 描述符是什么关系？一页一条，还是一段一条？

这篇文档只回答这两个问题。地址空间、BAR 和 BO 分配的基础见 [30 第 6.1 节](30-阶段2-KMD内存与DMA地址详解.md#61-两层地址取命令-vs-搬数据)。

- [1. 两个文件的分工](#1-两个文件的分工)
- [2. 先分清几种地址和两种描述符](#2-先分清几种地址和两种描述符)
- [3. gpgpu_dma.c：用户页怎样变成 DMA 段](#3-gpgpu_dmac用户页怎样变成-dma-段)
  - [3.1 入口和参数校验](#31-入口和参数校验)
  - [3.2 计算需要 pin 的页范围](#32-计算需要-pin-的页范围)
  - [3.3 pin 用户页](#33-pin-用户页)
  - [3.4 组 CPU 侧 SG 表](#34-组-cpu-侧-sg-表)
  - [3.5 dma_map_sgtable 得到 DMA 段](#35-dma_map_sgtable-得到-dma-段)
  - [3.6 登记 job 并交给 ring 层](#36-登记-job-并交给-ring-层)
  - [3.7 失败回滚与释放顺序](#37-失败回滚与释放顺序)
  - [3.8 SG 与 DMA API 速查](#38-sg-与-dma-api-速查)
- [4. gpgpu_queue.c：ring 和 64 字节描述符](#4-gpgpu_queuecring-和-64-字节描述符)
  - [4.1 coherent ring 的分配](#41-coherent-ring-的分配)
  - [4.2 队列寄存器编程](#42-队列寄存器编程)
  - [4.3 槽位、HEAD/TAIL 和 seqno](#43-槽位headtail-和-seqno)
  - [4.4 描述符布局](#44-描述符布局)
- [5. 核心：DMA SG 怎样变成 ring 描述符](#5-核心dma-sg-怎样变成-ring-描述符)
  - [5.1 两遍扫描](#51-两遍扫描)
  - [5.2 一个具体例子](#52-一个具体例子)
  - [5.3 匹配的本质](#53-匹配的本质)
  - [5.4 为什么要先计数再写](#54-为什么要先计数再写)
  - [5.5 五个“数量”不要混](#55-五个数量不要混)
- [6. seqno、FENCE 和完成回收](#6-seqnofence-和完成回收)
  - [6.1 描述符序号](#61-描述符序号)
  - [6.2 FENCE 作为终结边界](#62-fence-作为终结边界)
  - [6.3 completed_seqno 的高低高读法](#63-completed_seqno-的高低高读法)
  - [6.4 从 IRQ 到 WAIT/REAP](#64-从-irq-到-waitreap)
- [7. COMPUTE 路径有什么不同](#7-compute-路径有什么不同)
- [8. 可见性与生命周期](#8-可见性与生命周期)
  - [8.1 写描述符、屏障、doorbell](#81-写描述符屏障doorbell)
  - [8.2 资源释放顺序](#82-资源释放顺序)
  - [8.3 一张生命周期表](#83-一张生命周期表)
- [9. 常见问题](#9-常见问题)
- [10. 一页速查](#10-一页速查)
- [11. 相关文档与源码](#11-相关文档与源码)

## 1. 两个文件的分工

| 文件 | 层次 | 关键函数 | 负责什么 |
| --- | --- | --- | --- |
| `gpgpu_dma.c` | job 层 | `gpgpu_dma_submit()`、`gpgpu_compute_submit()`、`gpgpu_job_complete()`、`gpgpu_job_wait()`、`gpgpu_job_reap()` | 用户页 pin、SG 表、DMA 映射、job 生命周期、完成与回收 |
| `gpgpu_queue.c` | ring 层 | `gpgpu_queue_init()`、`gpgpu_queue_submit_dma_job()`、`gpgpu_queue_submit_compute_job()` | coherent ring、64 字节描述符、doorbell、seqno、队列进度 |

一句话：

> `gpgpu_dma.c` 把用户页变成设备能 DMA 的段；`gpgpu_queue.c` 把这些段写成 ring 里的设备命令。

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
    subgraph User["用户态"]
        U["source / result 缓冲区"]
    end
    subgraph Job["gpgpu_dma.c · job 层"]
        P["pin_user_pages_fast()<br/>page[]"]
        S["sg_alloc_table_from_pages()<br/>CPU 侧 SG"]
        M["dma_map_sgtable()<br/>DMA 侧 SG"]
        R["gpgpu_job_register()<br/>job_id → xarray"]
    end
    subgraph Ring["gpgpu_queue.c · ring 层"]
        C["两遍扫描<br/>合并相邻 DMA 段"]
        D["写 N 条 DMA + 1 条 FENCE"]
        W["dma_wmb() + BAR4 doorbell"]
    end
    U --> P --> S --> M --> R --> C --> D --> W
    W --> HW["QEMU GPGPU<br/>PCI DMA 或 RV32 执行"]
    HW -->|MSI-X| IRQ["gpgpu_irq.c<br/>queue_handle_irq()<br/>job_complete()"]
    IRQ --> REL["release_resources()<br/>unmap → free SG → unpin → put BO"]
```

## 2. 先分清几种地址和两种描述符

读这两个文件最容易混的是：**Linux 的 SG 描述符** 和 **ring 里的设备描述符** 不是同一个东西。

| 层 | 数据结构 | 地址字段 | 谁使用 |
| --- | --- | --- | --- |
| 用户缓冲区 | 用户虚拟地址 | `user_ptr` | 应用 |
| 固定后的页 | `struct page *pages[]` | page 指针 | 内核 |
| CPU 侧 SG | `sg_table.sgl` / `orig_nents` | `sg_page()` + offset/len | DMA API 之前 |
| DMA 侧 SG | `sg_table.nents` | `sg_dma_address()` / `sg_dma_len()` | 设备 DMA |
| ring 描述符 | `struct gpgpu_command_desc` | payload 里的 SRC/DST + space | 设备取指执行 |

对应代码：

- `struct scatterlist` 是 Linux DMA API 的段描述，**不会直接进 ring**；
- `struct gpgpu_command_desc` 才是 ring 里的 64 字节设备命令，见 [gpgpu_hw.h:162](../../../gpgpu-kmd/gpgpu_hw.h#L162)；
- `gpgpu_queue_submit_dma_job()` 是两者之间的桥。

前面几层的地址怎么产生，见 [30 第 6.1 节](30-阶段2-KMD内存与DMA地址详解.md#61-两层地址取命令-vs-搬数据)。这篇只跟最后一步：**DMA 段怎样变成 ring 描述符**。

## 3. gpgpu_dma.c：用户页怎样变成 DMA 段

入口是 [gpgpu_dma.c:102](../../../gpgpu-kmd/gpgpu_dma.c#L102) 的 `gpgpu_dma_submit()`。

### 3.1 入口和参数校验

```c
if ((direction != GPGPU_MEMCPY_H2D && direction != GPGPU_MEMCPY_D2H) ||
    !bytes || !access_ok(ptr, bytes) ||
    check_add_overflow(bo_offset, bytes, &end))
        return -EINVAL;

bo = gpgpu_bo_lookup(gfile, handle);
if (!bo)
        return -ENOENT;
if (end > bo->size)
        return -EINVAL;
```

这里做四件事：

1. 只接受 H2D 和 D2H；
2. `access_ok()` 粗查用户地址范围；
3. `check_add_overflow()` 防止 `bo_offset + bytes` 溢出；
4. `gpgpu_bo_lookup()` 拿到 BO 引用，保证 DMA 期间这段 VRAM 不会被 `gen_pool` 重新分配。

`bo` 的引用会存到 `job->bo`，一直活到 job 完成后的 `gpgpu_bo_put()`。

### 3.2 计算需要 pin 的页范围

用户缓冲区不一定页对齐。例如 `user_ptr` 在页内偏移 100 处，长度 20480：

```c
page_offset = offset_in_page(user_ptr);          // 100
span = bytes + page_offset;                      // 20580
job->npages = DIV_ROUND_UP_ULL(span, PAGE_SIZE); // 6 页
```

`npages` 是“覆盖首尾不对齐后实际要 pin 的整页数”，不是 DMA 段数：

```text
user_ptr
  │ 100 字节
  ▼
┌──────────┬──────────┬──────────┬──────────┬──────────┬──────────┐
│  page 0  │  page 1  │  page 2  │  page 3  │  page 4  │  page 5  │
│ 只用 3996│  4096    │  4096    │  4096    │  4096    │  只用 100│
└──────────┴──────────┴──────────┴──────────┴──────────┴──────────┘
```

第一页从 `page_offset` 开始，最后一页只取剩余字节。`bytes` 是用户可见的数据长度，不包括首尾对齐填充。

### 3.3 pin 用户页

```c
page_start = (unsigned long)user_ptr & PAGE_MASK;
pinned = pin_user_pages_fast(page_start, job->npages,
                             job->dirty ? FOLL_WRITE : 0,
                             job->pages);
```

- H2D 是设备读用户页，不需要 `FOLL_WRITE`；
- D2H 是设备写用户页，必须 `FOLL_WRITE`，否则可能写进只读页，或没有正确触发 COW；
- pin 的目的：阶段 2 没有 HMM/缺页回放，设备 DMA 期间这些页必须固定在内存里，不能被回收或迁移。

```text
H2D: 设备读用户页  → pin 不加 FOLL_WRITE → 完成后普通 unpin
D2H: 设备写用户页  → pin 加 FOLL_WRITE   → 完成后 unpin_user_pages_dirty_lock()
```

如果只 pin 到一部分，代码会把已 pin 的页先 unpin，再返回错误：

```c
if (pinned != job->npages) {
        ret = pinned < 0 ? pinned : -EFAULT;
        if (pinned > 0)
                unpin_user_pages(job->pages, pinned);
        kvfree(job->pages);
        job->pages = NULL;
        goto out_free_job;
}
```

### 3.4 组 CPU 侧 SG 表

```c
ret = sg_alloc_table_from_pages(&job->sgt, job->pages, job->npages,
                                page_offset, bytes, GFP_KERNEL);
```

这一步把 `page[]` 变成 `scatterlist`：

- 第一页从 `page_offset` 开始，长度是 `PAGE_SIZE - page_offset`；
- 最后一页只取 `bytes` 剩下的部分；
- 物理地址连续的页会被合并成一个 SG 节点（`sg_alloc_table_from_pages()` 内部会 squash 连续页）。

以上面的例子为例，6 页对应的 CPU 侧 SG 可能是：

```text
SG 项 1: page 0, offset 100, len 3996
SG 项 2: page 1, offset 0,   len 4096
SG 项 3: page 2, offset 0,   len 4096
SG 项 4: page 3, offset 0,   len 4096
SG 项 5: page 4, offset 0,   len 4096
SG 项 6: page 5, offset 0,   len 100
```

如果这些页物理连续，`sg_alloc_table_from_pages()` 可能把它们合并成更少的 SG 节点；如果物理不连续，就保持多项。此时 SG 里存的是 **page 指针**，还不是设备能用的 DMA 地址。

### 3.5 dma_map_sgtable 得到 DMA 段

```c
ret = dma_map_sgtable(&job->gdev->pdev->dev, &job->sgt,
                      job->direction, 0);
```

这一步才把 CPU 侧 SG 变成 **DMA 侧 SG**：

- `sg_dma_address(sg)`：设备能用的 DMA 地址（可能是 IOMMU IOVA，也可能是物理地址）；
- `sg_dma_len(sg)`：该段的 DMA 长度；
- `sgt.nents`：映射后的 DMA 段数，可能比 `orig_nents` 少，因为 IOMMU/DMA API 可能合并相邻段。

方向：

| 操作 | `direction` | pin 标志 | 完成后 |
| --- | --- | --- | --- |
| H2D | `DMA_TO_DEVICE` | 不加 `FOLL_WRITE` | 普通 unpin |
| D2H | `DMA_FROM_DEVICE` | 加 `FOLL_WRITE` | `unpin_user_pages_dirty_lock(..., true)` 标脏 |

为什么不能直接用用户虚拟地址或 `page_to_phys()`：

- 用户虚拟地址只有当前进程的 CPU 页表能解释，设备没有页表；
- 设备需要的是 DMA 地址，经过 IOMMU 时还要建立 IOVA 映射；
- `dma_map_sgtable()` 还会按方向处理 CPU 缓存所有权。

映射完成后，遍历必须用 DMA 视图：

```c
for_each_sgtable_dma_sg(&job->sgt, sg, i) {
        dma_addr_t dma = sg_dma_address(sg);
        u32 length = sg_dma_len(sg);
        ...
}
```

不要用 `for_each_sgtable_sg()` 去取设备地址：前者遍历 `nents` 和 `sg_dma_address`，后者遍历 `orig_nents` 和 `sg_page`。

### 3.6 登记 job 并交给 ring 层

```c
ret = gpgpu_job_register(job);          // job_id → gfile->jobs
if (ret)
        goto out_free_job;

ret = gpgpu_queue_submit_dma_job(job);  // 写描述符 + doorbell
```

必须先登记再敲门铃，否则设备极快完成时，IRQ 路径在 `gfile->jobs` 里找不到这个 job。

`gpgpu_job_register()` 在 [gpgpu_dma.c:73](../../../gpgpu-kmd/gpgpu_dma.c#L73)：

```c
mutex_lock(&gfile->object_lock);
id = ida_alloc_min(&gfile->job_ids, 1, GFP_KERNEL);
job->job_id = id;
ret = xa_err(xa_store(&gfile->jobs, id, job, GFP_KERNEL));
mutex_unlock(&gfile->object_lock);
```

job ID 只在当前 `gpgpu_file` 内有效，不能跨进程查询。

### 3.7 失败回滚与释放顺序

`gpgpu_job_release_resources()` 在 [gpgpu_dma.c:22](../../../gpgpu-kmd/gpgpu_dma.c#L22)，清理顺序和申请顺序严格相反：

```text
dma_unmap_sgtable()        撤销设备 DMA 映射
    → sg_free_table()      释放 SG 表
        → unpin_user_pages[_dirty_lock]()   解除用户页固定
            → kvfree(pages)                 释放页指针数组
                → gpgpu_bo_put()            归还 BO 引用
```

原因：

- 必须先 `unmap`，DMA API 才不会继续访问 SG；
- 必须先 `sg_free_table`，才能释放 SG 节点；
- 设备已经完成（或 reset 已停止设备），才能 `unpin` 用户页；
- BO 引用最后归还，保证整个 DMA 期间 `bo->offset` 对应的 VRAM 不会被重新分配。

`job->mapped`、`job->sgt_ready`、`job->pages` 这些标志让这个函数可以处理“建表建到一半失败”的情况，并且可以重复调用。

失败阶梯：

| 失败点 | 已取得的资源 | 回滚动作 |
| --- | --- | --- |
| `pin_user_pages_fast()` 只 pin 到一部分 | 部分页被 pin | 先 unpin 已 pin 的页，再释放 `pages` |
| `sg_alloc_table_from_pages()` 失败 | 页已 pin | `release_resources()` 看到 `pages`，unpin |
| `dma_map_sgtable()` 失败 | 页已 pin，SG 已建 | `release_resources()` 看到 `sgt_ready`，free SG，再 unpin |
| `gpgpu_job_register()` 失败 | 页、SG、DMA 映射都已建立 | `release_resources()` 全部反向释放 |
| `gpgpu_queue_submit_dma_job()` 失败 | job 已登记 | 先从 xarray/IDA 删除 job ID，再 `release_resources()` |

### 3.8 SG 与 DMA API 速查

前面几节用到的 API 集中列在这里。先记三个词：

- **page**：一个物理页；
- **scatterlist**：一条“从某个 page 的某个偏移开始，搬 N 字节”的记录；
- **sg_table**：这些记录的清单。

SG 就是 **scatter-gather**：把物理上不连续的一堆页，描述成逻辑上连续的一段缓冲区。

**建表相关**

| API | 作用 | 关键点 |
| --- | --- | --- |
| `kvmalloc_array(n, size, gfp)` | 分配 `struct page *` 数组 | 先尝试 `kmalloc`，失败再退回 `vmalloc`；用 `kvfree()` 释放 |
| `pin_user_pages_fast(start, nr_pages, flags, pages)` | 钉住用户页，填 `pages[]` | 从页首开始；D2H 加 `FOLL_WRITE`；返回值可能小于 `nr_pages` |
| `sg_alloc_table_from_pages(&sgt, pages, n_pages, offset, size, gfp)` | 按页数组**分配并填好** SG 表 | `offset` 是第一页页内偏移；`size` 是有效字节数；物理连续页可能被合并 |
| `sg_alloc_table_from_pages_segment(..., max_segment, gfp)` | 同上，但限制每个 SG 项的最大长度 | `sg_alloc_table_from_pages()` 内部就是传 `max_segment = UINT_MAX` |
| `sg_alloc_table(&sgt, nents, gfp)` | 只分配一张**空** SG 表 | 还要自己用 `sg_set_page()` 填每一项 |
| `sg_init_table(sgl, nents)` | 初始化调用者自己提供的 SG 数组 | 不分配内存；不要对它调用 `sg_free_table()` |
| `sg_set_page(sg, page, len, offset)` | 手动填一项 | 从 `page` 的 `offset` 开始，长度 `len` |
| `sg_free_table(&sgt)` | 释放 `sg_alloc_table*()` 分配的表 | 必须在 `dma_unmap_sgtable()` 之后调用 |
| `unpin_user_pages()` / `unpin_user_pages_dirty_lock()` | 解除页固定 | D2H 用 `_dirty_lock` 标脏；必须在 DMA 完成后调用 |

**映射和遍历**

| API | 作用 | 关键点 |
| --- | --- | --- |
| `dma_map_sgtable(dev, &sgt, dir, attrs)` | 把 CPU 侧 SG 映射成设备 DMA 段 | 成功返回 0；填 `sg_dma_address()`、`sg_dma_len()` 和 `sgt->nents` |
| `sg_dma_address(sg)` | 取这一段的 DMA 地址 | **映射之后才有效** |
| `sg_dma_len(sg)` | 取这一段的 DMA 长度 | **映射之后才有效** |
| `for_each_sgtable_sg(&sgt, sg, i)` | 按 CPU 视角遍历 | 用 `orig_nents`；配 `sg_page()` / `sg_phys()` |
| `for_each_sgtable_dma_sg(&sgt, sg, i)` | 按 DMA 视角遍历 | 用 `nents`；配 `sg_dma_address()` / `sg_dma_len()` |
| `dma_unmap_sgtable(dev, &sgt, dir, attrs)` | 撤销 DMA 映射 | 用 `orig_nents` 撤销；把所有权还给 CPU |
| `sg_page(sg)` / `sg_phys(sg)` | CPU 视角的页指针 / 物理地址 | 不要直接给设备用 |
| `dma_map_sg` / `dma_unmap_sg` | 老 API | `dma_map_sgtable()` 是它的封装，返回 0/负而不是 nents |

**`sg_table` 和 `scatterlist` 的关键字段**

| 字段 | 含义 |
| --- | --- |
| `sgt->sgl` | 第一条 `scatterlist` |
| `sgt->orig_nents` | CPU 视角的项数，建表时确定 |
| `sgt->nents` | DMA 映射后的段数，`dma_map_sgtable()` 设置，可能更少 |
| `sg->offset` / `sg->length` | 页内偏移和本段长度（CPU 视角） |
| `sg_dma_address(sg)` / `sg_dma_len(sg)` | DMA 地址和长度（设备视角） |

一条完整的建表链：

```c
/* 1. 分配 page 指针数组 */
job->pages = kvmalloc_array(job->npages, sizeof(*job->pages), GFP_KERNEL);

/* 2. 用户页 → page[] */
pin_user_pages_fast(page_start, job->npages, flags, job->pages);

/* 3. page[] → CPU 侧 SG 表 */
sg_alloc_table_from_pages(&job->sgt, job->pages, job->npages,
                          page_offset, bytes, GFP_KERNEL);

/* 4. CPU SG → 设备 DMA 段 */
dma_map_sgtable(dev, &job->sgt, direction, 0);

/* 5. 按 DMA 视角遍历 */
for_each_sgtable_dma_sg(&job->sgt, sg, i) {
        dma_addr_t dma = sg_dma_address(sg);
        u32 len = sg_dma_len(sg);
}

/* 6. 反向释放 */
dma_unmap_sgtable(dev, &job->sgt, direction, 0);
sg_free_table(&job->sgt);
/* H2D 用 unpin_user_pages()；D2H 用 unpin_user_pages_dirty_lock(..., true) */
unpin_user_pages(job->pages, job->npages);
kvfree(job->pages);
```

`orig_nents` 和 `nents` 的区别（假设三页物理不连续）：

```text
pages[]:   [page0]   [page1]   [page2]
              │
              ▼
sg_table:
  sgl ──> [sg0: page0, off=3, len=4093]
          [sg1: page1, off=0, len=4096]
          [sg2: page2, off=0, len=3]
  orig_nents = 3

dma_map_sgtable()
              │
              ▼
  nents = 2
  sg0: dma=A, len=4093
  sg1: dma=B, len=4099   ← 后两段被 IOMMU 合并
```

注意：`orig_nents` 是 CPU 视角的行数，`nents` 是设备视角的段数。IOMMU 可能合并相邻段，所以两者不一定相等。

三个最容易混的点：

1. **`sg_alloc_table_from_pages()` 之前要有 `pages[]`**：它不会帮你 pin 用户页，要先 `pin_user_pages_fast()`。
2. **`sg_dma_address()` 只能在 `dma_map_sgtable()` 之后用**：映射之前它没有意义。
3. **`for_each_sgtable_sg()` 和 `for_each_sgtable_dma_sg()` 不一样**：前者遍历 CPU 视角的 `orig_nents`，用 `sg_page()`；后者遍历 DMA 视角的 `nents`，用 `sg_dma_address()`。项目里的 `gpgpu_queue_submit_dma_job()` 用的是后者，见 [gpgpu_queue.c:387](../../../gpgpu-kmd/gpgpu_queue.c#L387)。

对应项目代码：[`kvmalloc_array()`](../../../gpgpu-kmd/gpgpu_dma.c#L151) · [pin 用户页](../../../gpgpu-kmd/gpgpu_dma.c#L160) · [SG 建表](../../../gpgpu-kmd/gpgpu_dma.c#L171) · [DMA 映射](../../../gpgpu-kmd/gpgpu_dma.c#L177) · [遍历 DMA 段](../../../gpgpu-kmd/gpgpu_queue.c#L387) · [unmap](../../../gpgpu-kmd/gpgpu_dma.c#L27) · [sg_free_table](../../../gpgpu-kmd/gpgpu_dma.c#L31) · [unpin](../../../gpgpu-kmd/gpgpu_dma.c#L37)。

## 4. gpgpu_queue.c：ring 和 64 字节描述符

### 4.1 coherent ring 的分配

[gpgpu_queue.c:95](../../../gpgpu-kmd/gpgpu_queue.c#L95)：

```c
size_t bytes = sizeof(*ring->cpu) * GPGPU_QUEUE_ENTRIES; // 64 * 256 = 16 KiB

ring->cpu = dma_alloc_coherent(&gdev->pdev->dev, bytes,
                               &ring->dma, DMA_BIDIRECTIONAL);
```

`dma_alloc_coherent()` 同时返回：

- `ring->cpu`：CPU 虚拟地址，内核往这里写描述符；
- `ring->dma`：设备 DMA 地址，写到 BAR0 的 `QUEUE_BASE_LO/HI`。

这块内存是 **CPU 和设备共享的一致性内存**：CPU 写、设备读，不需要每次 `dma_sync_single_for_device()`。ring 只有 16 KiB，长期存在，适合 coherent 分配。

```text
ring->cpu ──┐
            ├── 同一块 16 KiB 物理内存
ring->dma ──┘
```

详细地址关系见 [30 第 3 节](30-阶段2-KMD内存与DMA地址详解.md#3-ring-本体16-kib-的-coherent-缓冲区)。

### 4.2 队列寄存器编程

[gpgpu_queue.c:57](../../../gpgpu-kmd/gpgpu_queue.c#L57) 的顺序就是设备 ABI 的“建队事务”：

```text
QUEUE_CTRL = RESET
QUEUE_CONTEXT = 0
QUEUE_BASE_LO/HI = ring->dma
QUEUE_SIZE = 256
QUEUE_TIMEOUT = 10000 ms
QUEUE_ERROR = ~0        // 清错误
IRQ_ACK = ALL           // 清中断
GLOBAL_CTRL = ENABLE
IRQ_ENABLE = ALL
QUEUE_CTRL = ENABLE
```

然后读 `QUEUE_STATUS`，如果 `ERROR` 位被置起就返回 `-EIO`。成功后：

```c
ring->head_shadow = 0;
ring->tail_shadow = 0;
ring->next_seqno = 1;
ring->completed_seqno = 0;
```

`QUEUE_BASE_LO/HI` 存的是 `ring->dma`，不是 `ring->cpu`。设备通过 PCI DMA 从 guest 系统 RAM 取描述符；`ring->cpu` 只是 CPU 侧的写入口。

### 4.3 槽位、HEAD/TAIL 和 seqno

```c
desc = &ring->cpu[ring->tail_shadow & ring->mask];
```

- `tail_shadow` 是单调递增的 u32 计数器，不回绕清零；
- `mask = entries - 1 = 255`；
- 数组下标用 `tail_shadow & 0xff`，所以第 256 条会回到 slot 0；
- 设备通过 `QUEUE_BASE + index * 64` 取描述符。

`head_shadow` 从设备 `QUEUE_HEAD` 读回，表示设备已经消费到哪个位置。`used = tail_shadow - head_shadow` 就是 ring 里占用的槽数。

```text
ring->cpu（16 KiB，256 × 64 B）
┌────────┬────────┬────────┬─────┬─────────┐
│ slot 0 │ slot 1 │ slot 2 │ ... │ slot 255│
└────────┴────────┴────────┴─────┴─────────┘
     ▲
     └── tail_shadow & 0xff
```

注意：**HEAD 和 completed_seqno 不是一回事**：

| 计数器 | 谁推进 | 含义 | 用途 |
| --- | --- | --- | --- |
| `head_shadow` | 设备写 `QUEUE_HEAD` | 设备已经取走描述符 | 判断 ring 槽位能否复用 |
| `completed_seqno` | 设备写完成序号 | 命令已经执行完 | 判断 job 资源能否释放 |
| `tail_shadow` | 驱动 | 驱动已发布的描述符数量 | 决定下一个写入槽位 |
| `next_seqno` | 驱动 | 下一条描述符的序号 | 写进 descriptor 头部 |

### 4.4 描述符布局

`struct gpgpu_command_desc` 是 `__packed`，编译期用 `BUILD_BUG_ON(sizeof(...) != 64)` 卡死，见 [gpgpu_hw.h:162](../../../gpgpu-kmd/gpgpu_hw.h#L162)。

```text
偏移    字段              类型
0x00    version           __le16
0x02    opcode            u8
0x03    flags             u8
0x04    size              __le16
0x06    reserved0         __le16
0x08    context_id        __le32
0x0c    reserved1         __le32
0x10    seqno             __le64
0x18    payload[40]
```

DMA 命令的 payload 偏移是 **相对 payload[0] 算的**：

```text
payload+0x00  SRC        u64
payload+0x08  DST        u64
payload+0x10  LENGTH     u32
payload+0x14  SRC_SPACE  u8   // 0=SYSTEM DMA，1=VRAM offset
payload+0x15  DST_SPACE  u8
```

如果从整个描述符起点找，要加 `0x18`。例如 SRC 在整个描述符的 `0x18`，DST 在 `0x20`。

H2D：

```text
SRC = system DMA 地址, SRC_SPACE = 0
DST = VRAM offset,     DST_SPACE = 1
```

D2H 反过来。

`gpgpu_queue_append_locked()` 每写一条描述符都会先 `memset()` 清零整个槽位，保证 `reserved` 和 payload 中未使用的字节为 0，然后填头部：

```c
desc->version = cpu_to_le16(GPGPU_ABI_MAJOR);
desc->opcode = opcode;
desc->size = cpu_to_le16(sizeof(*desc));
desc->seqno = cpu_to_le64(seqno);
```

多字节字段统一用 `put_unaligned_le*()` / `cpu_to_le*()` 按小端编码，保证跨架构生成正确字节。

## 5. 核心：DMA SG 怎样变成 ring 描述符

关键函数是 [gpgpu_queue.c:375](../../../gpgpu-kmd/gpgpu_queue.c#L375) 的 `gpgpu_queue_submit_dma_job()`。

它不是“一页一条描述符”，而是 **把相邻的 DMA 段合并，每一段连续 DMA 地址写一条 DMA 描述符**。

### 5.1 两遍扫描

**第一遍：只计数，不写 ring。**

```c
needed = 1;                     // 先给 FENCE 留一条
pending_dma = 0;
pending_len = 0;

for_each_sgtable_dma_sg(&job->sgt, sg, i) {
        dma_addr_t dma = sg_dma_address(sg);
        u32 length = sg_dma_len(sg);

        if (pending_len && pending_dma + pending_len == dma &&
            length <= U32_MAX - pending_len) {
                pending_len += length;   // 地址连续，合并
                continue;
        }
        if (pending_len)
                needed++;                // 上一段结束，算一条 DMA 描述符
        pending_dma = dma;
        pending_len = length;
}
if (pending_len)
        needed++;
```

`needed` 的构成：

```text
needed = 合并后的 DMA 描述符数 + 1 条 FENCE
```

**第二遍：用完全相同的合并规则，真正写 ring。**

```c
pending_dma = 0;
pending_len = 0;
job->first_seqno = ring->next_seqno;

for_each_sgtable_dma_sg(&job->sgt, sg, i) {
        ...
        if (合并条件) {
                pending_len += length;
                continue;
        }
        if (pending_len) {
                gpgpu_queue_append_dma_locked(gdev, pending_dma, vram,
                                              pending_len, h2d);
                vram += pending_len;   // VRAM 侧游标前进
        }
        pending_dma = dma;
        pending_len = length;
}
if (pending_len) {
        gpgpu_queue_append_dma_locked(gdev, pending_dma, vram, pending_len, h2d);
}
job->terminal_seqno = gpgpu_queue_append_locked(gdev, GPGPU_CMD_FENCE);
```

两遍扫描的合并逻辑必须完全一致，否则第一遍算出的 `needed` 会和第二遍实际写入的描述符数对不上，导致 ring 空间预留错误。

### 5.2 一个具体例子

假设用户缓冲区 20480 字节，起始页内偏移 100，共 pin 6 页。DMA 映射后：

```text
SG 项 1: DMA = P+100,   len = 3996
SG 项 2: DMA = P+4096,  len = 4096
SG 项 3: DMA = Q,       len = 4096
SG 项 4: DMA = Q+4096,  len = 4096
SG 项 5: DMA = Q+8192,  len = 4096
SG 项 6: DMA = Q+12288, len = 100
```

其中 P 和 Q 是两个不连续的 DMA 区间。

合并过程：

```text
P+100 + 3996 = P+4096  → 和项 2 连续，合并
合并后长度 8092         → 第一段 run: [P+100, 8092)

Q + 4096 = Q+4096      → 和项 4 连续，合并
Q+4096 + 4096 = Q+8192 → 和项 5 连续，合并
Q+8192 + 4096 = Q+12288→ 和项 6 连续，合并
合并后长度 12388        → 第二段 run: [Q, 12388)
```

最终：

```text
needed = 1 (FENCE) + 2 (DMA) = 3
```

写入 ring 的内容：

| 描述符 | opcode | SRC | DST | LENGTH | SRC_SPACE | DST_SPACE |
| --- | --- | --- | --- | ---: | ---: | ---: |
| 1 | DMA | P+100 | vram+0 | 8092 | 0 | 1 |
| 2 | DMA | Q | vram+8092 | 12388 | 0 | 1 |
| 3 | FENCE | - | - | - | - | - |

`vram` 的初值是：

```c
u64 vram = job->bo->offset + job->bo_offset;
```

每写一条 DMA 描述符，`vram += pending_len`。所以：

- 描述符 1 把用户缓冲区第 0~8091 字节搬到 VRAM 的 `vram+0`；
- 描述符 2 把用户缓冲区第 8092~20479 字节搬到 VRAM 的 `vram+8092`；
- 两段拼起来正好是完整的 20480 字节。

D2H 只是把 SRC/DST 对调，`vram` 游标仍然按同样的长度递增：

```text
H2D: SRC = system DMA, SRC_SPACE = 0
     DST = vram,       DST_SPACE = 1

D2H: SRC = vram,       SRC_SPACE = 1
     DST = system DMA, DST_SPACE = 0
```

### 5.3 匹配的本质

不是“第 i 个 page 对应第 i 条 ring 描述符”，而是 **字节区间匹配**：

```text
用户缓冲区连续字节区间
        ⇅  同样的长度、同样的顺序
VRAM 连续字节区间
```

规则只有三条：

1. `for_each_sgtable_dma_sg()` 按用户缓冲区顺序遍历 DMA 段；
2. 只有 `pending_dma + pending_len == dma` 才合并，保证一条描述符的 SRC 在设备侧确实连续；
3. 每写一条描述符，`vram += pending_len`，保证 VRAM 侧也连续拼起来。

因此最终：

```text
sum(所有 DMA 描述符的 LENGTH) == job->bytes
```

描述符数量和用户页数没有固定关系：

- 用户页物理连续时，可能 6 页只产生 1 条 DMA 描述符；
- 用户页不连续、IOMMU 映射也不连续时，可能 6 页产生 6 条 DMA 描述符；
- IOMMU 合并相邻段后，又可能减少几条。

### 5.4 为什么要先计数再写

`gpgpu_queue_lock_space(gdev, needed)` 会 **一次预留整笔 job 的所有槽位**，成功返回时持有 `ring->lock`。

如果先写一半再发现空间不够，就会产生“半提交”：前面的描述符已经进 ring，后面的没写，设备可能把半个 job 当成完整命令执行。先算 `needed` 再整单预留，避免这种状态。

预留逻辑：

```c
used = ring->tail_shadow - ring->head_shadow;
if (used + needed <= ring->entries)
        return 0;   // 成功，持有 ring->lock
```

ring 满时等待 IRQ 或 20 ms 轮询，直到设备推进 HEAD 或超时。

成功返回后，调用者写完所有描述符、挂入 `pending_jobs`、执行 `dma_wmb()`、写 doorbell，最后 `mutex_unlock(&ring->lock)`。

### 5.5 五个“数量”不要混

| 计数 | 含义 | 例子 |
| --- | --- | ---: |
| `npages` | pin 的用户页数 | 6 |
| `sgt.orig_nents` | CPU 侧 SG 节点数（连续页可能被合并） | 1~6 |
| `sgt.nents` | DMA 侧段数（DMA/IOMMU 映射后可能再合并） | 1~6 |
| `needed - 1` | ring 里的 DMA 描述符数（驱动再合并连续 DMA 地址） | 2 |
| `job->descriptor_count` | DMA 描述符数 + 1 条 FENCE | 3 |

调试时如果看到“pin 了 6 页，但 ring 里只有 2 条 DMA 描述符”，这是正常的，不是丢数据。

## 6. seqno、FENCE 和完成回收

### 6.1 描述符序号

`gpgpu_queue_append_locked()` 每写一条描述符：

```c
u64 seqno = ring->next_seqno++;
desc->seqno = cpu_to_le64(seqno);
```

对于 DMA job：

```text
first_seqno    = 第一条 DMA 描述符的 seqno
...
terminal_seqno = FENCE 的 seqno
```

例如 `next_seqno` 从 101 开始：

```text
DMA 描述符 1  seqno = 101
DMA 描述符 2  seqno = 102
FENCE         seqno = 103   ← terminal_seqno
```

`job->first_seqno` 和 `job->terminal_seqno` 只用于驱动可观测性和完成判断，不暴露给用户 ABI。

### 6.2 FENCE 作为终结边界

设备按 ring 顺序消费。FENCE 是一个“完成边界”：

> FENCE 完成，意味着它之前的所有 DMA 描述符都已经完成。

所以 `gpgpu_job_complete()` 只需要判断：

```c
if (job->terminal_seqno <= completed)
        该 job 完成
```

不需要逐条 DMA 描述符记录状态。

`gpgpu_job_complete()` 在 [gpgpu_dma.c:325](../../../gpgpu-kmd/gpgpu_dma.c#L325)：

```c
completed = gdev->ring.completed_seqno;
list_for_each_entry_safe(job, tmp, &gdev->pending_jobs, pending_node) {
        if (job->terminal_seqno <= completed)
                list_move_tail(&job->pending_node, &done);
}
```

然后对每个完成的 job：

```text
gpgpu_job_release_resources(job)   // unmap、free SG、unpin、put BO
job->status = 0
挂到 gfile->completed_jobs
wake_up_all(&gfile->job_wq)
```

注意：**资源在完成时就释放，job 对象本身不释放**。因为 WAIT/POLL/REAP 还要读取 `status` 和 `terminal_seqno`。

### 6.3 completed_seqno 的高低高读法

[gpgpu_queue.c:25](../../../gpgpu-kmd/gpgpu_queue.c#L25)：

```c
do {
        hi_before = readl(QUEUE_COMPLETED_HI);
        lo        = readl(QUEUE_COMPLETED_LO);
        hi_after  = readl(QUEUE_COMPLETED_HI);
} while (hi_before != hi_after);
```

设备把 64 位序号拆成两个 32 位寄存器。必须“高-低-高”读，两次高半一致才说明低半属于同一个快照，否则低半可能在读取过程中进位。

### 6.4 从 IRQ 到 WAIT/REAP

```text
设备完成 FENCE
        ↓ MSI-X
gpgpu_irq_top()             硬中断：读 IRQ_STATUS，ACK，记录原因
        ↓ IRQ_WAKE_THREAD
gpgpu_irq_thread()          线程化下半部，可以睡眠
        ↓
gpgpu_queue_handle_irq()    刷新 head_shadow / completed_seqno
        ↓
gpgpu_job_complete()        terminal_seqno <= completed 的 job 出队
        ↓
gpgpu_job_release_resources()
        ↓
挂入 gfile->completed_jobs，wake_up_all(&gfile->job_wq)
        ↓
用户 WAIT：只读 status，不释放 job
用户 REAP：xa_erase + ida_free + kfree(job)
```

`gpgpu_queue_handle_irq()` 在 [gpgpu_queue.c:171](../../../gpgpu-kmd/gpgpu_queue.c#L171)：

```c
mutex_lock(&ring->lock);
gpgpu_queue_refresh_locked(gdev);
mutex_unlock(&ring->lock);

complete_all(&ring->irq_completion);
wake_up_all(&ring->space_wq);
```

`complete_all()` 唤醒正在 `gpgpu_queue_wait_seqno()` 或 `gpgpu_queue_lock_space()` 中等待的提交者。IRQ 可能早于 `completed_seqno` 更新到达，所以等待者醒来后仍会重新读寄存器确认。

如果设备出错，`gpgpu_irq_thread()` 还会：

```c
gpgpu_schedule_reset(gdev, status);
```

复位路径 `gpgpu_abort_all_jobs()` 会把所有在途 job 直接标成错误终态：

```c
list_splice_init(&gdev->pending_jobs, &aborted);
...
gpgpu_job_release_resources(job);
job->status = status;
list_add_tail(&job->completed_node, &job->gfile->completed_jobs);
wake_up_all(&job->gfile->job_wq);
```

reset 已经让设备停止，硬件不会再访问这些 SG 和用户页，所以可以安全地反向释放。

## 7. COMPUTE 路径有什么不同

`gpgpu_compute_submit()` 在 [gpgpu_dma.c:213](../../../gpgpu-kmd/gpgpu_dma.c#L213)，它 **不 pin 用户页，也不建 SG 表**。

它做的是：

1. 按 handle 查 `kernel_bo`、`args_bo` 和最多 8 个 `bound_bos`，各持一份引用；
2. 校验 offset 不越界；
3. 如果 `address_arg_mask` 指示某个参数槽是“另一个 BO 的地址”，就把 `bound->offset + bindings[i].offset` 写进 args BO；
4. 调用 `gpgpu_queue_submit_compute_job()` 写一条 `GPGPU_CMD_COMPUTE` 描述符。

参数改写用的是：

```c
memcpy_toio(job->gdev->bar2 + job->args_bo->offset +
            job->args_offset + i * sizeof(value),
            &value, sizeof(value));
```

原因是 BAR2 是 `ioremap` 出来的 MMIO/设备窗口，必须用 I/O 访问函数，不能当普通内存 `memcpy`。

COMPUTE 描述符的 payload：

```text
+0x00  kernel VRAM offset
+0x08  args VRAM offset
+0x10  grid_x, +0x12 grid_y, +0x14 grid_z
+0x16  block_x, +0x18 block_y, +0x1a block_z
+0x20  args_size
+0x24  max_cycles
```

COMPUTE 只有一条描述符，所以它的 `seqno` 自己就是 `terminal_seqno`，不需要额外的 FENCE。

注意：args BO 是被 **就地改写** 的。复用同一块参数 BO 之前，必须等上一次 COMPUTE 完成，否则会改到还在执行的参数。

## 8. 可见性与生命周期

### 8.1 写描述符、屏障、doorbell

`gpgpu_queue_submit_dma_job()` 的发布顺序：

```text
写 N 条 DMA 描述符 + 1 条 FENCE
        ↓
挂入 gdev->pending_jobs
        ↓
dma_wmb()
        ↓
writel(ring->tail_shadow, bar4 + GPGPU_DOORBELL_QUEUE0)
        ↓
trace_gpgpu_submit()
        ↓
mutex_unlock(&ring->lock)
```

三个顺序约束：

1. **先登记 job，再敲门铃**：防止 IRQ 找不到 job；
2. **先写描述符，再 `dma_wmb()`，最后写 doorbell**：保证设备看到 tail 时描述符已经对设备可见；
3. **doorbell 写的是 `tail_shadow`**，不是 `tail_shadow & mask`；设备自己用 ring size 做回绕。

`dma_wmb()` 是 DMA 写内存屏障。描述符是普通内存写，doorbell 是 MMIO 写；需要屏障保证描述符先于 doorbell 到达设备。

### 8.2 资源释放顺序

`gpgpu_job_release_resources()` 的顺序不能改：

```text
unmap DMA 映射
  → free SG 表
    → unpin 用户页
      → free pages 数组
        → put BO 引用
```

原因：

- `dma_unmap_sgtable()` 之后，DMA API 不会再访问 SG；
- `sg_free_table()` 之后，SG 节点可以归还；
- 设备已经完成（或 reset 已停止），才能 `unpin` 用户页；
- BO 引用最后归还，保证 VRAM 区间在 DMA 期间不会被 `gen_pool` 重新分配。

这个函数在正常完成、reset abort、提交失败回滚中都会调用，所以必须幂等；`mapped`、`sgt_ready`、`pages` 标志和指针置 NULL 保证重复调用安全。

### 8.3 一张生命周期表

| 阶段 | BO 引用 | 用户页 | SG 表 | DMA 映射 | job 对象 |
| --- | --- | --- | --- | --- | --- |
| `gpgpu_dma_submit()` 开始 | `lookup` +1 | - | - | - | `kzalloc` |
| pin 完成 | 持有 | 已 pin | - | - | 持有 |
| SG 建好 | 持有 | 已 pin | `sgt_ready` | - | 持有 |
| DMA map 完成 | 持有 | 已 pin | 持有 | `mapped` | 持有 |
| 写入 ring | 持有 | 已 pin | 持有 | 持有 | 已登记、在 `pending_jobs` |
| 设备完成 FENCE | `put` | unpin | free | unmap | 仍在 `completed_jobs` |
| 用户 REAP | - | - | - | - | `kfree` |

关键点：

> **资源在 job 完成时释放；job 对象在 REAP 时释放。**

这样 WAIT 可以在完成后安全读取 `status` 和 `terminal_seqno`，而不会提前把 job 对象删掉。

## 9. 常见问题

**Q1：一页对应一条 ring 描述符吗？**

不是。ring 描述符对应的是 **一段连续的 DMA 地址**，不是一页。多个连续 DMA 段会被合并成一条描述符；一个用户页也可能因为 IOMMU 映射被拆成多段。

**Q2：`sgt.nents` 就是 ring 描述符数吗？**

不是。`sgt.nents` 是 `dma_map_sgtable()` 之后的 DMA 段数；驱动还会在此基础上再做一次“相邻 DMA 地址合并”，得到 ring 里的 DMA 描述符数。最后还要加一条 FENCE。

**Q3：为什么不能把 `user_ptr` 直接写进描述符？**

因为 `user_ptr` 是进程虚拟地址，只有当前进程的 CPU 页表能解释。设备没有页表，必须使用 `dma_map_sgtable()` 得到的 DMA 地址。

**Q4：为什么需要 pin，`dma_map_sgtable()` 不够吗？**

两者解决不同问题：

- pin 保证传输期间页不被回收或迁移；
- DMA map 建立设备可见地址并处理缓存方向。

阶段 2 没有 HMM/缺页回放，所以必须先 pin 再 map。

**Q5：为什么 D2H 要 `FOLL_WRITE` 和 dirty unpin？**

设备要写用户页，所以 pin 时必须允许写，触发必要的 COW；完成后 `unpin_user_pages_dirty_lock(..., true)` 告诉内核这些页已经被设备写过，需要回写。

**Q6：为什么需要 FENCE？**

FENCE 给一笔多描述符 DMA 提供一个统一的完成边界。设备完成 FENCE，就说明它前面的所有 DMA 描述符都完成了，驱动只需要等一个 seqno。

**Q7：为什么 doorbell 在 `dma_wmb()` 之后？**

描述符是普通内存写，doorbell 是 MMIO 写。没有屏障，设备可能在描述符还没对设备可见时就收到 doorbell，读到旧的或半写的描述符。

**Q8：为什么 `space_wq` 没有等待者？**

当前代码里 `ring->space_wq` 只在 `gpgpu_queue_init()` 初始化、在 `gpgpu_queue_handle_irq()` 唤醒，但 `gpgpu_queue_lock_space()` 实际等待的是 `ring->irq_completion`。这是遗留字段和注释不一致，不影响功能；读代码时以 `irq_completion` 为准。

**Q9：为什么 job 完成时不直接 `kfree(job)`？**

因为 WAIT/POLL/REAP 还要读取 `status` 和 `terminal_seqno`。完成时只释放 DMA 资源，job 对象挂到 `completed_jobs`，等 REAP 再删。

## 10. 一页速查

```text
用户缓冲区
  │ user_ptr（用户 VA）
  ▼
pin_user_pages_fast()
  │ page[]（npages）
  ▼
sg_alloc_table_from_pages(page_offset, bytes)
  │ CPU SG（orig_nents，连续页可能合并）
  ▼
dma_map_sgtable(direction)
  │ DMA SG（nents，sg_dma_address / sg_dma_len）
  ▼
gpgpu_queue_submit_dma_job()
  │ 两遍扫描，合并相邻 DMA 地址
  │ 每段写一条 GPGPU_CMD_DMA
  │ vram += 段长
  │ 最后写一条 GPGPU_CMD_FENCE
  ▼
dma_wmb() → BAR4 doorbell（tail_shadow）
  ▼
设备按序执行，推进 completed_seqno
  ▼
IRQ → gpgpu_job_complete()
  │ terminal_seqno <= completed
  ▼
unmap → free SG → unpin → put BO
  ▼
WAIT 读结果，REAP 释放 job
```

一句话面试版：

> 用户页先 `pin_user_pages_fast()` 固定，`sg_alloc_table_from_pages()` 组 CPU SG，`dma_map_sgtable()` 得到设备 DMA 段；ring 层用两遍扫描把相邻 DMA 地址的段合并，每段写一条 64 字节 `GPGPU_CMD_DMA` 描述符，VRAM 偏移按段长递进，最后写一条 FENCE 作为 terminal seqno；`dma_wmb()` 后写 BAR4 doorbell 发布 tail；设备按序执行并推进 `completed_seqno`，IRQ 线程在 `terminal_seqno <= completed` 时反向拆表，归还 SG、用户页和 BO 引用。

## 11. 相关文档与源码

- [30 阶段 2 KMD 内存与 DMA 地址详解](30-阶段2-KMD内存与DMA地址详解.md)：BAR、VRAM、BO、两层地址和六条数据路径。
- [13 阶段 2 KMD 架构与函数调用详解](13-阶段2-KMD架构与函数调用详解.md#5-跟一次-memcpy-走完整条链)：从 ioctl 到 WAIT/REAP 的完整调用链。
- [21 阶段 2 KMD 测试逐项详解](21-阶段2-KMD测试逐项详解.md)：在 Guest 里验证 H2D/D2H 和并发。

源码：

- [DMA submit](../../../gpgpu-kmd/gpgpu_dma.c#L102) · [pin 用户页](../../../gpgpu-kmd/gpgpu_dma.c#L160) · [SG 建表](../../../gpgpu-kmd/gpgpu_dma.c#L171) · [DMA map](../../../gpgpu-kmd/gpgpu_dma.c#L177) · [资源释放](../../../gpgpu-kmd/gpgpu_dma.c#L22)
- [COMPUTE submit](../../../gpgpu-kmd/gpgpu_dma.c#L213) · [job 完成](../../../gpgpu-kmd/gpgpu_dma.c#L325) · [abort](../../../gpgpu-kmd/gpgpu_dma.c#L363) · [WAIT](../../../gpgpu-kmd/gpgpu_dma.c#L413) · [REAP](../../../gpgpu-kmd/gpgpu_dma.c#L455)
- [ring 初始化](../../../gpgpu-kmd/gpgpu_queue.c#L95) · [队列编程](../../../gpgpu-kmd/gpgpu_queue.c#L57) · [追加描述符](../../../gpgpu-kmd/gpgpu_queue.c#L190) · [等待 seqno](../../../gpgpu-kmd/gpgpu_queue.c#L212) · [预留空间](../../../gpgpu-kmd/gpgpu_queue.c#L247)
- [DMA 描述符填充](../../../gpgpu-kmd/gpgpu_queue.c#L344) · [DMA job 提交](../../../gpgpu-kmd/gpgpu_queue.c#L375) · [COMPUTE job 提交](../../../gpgpu-kmd/gpgpu_queue.c#L461)
- [描述符布局](../../../gpgpu-kmd/gpgpu_hw.h#L162) · [ring 结构](../../../gpgpu-kmd/gpgpu_drv.h#L47) · [job 结构](../../../gpgpu-kmd/gpgpu_drv.h#L90) · [IRQ 线程](../../../gpgpu-kmd/gpgpu_irq.c#L41)

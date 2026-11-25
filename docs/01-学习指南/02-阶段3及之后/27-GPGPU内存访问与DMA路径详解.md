# GPGPU 内存访问与 DMA 路径详解

当前 GPGPU 已实现 **CPU 经 BAR2 直读写显存、设备 COPY 在主存与显存间搬运、kernel 直接读写本地 VRAM 或 Guest RAM、SYSTEM DMA-BUF 共享、用户页按需映射，以及 RAM 与 VRAM 之间的真实页迁移**。这几条路径中，有的由 CPU 发 MMIO，有的由模拟 GPU 发 PCI DMA，有的只访问 QEMU 内部的显存 backing。本文按「谁发起、用什么地址、读写哪份数据」追到实际代码。

范围覆盖当前 `gpgpu-accel` 和 QEMU 设备端，并保留阶段 2 `gpgpu-kmd` 的对照。术语沿用本地三份专题，项目结论以本地 Linux 7.2、驱动、QEMU 代码及已有验收记录为准。 [IOMMU 与 SMMU 专题](../../../../linux内核/DMA专题/补充01_IOMMU与ARM_SMMU原理及DMA使用实践.md) · [DMA-BUF 与 udmabuf 专题](../../../../linux内核/DMA专题/补充02_dma-buf与udmabuf_设备间共享及零拷贝.md) · [GPU 访存和 PCIe P2P 专题](../../../../linux内核/DMA专题/补充03_GPU内存访问_页表属性与PCIe_P2PDMA全流程.md)

## 目录

- [1. 实现清单与系统框图](#1-实现清单与系统框图)
- [2. CPU 访问 BAR 与 WC 映射](#2-cpu-访问-bar-与-wc-映射)
- [3. 显式搬运与设备 COPY](#3-显式搬运与设备-copy)
- [4. GPU 指令直接访问 VRAM 和主存](#4-gpu-指令直接访问-vram-和主存)
- [5. DMA API 与 IOMMU 的接合点](#5-dma-api-与-iommu-的接合点)
- [6. DMA-BUF 共享和 PCIe P2P 边界](#6-dma-buf-共享和-pcie-p2p-边界)
- [7. 用户页直访与真实迁移](#7-用户页直访与真实迁移)
- [8. 顺序缓存与回收](#8-顺序缓存与回收)
- [9. 按证据验证与读源码](#9-按证据验证与读源码)

## 1. 实现清单与系统框图

| 对照专题的访问形式 | 当前实现 | 数据实际怎么走 |
| --- | --- | --- |
| CPU 直接读写显存 | **已实现**，GEM VRAM BO 支持 WC 用户映射。阶段 2 也有 BAR2 mmap。 | Guest CPU → CPU 页表 → BAR2 → QEMU VRAM。 |
| GPU COPY 在 RAM 与 VRAM 之间搬运 | **已实现**。当前是 GPUVA COPY，旧 KMD 是 v1 DMA 描述符。 | GPU 从 SYSTEM 端发 PCI DMA 到 Guest RAM，从 VRAM 端访问设备 backing。普通 UMD 还有 Guest CPU staging 拷贝。 |
| 同一块 GPU 内 VRAM → VRAM，或 SYSTEM → SYSTEM | **已实现**于具备 GPUVM 的正式 COPY。 | 两端各查 GPU 页表。VRAM 端走设备内存，SYSTEM 端走 PCI DMA。 |
| GPU kernel 直接访问本地 VRAM | **已实现**。legacy 用受控 VRAM 偏移，当前用 GPUVA。 | GPU 取指、读取或写回按 GPU PTE 权限访问 `vram_ptr` 对应字节。 |
| GPU kernel 直接访问已映射主存 | **已实现**。SYSTEM BO 可绑定，managed 可为登记的用户页短期建 SYSTEM PTE。 | GPUVA → SYSTEM DMA 地址 → PCI DMA → Guest RAM。无需先把该数据复制进 VRAM。 |
| 两块设备共享 SYSTEM DMA-BUF | **已实现并验收**。 | 两块设备各建 DMA 映射，各发自己的 DMA 访问同一份 Guest RAM。 |
| Managed/Unified Memory 类访问和页迁移 | **已实现受限实验路径**。需启用相应设备能力，真实 PRIVATE 迁移还需驱动和内核支持。 | 同值 CPU VA/GPUVA，可保留页在 RAM 直访，也可用维护通道迁入 VRAM、由 CPU 缺页触发回迁。 |
| coherent 控制内存 | **已实现**。 | 驱动与设备共享 RAM 中的命令 ring、GPU 页表和 fault ring，设备通过 PCI DMA 取命令、读页表或写故障记录。 |
| DMA-IOMMU 与硬件共享地址空间 | **使用通用 DMA API，实际翻译取决于部署**。 | QEMU PCI 总线支持设备 DMA address space。常用验收启动没有显式启用 vIOMMU。SMMU、ATS/PRI/PASID、硬件 SVA 未作为项目能力接入或验收。 |
| GPU 跨卡直访对端 VRAM、NIC 直接 DMA 到 VRAM | **当前无项目支持路径**。 | 已做的是多卡共享 SYSTEM 页。本项目未导出 VRAM P2P 资源，也没有 RNIC peer memory 注册链路。 |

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
    CPU["Guest CPU<br/>应用和 KMD"] -->|普通 load / store| RAM["Guest RAM<br/>SYSTEM BO 与用户页"]
    CPU -->|CPU 页表 + MMIO| BAR["BAR2 显存窗口"]
    BAR --> V["QEMU GPU 的 VRAM backing"]
    CPU -->|写描述符，敲 BAR4| Cmd["QEMU GPU<br/>COPY 或 kernel"]
    Cmd -->|GPUVA| PT["GPU 页表 / TLB"]
    PT -->|VRAM 叶| V
    PT -->|SYSTEM 叶| D["PCI DMA 地址空间"]
    D -->|按平台路径访问| RAM
```

读下面各节时分清地址。**CPU VA** 属于 Guest 进程或内核。**BAR2 基址** 是 Guest CPU 看到的 PCI 资源地址。**VRAM offset** 是设备内部相对偏移。**GPUVA** 由当前设备 context 的页表解释。**DMA 地址**由 Linux DMA API 针对访问设备生成，有 IOMMU 翻译时可为 IOVA。宿主 QEMU 用 `vram_ptr + offset` 访问模拟显存，`vram_ptr` 是宿主进程的指针。 [地址图解](24-GPGPU显存管理专题.md#0-框架与地址地图) · [设备访存实现](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L231)

## 2. CPU 访问 BAR 与 WC 映射

**这条路由 Guest CPU 发起。** `gpgpu_probe()` 通过 `pcim_iomap_regions()` 准备 BAR 资源，BAR0 用来读写控制寄存器，BAR4 用来通知命令可取，BAR2 才是显存数据窗口。QEMU 把三块注册成不同的 MMIO region。比如 CPU 写 BAR4 的值是 ring 的 tail，随后设备才从 Guest RAM 取出描述符。数据不会附着在 doorbell 寄存器上。 [Guest BAR 映射](../../../gpgpu-accel/gpgpu_drv.c#L318) · [QEMU 注册 BAR](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1480)

```text
Guest 用户态在 accel fd 上 mmap VRAM BO
  → gpgpu_gem_mmap()          查 GEM fake offset、文件授权和对象范围
  → gpgpu_vram_mmap()         设置共享 WC VMA
  → CPU 首次访问该页
  → gpgpu_vram_fault()        插入 BAR2 基址 + VRAM 区间偏移所对应的 PFN
  → CPU 以后直接对该用户 VA 执行 load / store
  → QEMU gpgpu_vram_read() / gpgpu_vram_write()
  → 读取或修改 vram_ptr 中的字节
```

`mmap()` 的 offset 是用来定位对象的 GEM fake offset。实际插入 CPU 页表时，驱动才计算 `BAR2 Guest 物理基址 + bo->node.start + BO 内页偏移`。`pgprot_writecombine()` 设置的是 **CPU VMA** 的映射属性，适合顺序写。驱动访问 VRAM BO 的 CPU PREP/FINI 分支分别使用 `rmb()`、`wmb()`。BAR2 在 QEMU 中仍由 `MemoryRegionOps` 回调实现，所以 Guest 设置 WC 只能说明建立了该 CPU 映射语义，真实 PCIe 的事务合并、PAT/MTRR 和 ARM MAIR 行为要另有平台证据。 [GEM mmap 入口](../../../gpgpu-accel/gpgpu_gem.c#L621) · [WC 和 PFN](../../../gpgpu-accel/gpgpu_gem.c#L468) · [CPU 交接](../../../gpgpu-accel/gpgpu_gem.c#L765) · [QEMU BAR2 回调](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1301)

阶段 2 的 `gpgpu_bo_mmap()` 使用 file 私有 mmap token 查 BO，再用 `remap_pfn_range()` 直接映射 BO 所在 BAR2 PFN。新驱动用 GEM offset 和 VMA fault 逐页建立，两代的目标都指向同一类设备窗口。容量实验线还用 `vram_size` 在 QEMU **启动时**决定 BAR2 的大小，可通过大显存 storage/view 按需映射 GPUVA。这里的启动参数与 PCIe Resizable BAR capability 是不同接口。 [旧 KMD mmap](../../../gpgpu-kmd/gpgpu_bo.c#L250) · [显存容量协议](../../02-接口协议/06-gpgpu-vram-v1.md)

## 3. 显式搬运与设备 COPY

### 3.1 阶段 2 直接 pin 用户页并发 v1 DMA

`/dev/gpgpu0` 的 `MEMCPY` 同时接收 `user_ptr`、VRAM `handle`、BO 内偏移和长度。`gpgpu_dma_submit()` 计算覆盖的页面并用 `pin_user_pages_fast()` 保活，D2H 的设备写入要求相应的可写页。随后 `sg_alloc_table_from_pages()` 描述原始页，`dma_map_sgtable(&pdev->dev, ...)` 为这块 PCI 设备取得 DMA 段。DMA 地址来自 `sg_dma_address()`，BO 侧使用内部 VRAM 偏移。 [阶段 2 DMA 提交](../../../gpgpu-kmd/gpgpu_dma.c#L102)

```text
MEMCPY ioctl
  → gpgpu_dma_submit()
      → pin_user_pages_fast()
      → sg_alloc_table_from_pages()
      → dma_map_sgtable()
  → gpgpu_queue_submit_dma_job()
      → 遍历已映射的 DMA 段，合并相邻地址
      → 按合并结果计算槽数、写 DMA 描述符、追加 FENCE
      → 写屏障后敲 BAR4
  → QEMU gpgpu_queue_bh() → gpgpu_queue_execute_dma()
      → H2D 用 pci_dma_read()，D2H 用 pci_dma_write()
  → 设备到达终态，KMD unmap → SG free → unpin → put BO
```

队列先扫一遍计算合并后的描述符数，再扫一遍填 ring，确保同一 job 的描述符能整批放下。最终 `sgt.nents` 和原始 `orig_nents` 概念不同。KMD 遍历的是已映射 DMA 段，`dma_unmap_sgtable()` 由 API 处理匹配的原始项数。此路径省去了 UMD 到 staging BO 的那一次 CPU memcpy。QEMU 设备内部会用固定 4 KiB 宿主临时缓冲模拟 RAM ↔ VRAM 复制。阶段 1 的 v1 设备 `DMA` 还支持同设备 VRAM → VRAM 的 `memmove()`，v1 `SYSTEM → SYSTEM` 返回不支持，阶段 2 的 `MEMCPY` UAPI 主路径是 H2D/D2H。 [合并和下发](../../../gpgpu-kmd/gpgpu_queue.c#L375) · [释放 DMA 资源](../../../gpgpu-kmd/gpgpu_dma.c#L22) · [QEMU v1 DMA](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L141)

### 3.2 当前 UMD 用 SYSTEM staging 和正式 GPUVA COPY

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
    subgraph Up["H2D 上传"]
        HS["应用源数组"] -->|Guest CPU memcpy| HT["SYSTEM staging BO"]
        HT -->|设备 COPY| HV["目的 VRAM BO"]
    end
    subgraph Down["D2H 下载"]
        DV["源 VRAM BO"] -->|设备 COPY| DT["SYSTEM staging BO"]
        DT -->|fence 成功后 CPU memcpy| DS["应用目的数组"]
    end
```

H2D 的 `transfer()` 创建一个临时 SYSTEM BO，先 `CPU_PREP`、复制应用输入，再 `CPU_FINI`，然后用 staging 和目的 BO 的 **GPUVA** 发 COPY。应用输入在返回前已快照。D2H 则由设备先写 staging，等 `finish_job()` 确认 fence 成功才读出并复制到应用数组。应用的下载目的地址要保活到 Wait 或 Synchronize 完成。这里能看到两种不同的临时存储，**Guest UMD 的 SYSTEM BO** 用来接两端的应用数组，**QEMU 宿主的分段临时缓冲** 用来模拟设备复制。 [UMD transfer](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [D2H 收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

KMD 的 `gpgpu_copy_ioctl()` 从 `planned` 取得当前页表镜像，检查源可读、目的可写，以及两端是不是重叠的 backing。即使 GPUVA 不同，指向同一个共享 BO 的重叠区间也会拒绝。通过后写 `GPGPU_V2_CMD_COPY`，由 scheduler 收集 fence 并下发。设备侧 `gpgpu_queue_execute_copy()` 经 `gpgpu_mem_read/write()` 分开翻译两端，开启 replay 时由 `gpgpu_replay_run()` 用不会同时跨过两边页边界的片段推进 `copy_done`。已成功写入的前缀不会因补页重做。 [COPY ioctl](../../../gpgpu-accel/gpgpu_sched.c#L1491) · [共享 backing 交叠](../../../gpgpu-accel/gpgpu_vm.c#L501) · [QEMU COPY](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L373) · [replay COPY](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_replay.c#L220)

因此同一设备 context 内，只要映射和权限满足，正式 COPY 就支持 `SYSTEM → VRAM`、`VRAM → SYSTEM`、`VRAM → VRAM`、`SYSTEM → SYSTEM`。当前公开 UMD 提供常用 H2D/D2H 包装，其他组合可由项目的正式 COPY UAPI 表达。这里的 VRAM → VRAM 发生在**一块模拟 GPU**内部。 [UMD 公共接口](../../../gpgpu-runtime/include/gpgpu.h) · [设备访存分派](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L265)

看寄存器手册时，会发现 BAR0 还保留了旧 `DMA_SRC/DST/SIZE/CTRL`。写旧 `DMA_CTRL` 在源码里只保存寄存器值，旧 timer 回调也是空的。正常搬运的入口是 **ring 上的 DMA/COPY 描述符**。第 7 节的 PRIVATE 迁移另有实际执行复制的维护邮箱。区分这三处后，就能从 `writel()` 找到真正启动数据搬运的位置。 [旧寄存器写入](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1122) · [旧 timer](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1414)

## 4. GPU 指令直接访问 VRAM 和主存

**这条路的发起者是 kernel 的取指、load 或 store。** 应用通过 `SUBMIT` 交代码和参数，设备执行到访存指令时按 GPUVA 访存。它和专门发一个 `COPY` 命令的目标不同，可能只取一个整数，也可能由算子进行多次访问。普通 BO 的 A/B/C 示例里，分配到 VRAM 就走本地设备 backing。若直接绑定 SYSTEM BO，kernel 可以在 PCI DMA 路径上读写它。3E 的 `compute_bind_order()` 就用 SYSTEM BO 存两份代码和结果，重绑同一 GPUVA 前后计算并检查得到 `17`、`29`。 [SYSTEM BO 测试构造](../../../gpgpu-accel/tests/gpgpu-test.h#L19) · [真实 GPUVA 计算](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L120)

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
    F["kernel 取指 / load / store"] --> M["gpgpu_mem_read / write"]
    M --> T["GPUVA 查询 TLB"]
    T -->|miss| P["经 PCI DMA 读两级 PTE"]
    T -->|hit| C{"校验 R / W / X<br/>确认叶类型"}
    P --> C
    C -->|VRAM| L["访问 vram_ptr + offset"]
    C -->|SYSTEM| D["pci_dma_read / write"]
    C -->|失效或权限失败| E["设备 fault 或错误终态"]
```

1. `gpgpu_bo_dma_pages()` 给 `emit_pte()` 提供已知页位置。VRAM 使用 `node.start + BO 内偏移`，SYSTEM 顺序展开已经 DMA mapped 的 SG 段。`emit_pte()` 写 R/W/X 与 backing 类型位。GPUVA 索引是 `10 + 10 + 12`，数据页是 4 KiB。 [BO 逐页迭代](../../../gpgpu-accel/gpgpu_gem.c#L56) · [生成 PTE](../../../gpgpu-accel/gpgpu_vm.c#L310)
2. 设备执行端从 `gpgpu_core.c` 的访存封装进入 `gpgpu_mem_read/write()`。设备的 `gpgpu_vm_translate()` 在 TLB 命中后仍核对访问权限，miss 时用设备 DMA 读取根条目和二级条目。启用 fast 算子后，受支持的快路径也会调用设备访存接口。 [解释器封装](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c#L33) · [快路径访存](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_fast.c#L83) · [翻译和权限检查](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71)
3. `gpgpu_mem_access()` 根据翻译结果选择数据路径。VRAM payload 在设备 backing 中读写。SYSTEM payload 发模拟 PCI DMA。所以即使 payload 留在 VRAM，首次 GPUVA 翻译仍可能去 Guest RAM 读取 PTE。 [最终访问](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L231)

本项目建模了访问语义、SIMT lane 和 TLB。`gpgpu_core_step_warp()` 按 lane 推进执行，分块 COPY 的 4 KiB 缓冲是实现选择。专题里提到的真实硬件 warp coalescing、L1/L2 数据缓存、TLP 合并、MPS 和 MRRS 吞吐，需要真实微结构和链路证据。当前可以用 TLB 与数据结果判断翻译是否正确，QEMU 时间可用来比较项目自己的实现开销。 [SIMT lane 推进](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c#L874) · [GPU 访存专题中的合并](../../../../linux内核/DMA专题/补充03_GPU内存访问_页表属性与PCIe_P2PDMA全流程.md#L442)

## 5. DMA API 与 IOMMU 的接合点

`gpgpu-accel` 调用 `dma_set_mask_and_coherent(&pdev->dev, ...)`，默认优先 64 位，失败后尝试 32 位，也可用 `force_dma32=1` 验证 32 位路径。`pci_set_master()` 再允许设备发起 PCI DMA。**DMA mask 是设备能够使用的 DMA 地址位宽，GPUVA 是 kernel 的地址位宽。** 当前 32 位 GPUVA 的叶可以记录 `dma_addr_t` 或更高的 VRAM 页偏移，二者由不同字段决定。 [probe 设置](../../../gpgpu-accel/gpgpu_drv.c#L365) · [设备 PTE 格式](../../../include/hw/gpgpu_abi_v2.h#L73)

| 项目中被设备访问的内存 | 建立地址的 API | 谁在使用地址 |
| --- | --- | --- |
| 命令 ring、GPU 页表根和二级表、fault ring | `dma_alloc_coherent()` 返回 CPU 指针和 DMA 地址。 | CPU 填命令和 PTE，设备读 ring/PTE，设备写 fault ring，CPU 再读取故障记录。 |
| GEM shmem SYSTEM BO | `drm_gem_shmem_get_pages_sgt()` 建本地 DMA SG 表。 | 设备从 SYSTEM 叶读取或写入。CPU 接管时使用相应的 streaming 同步。 |
| PRIME attachment | `drm_gem_map_dma_buf()` 用当前 `attach->dev` 做 `dma_map_sgtable()`。 | 每个 importer 使用自己映射后的 SG 段。 |
| 旧 KMD 用户缓冲 | `pin_user_pages_fast()` + `dma_map_sgtable()`。 | v1 DMA 描述符的 SYSTEM 端直接使用映射后段地址。 |
| 当前 userptr 与 PRIVATE 迁移的 RAM 端 | `dma_map_page()`，在访问结束后按原设备和方向 unmap。 | SYSTEM PTE 使用页 DMA 地址，迁移维护通道把 DMA 地址写入 BAR0 约定的寄存器。 |

这些 API 后面可能走 DMA direct、DMA-IOMMU 或平台需要的中转，具体由 Linux 为 `pdev->dev` 选定。DMA 方向也从设备视角看。`DMA_TO_DEVICE` 是设备读 RAM，`DMA_FROM_DEVICE` 是设备写 RAM。用户页、SG 表、DMA 映射和数据可见性分别有自己的约束。项目提交任务仍用 PCI 自有 ring 和 BAR4 门铃，**Linux DMAEngine 是另一套提交与通道框架**。 [ring 分配](../../../gpgpu-accel/gpgpu_sched.c#L748) · [页表分配](../../../gpgpu-accel/gpgpu_vm.c#L25) · [fault ring 分配](../../../gpgpu-accel/gpgpu_fault.c#L175) · [本地 SYSTEM 映射](../../../gpgpu-accel/gpgpu_gem.c#L694) · [Linux DMA API 说明](../../../../linux-7.2/Documentation/core-api/dma-api-howto.rst)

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
    A["GPUVA"] --> T["GPU MMU<br/>查本项目的两级 GPU 页表"]
    T -->|VRAM 叶| V["设备 VRAM backing"]
    T -->|SYSTEM 叶| B["设备 DMA 地址"]
    P["读 ring、读 PTE 或写 fault ring"] --> B
    B --> S["QEMU PCI<br/>bus master address space"]
    S -->|普通启动| R["Guest 物理内存"]
    S -->|配置并启用翻译时| I["vIOMMU<br/>按设备 domain 翻译 IOVA"]
    I --> R
```

源码能证明这两个接合点。Guest KMD 始终通过 DMA API 拿地址。QEMU 的 `pci_dma_rw()` 使用该 PCI 设备的 `bus_master_as`，PCI Core 初始化它时查 `pci_device_iommu_address_space()`，若总线挂有相应 IOMMU 操作，就取它提供的 address space，否则使用 `address_space_memory`。`dma_alloc_coherent()` 自身成功只表示设备能用返回地址访问这份内存。`force_dma32=1` 通过也只证明配置了 32 位地址范围仍能完成任务，两者都不能证明实际经过 vIOMMU 翻译。常用的阶段 3 验收与阶段 6 推理以 QEMU x86 `q35` 启动，命令没有显式安装 vIOMMU。 [QEMU PCI DMA](../../../../qemu-camp-2026-exper-Mryzyyzy/include/hw/pci/pci_device.h#L235) · [bus master 初始化](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/pci/pci.c#L153) · [IOMMU address space 选择](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/pci/pci.c#L2999) · [阶段 3 启动参数](../../../gpgpu-accel/scripts/运行阶段3B验收.py#L350) · [阶段 6 启动参数](../../../gpgpu-chat/host/launch.py#L77)

从补充 01 的 BSP 场景看，SMMU 页表、stream ID、IOTLB 是平台侧机制。本项目有的是 **KMD 填 GPU 页表**、设备读 PTE 并缓存 **GPU TLB**。宿主进程还通过自己的 CPU 虚拟地址访问 QEMU backing。区分这三层，才能判断出错的是 CPU 映射、GPUVA 翻译，还是 PCI DMA 地址路径。 [补充 01 的 DMA-IOMMU 流程](../../../../linux内核/DMA专题/补充01_IOMMU与ARM_SMMU原理及DMA使用实践.md#L306) · [项目 GPU TLB](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L36)

例如，一张 SYSTEM 叶把 GPUVA 页 `0x80010000` 映射到 DMA 页地址 `0x20000000`。kernel 读取 `0x80010018`，GPU MMU 先得到设备地址 `0x20000018`。若该部署启用了 IOMMU，且这页的 IOVA 映射到 Guest 物理页 `0x12000000`，最终读的是 Guest RAM 的 `0x12000018`。这组数字是演算示例。把叶换成 VRAM 类型时，同一个地址字段解释为 VRAM 页偏移，数据路径自 GPU 翻译结果直接进入设备 backing。 [页内偏移计算](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L127)

## 6. DMA-BUF 共享和 PCIe P2P 边界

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
    A["设备 A 的 GEM / GPUVA"] -->|A 的 DMA 地址| R["同一份 SYSTEM 页<br/>共享 dma_resv"]
    B["设备 B 的 GEM / GPUVA"] -->|B 的 DMA 地址| R
    F["通过 PRIME 传递 dma-buf fd"] --> R
    A -.->|A 发布写 fence| S["共享 reservation<br/>约束前后访问"]
    S -.->|B 收集依赖| B
```

1. `DRM_IOCTL_PRIME_HANDLE_TO_FD` 调 `gpgpu_prime_export()`，把 SYSTEM GEM 的同一份 backing 和 `obj->resv` 交给 DMA-BUF。`SCM_RIGHTS` 可以把共享文件引用传到另一个 Guest 进程。 [导出](../../../gpgpu-accel/gpgpu_prime.c#L256) · [跨进程测试](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L328)
2. `DRM_IOCTL_PRIME_FD_TO_HANDLE` 调 `gpgpu_prime_import()`。同设备可以复用 GEM，跨设备调用通用 `drm_gem_prime_import_dev()`。它建立 attachment，`gpgpu_dmabuf_map()` 从原页生成供 importer 使用的已映射 SG 表。`gpgpu_prime_import_sg()` 接管这张表，不再给它做第二次 DMA map。 [每设备 DMA map](../../../gpgpu-accel/gpgpu_prime.c#L83) · [导入](../../../gpgpu-accel/gpgpu_prime.c#L279) · [Linux PRIME helper](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L968)
3. importer 用自己的 `VM_BIND` 写 SYSTEM PTE。两个设备可以轮流访问同一份 RAM，无需为 B 另建一份数据副本。GEM 或共享 fd 的 CPU 映射则通过对应的 CPU access 回调完成缓存交接。3E 的 `imported_gpuva()` 关闭原设备 fd、原 handle 和共享 fd 后，仍让 B 从导入 GPUVA 做 COPY 并得到 `0x6b`。 [导入后的真实 GPUVA COPY](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L157) · [项目 DMA-BUF 详解](25-GPGPU-DMA-BUF共享专题.md)

补充 02 还讲了 **DMA heaps** 与 **udmabuf**。它们是不同的 dma-buf 来源。当前项目的 exporter 是 GPGPU 的 GEM shmem BO，已有测试以此为起点。通用 PRIME import 能尝试接收符合尺寸、页对齐、DMA 映射和同步约束的外部 exporter。当前证据没有专门验证 `/dev/dma_heap/*` 或 `/dev/udmabuf` 产出的 fd。managed 登记用户 VA 则是另一条 UAPI，用于当前 `mm` 的访问授权，不会创建可分享的 dma-buf fd。 [项目导入约束](../../../gpgpu-accel/gpgpu_prime.c#L279) · [USERPTR UAPI](../../../include/uapi/drm/gpgpu_accel.h#L185) · [补充 02 的三种分配入口](../../../../linux内核/DMA专题/补充02_dma-buf与udmabuf_设备间共享及零拷贝.md#L373)

**判定是否真的有 P2P，要看设备 DMA 的目标资源。** 这里目标是 Guest RAM。如果 GPU B 直接读 GPU A 的 VRAM，或者 RNIC 把报文直写 GPU VRAM，才需要对端 VRAM 窗口、peer 可达性、设备映射、依赖和生命周期协议。项目 `gpgpu_vram_export()` 明确返回 `EOPNOTSUPP`，既没有提供 PCI P2PDMA provider/client 接入，也没有 RNIC 的 MR 或 peer-memory 注册。QEMU 里有 BAR2、同卡 VRAM COPY、多个 accel 节点，只能分别说明这三类能力。可选 RDMA 留在项目计划的后续阶段。 [显存导出边界](../../../gpgpu-accel/gpgpu_gem.c#L509) · [Linux PCI P2PDMA 角色](../../../../linux-7.2/Documentation/driver-api/pci/p2pdma.rst) · [项目计划](../../00-项目计划书.md#L485)

## 7. 用户页直访与真实迁移

### 7.1 用户指针数值可以给 GPU 使用

普通 `malloc()` 返回 CPU VA。当前 managed UMD 会分配或登记合规的低地址匿名私有 VMA，KMD 的 `gpgpu_userptr_register()` 记录所属 `mm`、范围和权限，并注册 `mmu_interval_notifier`。登记动作保留的是访问范围和失效通知，GPU 要访问时仍需获得实际页并建立自己的 PTE。代码主要按三种时机准备页。 [UMD managed 分配](../../../gpgpu-runtime/gpgpu_runtime.c#L726) · [KMD 范围登记](../../../gpgpu-accel/gpgpu_userptr.c#L319)

| 准备时机 | 实现路径 | 数据在哪里 |
| --- | --- | --- |
| 主动 userptr COPY | `gpgpu_userptr_copy()` 查询当前 VMA/PFN，短期 pin 并逐页 `dma_map_page()`，建临时 GPUVM，COPY 完成后撤销。 | 用户 RAM 页是 COPY 的一端。 |
| 设备缺页时再准备 | `gpgpu_userptr_prepare()` 建 job 私有镜像，先留空叶，fault worker 在设备暂停后补 PTE。 | SYSTEM 叶直接指向短期 DMA mapped RAM 页。已驻留的本设备 PRIVATE 页可得到 VRAM 叶。 |
| 任务开始前准备 | `gpgpu_userptr_prefetch_start()` 在依赖满足后、发布硬件根前为登记页填 PTE。 | 同样依靠 HMM 和当次任务引用，准备时机提前。 |

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant Q as QEMU GPGPU
    participant K as Guest fault worker
    participant M as Guest Linux MM
    Q->>Q: GPUVA 缺页，任务暂停
    Q-->>K: 写 fault ring，通知 KMD
    K->>M: HMM 查页，复核权限和代次
    M-->>K: 返回 SYSTEM 或本设备 PRIVATE 页
    K->>K: SYSTEM 做短期 pin / DMA map<br/>或取得 PRIVATE 页引用
    K->>Q: 写 PTE，INSTALL_ROOT
    Q-->>K: 失效旧翻译并 ACK
    K->>Q: RESUME 原访问
```

QEMU `replay_publish_fault()` 通过 PCI DMA 把 GPUVA、任务序号、context 和 token 写入 fault ring。`fault_work()` 和 `gpgpu_userptr_repair()` 核对身份，`repair_page()` 用 HMM 结果确认页和权限，并复查 notifier 代次。设备确认新根和翻译失效后才继续。如果 CPU `munmap()` 或 `mprotect()` 使原映射失效，驱动先撤销设备可达性，再 unmap DMA 并归还页。这个方案实现了**特定登记范围的同值指针语义**，CPU/GPU 仍各自有页表。GPU replay 使用项目自己的 FQ 和 MMIO 邮箱协议。 [用户页 COPY](../../../gpgpu-accel/gpgpu_userptr.c#L468) · [逐页修复](../../../gpgpu-accel/gpgpu_userptr.c#L831) · [notifier 失效](../../../gpgpu-accel/gpgpu_userptr.c#L119) · [QEMU fault record](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_replay.c#L155)

### 7.2 PRIVATE 把数据真的搬到 VRAM

开启 `private_migrate` 等能力后，`gpgpu_migrate_init()` 用 `drm_mm` 预留 VRAM 槽位，并通过 `MEMORY_DEVICE_PRIVATE` 注册 Linux MM 可追踪的页身份。页的 PFN 供 MM 记录驻留，数据实际位置由槽号算 VRAM offset。`gpgpuManagedPrefetch(PRIVATE)` 可主动请求迁移，受支持的按需路径也可尝试迁入。 [迁移池初始化](../../../gpgpu-accel/gpgpu_migrate.c#L724) · [runtime 预取](../../../gpgpu-runtime/gpgpu_runtime.c#L861)

```text
RAM → VRAM
  migrate_chunk()
    → migrate_vma_setup() 隔离源页
    → migration_copy_page() 映射 RAM，写 BAR0 维护邮箱
    → QEMU 读 PCI DMA，再写设备 VRAM
    → migrate_vma_pages() / finalize() 提交迁移结果
    → GPU 按需建立指向该 VRAM 槽的 PRIVATE PTE

VRAM → RAM
  CPU 访问 DEVICE_PRIVATE 条目产生缺页
    → to_ram() 用预留 RAM 页准备回迁
    → 独立维护通道从 VRAM 读出并 PCI DMA 写入 RAM
    → MM 完成迁移，CPU 回到原 VA 继续访问
```

这是实质数据迁移，与「SYSTEM 页留在 RAM、只补一个 PTE」是两种行为。独立维护通道不依赖原计算队列继续运行，避免回迁时需要等待已经因内存问题暂停的任务。`migration_copy_page()` 在状态读回后才撤掉这次 RAM DMA 映射。旧翻译的失效、目标页引用和 CPU/GPU 恢复必须分别确认。 [批迁移](../../../gpgpu-accel/gpgpu_migrate.c#L479) · [维护 DMA](../../../gpgpu-accel/gpgpu_migrate.c#L151) · [CPU 缺页回迁](../../../gpgpu-accel/gpgpu_migrate.c#L236) · [QEMU 维护通道](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_maint.c#L44)

## 8. 顺序缓存与回收

下面五件事经常发生在一次提交中。调试时要分别观察，各自有不同的失败表现。

| 要确认的事情 | 当前代码怎么做 | 典型问题 |
| --- | --- | --- |
| 地址可达 | `dma_map_*` 为实际访问设备建映射，`VM_BIND` 和 GPU PTE 表达该 context 的访问范围和权限。 | DMA 地址交错设备，或者 GPUVA 尚未绑定。 |
| 数据可见 | SYSTEM 走 `dma_sync_sgtable_*` 或 exporter 回调，VRAM WC 走相应 I/O 访问与交接顺序。 | 地址对了，读到的却不是生产者写完的版本。 |
| 描述符发布有序 | CPU 写 coherent ring 或页表，`dma_wmb()` 后再写门铃或控制寄存器。 | 设备已经收到通知，但先看到了尚未完整发布的数据。 |
| 旧翻译退场 | 换根或缺页修复推进 GPU 代次并失效 TLB，等待相应完成点。 | 同一 GPUVA 重绑后仍按旧翻译取数。 |
| 访问真正结束 | 驱动根据 IRQ/轮询确认终态，或先停止设备，再撤映射、unpin 并放对象引用。 | 超时就回收，设备仍能访问已复用的内存。 |

**coherent、cache sync 和 fence 各解决一个问题。** ring 和 PTE 使用 coherent 分配，驱动仍要用屏障保证先准备内容再通知设备。对持续映射的 SYSTEM 或 PRIME SG，CPU 接管还要先等待相关 fence，再同步缓存。最后释放 BO 或用户页，必须先保证设备再也用不到原地址。直接读 C 数组是否有效，还取决于 UMD 有没有做完 D2H 写回。 [门铃前屏障](../../../gpgpu-accel/gpgpu_sched.c#L609) · [PRIME cache 同步](../../../gpgpu-accel/gpgpu_prime.c#L142) · [设备终态](../../../gpgpu-accel/gpgpu_sched.c#L258) · [解除用户页映射](../../../gpgpu-accel/gpgpu_userptr.c#L70)

## 9. 按证据验证与读源码

| 想验证什么 | 现有验收和判据 |
| --- | --- |
| CPU BAR2、非页对齐的旧 DMA H2D/D2H | 阶段 2 `/gpgpu-2b-test` 用 `source + 3`、`result + 5` 做跨页传输，先从 BAR2 映射看 H2D 结果，再检查 D2H 目标数组。 [阶段 2 测试](../01-阶段2-KMD与UMD/21-阶段2-KMD测试逐项详解.md) |
| 正式 GPUVA COPY 与 kernel 读写 SYSTEM | 3E 测试含跨 context、权限、REMAP、SYSTEM 计算和跨设备导入 COPY。`17/29` 对照旧新页表，`0x6b` 验证 importer 的 backing。 [3E 测试](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L120) |
| 当前普通 H2D、计算、D2H | runtime smoke 做向量加、ReLU、GEMM 并与 CPU 参考比较。验证 UMD staging、提交、等待和最后写回。 [runtime 测试说明](22-GPGPU-runtime测试逐项详解.md) |
| 真实 32 位 DMA mask | 3F 脚本用 `force_dma32=1` 重载模块并跑真实上传、计算、下载，用例验证的是 DMA API 配置。 [3F 验收脚本](../../../gpgpu-accel/scripts/guest阶段3F验收.sh#L34) · [原始日志](../../实验记录/阶段3复审/stage3f-guest.log#L621) |
| 两设备共享 SYSTEM 页、CPU 接管顺序 | 3B 让另一进程和设备读到同一份 `0x6d`，3F 让设备写任务挂起，确认 `cpu_syncs` 在任务终态后才增长。 [3B 测试](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L364) · [3F 接管测试](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L153) · [原始验收日志](../../实验记录/阶段3复审/stage3f-guest.log#L462) |
| userptr 与真实回迁 | 4A 检查主动 COPY、设备缺页与短期 pin/map 归还。4B 检查实际 GPU 写入、PRIVATE PTE、CPU 访问后的回迁数据和引用回收。 [4A/4B 验收入口](23-GPGPU-accel测试逐项详解.md) · [PRIVATE 生命周期日志](../../实验记录/阶段4A-4B复审定稿/guest-0.log#L450) |

可先在已加载 accel 的实验 Guest 中观察下面这些只读信息。用实际 BDF 替换 `0000:00:04.0`，然后对同一设备在运行测试前后分别读取统计。

```sh
# Guest：核对 PCI 设备与驱动，-vv 会显示 BAR 和 MSI-X 等能力。
lspci -nnk -d 1234:1337
BDF=0000:00:04.0
PCI=/sys/bus/pci/devices/$BDF
lspci -vv -s "$BDF"

# 从 sysfs 确认这个设备有没有关联 Guest IOMMU group。
# 有 group 之后还需核对 domain 和翻译证据，才能判断 DMA 是否在重映射模式。
if [ -L "$PCI/iommu_group" ]; then
    readlink "$PCI/iommu_group"
fi

# 找到驱动统计。只有 debugfs 未挂载时才执行 mount。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D="/sys/kernel/debug/accel/$BDF/gpgpu"

# COPY、doorbell 与 GPU TLB 数据是累计量，按测试前后差来看。
grep -E '^(copy_bytes|doorbells|tlb_hits|tlb_misses|pte_reads) ' "$D/stats"

# 共享和用户页的活跃引用应在清理后回落，已处理的 fault 是累计量。
grep -E '^(attachments|dma_maps|userptr_pins|userptr_dma_maps|userptr_private_refs|fault_received|fault_repaired|private_pte_installs) ' "$D/stats"
```

`copy_bytes` 在驱动填 ring 时按 DMA/COPY 描述符长度累计。任务后续即使失败，计数也可能已经增加。验证结果还要看 fence 和内容比对。`pte_reads` 是 GPU 设备读 PTE 的计数，和 IOMMU 的 IOTLB 是不同层次。测试退出太快时 `userptr_pins` 或 `attachments` 可能已经归零，可结合故障与峰值计数判断中途活动。迁移位置和字节要从 MIGRATE/POLICY 或 runtime `ManagedQuery` 等接口核对。 [COPY 字节计数](../../../gpgpu-accel/gpgpu_sched.c#L573) · [debugfs 计数定义](../../../gpgpu-accel/gpgpu_debugfs.c#L16) · [迁移统计和观察方法](../../05-项目总结文档/10-阶段4A-4B任务总结报告.md#L634)

第一次读建议沿三条最短链跳转。**CPU 访问**看 `gpgpu_vram_mmap()` → `gpgpu_vram_fault()` → `gpgpu_vram_write()`。**普通任务**看 `transfer()` → `gpgpu_copy_ioctl()` → `gpgpu_mem_access()`。**主存直访**看 `emit_pte()` → `gpgpu_vm_translate()` → `pci_dma_read()`，再回头接上 PRIME 或 userptr 如何把页交给同一个翻译器。 [KMD 框架入门](26-DRM入门与GPGPU-KMD详解.md) · [KMD 调用总图](08-GPGPU-accel架构与函数调用详解.md)

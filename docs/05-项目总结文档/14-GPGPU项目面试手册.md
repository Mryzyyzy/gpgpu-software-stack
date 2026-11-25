# GPGPU 项目面试手册

[返回项目总结文档](README.md)

这份手册面向 Linux 内核驱动、用户态驱动和 BSP 岗位。先用一次向量加法介绍完整驱动链路，再从五个专题里选一到两个展开。前四个依次讲共享缓冲区、完成凭据失败、参数页优化和 PCIe bring-up。第五个单独讲 GPU 显存管理。Qwen 多轮问答放在结尾，作为端到端演示。

本文按软件栈提交 `872d241` 的当前 accel 主线梳理。阶段 2 的字符设备用于讲演进背景，三个基本功设计和常见易错点见第 6 节。性能、故障和压力结果引用项目已有验收记录。 [当前 accel](../01-学习指南/02-阶段3及之后/08-GPGPU-accel架构与函数调用详解.md) · [当前 UMD](../01-学习指南/02-阶段3及之后/09-GPGPU-UMD架构与函数调用详解.md) · [阶段 2 面试复盘](15-阶段2面试复盘手册.md)

## 小目录

- [1. 三类岗位各讲什么](#1-三类岗位各讲什么)
- [2. 用一次向量加法介绍项目](#2-用一次向量加法介绍项目)
- [3. 五个面试重点](#3-五个面试重点)
  - [重点一 · dma-buf 共享与 CPU cache 接管](#31-dma-buf-共享与-cpu-cache-接管)
  - [重点二 · VM_BIND 已接受但拿不到完成凭据](#32-vm_bind-已接受但拿不到完成凭据)
  - [重点三 · 64 字节参数的提交开销与缓存](#33-64-字节参数的提交开销与缓存)
  - [重点四 · PCIe 设备启动与第一笔 DMA](#34-pcie-设备启动与第一笔-dma)
  - [重点五 · GPU 显存管理设计](#35-gpu-显存管理设计)
    - [两级 GPU 页表的设计与实现](#352-两级-gpu-页表的设计与实现)
- [4. 高频追问和证据](#4-高频追问和证据)
- [5. 一分钟开场和准备顺序](#5-一分钟开场和准备顺序)
- [6. 附：阶段 2 KMD 的设计点与易错点](#6-附阶段-2-kmd-的设计点与易错点)

## 1. 三类岗位各讲什么

| 岗位 | 最适合开场的设计 | 用什么证明深度 | 演示或补充 |
| --- | --- | --- | --- |
| **Linux 内核驱动** | 重点一 · PRIME 共享、`dma_resv` 和 CPU cache 接管 | 重点五 · 显存 BO、GPUVM 快照与回收。偏 Linux MM 的面试可深入 HMM 回迁竞争 | CPU 接管顺序、解绑、KASAN/lockdep |
| **用户态驱动** | 重点二 · 准入后失败与独立 `sync_file` | 重点三 · 参数快照、缓存和 A/B 对照 | 逆序 Wait、D2H 收尾、真实 EMFILE |
| **BSP / 底层驱动** | 重点四 · PCIe 枚举、BAR、DMA mask、ring 与 MSI-X | 重点五中的大 BAR、显存窗口和三类设备地址 | `lspci` 前后对照、32 位 DMA mask、4 GiB 高位显存偏移 |

可用同一条提交链开场，再按岗位切到相应专题。讲每个专题时带一道真实问题和一条验证证据。

## 2. 用一次向量加法介绍项目

~~~text
应用
├── gpgpuMalloc(A/B/C) → BO_CREATE → VM_BIND → 等绑定完成
├── gpgpuMemcpyH2D(A/B)
│   └── CPU 写 SYSTEM staging → COPY 到 VRAM → 独立 fence
├── gpgpuLaunchKernel() 或 gpgpuLaunchValues()
│   ├── 在独占 64 字节快照里写 A/B/C 的 GPUVA
│   └── SUBMIT → KMD 固定 VM image，处理 BO 依赖与调度
│       └── 写 coherent ring → DMA 屏障 → doorbell
│           └── 设备按 GPUVM 翻译与执行 → IRQ/poll → fence
├── gpgpuMemcpyD2H(C) → GPU COPY 到 staging
├── gpgpuWait()
│   └── 检查 fence 终态 → CPU_PREP → memcpy 到用户数组 → CPU_FINI
└── UNMAP 并等待完成 → 归还对象引用
~~~

面试时用这一条链衔接内存和异步。**设备完成 COPY 时，D2H 只保证 staging 已完成。** 应用目标数组要等 runtime 收尾后才能读。逆序等待 B 时，runtime 会收尾链表中先前的 A，再消费 B 的记录，允许之后读取 A 的缓存状态。 [向量加实测代码](../../gpgpu-runtime/tests/gpgpu-smoke.c#L221) · [D2H 与 CPU 收尾](../../gpgpu-runtime/gpgpu_runtime.c#L345) · [逆序 Wait](../../gpgpu-runtime/gpgpu_runtime.c#L611)

## 3. 五个面试重点

每个案例按「现象 → 原因 → 设计选择 → 怎么验证」来讲。两分钟内先讲完这个闭环，再等追问细节。

### 3.1 dma-buf 共享与 CPU cache 接管

**现象。** 另一个进程已经拿到 dma-buf fd，甚至能 mmap。此时原设备上还可能有一个 COPY 正在写这个 buffer。CPU 直接读，可能读到前一次内容或尚未完成的写入。

**设计。** PRIME 共享 backing 与 reservation。CPU_PREP 或 dma-buf 的 CPU START 先等冲突 fence，然后走 backing 对应的 CPU cache 同步。CPU 读等写者，CPU 写还要等既有读者。结束时执行 FINI 或 CPU END，向设备交还访问。在跨设备导入时，每个 importer 再拿自己的 DMA 地址。项目的 PRIME 共享覆盖 SYSTEM BO，VRAM BO 明确拒绝直接 export。普通 H2D/D2H 会用 staging，所以“避免为共享再复制数据”应限定在 PRIME 的共享 backing 上。

**证据。** 测试把设备 COPY 保持在途，再让子进程对 dma-buf 发 `SYNC_START`。在硬件仍 pending、fence 尚未终态时，`cpu_syncs` 保持不变。在设备错误终态后，CPU 接管才继续、计数才增长。它验证的是时序，能解释为什么单靠 x86 上数据恰好可见无法覆盖缓存协议错误。 [PRIME 实现](../../gpgpu-accel/gpgpu_prime.c#L256) · [接管顺序测试](../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L150)

### 3.2 VM_BIND 已接受但拿不到完成凭据

**现象。** 在受控故障下同步 MAP 返回错误。完成 fd 导出失败后，runtime 的 job 链可能为空，但该 `ioctl()` 已被内核接受。在另一条故障用例中，设备也可能用错误 fence 报 `-ETIMEDOUT`。如果应用继续分配或释放 VA，会失去“现在到底是哪套映射”的可靠判断。

| 情形 | 正确处理 |
| --- | --- |
| 准入前 ENOMEM / ENOSPC | 新建 MAP 未被接受，回滚未发布对象，可以根据资源情况重试 |
| 已接受，再遇到错误 fence 或导出 fd 发生 EMFILE | 将准确错误返回本次调用，标记 LOST，后续通过 Close/Open 重建 |
| 应用有限 Wait 到期，任务仍在途 | 保活 job、fd、临时 BO，应用可以再次 Wait |

**证据。** 真实 guest 故障用例触发了完成 fence 的终态超时。另一例降低 `RLIMIT_NOFILE` 并耗尽 fd，验证完成 fd 导出失败后的隔离。Host 再对 MAP 和 UNMAP 做 8 个边界断言，确认准入拒绝与已接受后的失败能分别处理。补充对比：LLM 的逻辑 Reset 清的是 KV，底层 file LOST 时要重开并重建 BO。 [runtime bind 实现](../../gpgpu-runtime/gpgpu_runtime.c#L200) · [真实故障与回归](../03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md#L47)

### 3.3 64 字节参数的提交开销与缓存

**定位。** 每个算子的 64 字节 CPU 参数需要一个可见的 SYSTEM 快照。反复 CREATE、mmap、MAP、UNMAP，会带来 BO 和页表成本，尤其是大模型高频的小提交。

**设计。** 使用 `gpgpuLaunchValues()` 直接写 CPU 值，启用可选的单页空闲缓存。只有实际成功完成的参数页才能归还。前一任务还在途时，下一任务必须使用其他页。CPU_PREP/FINI、提交和 fence 仍保留。原 `gpgpuLaunchKernel()` 支持从可能被 GPU 更新的 args BO 取值，继续用它自己的快照路径。

**证据。** 同一矩阵每轮 64 次计算，关闭缓存时有 64 次分配、128 次 VM_BIND，开启单页后是 **1 次分配、1 次 VM_BIND**。该计时窗口结束后另做清缓存的 UNMAP。计算次数和逐元素结果一致。在同一 QEMU 构建与调度方式下，同一冻结短问的首 token 中位数从 **285.5 秒到 129.6 秒**。两组数字分别说明机制和端到端收益，统计环境是软件模拟。 [参数缓存源码](../../gpgpu-runtime/gpgpu_runtime.c#L308) · [机制对照](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md#L323) · [首 token 对照](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md#L24)

### 3.4 PCIe 设备启动与第一笔 DMA

~~~text
QEMU q35 枚举 PCIe GPGPU
  → Linux 驱动匹配 VID:DID
  → enable / 申请 BAR / 映射寄存器、VRAM 和 doorbell
  → 设置 DMA mask，分配 coherent ring，启用 Bus Master 与 MSI-X
  → CPU 填 descriptor，dma_wmb() 后写 doorbell
  → 设备 DMA/计算，更新完成状态并通知
  → IRQ 或 poll 走同一完成判定，按 seqno/error/epoch 收尾
~~~

**BSP 的亮点是能把“设备无响应”拆成可观察的层。** capability 出现在 `lspci` 中只证明设备声明了它，`Enable+` 才代表当时已启用 MSI-X。DMA mask 规定设备可寻址范围，驱动经 DMA API 拿设备地址。项目用 `force_dma32=1` 验过 coherent 与 streaming DMA 走 32 位配置，实际跑上传、计算和下载。**coherent 内存与发布屏障解决不同问题**，填好的 descriptor 要在 doorbell 通知前按序对设备可见。 [probe](../../gpgpu-accel/gpgpu_drv.c#L311) · [DMA mask 和诊断](09-阶段3C-3F任务总结报告.md#L345) · [PCI 状态对比](../01-学习指南/05-加载驱动前后PCI状态对比.md#L30)

在已启动并装好相应驱动的 **Buildroot guest** 里，可以运行下面的命令观察 PCI 和驱动状态。

~~~sh
# 看 GPGPU 的 BAR、Bus Master 和 MSI-X 状态，-s 按设备地址筛选。
lspci -vv -s 00:04.0

# 核对设备绑定和 BAR 范围，BAR 范围是 guest CPU 物理资源，不是 GPUVA。
readlink /sys/bus/pci/devices/0000:00:04.0/driver
cat /sys/bus/pci/devices/0000:00:04.0/resource

# 统计驱动相关的中断，再与任务完成计数一起看。
grep -Ei 'gpgpu|00:04.0' /proc/interrupts

# 如尚未挂载，挂载内核的 debugfs，再查作业、映射、页表和 CPU 访问。
grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs none /sys/kernel/debug
DBG=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
grep -E '^(contexts|mappings|vram_bytes|pt_bytes|cpu_syncs|userptr_pins|submitted|finished|irq|poll) ' "$DBG/stats"
~~~

正常顺序是先看 PCI 枚举与驱动绑定，再看 job 是否发布、设备是否完成、数据是否正确，最后查资源能否回收。此项目的 bring-up 和竞争验证基于 QEMU PCIe 与 x86_64 guest。真实板卡的链路训练、SMMU/ATS/PRI/PASID 和非一致性平台的 cache 行为属于另外的验证范围。 [阶段 3F 验证范围](09-阶段3C-3F任务总结报告.md#L643)

如果面试官关注底层内存系统，可以从 DMA 地址继续展开重点五，再选 HMM/PRIVATE 回迁竞态作为进阶题。

### 3.5 GPU 显存管理设计

**单独讲这题可以从 64 MiB 扩到数 GiB 的问题切入。** 显存容量扩大后，设备仍用 32 位 GPUVA，宿主也无需一开始就把显存全触达。解决思路是把显存 backing 的分配、GPUVA 映射、应用驻留策略分开处理。讲解按「分配什么 → GPU 怎么访问 → 旧映射何时能释放 → 资源紧张时如何处理」展开。

**面试速讲。** 我在 KMD 用 `drm_mm` 分配显存区间，用 GEM 管引用，清零后才把 BO handle 交给应用。每个打开的 file 有自己的 GPUVM，`VM_BIND` 把 BO 的某个区间映射进去，旧任务保留原页表快照。显存扩到 8 GiB 后，UMD 只映射当前使用的 view，所以 32 位 GPUVA 仍能落到 4 GiB 以上的 backing 偏移。验收用同一页做写入、解除映射、重绑和读回，并检查新 BO 复用同一区间时读零。

#### 3.5.1 数据放在哪，谁在分配

| 对象 | 本项目的分配机制 | 面试时需要讲清 |
| --- | --- | --- |
| **VRAM BO** | KMD 用 GEM 包住对象，用 `drm_mm` 在 BAR2 对应的显存空间选一段偏移。清零成功后发布 handle | `drm_mm` 管区间，GEM 管对象、引用和 handle。两者配合决定何时可安全复用显存 |
| **SYSTEM BO** | DRM GEM shmem 提供系统页，驱动通过 SG/DMA 映射让设备访问 | 页可以离散，GPUVA 可连续。runtime 常用它作上传下载 staging 和参数快照 |
| **命令 ring / 设备页表** | 驱动为硬件使用的一致性结构分配 DMA 内存 | CPU 地址用于填写，DMA 地址交给设备。描述符和页表发布仍需要对应顺序约束 |
| **大 storage / 小 view** | 一个大 VRAM BO 留作 backing，只把某个 `bo_offset + length` 绑定到有限 GPUVA 窗口 | 同一 backing 可换窗口或建立多个 view，最后一个 view 释放后才允许 Free storage |
| **Managed userptr** | 登记一段 CPU VA，按任务建立 SYSTEM 镜像或为已迁入的 PRIVATE 页建立 VRAM 映射 | 页的驻留和地址授权随缺页、失效和任务结束变化。它有独立的生命周期 |

**显存分配的验证点是新对象读零和失败不发布。** 分配先占 `drm_mm` 节点，再按设备模式清零，成功才创建可见 handle。稀疏显存路径用分段零化，清零失败会归还节点。对象释放以最后引用为界，handle、CPU VMA、GPUVM image 和在途 job 可能分别保有引用。除了显存总容量，项目还限制每个 file、单 BO、SYSTEM 与页表预算。 [GEM 创建](../../gpgpu-accel/gpgpu_gem.c#L668) · [VRAM 分配与清零](../../gpgpu-accel/gpgpu_gem.c#L583) · [容量与权限契约](../02-接口协议/06-gpgpu-vram-v1.md)

这里有两次区间选择。KMD 的 `DRM_MM_INSERT_BEST` 从全设备 VRAM 空间选择空洞。UMD 在当前 file 的高半 GPUVA 有序链表上做首适配，选择虚拟地址。分配失败时，显存配额、找不到足够连续的显存区间，以及虚拟地址窗口不足都可能是原因，应分别观察。 [显存区间](../../gpgpu-accel/gpgpu_gem.c#L583) · [UMD GPUVA 首适配](../../gpgpu-runtime/gpgpu_runtime.c#L251)

#### 3.5.2 两级 GPU 页表的设计与实现

**两级页表属于 GPGPU 设备 ABI v2。** 软件栈的 UMD 选 GPUVA，内核驱动建立页表，QEMU 设备逐级查表。协议头定义每一位的含义，驱动和设备各持同样的定义。阶段 3D-1 的任务记录详细解释了设备地址翻译的设计过程。 [设备 ABI v2](../02-接口协议/04-gpgpu-device-abi-v2.md#2-gpuva-与页表) · [阶段 3D-1 设计过程](08-阶段3A-3B-3D1任务总结报告.md)

| 想知道什么 | 从哪里读 |
| --- | --- |
| 页表项长什么样，地址位和权限位怎么分 | [软件栈的 ABI 定义](../../include/hw/gpgpu_abi_v2.h#L73) · [QEMU 的同份定义](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_abi_v2.h#L73) |
| 谁分配页表、谁填 PDE/PTE | `pt_alloc()` 分配 DMA 可见的表，`emit_pte()` 按映射逐页写表。 [内核建表](../../gpgpu-accel/gpgpu_vm.c#L25) · [填表](../../gpgpu-accel/gpgpu_vm.c#L310) |
| 什么时刻把根交给设备 | `gpgpu_run_job()` 调用 `gpgpu_vm_install()`。切换 context 时写 `CTX_ROOT_LO/HI`，同 context 换根时提交 `VM_BIND(REPLACE)`。 [安装页表根](../../gpgpu-accel/gpgpu_vm.c#L526) |
| QEMU 怎么根据 GPUVA 找到数据 | `gpgpu_vm_translate()` 查 TLB，未命中则经 `pci_dma_read()` 读一级和二级表并校验权限。 [设备查表](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71) |

**表的大小和数据页的大小分别计算。** GPUVA 共 32 位，4 KiB 数据页需要 12 位页内偏移，剩余 20 位拆成两个 10 位索引。每一级都有 1024 个条目，每个条目是一个 8 字节小端数，因此根表和每张 L2 都是 **8 KiB，要求 8 KiB 对齐**。一张 L2 可映射 `1024 × 4 KiB = 4 MiB` 的 GPUVA，只有对应地址区域需要映射时才分配它。比如一个页表快照只映射很小的一段、且完全落在一个 4 MiB 区间时，硬件表本身只需一张根表和一张 L2，共 16 KiB。 [表大小和对齐](../../include/hw/gpgpu_abi_v2.h#L14) · [按需建立 L2](../../gpgpu-accel/gpgpu_vm.c#L310)

~~~text
32 位 GPUVA
31                22 21                12 11                  0
+-------------------+--------------------+---------------------+
| 一级索引  10 位    | 二级索引  10 位     | 页内偏移   12 位    |
+-------------------+--------------------+---------------------+

当前 context 的 root_dma
  └── root_dma + 一级索引 × 8 → 读 PDE，得到 L2 表的 DMA 基址
      └── L2 DMA 基址 + 二级索引 × 8 → 读 PTE，得到数据页基址和 R/W/X
          └── 数据页基址 + 页内偏移 → 最终设备访问地址
~~~

| 位 | 一级目录项 PDE | 二级叶项 PTE |
| --- | --- | --- |
| 0 | VALID | VALID |
| 1 | TABLE，置 1 | 置 0 |
| 2–4 | 置 0 | R/W/X，分别允许读、写、取指 |
| 5 | 置 0 | VRAM。0 表示 SYSTEM DMA 地址，1 表示 VRAM 偏移 |
| 6–11 | 保留，置 0 | 保留，置 0 |
| 12–63 | L2 表的 DMA 基址 | 4 KiB 对齐的数据页基址 |

例如一个 view 把 **显存偏移 `0x100000000`** 的一页映射到 **GPUVA `0x80001000`**，GPU 要读 `0x80001234`。下面假设根表 DMA 基址为 `0x00100000`，L2 表 DMA 基址为 `0x00200000`，便于手算。

1. 一级索引 `0x80001234 >> 22 = 0x200`。查 `root[0x200]`，PDE 放在 DMA 地址 `0x00101000`，值为 `0x00200003`，低位 `0x03` 代表 VALID 和 TABLE。
2. 二级索引 `(0x80001234 >> 12) & 0x3ff = 1`。查 `L2[1]`，PTE 放在 DMA 地址 `0x00200008`。若这页是可读写的 VRAM，PTE 值为 `0x000000010000002d`，低位 `0x2d` 代表 VALID、R、W 和 VRAM。
3. 取 PTE 中的页基址，再加页内偏移 `0x234`，实际读 **VRAM 偏移 `0x100000234`**。若叶项标记为 SYSTEM，最后得到的就是 PCI DMA 地址，设备通过 DMA API 访问对应的数据。

**内核建表与设备查表的调用顺序**

~~~text
guest KMD 建表
  gpgpu_vm_bind_ioctl()
    └── gpgpu_vm_batch() → gpgpu_vm_batch_build()
        └── gpgpu_bo_dma_pages() → emit_pte()
            ├── 必要时 pt_alloc() 分配 L2，向根表写 PDE
            └── 将 backing 地址和权限编码为小端 PTE
  调度时 gpgpu_vm_install() 发布根表地址

QEMU 设备在取指或访问数据时查表
  gpgpu_mem_prepare() → gpgpu_vm_translate()
    ├── TLB 命中：用保存的 PTE，按本次 R/W/X 重新校验
    └── TLB 未命中：gpgpu_vm_read_pte() 读 PDE，再读叶 PTE
  根据叶项选择 SYSTEM 或 VRAM，并加页内偏移
~~~

驱动用 DMA API 得到 SYSTEM 页和页表的设备地址。设备会检查表项格式、地址范围以及本次访问权限，跨 4 KiB 页的访问逐页检查。同一个 GPUVA 在不同 context 中可以得到不同物理页。这里的 GPU 页表由 GPGPU 的设备端遍历，CPU 页表负责 CPU VA，IOMMU 如在 DMA 路径上则继续负责设备 DMA 地址翻译。 [批量建表](../../gpgpu-accel/gpgpu_vm.c#L350) · [跨页翻译检查](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L169) · [IOMMU 边界](10-阶段4A-4B任务总结报告.md#L84)

面试可以举两个测试说明这套逻辑怎样验。一个让两个 context 对同一个 GPUVA 读到各自的内容。一个让访问跨到第二页并触发权限错误。进一步追问 TLB 记录何时失效，再看下一小节的换根 ACK。 [QTest 源码](../../../qemu-camp-2026-exper-Mryzyyzy/tests/qtest/gpgpu-gpuvm-test.c) · [已有多 context 记录](../实验记录/阶段6性能优化/qtest-idle/071-multi-context.log) · [已有跨页写权限记录](../实验记录/阶段6性能优化/qtest-idle/043-second-page-write.log)

**回到需要区分的地址层级**

~~~text
应用与 UMD
  gpgpu_buffer + 对象内偏移
      └── 当前 file 的 GPUVA + 偏移
          └── QEMU 设备 GPUVM / TLB，检查 R/W/X
              ├── SYSTEM 叶：设备 DMA 地址 + 页内偏移 → guest 系统页
              └── VRAM 叶：显存偏移 + 页内偏移 → 设备 BAR2 backing

CPU mmap 路径
  CPU 用户 VA → Linux CPU 页表 → SYSTEM RAM 页或 VRAM 的 WC 映射
~~~

**32 位 GPUVA 可以访问 4 GiB 以上的显存偏移。** 宽度限制的是单个虚拟地址窗口。比如在一个 8 GiB 配置中，`StorageMap` 可以把 storage 内 `0x100000000` 起始的一页映射到 `0x80000000`。kernel 仍用 32 位 GPUVA，PTE 最终指向高位 backing。还要分清 **BAR/VRAM 公布的容量**、**本 file 的资源配额** 与 **QEMU 宿主实际 RSS**。项目按访问触达宿主 backing，原始实验中 8/16 GiB 配置显存映射初始 RSS 为 0，写入 64 MiB 后约增长到 64 MiB，全局 reset 后回到 0。这个 RSS 指显存 VMA。 [storage/view 实现](../../gpgpu-runtime/gpgpu_runtime.c#L960) · [高位、重绑与 RSS 实测](../03-实现与复审/阶段5-算子与模型/01-阶段5P实现记录.md#L32)

#### 3.5.3 GPUVM 为什么选快照，谁持有旧页表

| 状态 | 属于谁 | 解决什么问题 |
| --- | --- | --- |
| `planned` | 当前 file 已接受的映射计划 | 后续提交基于最新已接受计划进行校验和排队 |
| job 的 `image` | 已提交的具体作业 | 固定提交时看到的映射与 BO 引用 |
| `active` | 设备实际安装的根 | 表示硬件正在使用哪组页表与代次 |

`VM_BIND` 先构建完整新 image，再随着任务有序安装。旧提交继续持有自己那代 image。换根或失效完成得到设备确认后，旧设备访问路径才算消失，随后可归还相应 BO、DMA 映射和页表引用。设计收益是**批次失败易回滚，正在运行的 job 有稳定的视图**。代价是普通 VM_BIND 重建快照，多个小 BO 频繁绑定时成本会放大。同 image 可复用根和 TLB，可选的 L2 COW 针对 managed 临时根。 [VM_BIND 构建](../../gpgpu-accel/gpgpu_vm.c#L350) · [快照、代价与复用](07-阶段3任务总结报告.md#L50)

白板上可以只画两个 job。A 使用旧根，B 需要新绑定。让 A 保住旧 image，按序发布新根，收到设备确认，再回收旧根。若面试官问“为什么不直接改活跃 PTE”，就从**在途设备读表、TLB 旧翻译、撤权和多操作回滚**四点回答。

#### 3.5.4 共享、同址和迁移怎么区分

| 能力 | 解决的问题 | 向下追一层 |
| --- | --- | --- |
| **dma-buf / PRIME** | 另一 file 或设备访问同一 SYSTEM backing | 导出 fd，跨设备 attach 并按 importer 设备 map SG，沿用同一 `dma_resv`。导入后独立建 GPUVA |
| **HMM 同址 SYSTEM** | GPU 访问应用登记的 CPU 地址 | HMM 查 CPU 页，短期 pin 保活，DMA map 给设备地址，填临时 GPU PTE，失效后撤权再 unpin |
| **DEVICE_PRIVATE 迁移** | 同一逻辑页在 GPU 或 CPU 访问时改变驻留 | Linux `migrate_vma` 与驱动迁移池协同，DMA 把数据搬入 VRAM。普通 CPU 读取触发回迁 |
| **普通上传下载** | 普通数组与 VRAM BO 交换数据 | 通过独占 SYSTEM staging，D2H 还要 CPU memcpy。普通 Qwen 权重 resident 主要使用 storage/view |

~~~text
Managed SUBMIT → GPU fault
  → 暂停并核对 context/代次/任务及 fault token
  → HMM 查页并复验映射
  ├── SYSTEM：短期 pin → DMA map → 构造 SYSTEM PTE
  └── PRIVATE：核对页与槽身份 → 持页引用 → 构造 VRAM PTE
  → 更新 GPU 页表，完成所需的 TLB 维护并获 ACK
  → RESUME，从原执行点继续
~~~

**反方向也要讲。** CPU 的 munmap、权限变化或回迁可能使 GPU 缓存的映射失效。驱动用 `mmu_interval_notifier` 和租期管理撤权，先确认设备旧访问已停止或不可达，再归还 DMA 映射和页引用。迁移池有容量限制，显式软预取可按访问位采样选择冷页，CPU 刚回迁的页有冷却时间，避免来回搬。应急回迁 RAM 是实打实的空间开销。普通 GEM VRAM BO 仍按 GEM 生命周期管理，采样 LRU 作用于 PRIVATE 迁移池。 [USERPTR 修页](../../gpgpu-accel/gpgpu_userptr.c#L831) · [迁移实现](../../gpgpu-accel/gpgpu_migrate.c#L479) · [回迁、撤销与代价](10-阶段4A-4B任务总结报告.md#L145)

#### 3.5.5 进阶追问：HMM 查页后，页身份又变了

**场景。** GPU 缺页后，worker 已看到一页的 PRIVATE PFN。它还没取引用和安装 PTE 时，CPU 就可能缺页回迁。原 VRAM 槽随后被另一页复用。此时只检查一次“这是 PRIVATE 页”就继续，会把过期快照当作当前有效的物理身份。

**设计。** 在短期 lease 下重新验证 notifier 序号、登记代次和页槽身份，再取引用及 VRAM offset。锁外准备可睡眠的资源，锁内复验并发布。CPU 侧撤销或回迁前，先使旧设备访问不可达，再归还映射和引用。CPU 回迁用独立的设备维护通道，避免排在正在等待补页的普通 ring 任务后面。

**证据。** 复审测试在“已取快照、尚未装页”时停住 worker，让 CPU 回迁原页，再用另一页复用槽。恢复后原页数据从 **9 变 10**，另一页仍是 **123**，同时核对 retry 增长。这是有意构造的竞态回归，复盘中保留了它的验证范围。可再补一个退化策略：池满时可走 SYSTEM，已承诺的 PRIVATE 页有回迁目标页预算。 [竞态源码](../../gpgpu-accel/tests/gpgpu-private-review-test.c) · [复审与观测](10-阶段4A-4B任务总结报告.md#L380) · [回迁预算](10-阶段4A-4B任务总结报告.md#L417)

## 4. 高频追问和证据

| 问题 | 用本项目回答 |
| --- | --- |
| `kzalloc` 与 `dma_alloc_coherent` 有什么区别？ | 前者用于驱动元数据。coherent 分配给 CPU 地址和设备 DMA 地址，适合共享 descriptor 或设备页表。普通已分配内存用于传输要走适用的 DMA mapping。coherent 发布仍需内存顺序约束 |
| BO 与 GPUVA 是一个东西吗？ | BO 管 backing 和生命周期，GPUVA 是一套 VM 里的映射。同一 storage 可以按不同位置建 view，不同 file 相同的 GPUVA 数值也可以指向不同对象 |
| 两个进程分享一个 dma-buf，怎么防止同时读写冲突？ | 内核通过共享 `dma_resv` 加入冲突依赖，通过 fence 看完成。CPU 另遵循访问开始/结束协议。若双方有应用层并发写入，还需应用约定访问顺序 |
| SYS 页内容不复制就能让 GPU 使用吗？ | PRIME 可共享已存在的 SYSTEM backing，managed SYSTEM 可在 GPU fault 后映射登记的 CPU 页。普通用户指针上传下载有 staging，PRIVATE 迁移也会搬数据 |
| GPUVM、HMM、IOMMU 分别在做什么？ | GPUVM 是设备的 GPUVA 翻译。HMM 帮驱动观察和维护 CPU 映射对应的页。IOMMU 在具备该配置时处理设备 DMA 地址翻译和隔离 |
| 显存满了怎么办？ | 普通 BO 按区间及配额分配，资源不足会明确失败。PRIVATE 池可以按策略驱逐或保留 SYSTEM。模型还可在创建时选 STREAM，并用 tile 减少显存驻留需求 |
| 关闭 fd 就能释放 GPU 内存吗？ | 关闭 fd 结束该 file 的操作入口，已持有的 BO、VMA、dma-buf、VM image 和在途 job 引用还能延长对象生命。排空访问、撤映射后，最后引用决定何时释放 |
| 为什么要停 DMA / 等失效 ACK 才解除映射？ | GPU 可能还持有旧页表项或 TLB 翻译。先归还页，后续 DMA 就可能访问已被别人复用的 backing |
| 你做了 GPU 内存管理器或 TTM 吗？ | 项目用 GEM shmem、`drm_mm`、DRM GPUVM、自己的设备页表和 HMM 迁移池。说明每层管理的对象和取舍，普通 BO 与 PRIVATE 页池要分别讲 |

准备现场能打开的三份证据。**一段源码**讲实现，**一个负例**讲故障，**一张对照表**讲结果。内核岗位可选 `gpgpu_vm_batch_build()`、共享 CPU 接管顺序和 HMM 重试。UMD 岗位可选 `bind_one()`、真实 EMFILE 与参数页次数。BSP 岗位可选 `gpgpu_probe()`、IRQ/poll 恢复和 32 位 DMA 验证。 [阶段 3 代码与问题索引](07-阶段3任务总结报告.md#L72) · [阶段 4 验收证据](../实验记录/阶段4A-4B复审定稿/README.md) · [阶段 5P 验收证据](../实验记录/阶段5P/README.md)

## 5. 一分钟开场和准备顺序

> 我做的是一个基于 QEMU 的 PCIe GPGPU 原型，覆盖设备模型、Linux DRM/accel 驱动和用户态 runtime。早期跑通 PCIe、DMA 和 MSI-X，后来加入 GEM/PRIME、每个 file 的 GPUVM 和 fence。一次任务从用户态提交，经内核调度、设备执行，再到完成确认和资源回收。我准备了两个能展开的例子，比如 dma-buf 共享后 CPU 如何安全接管，以及 64 字节参数页怎样通过复用减少 VM_BIND。最后用 Qwen 多轮问答验证整条链路。

内核岗从 PRIME 或 GPUVM 隔离展开。UMD 岗从错误收尾或参数缓存展开。BSP 岗先讲第一笔 DMA，遇到地址空间和大 BAR 的追问，再讲显存管理专题。按自己的实际职责调整开场。

**准备顺序**

1. 先画一次完整提交，说明 PCI 设备、UMD、KMD 和设备分别做了什么。
2. 从五个专题选一个主讲案例和一个备选，分别准备现象、设计、验证。
3. 若要讲显存管理，用第 3.5 节画出 `BO backing → view → GPUVA`，再手算一次 4 GiB 高位偏移。
4. 最后把测试日志、性能对照和问答演示准备好，用于回答追问。

[当前 UMD 源码路线](../01-学习指南/02-阶段3及之后/09-GPGPU-UMD架构与函数调用详解.md) · [当前 accel 源码路线](../01-学习指南/02-阶段3及之后/08-GPGPU-accel架构与函数调用详解.md) · [交互与演示源码路线](../01-学习指南/02-阶段3及之后/12-GPGPU-Chat架构与函数调用详解.md)

## 6. 附：阶段 2 KMD 的设计点与易错点

阶段 2 的 `/dev/gpgpu0` 不追求大而全，但三个基本功很适合回答“驱动基础是否扎实”：**两条 DMA 地址路径、ring 的发布/完成模型、用 Linux genalloc 管显存**。一句话版本：

> 阶段 2 用 16 KiB coherent ring 发布 64 字节 descriptor，设备按 `ring->dma` 取命令；命令里的 SYSTEM 侧写 `sg_dma_address()`，VRAM 侧写 `bo->offset`。ring 用单调 head/tail 和 FENCE seqno 管理，完成以 `completed_seqno` 为准，中断只负责提醒。显存用 `gen_pool` 按 4 KiB 粒度分配偏移，`gen_pool_alloc_algo()` 返回 `bo->offset`，handle 和 mmap token 只做权限隔离。

### 6.1 两条 DMA 地址路径

一笔 H2D 有两层地址，不能混：

```text
第一层：设备取命令
  BAR0 QUEUE_BASE_LO/HI = ring->dma
  设备：pci_dma_read(ring->dma + slot*64) → 64 B descriptor

第二层：设备搬数据
  descriptor.src_space = SYSTEM(0)
    src_addr = sg_dma_address(sg)      ← 用户页的 DMA 地址
  descriptor.dst_space = VRAM(1)
    dst_addr = bo->offset + bo_offset  ← 模拟显存偏移
```

| 地址 | 指向 | 放在哪里 | 关键点 |
| --- | --- | --- | --- |
| `ring->dma` | 16 KiB descriptor 数组 | BAR0 `QUEUE_BASE` | 只用于取命令 |
| `sg_dma_address(sg)` | 被 pin 的用户页 | descriptor 的 SYSTEM 侧 | 由 `dma_map_sgtable()` 产生，不是 `ring->dma` |
| `bo->offset + bo_offset` | 显存里的 BO | descriptor 的 VRAM 侧 | 设备用 `s_vram_ptr + offset` 访问 |

**面试口径：** “`ring->dma` 和 `sg_dma_address()` 都是 DMA 地址，但生命周期和用途不同：前者是长期 coherent ring 的地址，后者是单笔 job 的流式映射。descriptor 里的 `src_space/dst_space` 决定这个字段是 DMA 地址还是 VRAM 偏移。”

### 6.2 ring 的设计

- **本体**：`dma_alloc_coherent()` 分配 `256 × 64 B = 16 KiB`，在 guest RAM，不在 BAR0/VRAM。
- **寄存器**：BAR0 存 `QUEUE_BASE_LO/HI`、`QUEUE_SIZE`、`QUEUE_HEAD`；BAR4 写 doorbell。
- **计数**：`head_shadow/tail_shadow` 单调递增，数组下标 `counter & (entries-1)`，已用槽位 `tail - head`。
- **发布**：先合并相邻 SG、算出整单槽数、一次性预留；写 N 条 DMA + 1 条 FENCE；`dma_wmb()` 后只敲一次 doorbell。
- **完成**：DMA job 的 FENCE seqno 是 `terminal_seqno`；COMPUTE 用计算 descriptor 的 seqno。IRQ 线程重新读 `completed_seqno`（高-低-高），覆盖终态才把 job 放入完成 FIFO。
- **等待**：`WAIT(job_id)` 查指定 job，`poll` 看有无完成记录，`REAP` 取走并释放；用户 job 由 IRQ 线程刷新完成边界后入 FIFO，队列自检则直接读 `completed_seqno` 轮询。

**为什么好：** 发布是事务边界，不会出现“半个 job 已写进 ring、后半个没空间”；完成以设备 seqno 为事实，不依赖 IRQ 次数；一个 job 一次 doorbell，中断合并也不会误判。

### 6.3 显存：Linux genalloc (`gen_pool`)

- `gen_pool_create(PAGE_SHIFT, -1)`：最小粒度 4 KiB，一个 bit 管一个页。
- `gen_pool_add(pool, 0x10000, vram_size - 0x10000, -1)`：低 64 KiB 留给 probe 自检，可分配区间从 `0x10000` 开始。
- `gen_pool_alloc_algo(..., gen_pool_best_fit, ...)`：按位图找连续空闲 bit，优先小空洞，返回 **VRAM 偏移**，不是 CPU 指针。
- `gen_pool_free(pool, bo->offset, bo->size)`：最后一个 BO 引用消失时归还区间。
- 返回 0 表示失败，所以池从 `0x10000` 开始，合法分配不会和“失败 0”混淆。

BO 这一层再叠两套编号：

| 值 | 用途 |
| --- | --- |
| `handle` | ioctl 查 BO：`MEMCPY`、`SUBMIT`、`BO_DESTROY` |
| `mmap token` | `mmap_offset = token << PAGE_SHIFT`，只用于 `mmap()` 查表 |
| `bo->offset` | 真正的 VRAM 偏移，用户看不到 |

`BO_DESTROY` 只删 handle/token 表项；VMA 和在途 job 还持有 `kref`，最后一份引用才 `gen_pool_free()`。

**为什么好：** `gen_pool` 管的是“设备地址区间”，不需要 `struct page`、不经过页分配器，适合 VRAM、片上 SRAM、固定 I/O 窗口；best-fit 优先填小空洞、保留大连续区间，代价是扫描更久，仍可能留下小碎片。

### 6.4 常见追问

| 追问 | 回答 |
| --- | --- |
| ring 为什么放 guest RAM？ | 放 BAR0 会把每次 descriptor 写变 MMIO；放 VRAM 会占显存且 ring 是控制面数据。放 guest RAM 正好利用 PCIe Bus Master DMA，BAR0 只存 `ring->dma` |
| 为什么用 seqno，不数 IRQ？ | IRQ 会合并、丢失、早到；`completed_seqno` 是设备推进的事实，队列自检/ring 等待会主动读它确认，用户 WAIT 则依赖 IRQ 线程推进完成 FIFO |
| 为什么 handle 和 token 分开？ | ioctl 需要 BO 编号，`mmap` 需要页对齐的查找键；两者都只在当前 file 有效，用户拿不到全局 VRAM 偏移 |
| `gen_pool_alloc_algo()` 返回 0 怎么办？ | 0 表示失败；池从 `0x10000` 开始，合法偏移不会为 0。这也是低 64 KiB guard 的第二个理由 |
| genalloc 能管 SYSTEM BO 吗？ | 不适合。SYSTEM 需要普通页、DMA 映射和 shmem/PRIME 语义；阶段 2 的 gen_pool 只适合“有地址但不是页分配器管理”的设备内存 |

### 6.5 DMA 建表最容易错的几个点

面试里问“用户态地址怎么给设备用”，不要只答 `dma_map_sgtable()`。完整顺序是：

```text
access_ok 校验
  → page_start = user_ptr & PAGE_MASK
  → npages = ceil((bytes + offset_in_page(user_ptr)) / PAGE_SIZE)
  → pin_user_pages_fast(page_start, npages, ...)
  → sg_alloc_table_from_pages(..., page_offset, bytes, ...)
  → dma_map_sgtable(..., direction, ...)
  → descriptor 写 sg_dma_address()
  → 挂入 pending_jobs
  → dma_wmb()
  → 写 BAR4 doorbell
```

最关键的三行：

```c
page_offset = offset_in_page(user_ptr);
span = bytes + page_offset;
npages = DIV_ROUND_UP_ULL(span, PAGE_SIZE);
```

`bytes = 8192`、页内偏移 `p != 0` 时，`span = 8192 + p`，所以需要 **3 页**，不是 2 页：

```text
第一页 4096-p 字节 + 第二页 4096 字节 + 第三页 p 字节
```

如果把 `npages` 写成 `DIV_ROUND_UP(bytes, PAGE_SIZE)`，最后一页不会被 pin，DMA 要么越界，要么丢掉最后 `p` 字节。

对应代码：[page_offset/span/npages](../../gpgpu-kmd/gpgpu_dma.c#L126) · [pin 用户页](../../gpgpu-kmd/gpgpu_dma.c#L160) · [SG 建表](../../gpgpu-kmd/gpgpu_dma.c#L171) · [DMA 映射](../../gpgpu-kmd/gpgpu_dma.c#L177)。

ring 发布的最后一步也有顺序：**写 descriptor → 挂 `pending_jobs` → `dma_wmb()` → 写 BAR4 doorbell**。doorbell 是 MMIO 写，设备收到后按 `ring->dma` 去取描述符；如果描述符还没对设备可见，就会读到旧的或半写的命令。`dma_wmb()` 不是 `dma_map_sgtable()`，它保证的是普通内存写先于 doorbell 的 MMIO 写。

| 易错点 | 错误写法 | 后果 | 正确做法 |
| --- | --- | --- | --- |
| 直接把用户指针给设备 | descriptor 里写 `user_ptr` | 设备没有进程页表，地址非法 | pin + `dma_map_sgtable()`，写 `sg_dma_address()` |
| 不校验地址或长度 | 直接 pin 或加偏移 | 非法用户地址、整数回绕绕过校验 | `access_ok()` + `check_add_overflow()` |
| 按 `bytes` 算页数 | `DIV_ROUND_UP(bytes, PAGE_SIZE)` | 非页对齐时少 pin 最后一页 | `span = bytes + page_offset` 后再向上取整 |
| 把 `user_ptr` 当页首用 | `pin_user_pages_fast(user_ptr, ...)` 且 `npages` 按 `bytes` 算 | 内核虽会向下取整，`npages` 仍可能少一页 | 显式算 `page_start` 和 `page_offset`，页数用 `span` |
| 部分 pin 成功不清理 | 直接返回错误 | 已 pin 的页泄漏 | 先 unpin 已成功的那部分 |
| SG 建表漏 `page_offset` | `sg_alloc_table_from_pages(..., 0, bytes, ...)` | 第一页从页首开始搬，数据整体错位 | 传 `page_offset` 和 `bytes`，首尾页用部分长度 |
| 用 `page_to_phys()` 取设备地址 | `page_to_phys(pages[i])` | IOMMU 下地址错误 | 用 `dma_map_sgtable()` 后的 `sg_dma_address()` |
| D2H 不加写权限、不标脏 | `FOLL_WRITE` 和 `unpin_user_pages()` 都省掉 | 设备写只读页或 COW 页，CPU 可能看不到结果 | D2H 带 `FOLL_WRITE`，完成后 `unpin_user_pages_dirty_lock(..., true)` |
| DMA 方向写反 | H2D 用 `DMA_FROM_DEVICE` | 缓存/IOMMU 方向错误 | H2D `DMA_TO_DEVICE`，D2H `DMA_FROM_DEVICE` |
| 释放顺序随意 | 先 `sg_free_table()` 再 `unmap` | DMA 访问已释放的 SG 或页 | `unmap → free SG → unpin → put BO` |
| 映射失败不区分状态 | 直接 `sg_free_table()` 或 `unmap` | 未映射也 unmap，或资源泄漏 | `mapped` / `sgt_ready` 标志 + 幂等释放 |
| 不持有 BO 引用 | 只记 `bo->offset` | 完成前 VRAM 被 `gen_pool` 复用 | `gpgpu_bo_lookup()` 持有，完成后 `put` |
| 完成前就 unmap | DMA 还在跑就释放 | use-after-free | `terminal_seqno <= completed` 或 reset 停止设备后再释放 |
| 用 `for_each_sgtable_sg` 取 DMA 地址 | 遍历 `orig_nents` | 拿到 page 而不是 DMA 地址 | 用 `for_each_sgtable_dma_sg` 遍历 `nents` |
| 把 `npages` 当描述符数 | 用 `npages` 预留 ring 槽位 | 预留数和实际写入数不一致，可能半提交 | 两遍合并相邻 DMA 段，`needed = DMA 段数 + FENCE` |
| doorbell 顺序错误 | 先写 BAR4，或没挂 `pending_jobs` / 没 `dma_wmb()` | 设备读到旧描述符，或快速完成 IRQ 找不到 job | 写 descriptor → 挂 `pending_jobs` → `dma_wmb()` → 写 BAR4 |

一段能背下来的面试回答：

> 用户态地址不能直接给设备。先 `access_ok` 校验，再从 `user_ptr & PAGE_MASK` 开始 pin `ceil((bytes + offset_in_page(user_ptr)) / PAGE_SIZE)` 页；然后用 `sg_alloc_table_from_pages()` 带上 `page_offset` 和 `bytes` 组 SG，`dma_map_sgtable()` 得到 `sg_dma_address`。H2D 用 `DMA_TO_DEVICE`，D2H 用 `DMA_FROM_DEVICE` 并带 `FOLL_WRITE`、unpin 时标脏。发布时先写 descriptor、挂 `pending_jobs`，`dma_wmb()` 之后再写 BAR4 doorbell；完成后严格逆序 `unmap → free SG → unpin → put BO`。

**为什么容易错：** 用户缓冲区通常不是页对齐的，`bytes` 和 `npages` 不是一回事；`page_offset` 既影响 pin 的起始页，也影响首尾 SG 的长度。测试里故意用 `source + 3`、`result + 5`（相对 `malloc` 基址）和 8192 字节，就是为了让传输跨 3 页，逼出“少 pin 一页”或“SG 偏移错位”的 bug，见 [gpgpu-2b-test.c:135](../../gpgpu-kmd/tests/gpgpu-2b-test.c#L135)。另外，发布顺序不能反：doorbell 是 MMIO 写，必须排在 descriptor 和 `dma_wmb()` 之后。

[阶段 2 地址与 DMA 详解](../01-学习指南/01-阶段2-KMD与UMD/30-阶段2-KMD内存与DMA地址详解.md#bo-alloc) · [DMA 建表与描述符匹配](../01-学习指南/01-阶段2-KMD与UMD/31-阶段2-KMD-DMA建表与Ring描述符匹配详解.md) · [阶段 2 调用链](../01-学习指南/01-阶段2-KMD与UMD/13-阶段2-KMD架构与函数调用详解.md#5-跟一次-memcpy-走完整条链) · [ring 初始化](../../gpgpu-kmd/gpgpu_queue.c#L95) · [DMA 提交](../../gpgpu-kmd/gpgpu_dma.c#L102) · [BO 分配](../../gpgpu-kmd/gpgpu_bo.c#L114)

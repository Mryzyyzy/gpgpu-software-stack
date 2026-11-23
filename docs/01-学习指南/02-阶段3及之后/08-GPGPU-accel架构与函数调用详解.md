# GPGPU accel 架构与函数调用详解

当前 `gpgpu-accel/` 是运行在 **Buildroot guest 内核里**的计算驱动，模块叫 `gpgpu_accel.ko`，节点是 `/dev/accel/accel0`。最容易看懂它的方法，是追一块普通显存从创建到读回的过程。一路只问四个问题：**谁分配内存，谁把它映射给 GPU，谁提交命令，谁确认设备已经用完？**

本文以软件栈 `872d241` 的驱动源码为阅读基准。阶段 2 的 `/dev/gpgpu0` 可对照 [KMD 手册](../01-阶段2-KMD与UMD/13-阶段2-KMD架构与函数调用详解.md) 和 [UMD 手册](../01-阶段2-KMD与UMD/14-阶段2-UMD架构与函数调用详解.md)。

## 系统框图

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
    UMD["Guest 用户态<br/>应用与 UMD"] -->|ioctl| Entry
    subgraph Guest["Guest 内核 · gpgpu-accel"]
        Entry["gpgpu_drv.c<br/>/dev/accel/accel0"]
        Entry -->|BO_CREATE 和 PRIME| GEM["gpgpu_gem.c / gpgpu_prime.c<br/>分配、CPU 访问、共享"]
        Entry -->|VM_BIND| VM["gpgpu_vm.c<br/>GPUVA 区间与两级页表"]
        Entry -->|COPY / SUBMIT| Sched["gpgpu_sched.c<br/>等依赖、装根、提交 job"]
        GEM -->|BO 引用与 backing| VM
        VM -->|页表快照| Sched
        Done["IRQ / 轮询<br/>推进完成，通知 fence"]
        Fault["gpgpu_fault.c / gpgpu_userptr.c<br/>验证、撤销或补页"]
    end
    Sched -->|ring + BAR4 门铃| Dev["宿主 QEMU GPGPU<br/>查 GPU 页表 / TLB<br/>执行 COPY / COMPUTE"]
    Dev -->|完成序号 / MSI-X| Done
    Dev -->|可恢复缺页记录| Fault
    Fault -->|INSTALL_ROOT / RESUME| Dev
    Done -.->|sync_file 就绪| UMD
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Entry,GEM,VM,Sched,Done,Fault focus
```

分配走 GEM，设备寻址走 GPUVM，命令执行和完成走 scheduler。查三个模块如何一起管理内存，可以接着读显存专题。 [GPGPU 显存管理专题](24-GPGPU显存管理专题.md)

## 目录

- [1. 总体设计与文件地图](#1-总体设计与文件地图)
- [2. 先认识对象和地址](#2-先认识对象和地址)
- [3. 从 PCI 匹配到打开 accel](#3-从-pci-匹配到打开-accel)
- [4. GEM、PRIME 和 CPU 访问](#4-gemprime-和-cpu-访问)
- [5. VM_BIND 怎样把 BO 变成 GPUVA](#5-vm_bind-怎样把-bo-变成-gpuva)
- [6. 从 COPY 或 SUBMIT 走完一次任务](#6-从-copy-或-submit-走完一次任务)
- [7. userptr、GPU 缺页和短期映射](#7-userptrgpu-缺页和短期映射)
- [8. DEVICE_PRIVATE 迁移与大显存](#8-device_private-迁移与大显存)
- [9. 复位、关闭和解绑](#9-复位关闭和解绑)
- [10. 在 guest 里调试验证](#10-在-guest-里调试验证)
- [11. 推荐的源码阅读顺序](#11-推荐的源码阅读顺序)

## 1. 总体设计与文件地图

~~~text
Buildroot 用户态
  应用 → gpgpu-runtime → ioctl(/dev/accel/accel0)
      │ Linux UAPI：GEM handle、GPUVA、syncobj
      ▼
Buildroot 内核 · DRM core 的 compute accel 入口
  accel_open / drm_ioctl
      ├── GEM/PRIME：管内存对象、共享和 CPU 访问
      ├── GPUVM：管 GPUVA → BO backing 的映射与权限
      └── DRM scheduler：管依赖、提交和完成
            │ 设备 ABI：guest RAM 中的 descriptor ring、BAR0、BAR4
            ▼
WSL 宿主 · QEMU GPGPU 设备模型
  取 descriptor → 走 GPU 页表/TLB → 执行 COPY 或 COMPUTE
            │ 完成序号、MSI-X、可恢复缺页记录
            ▼
驱动 IRQ / poll / fault worker → fence 完成 → 用户态继续
~~~

DRM 是底层框架，accel 是 DRM 的计算设备入口。此驱动声明 `DRIVER_COMPUTE_ACCEL | DRIVER_GEM | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE`，由框架管理节点、GEM handle 和同步对象。驱动自己实现 QEMU 专用的页表格式、设备命令、MMIO 和完成处理。固定 ioctl 结构由 DRM core 复制，`VM_BIND` 操作数组等二级用户指针仍由驱动复制和校验。 [入口实现](../../../gpgpu-accel/gpgpu_drv.c#L247) · [accel UAPI](../../02-接口协议/03-gpgpu-accel-uapi-v1.md)

| 文件 | 在解决什么问题 | 第一次先看 |
| --- | --- | --- |
| [`gpgpu_drv.c`](../../../gpgpu-accel/gpgpu_drv.c) | PCI 绑定、capability 查询、每次打开的上下文、ioctl 分发 | `gpgpu_probe()`、`gpgpu_open()`、`gpgpu_ioctls[]` |
| [`gpgpu_drv.h`](../../../gpgpu-accel/gpgpu_drv.h) | 跨文件对象、锁与统计字段 | `struct gpgpu_accel`、`struct gpgpu_file` |
| [`gpgpu_gem.c`](../../../gpgpu-accel/gpgpu_gem.c) / [`.h`](../../../gpgpu-accel/gpgpu_gem.h) | SYSTEM/VRAM BO、配额、mmap、CPU 可见性 | `gpgpu_bo_create()`、`gpgpu_bo_dma_pages()`、`gpgpu_cpu_access()` |
| [`gpgpu_prime.c`](../../../gpgpu-accel/gpgpu_prime.c) | dma-buf 共享、每个设备的 attachment 和 DMA 映射 | `gpgpu_prime_export()`、`gpgpu_prime_import()`、`gpgpu_dmabuf_map()` |
| [`gpgpu_vm.c`](../../../gpgpu-accel/gpgpu_vm.c) / [`.h`](../../../gpgpu-accel/gpgpu_vm.h) | 软件 GPUVA 树、两级硬件页表、换根与旧根回收 | `gpgpu_vm_batch_build()`、`emit_pte()`、`gpgpu_vm_install()` |
| [`gpgpu_sched.c`](../../../gpgpu-accel/gpgpu_sched.c) | VM_BIND/COPY/SUBMIT 的入口、依赖、ring、完成与复位 | `gpgpu_job_publish()`、`gpgpu_run_job()`、`gpgpu_complete()`、`gpgpu_job_free()` |
| [`gpgpu_userptr.c`](../../../gpgpu-accel/gpgpu_userptr.c) / [`.h`](../../../gpgpu-accel/gpgpu_userptr.h) | 注册 CPU VA，短期获得页和 DMA 地址，处理 Linux MM 失效 | `gpgpu_userptr_register()`、`invalidate()`、`repair_page()`、`gpgpu_userptr_finish()` |
| [`gpgpu_fault.c`](../../../gpgpu-accel/gpgpu_fault.c) / [`.h`](../../../gpgpu-accel/gpgpu_fault.h) | 管故障记录队列 FQ，在 worker 校验并分发记录 | `gpgpu_fault_kick()`、`fault_work()` |
| [`gpgpu_private.c`](../../../gpgpu-accel/gpgpu_private.c) / [`.h`](../../../gpgpu-accel/gpgpu_private.h) | 4B-0 单页 DEVICE_PRIVATE 实验，验证能迁入也能回迁 | `migrate_one()`、`private_to_ram()` |
| [`gpgpu_migrate.c`](../../../gpgpu-accel/gpgpu_migrate.c) / [`.h`](../../../gpgpu-accel/gpgpu_migrate.h) | 有界私有页池、批量迁移、CPU 回迁、显存压力策略 | `gpgpu_migrate_ioctl()`、`migrate_chunk()`、`to_ram()` |
| [`gpgpu_debugfs.c`](../../../gpgpu-accel/gpgpu_debugfs.c) / [`gpgpu_trace.h`](../../../gpgpu-accel/gpgpu_trace.h) | 计数、上下文、跟踪事件和特权测试控制 | `stats_show()`、`contexts_show()`、`gpgpu_accel_event` |

第一次只需打开 `gpgpu_drv.c`、`gpgpu_gem.c`、`gpgpu_vm.c` 和 `gpgpu_sched.c`。普通 BO 的计算已经能沿这四个文件走完。QEMU 设备在对侧通过 `gpgpu_doorbell_write()` 接到门铃，后续由 `gpgpu_queue_bh()` 取命令。 [QEMU 设备入口](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L1373)

## 2. 先认识对象和地址

~~~text
一块 PCI 设备 → struct gpgpu_accel，内嵌 drm_device
├── 共享：BAR0/2/4、vram_mm、scheduler、硬件 ring、FQ
├── 硬件当前状态：active_image / hw_context / pending
└── N 次独立 open，每次一份 struct gpgpu_file
    ├── DRM handle 表由 drm_file 管；本驱动另记配额和 CPU_PREP 状态
    ├── 本 file 的 DRM scheduler entity → 已接受、等依赖的 job
    ├── planned → gpgpu_vm_image
    │               ├── drm_gpuvm 软件映射树
    │               ├── coherent root / L2 硬件表
    │               └── 映射持有的 GEM BO 引用
    ├── last_vm_fence → 约束同 file 的后续操作
    └── userptr 登记范围 → 可选的一次任务级短期映射

gpgpu_job
├── 持有 file、BO 和本次要用的 image
├── 持有 CPU 侧准备好的 descriptor 数组
└── 持有硬件 fence、scheduler 任务和独立完成 fence
~~~

**`planned` 用于接收下一笔 ioctl，`active_image` 给设备执行。** 例如 VM_BIND 已成功排队，但还等前序任务结束，此时 file 的计划可以先指向新根。随后 SUBMIT 按新计划检查 GPUVA，并持有自己的快照引用。它还依赖前序完成 fence，等真正轮到运行才安装该根。调试时从 `contexts` 看到的是计划。 [设备和文件结构](../../../gpgpu-accel/gpgpu_drv.h) · [job 定义](../../../gpgpu-accel/gpgpu_sched.c#L115)

| 代码中的值 | 用途 |
| --- | --- |
| GEM handle | 由 DRM 在当前 file 中查 BO。即使两个 file 的数字一样，也可指不同对象 |
| mmap offset / CPU VA | 前者是 DRM 映射索引，传给 `mmap()`。后者是 CPU 最终访问 VMA 的地址 |
| GPUVA | 设备访问指令、参数和数据的虚拟地址。相同数值在两个 context 下可以映射不同 BO |
| SYSTEM DMA 地址 | Linux DMA API 为特定设备返回的地址，写入 SYSTEM 叶 PTE。设备按它访问 guest RAM |
| VRAM offset | 设备显存内部起点，写入带 VRAM 标志的叶 PTE。CPU 映射则使用 BAR2 CPU 物理基址加该偏移 |

另外区分三个编号。QUERY 的 `context_id` 是用于诊断的**逻辑 ID**，`ctx->context_id` 是有限的**硬件槽号**，两者分开分配。descriptor 上的 **transport seqno** 用来匹配设备完成寄存器，`done_seqno` 则属于每个 file 的完成 fence 时间线。用户自己的 syncobj timeline point 由 UAPI 另行指定。

## 3. 从 PCI 匹配到打开 accel

~~~text
modprobe gpgpu_accel / insmod gpgpu_accel.ko
└── gpgpu_init()
    ├── gpgpu_sched_module_init() · 先建最终引用释放队列
    └── pci_register_driver() · PCI core 匹配 1234:1337
        └── gpgpu_probe()
            ├── pcim_enable_device() / pcim_iomap_regions() · BAR0、2、4
            ├── devm_drm_dev_alloc() · 分配内嵌 drm_device 的 gpu
            ├── 读 magic、设备 ABI、caps、VRAM 容量，设置 DMA mask
            ├── gpgpu_gem_init() · 建设备显存区间分配器
            ├── pci_set_master()
            ├── gpgpu_sched_init()
            │   ├── dma_alloc_coherent() · 命令 ring
            │   ├── gpgpu_fault_init() · REPLAY 启用时才建 FQ
            │   ├── pci_alloc_irq_vectors() / request_irq() · 三路或四路 MSI-X
            │   └── drm_sched_init() · 单硬件队列，credit_limit=1
            ├── gpgpu_private_init() / gpgpu_migrate_init() · 可选私有页池
            └── drm_dev_register() → gpgpu_debugfs_init()

open("/dev/accel/accel0")
└── accel_open() → DRM core → gpgpu_open()
    ├── 创建 gpgpu_file，分配逻辑 context ID 和完成 fence context
    ├── drm_sched_entity_init() · 给这个 file 建软件队列
    ├── gpgpu_vm_file_init() · GPUVM 模式下分配槽号、私有 resv 和空计划
    ├── 保留 DRM、模块和 owner_mm 引用
    └── 发布 file->driver_priv 供 ioctl 取回
~~~

节点出现代表 probe 已完成。能力要看 `gpgpu_query()` 的 `accel_caps`。设备 ABI 1.0 环境可做 BO/PRIME，正式 GPUVA 路径还要求设备的 GPUVM 和 ENGINE_RESET 能力。REPLAY 路径还要设备支持缺页协议。DEVICE_PRIVATE 与预取的公开位则受内核配置、设备和模块参数共同影响。因此就算两个 guest 都有 `/dev/accel/accel0`，能用的 ioctl 也可能不同。 [probe](../../../gpgpu-accel/gpgpu_drv.c#L311) · [open](../../../gpgpu-accel/gpgpu_drv.c#L51) · [QUERY](../../../gpgpu-accel/gpgpu_drv.c#L146)

## 4. GEM、PRIME 和 CPU 访问

### 一块 BO 在哪里

~~~text
drm_ioctl() → gpgpu_bo_create()
├── SYSTEM
│   ├── drm_gem_shmem_create() → gpgpu_system_alloc() · 创建对象
│   ├── gpgpu_system_activate() · 取得设备引用、记 SYSTEM 配额
│   └── drm_gem_shmem_get_pages_sgt() · helper 建本地 SG 和 DMA 映射
├── VRAM → gpgpu_vram_create()
│   ├── drm_mm_insert_node_generic() · 从 BAR2 管理范围划一段 offset
│   ├── gpgpu_zero_bo() 或 memset_io() · 初始化完才发布
│   └── drm_gem_create_mmap_offset()
└── drm_gem_handle_create() → gpgpu_handle_open() · 建 handle 并记 file 配额

BO_MMAP_OFFSET → gpgpu_bo_mmap_offset() → 返回 fake offset
mmap(fd, offset) → gpgpu_gem_mmap() → DRM 查对象和访问权限
├── SYSTEM → gpgpu_system_mmap() / gpgpu_system_fault() · 映射系统页
└── VRAM → gpgpu_vram_mmap() / gpgpu_vram_fault() · 按需映射 BAR2 PFN
~~~

SYSTEM 的 backing 在 guest 系统 RAM，GPU 通过 SG 对应的 DMA 地址访问。VRAM BO 的 `drm_mm_node` 记录显存内部区间。CPU 可以 mmap 两种 BO，GPU 则还需要 VM_BIND。handle、CPU VMA、GPUVM 映射和任务各有引用，所以关闭一个 handle 后，仍存在的映射能继续保住对象。 [BO 创建](../../../gpgpu-accel/gpgpu_gem.c#L668) · [mmap](../../../gpgpu-accel/gpgpu_gem.c#L621)

### PRIME 保持同一份 backing，设备各拿各的 DMA 地址

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart LR
    E["exporter SYSTEM BO"] --> B["共享 backing 和 dma_resv"]
    B -->|dma-buf fd| I["importer attachment"]
    B --> D1["导出设备的 DMA 地址"]
    I -->|映射 SG| D2["导入设备的 DMA 地址"]
    D1 --> V1["file A 的 GPUVA / 权限"]
    D2 --> V2["file B 的 GPUVA / 权限"]
```

~~~text
DRM PRIME_HANDLE_TO_FD → gpgpu_prime_export()
└── SYSTEM BO → dma-buf fd，沿用 GEM 的 dma_resv

另一个 DRM file：PRIME_FD_TO_HANDLE → gpgpu_prime_import()
├── 同一 GPU：直接给原 GEM 对象加引用
└── 跨设备：drm_gem_prime_import_dev()
    ├── attach → gpgpu_dmabuf_attach() · 跟踪 importer 设备
    ├── map → gpgpu_dmabuf_map() · 为 attach->dev 映射 SG
    └── gpgpu_prime_import_sg() · 包装已映射的 SG，建立进口 GEM 对象
~~~

跨设备导入组合了三件事：**共享 backing、共享 reservation、各设备独立 DMA 映射**。它避免为了分享数据另复制一份 BO。两个设备的 IOVA 仍可能不同，所以不能把导出端自己的 DMA 地址直接给导入端用。本驱动的 VRAM BO 拒绝 PRIME export。 [PRIME 实现](../../../gpgpu-accel/gpgpu_prime.c#L256) · [VRAM 对象回调](../../../gpgpu-accel/gpgpu_gem.c#L510)

`CPU_PREP` 和 `CPU_FINI` 经 `gpgpu_cpu_access()` 处理。PREP 先等待 `dma_resv` 里的冲突 fence，再执行所需的 DMA cache 同步。CPU 读等待 GPU 写入，CPU 写还要等已有读者。FINI 负责配对结束并向设备同步 CPU 修改。SYSTEM 的本地映射与 PRIME attachment 都要考虑。VRAM 走 MMIO/WC 对应的屏障。这个配对记录 CPU 的使用阶段，其他进程仍需遵循同样的访问约定。 [CPU 访问实现](../../../gpgpu-accel/gpgpu_gem.c#L765) · [PRIME cache 同步](../../../gpgpu-accel/gpgpu_prime.c#L142)

## 5. VM_BIND 怎样把 BO 变成 GPUVA

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant U as Guest 应用
    participant K as KMD GPUVM 和 scheduler
    participant D as QEMU GPUVM
    U->>K: 提交 A，引用旧快照
    U->>K: VM_BIND 请求重绑同一 VA
    Note over K: 构建候选页表<br/>发布后更新 planned
    U->>K: 提交 B，引用新快照
    K->>D: 先运行 A，用旧页表
    D-->>K: A 完成
    K->>D: REPLACE 安装新根<br/>推进代次，失效旧 TLB
    D-->>K: BIND 完成，旧根可回收
    K->>D: 运行 B，用新映射
```

例如先创建一个 8 KiB SYSTEM BO，再将其 offset 0 的 8 KiB 以 RW 绑定到 `0x80000000`。设备访问 `0x80001234` 时，查到该 BO 的第 2 个 4 KiB 页，取该页的设备 DMA 地址再加 `0x234`。换成 VRAM BO 时，叶 PTE 给出的 backing 就是显存偏移。普通 runtime 把自己的 BO 放在 `0x80000000–0xffffffff`，低半留给同址 managed 范围。设备页表协议本身提供 32 位 GPUVA。 [页表格式](../../02-接口协议/04-gpgpu-device-abi-v2.md) · [runtime 地址布局](../../../gpgpu-runtime/gpgpu_runtime.c#L24)

~~~text
ioctl(VM_BIND) → gpgpu_vm_bind_ioctl() [sched.c]
├── memdup_array_user() · 复制一次 MAP/UNMAP/REMAP 批次
├── submit_lock → formal_alloc()
├── gpgpu_vm_batch() [vm.c]
│   └── gpgpu_vm_batch_build()
│       ├── image_new() / pt_alloc() · 建独立根
│       ├── 克隆 ctx->planned 的软件映射和 BO 引用
│       ├── 在副本应用 batch，支持拆分和重映射
│       └── gpgpu_bo_dma_pages() → emit_pte() · 按最终映射填表
├── formal_publish() → gpgpu_job_publish()
│   ├── 预先检查/分配依赖及输出同步对象
│   └── 成功接受才更新 ctx->planned，并排队
└── 任一步失败 → formal_abort() / gpgpu_vm_put() · 丢弃候选计划

稍后，scheduler 调用 gpgpu_run_job()
└── gpgpu_vm_install() [vm.c]
    ├── 同一槽号、同一快照 → NOP，保留现有 TLB
    ├── 同槽新快照 → VM_BIND REPLACE，推进硬件 generation
    └── 切换槽号 → STOP / DESTROY / CREATE / ENABLE，再 PUBLISH
        └── 旧 active 引用转给 job，等完成或确认停止后归还
~~~

页表把 32 位 VA 拆成 **10 位根索引、10 位 L2 索引、12 位页内偏移**。根与每张 L2 都是 1024 个小端 64 位条目，占 8 KiB。每张 L2 覆盖 4 MiB GPUVA，只有需要时才分配。根条目放 L2 的 DMA 地址，叶条目放 backing 和 R/W/X 权限。驱动检查 kernel 入口、参数和 COPY 两端已知范围，QEMU 执行中的动态 load/store 仍通过 GPUVM 检查。

这份设计用「先构建，后发布」让批次回滚清楚。成本是普通 VM_BIND 会重建整个快照，绑定很多小段时会消耗 CPU 时间和页表预算。连续任务如果继续使用同一个 image，就可以复用已驻留的根和 TLB。可选 `userptr_l2_cow` 只涉及临时 userptr 根，修改共享 L2 之前会先复制。可对照诊断项 `pt_build_ns`、`vm_reuse`、`vm_replace`、`vm_switch`。 [建表](../../../gpgpu-accel/gpgpu_vm.c#L350) · [硬件换根](../../../gpgpu-accel/gpgpu_vm.c#L526)

## 6. 从 COPY 或 SUBMIT 走完一次任务

### 6.1 接受请求时，先收齐对象和依赖

~~~text
gpgpu_copy_ioctl()                        gpgpu_submit_ioctl()
├── 持有 planned                           ├── 持有 planned，managed 时改用临时根
├── 检查 src R、dst W 和 backing 重叠      ├── 检查入口 X、args R、grid/block 与预算
├── 收集 COPY 两端相关 BO                  ├── 保守收集快照中的普通 BO
└── 写 COPY descriptor                     └── 写 COMPUTE descriptor
                   │
                   ▼
formal_publish()
├── 添末尾 FENCE，统一 descriptor 版本和硬件 context ID
└── gpgpu_job_publish()
    ├── 查用户的 in_syncobj / out_syncobj，验证或准备 timeline 点
    ├── drm_sched_job_init() · 任务归入当前 file 的 entity
    ├── drm_exec_prepare_obj() · 获取各 BO resv 锁并预留 fence 空间
    ├── 收集三种依赖
    │   ├── 用户显式 in_syncobj
    │   ├── file 的 last_vm_fence
    │   └── BO 的 dma_resv 隐式读写依赖
    └── drm_sched_job_arm() → 发布 done fence → drm_sched_entity_push_job()
~~~

`COPY` 两端都是 GPUVA，可以覆盖 SYSTEM↔VRAM 等组合。`SUBMIT` 传入 GPU 代码与参数的 GPUVA，由 QEMU 执行。驱动不可能提前枚举通用 RV32 程序所有动态访问，所以 COMPUTE 从可信映射快照保守收集 BO，用户的 access 列表只补充信息。隐式依赖中的典型例子是 A 写一个 BO、B 读同一块 BO，B 必须等 A 的写 fence。跨设备导入后的两个对象也可以通过共享的 resv 建立这种关系。 [COPY](../../../gpgpu-accel/gpgpu_sched.c#L1491) · [SUBMIT](../../../gpgpu-accel/gpgpu_sched.c#L1386) · [发布与依赖](../../../gpgpu-accel/gpgpu_sched.c#L891)

### 6.2 真到设备运行时才写 ring

~~~text
DRM scheduler 等待依赖
└── gpgpu_run_job()
    ├── 等启动门闩（若有），检查依赖的错误状态
    ├── 若启用 PREFETCH_ON_START，先准备本次 managed 页，再进入硬件临界区
    ├── 检查设备存活、epoch、ring 空间和临时根的撤销状态
    ├── gpgpu_vm_install() · 安装或复用根
    ├── 分配 transport seqno，将整个批次复制到 coherent ring
    │   ├── VM_BIND：安装/复用 + FENCE
    │   └── COPY/SUBMIT：安装/复用 + 数据命令 + FENCE
    ├── 设置唯一在途的 gpu->pending
    └── dma_wmb() → writel(tail, BAR4) · 一批一次门铃，启动轮询兜底
        ⋮ QEMU 消费 descriptor，更新已完成序号
        gpgpu_irq() 或 gpgpu_poll()
        └── gpgpu_complete()
            ├── 在 ring_lock 内校验完成边界并摘下 pending
            └── 锁外 signal 硬件 fence
                ⋮ scheduler 推进任务到终态
                gpgpu_job_free()
                ├── gpgpu_userptr_finish() · 若有租期，先撤根并还页
                ├── signal 独立 done fence · 用户态现在能收到结果
                └── 归还 BO/页表等剩余引用，最终 DRM put 排到回收队列
~~~

预取可能睡眠，`run_job` 在持 `ring_lock` 前完成准备，再检查这一期间是否已复位或撤销。单个 file 允许积压的 job 由 `GPGPU_PENDING_LIMIT=128` 背压，硬件同一时刻只有 **1 个在途批次**。多个 file 各有 entity，验收镜像可配置 RR 调度。若支持 `BATCH_IRQ`，数据命令带 QUIET，FENCE 负责终态通知。 [运行](../../../gpgpu-accel/gpgpu_sched.c#L506) · [完成仲裁](../../../gpgpu-accel/gpgpu_sched.c#L258)

### 6.3 三种 fence 为什么都存在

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
    D["设备完成或驱动确认终止"] --> H["gpgpu_hw_fence<br/>反馈给 DRM scheduler"]
    H --> S["scheduler 完成 fence<br/>进入任务收尾"]
    S --> C["free_job<br/>先撤销 userptr 访问"]
    C --> F["独立 done fence<br/>发布到 dma_resv 和 syncobj<br/>用户经 sync_file 读取"]
    F --> R["归还剩余的 BO 和普通页表引用"]
```

| 源码中的 fence | 谁用它，何时完成 |
| --- | --- |
| `job->hw->base` | 驱动的硬件 fence。IRQ/poll 看到末尾序号，或确认错误访问已停止后 signal |
| `job->base.s_fence->finished` | DRM scheduler 跟踪自己的任务终态，依赖失败或旧 epoch 任务也能走到回收 |
| `job->done->base` | 对外独立 fence，放进 resv、syncobj 与 VM 顺序依赖。短期用户页已撤销后再 signal，可由 sync_file fd 持有 |

独立 done fence 不需要保留 job 或 scheduler 指针，由 fence 对象自己的引用控制寿命。一份 file 共用一个 `done_context`，每次发布递增序号，让 resv 可以合并同一时间线的旧项。否则连续提交给同一 BO 的任务可能累计大量依赖。非零输出 point 用 timeline chain，point 0 用 binary syncobj。当前 runtime 会从 syncobj 导出可等待的 sync_file，并查终态错误。D2H 的 GPU COPY 完成后，runtime 还会把 SYSTEM staging 的数据拷给应用缓冲区。 [回收路径](../../../gpgpu-accel/gpgpu_sched.c#L658) · [runtime 完成处理](../../../gpgpu-runtime/gpgpu_runtime.c#L327)

## 7. userptr、GPU 缺页和短期映射

普通 BO 的 backing 由 GEM 管理。userptr 从 **进程已经存在的 CPU 虚拟地址区间**出发，希望 GPU 用同一个数字访问。这段可映射的低地址范围必须先登记。驱动记录 owner mm、权限，安装 `mmu_interval_notifier`，为这段 GPUVA 留出位置。单独 REGISTER 时还没有把对应页长期 pin 住，也没有给设备发布叶 PTE。当前路径的准入条件是 x86-64、4 KiB 页、HMM、GPUVM 和 DMA 一致设备。 [能力门禁](../../../gpgpu-accel/gpgpu_userptr.c#L108)

~~~text
USERPTR_REGISTER → gpgpu_userptr_register()
├── 校验当前 mm、范围、权限与普通 GPUVA 映射不冲突
└── 注册 notifier、分配 userptr ID

实际使用时
├── 主动 USERPTR_COPY → gpgpu_userptr_copy()
│   ├── HMM 检查 → GUP 短 pin → DMA map → 在临时根补 SYSTEM PTE
│   ├── gpgpu_userptr_copy_job() · 用同一 scheduler 提交 COPY 并等待
│   └── 返回前撤销临时根、归还本次 map/pin
├── DEMAND USERPTR_COPY → gpgpu_userptr_demand()
│   ├── 占设备的 fault_slot，临时根保留空 userptr 叶
│   ├── gpgpu_userptr_copy_job() → 访问时按需补页
│   └── 同步返回前排空 fault worker、撤根和归还资源
└── managed SUBMIT → gpgpu_submit_ioctl()
    ├── gpgpu_userptr_prepare() · 建 job 的租期与临时根
    ├── gpgpu_run_job() · 依赖满足后启动，可选先做有界准备
    └── gpgpu_job_free() → gpgpu_userptr_finish() → signal done fence
~~~

这里的**租期**是驱动对一次操作的短期硬件访问权，由 `gpgpu_fault_lease` 持有。一个设备只允许一份走 REPLAY 的租期占 `fault_slot`，竞争时返回 `-EBUSY`。已登记的 CPU VA 只是查页的起点。HMM 给出 Linux MM 的当前快照，pin 保住页的生命周期，DMA map 再提供设备可用的地址。设备 PTE 使用该 DMA 地址，CPU VA 只用于计算 GPU 页表索引。

同步 USERPTR_COPY 在 `gpgpu_userptr_copy_job()` 中标为 `short_lease`。它发布时对 resv 使用 trylock，遇到未完成依赖也会返回 `-EBUSY`，这样不会持短期资源无限等待外部 fence。异步 managed SUBMIT 可以先排队等依赖，等到启动准备或实际缺页才取得页。

### 设备报告一次可恢复缺页后

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant D as QEMU GPGPU
    participant W as Guest fault worker
    participant M as Linux MM
    D->>D: 访问失败并暂停在可重放点
    D-->>W: fault ring<br/>GPUVA 与任务身份
    W->>M: HMM 查页<br/>复核权限与失效序列
    M-->>W: SYSTEM 或本设备 PRIVATE 页
    W->>W: SYSTEM 建短期 DMA map<br/>PRIVATE 取得页引用
    W->>D: 写私有 PTE 后 INSTALL_ROOT
    D-->>W: 新代次的 ACK
    W->>D: RESUME
    M-->>W: CPU 映射失效<br/>先撤设备访问，再归还引用
```

~~~text
QEMU 执行 COPY/COMPUTE 访问空叶
└── 暂停在可重放访问，写故障记录到 FQ
    ⋮ fault MSI-X 或驱动 poll
    gpgpu_fault_kick() → schedule_work()
    └── fault_work() [fault.c]
        ├── 读 producer → dma_rmb() → 取记录 → 更新 consumer
        ├── 匹配仍在运行的 context、epoch、seqno、token 和租期
        └── gpgpu_userptr_repair() [userptr.c]
            ├── repair_page() · 对正确的 mm 做 HMM/GUP/DMA 或取得 PRIVATE 页
            ├── 复查 notifier 代次，再写临时 PTE
            ├── 按需要维护设备页表/TLB，等待控制邮箱确认
            └── RESUME · 用匹配的 token 恢复该暂停点
~~~

worker 校验失败时区分已经过期的记录和当前任务的不可恢复错误。它不会拿过期 token 恢复另一个任务。补页只处理当前租期允许的范围，必需页之外可尝试少量邻近页。CPU 的 `munmap`、`mprotect` 或退出会使旧证明失效，`invalidate()` 与租期逻辑配合，先让设备访问停止或旧映射不可达，再归还 pin/map。通用完成路径随后唤醒用户。

`PREFETCH_ON_START` 是 5B 新增的同一套页准备的提前执行方式。它在 scheduler 依赖满足后、首次安装硬件根前运行，最多准备 64 页，仍以本 job 终态为访问寿命。可以用 `start_prepare_*` 与 `fault_received` 区分提前准备和设备真正报缺页。 [notifier](../../../gpgpu-accel/gpgpu_userptr.c#L119) · [FQ worker](../../../gpgpu-accel/gpgpu_fault.c#L63) · [提前准备](../../../gpgpu-accel/gpgpu_userptr.c#L1076) · [租期收尾](../../../gpgpu-accel/gpgpu_userptr.c#L1277) · [REPLAY 协议](../../02-接口协议/05-gpgpu-abi-v1.2.md)

## 8. DEVICE_PRIVATE 迁移与大显存

### 物理 backing 跟着数据换位置

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart LR
    RAM["Guest RAM · CPU 页"] -->|H2D 后提交迁移| VRAM["VRAM · PRIVATE 槽"]
    VRAM -->|CPU 访问触发回迁| Back["预留 RAM 页"]
    Back -->|D2H 后提交回迁| CPU["CPU 继续访问原 VA"]
    VRAM -.->|HMM 识别 PRIVATE 页| GPU["GPU PTE 记录<br/>实际 VRAM 偏移"]
```

把 userptr 的 SYSTEM 页映射给 GPU 时，数据仍在系统 RAM。DEVICE_PRIVATE 则用 Linux `ZONE_DEVICE` 和 `dev_pagemap` 表示设备私有页，把数据实际搬到模拟 VRAM，并更新 CPU 那边的 PTE。应用通常还能用原来的 CPU VA。CPU 访问驻留在 PRIVATE 的页时，Linux 会通过回调把数据迁回 RAM。

| 文件 | 主要模型 | 入口 |
| --- | --- | --- |
| `gpgpu_private.c` | 4B-0 单页可行性实验，一个 VRAM 槽、一次往返 | `gpgpu_private_ioctl()` → `migrate_one()`，CPU fault → `private_to_ram()` |
| `gpgpu_migrate.c` | 4B 后续的有界多页池，有页所有者、代次、逐页结果、压力策略 | `gpgpu_migrate_ioctl()` / `gpgpu_migrate_policy_ioctl()` / `gpgpu_migrate_fault_page()` |

单页模式和批量池是两个互斥的实验模式。启用批量池需要对应内核配置、设备维护协议和 `private_migrate` 等加载参数。下面按多页池读实现。

~~~text
显式 MIGRATE ioctl，或 PRIVATE managed fault
├── gpgpu_migrate_ioctl() · 校验 owner mm/权限，按 VMA 切批
│   └── migrate_chunk() · 对这一批页准备和提交
└── repair_page() → gpgpu_migrate_fault_page()
    └── 需要时走同一个批迁移逻辑将目标页迁入

migrate_chunk()
├── migrate_vma_setup() · 锁定并筛选可迁移源页
├── 分配/准备 PRIVATE 槽和目标页，记录所有权
├── migration_copy_page() · RAM 经 DMA 与 VRAM 搬运
│   └── 写独立维护邮箱，确认同步命令完成
├── migrate_vma_pages() · 提交可成功迁移的 CPU PTE
└── migrate_vma_finalize() · 完成映射和页生命周期，失败页逐项反馈

CPU 访问已迁入的页 → dev_pagemap.migrate_to_ram → to_ram()
├── 准备 RAM 页，撤销相关 GPU 访问，迁回数据
└── 恢复 CPU 映射，回收 PRIVATE 引用或槽
~~~

维护邮箱和用户任务 ring 是不同入口。CPU 回迁可能发生在 GPU 已暂停等缺页处理的时候，如果把回迁 COPY 排到同一个阻塞中的队列后面，就可能等自己。用独立同步邮箱可以在维护路径完成搬运。批量池按页所有权与代次管理，采用采样访问位、冷热顺序、软水位和扫描限额控制驱逐成本。允许 SYSTEM fallback 的请求在有限配额下仍可继续执行。显式迁移对外给逐页结果，`migrated` 也会统计已在目标域的成功页。 [迁移事务](../../../gpgpu-accel/gpgpu_migrate.c#L479) · [CPU 回迁](../../../gpgpu-accel/gpgpu_migrate.c#L236) · [策略入口](../../../gpgpu-accel/gpgpu_migrate.c#L967) · [阶段 4 实现记录](../../03-实现与复审/阶段4-统一内存/README.md)

### 容量很大的 BO 如何放进有限 GPUVA

设备支持启动配置更大的 BAR2 和按访问分配的宿主 backing。驱动协商到清零能力后，`gpgpu_vram_create()` 先留出 VRAM 区间，再由 `gpgpu_zero_bo()` 用带序号和 epoch 的同步邮箱分段清零，确认全部完成后才发布 GEM handle。容量更大时 SYSTEM 配额仍独立受限。 [大 BO 创建](../../../gpgpu-accel/gpgpu_gem.c#L527) · [显存协议](../../02-接口协议/06-gpgpu-vram-v1.md)

storage/view 是 runtime 在这些原语上加的封装。它允许一个大 VRAM BO 保持存储所有权，只把当前使用的片段以 `bo_offset + length` 做 VM_BIND。8 GiB 存储里位于 4 GiB 以上的一页，仍可以映射到 32 位 GPUVA，因为 **页表叶保存宽显存偏移，GPUVA 只用来查这一片映射**。读取 5P 测试时，沿 `gpgpuStorageMap()` → `bind_one()` → `gpgpu_vm_bind_ioctl()` 追即可。 [storage/view 实现](../../../gpgpu-runtime/gpgpu_runtime.c#L960) · [5P 验收](../../../gpgpu-accel/tests/gpgpu-vram-test.c#L20)

## 9. 复位、关闭和解绑

~~~text
硬件出错 / watchdog 超时 → gpgpu_complete()
├── 保存原 context 的原因与 fault GPUVA
├── 清 active 根，重置 engine/ring，推进 reset_epoch
└── signal 错误硬件 fence → scheduler 按终态回收

显式诊断 reset → gpgpu_device_reset()
├── engine reset：推进设备代次，保留 VRAM 数据
└── full reset：在 PRIVATE 状态允许时清 VRAM，另推进 content_epoch

最后一个 fd 引用关闭 → DRM release → gpgpu_postclose()
├── DRM 先关闭 GEM handles
├── gpgpu_userptr_fini() → drm_sched_entity_fini()
└── gpgpu_file_put() · job 仍可持 ctx，最后一个引用安排 release worker

PCI remove → gpgpu_remove()
├── gpgpu_migrate_stop() / gpgpu_private_stop() · BAR 仍有效时先处理回迁
├── drm_dev_unplug() · 封入口，等已有 drm_dev_enter() 临界区离开
├── gpgpu_sched_unplug()
│   ├── stopping → cancel poll → 终结在途批次 → 停止 ring
│   ├── complete_all(dma_stopped) · 先发布停止事实
│   └── 释放 IRQ、排空 FQ/租期、释放 coherent ring
└── 回收私有迁移池并 pci_clear_master()
~~~

`CONTEXT_STATUS` 能报告 READY、FAULT、LOST 或 CONTENT_LOST。旧 context 的 epoch 不符时不能继续提交，应用需要关闭后重新打开，并按状态重建映射或内容。REPLAY 恢复的是**仍停在当前任务里的那次访问**。engine reset 则切断旧 epoch，取消旧任务。两者都可能出现在日志，判断时先数是否推进 `reset_epoch`。

拆除硬件和释放软件对象也是不同时间点。解绑后，已有 VMA、dma-buf、job 或诊断文件可能仍持 DRM 引用。代码借 `drm_dev_enter()/exit()` 保护短期 MMIO，靠独立的回收工作队列归还最后的引用。解绑要先通知 `dma_stopped` 再排空缺页 worker，否则持 `lease_lock` 等停止的 notifier 和等这把锁的 worker 可能互相卡住。 [复位](../../../gpgpu-accel/gpgpu_sched.c#L412) · [上下文状态](../../../gpgpu-accel/gpgpu_sched.c#L1537) · [卸载](../../../gpgpu-accel/gpgpu_drv.c#L441)

| 看见的锁或保护 | 它管什么 |
| --- | --- |
| `memory_lock` / `zero_lock` | 显存区间和 SYSTEM 计费 / 同步清零邮箱 |
| `submit_lock` | 发布任务、syncobj 输出点、`planned` 与上下文链 |
| `drm_exec` / `dma_resv` | 多 BO 的依赖收集、fence 预留和发布 |
| `ring_lock` | IRQ 和线程共享的 pending、序号、active 根和故障记录身份 |
| `userptr_lock` / `lease_lock` | 每 file 登记范围 / 本次租期的 pin、代次与撤销 |
| `drm_dev_enter()` / `dma_stopped` | MMIO 的存活保护 / 拆除时硬件已经停止访问的同步点 |

## 10. 在 guest 里调试验证

下面用已有 5P 根盘制作临时副本，保留其中的 DRM 依赖，用源码重编模块和三个小测试。普通内核、HMM 内核与 4B 内核的配对关系见 [环境版本与启动速查](../02-GPGPU环境版本与启动速查.md)。

```bash
# WSL：选 4B 普通内核，以及与 Buildroot 用户态匹配的 gcc。
WS=/home/yzy/work/gpgpu
STACK="$WS/gpgpu-software-stack"
KDIR="$WS/linux-7.2/build-gpgpu-4b0"
CC="$WS/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"
LAB=$(mktemp -d /tmp/gpgpu-accel-study.XXXXXX)

# 驱动生成物都进临时目录。需要 VS Code 定义跳转时，可在 gpgpu-accel 用同一 KDIR 跑 compile_commands。
make -C "$STACK/gpgpu-accel" KDIR="$KDIR" BUILD_DIR="$LAB/module"
# VM 测试直接调用 UAPI，显存测试额外链接用户态 runtime。
"$CC" -std=c11 -O2 -D_GNU_SOURCE -I"$STACK/include/uapi" \
  "$STACK/gpgpu-accel/tests/gpgpu-vm-test.c" -o "$LAB/guide-vm-test"
"$CC" -std=c11 -O2 -D_GNU_SOURCE -I"$STACK/include/uapi" \
  -I"$STACK/gpgpu-runtime/include" "$STACK/gpgpu-accel/tests/gpgpu-vram-test.c" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" -pthread -o "$LAB/guide-vram-test"
# 缺页测试使用线程和 debugfs 中的计数验证 HMM/REPLAY 闭环。
"$CC" -std=c11 -O2 -D_GNU_SOURCE -I"$STACK/include/uapi" \
  "$STACK/gpgpu-accel/tests/gpgpu-userptr-fault-test.c" -pthread -o "$LAB/guide-fault-test"

# 基础镜像停用后复制。WSL 的 debugfs 工具只写下面这份 ext2 副本。
IMAGE="$LAB/rootfs.ext2"
cp "$STACK/gpgpu-accel/build/5p/rootfs.ext2" "$IMAGE"
debugfs -w -R "write $LAB/module/gpgpu_accel.ko /guide-accel.ko" "$IMAGE"
debugfs -w -R "write $LAB/guide-vm-test /guide-vm-test" "$IMAGE"
debugfs -w -R "write $LAB/guide-vram-test /guide-vram-test" "$IMAGE"
debugfs -w -R "write $LAB/guide-fault-test /guide-fault-test" "$IMAGE"

# 启动一个带 GPUVM、REPLAY 与可配置显存的设备，串口留在当前终端。
"$WS/qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64" \
  -M q35,hpet=off -global q35-pcihost.pci-hole64-size=64G \
  -m 2G -smp 2 -nographic -monitor none -nic none -no-reboot \
  -kernel "$KDIR/arch/x86/boot/bzImage" -append 'console=ttyS0 root=/dev/vda rw nokaslr' \
  -drive "file=$IMAGE,format=raw,if=none,id=rootfs" -device virtio-blk-pci,drive=rootfs \
  -device gpgpu,addr=04.0,vram_size=512M,experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on
```

看到 `buildroot login:` 时输入 `root`，以下在 **guest** 中执行。

```sh
# 先用 modprobe 加载依赖，再加载本次编出来的树外模块。
modprobe gpu-sched sched_policy=0
modprobe drm_exec
modprobe drm_gpuvm
insmod /guide-accel.ko

# 查看 PCI 绑定、BAR 和驱动接口。REPLAY 环境应能看到第四个 fault MSI-X。
lspci -nnk -s 00:04.0
lspci -vv -s 00:04.0
ls -l /dev/accel/ /sys/bus/pci/devices/0000:00:04.0/driver
grep gpgpu /proc/interrupts

# 挂载 guest 的调试文件系统，用 PCI BDF 找到正确的设备目录。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
grep -qs ' /sys/kernel/tracing tracefs ' /proc/mounts ||
    mount -t tracefs none /sys/kernel/tracing
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
TRACE=/sys/kernel/tracing
echo 1 > "$TRACE/events/gpgpu_accel/enable"

# 先跑普通 GPUVA 和大显存，再跑缺页。显式传入按 BDF 命名的 stats。
/guide-vm-test
/guide-vram-test
/guide-fault-test /dev/accel/accel0 "$D/stats"

# 对照已运行/已完成计数、在途资源、当前 VM 计划和跟踪事件。
cat "$D/stats"
cat "$D/contexts" "$D/vm_mappings"
grep gpgpu_accel_event "$TRACE/trace" | tail -n 12
echo 0 > "$TRACE/events/gpgpu_accel/enable"
# 结束本次实验，回到 WSL 终端。
poweroff -f
```

### 本次运行的观察结果

新编译模块在现有 QEMU 和 4B 普通内核下绑定成功，设备 ABI 为 1.3，四路 MSI-X 均已分配。三组测试的结果如下。

| 测试 | 实际验证内容 |
| --- | --- |
| 正式 GPUVA | 同一设备上验证 VM_BIND 拆分、REMAP、权限、跨上下文隔离，以及混合 COMPUTE/COPY 的执行顺序 |
| 512 MiB 显存 | storage/view 在偏移 0、64 MiB 和 256 MiB 前最后一页完成绑定、COPY、计算和读回 |
| USERPTR REPLAY | 21 项通过。该组收到并修复 569 条缺页记录，结束时 `userptr_pins=0`、`userptr_dma_maps=0`。只开轮询的子测期间 fault 向量计数未变，任务仍完成 |

第一次直接运行缺页测试时，程序按自身默认路径查 `/sys/kernel/debug/accel/0/gpgpu/stats`，在 `fopen()` 得到 `ENOENT`。用 `lspci` 确认 BDF，传入 `/sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats` 后整组通过。遇到这个报错时，先核对 stats 路径和挂载状态。 [测试的默认路径与参数](../../../gpgpu-accel/tests/gpgpu-userptr-fault-test.c#L53)

本次收尾看到 `submitted=154`、`finished=154`、`jobs=0`、`images=0`。两个错误终态来自 GPUVA 测试刻意触发的故障。DEVICE_PRIVATE 专项和跨设备 PRIME 需要各自的配套验收。 [各阶段测试入口](../../../gpgpu-accel/README.md)

### 看输出时对照哪段源码

| 现象 | 先看什么 |
| --- | --- |
| `lspci` 有设备，`/dev/accel` 没有对应节点 | `dmesg` 与 `gpgpu_probe()`，检查驱动、ABI、BAR、DMA mask |
| ioctl 成功但没有看到设备执行 | trace 的 phase 1 是否有对应 phase 2，检查 syncobj/resv 等待和 scheduler |
| 分不清是重复换根还是算子慢 | 对比 `vm_reuse/vm_replace/vm_switch` 和 `pt_build_ns/run_ns` 的前后差值 |
| fault 增加但任务失败 | `fault_repaired/fault_stale/fault_fatal`、`last_gpuva/last_reason`，同时查 epoch |
| 程序结束后怀疑资源没回收 | 等异步析构完成后再看 `jobs/images/userptr_pins/dma_maps` 等存活量 |

`gpgpu_accel_event` 的 phase 1、2、3、4 依次对应接受、下发、硬件完成及驱动回收，phase 5 记录出错复位。phase 1 时还没分配 transport seqno，通常是 `seq=0`。看 `ctx`、`epoch`、`seq` 和时间列可以把剩下的事件配起来。测试退出且 worker 清理完成后，`contexts` 和 `vm_mappings` 可能是空的。`stats` 是多字段独立快照，累计的 `submitted` 不会跟着当前 `jobs` 归零。 [诊断文件实现](../../../gpgpu-accel/gpgpu_debugfs.c#L44)

下面是本次最后一个任务的实际 trace，保留匹配所需的字段。

~~~text
phase=1 ctx=15 epoch=2 seq=0   status=0
phase=2 ctx=15 epoch=2 seq=375 status=0
phase=3 ctx=15 epoch=2 seq=375 status=0
phase=4 ctx=15 epoch=2 seq=375 status=0
~~~

## 11. 推荐的源码阅读顺序

1. **先走一条普通 COPY。** 从 [`gpgpu-vm-test.c`](../../../gpgpu-accel/tests/gpgpu-vm-test.c) 对照 [`gpgpu_copy_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1491) → `formal_publish()` → `gpgpu_job_publish()` → `gpgpu_run_job()`。先认输入 GPUVA、输出 syncobj 和末尾 FENCE。
2. **追一个地址到底。** 从 [`gpgpu_bo_create()`](../../../gpgpu-accel/gpgpu_gem.c#L668) 找 BO backing，再从 [`gpgpu_vm_batch_build()`](../../../gpgpu-accel/gpgpu_vm.c#L350) 追 `gpgpu_bo_dma_pages()` 和 `emit_pte()`。分别对 SYSTEM 和 VRAM 手算一条叶 PTE。
3. **看同一任务怎样返回。** 从 [`gpgpu_complete()`](../../../gpgpu-accel/gpgpu_sched.c#L258) 走到 [`gpgpu_job_free()`](../../../gpgpu-accel/gpgpu_sched.c#L658)，对照 phase 2/3/4，解释三个 fence 各自保护什么。
4. **把普通 BO 换成一个需要补页的范围。** 从 [`gpgpu_userptr_register()`](../../../gpgpu-accel/gpgpu_userptr.c#L319) 和 [`gpgpu_userptr_prepare()`](../../../gpgpu-accel/gpgpu_userptr.c#L1217) 追到 `fault_work()`、`gpgpu_userptr_repair()` 和 `gpgpu_userptr_finish()`。最后再加 DEVICE_PRIVATE，结合 CPU 回迁读 `migrate_chunk()` 和 `to_ram()`。
5. **对照设计是怎么来的。** 阶段 3A/3B 引入 accel、GEM 和 PRIME，3C 接入 scheduler 与同步，3E 完成正式 GPUVA，3F 处理生命周期与错误。阶段 4 增加用户页短期映射、精确恢复和迁移，5P 让大 BO 按片映射，5B 再为常用 managed 页做有界启动准备。 [阶段 3 记录](../../03-实现与复审/阶段3-DRM与GPUVM/README.md) · [阶段 4 记录](../../03-实现与复审/阶段4-统一内存/README.md) · [阶段 5 记录](../../03-实现与复审/阶段5-算子与模型/README.md)

# DRM 入门与 GPGPU KMD 详解

读这篇时可以把 [`gpgpu_gem.c`](../../../gpgpu-accel/gpgpu_gem.c) 放在旁边。第一章先认识 DRM 的通用对象和使用方法，第二章从项目初始化显存区间的 `drm_mm_init()` 展开，追一块 BO 怎样分配、共享并进入设备任务。

**目录**

- [第一章 DRM 基础和使用方法](#第一章-drm-基础和使用方法)
  - [1.1 DRM 解决哪些问题](#11-drm-解决哪些问题)
  - [1.2 常见模块和术语](#12-常见模块和术语)
  - [1.3 用户态怎么用 DRM](#13-用户态怎么用-drm)
  - [1.4 内核驱动怎么接入 DRM](#14-内核驱动怎么接入-drm)
- [第二章 项目 KMD 的整体设计和实现](#第二章-项目-kmd-的整体设计和实现)
  - [2.1 KMD 在系统里的位置](#21-kmd-在系统里的位置)
  - [2.2 从 PCI 枚举到 accel 节点](#22-从-pci-枚举到-accel-节点)
  - [2.3 从 drm_mm_init 到 BO 分配](#23-从-drm_mm_init-到-bo-分配)
  - [2.4 从 BO 到 GPUVA](#24-从-bo-到-gpuva)
  - [2.5 DMA-BUF 怎样进入同一套 KMD](#25-dma-buf-怎样进入同一套-kmd)
  - [2.6 跟一次任务走到设备并返回](#26-跟一次任务走到设备并返回)
  - [2.7 资源何时释放](#27-资源何时释放)
  - [2.8 源码阅读和动手观察](#28-源码阅读和动手观察)

## 第一章 DRM 基础和使用方法

### 1.1 DRM 解决哪些问题

DRM（Direct Rendering Manager）是 Linux 内核里的图形与加速器驱动框架。假设两个进程都想向同一块 GPU 交任务，内核得管理它们各自打开的文件、分配的内存和未完成的工作。若两者还共享一个缓冲区，内核需要让使用方找到同一份数据，并处理读写依赖。设备节点、对象编号、引用计数和同步机制可以由多个驱动复用。具体设备的寄存器、地址翻译格式和命令协议由驱动接入这些机制。 [Linux DRM 内部框架](../../../../linux-7.2/Documentation/gpu/drm-internals.rst)

从一个设备节点看，DRM 有几种入口。显示设备常见 `/dev/dri/cardN`，部分驱动也提供面向渲染的 `/dev/dri/renderDN`。计算加速器可以通过 accel 暴露 `/dev/accel/accelN`。实际能看到哪些节点，取决于驱动声明的能力。用户态的 `libdrm` 可为 ioctl 等操作提供 C 封装，本项目也可以像测试代码那样，直接使用项目的 UAPI 头和 libc 的 `ioctl()`。 [Linux DRM UAPI](../../../../linux-7.2/Documentation/gpu/drm-uapi.rst) · [Linux DRM 设备类型初始化](../../../../linux-7.2/drivers/gpu/drm/drm_drv.c#L703)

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
    App["应用或用户态运行时"] -->|open / ioctl / mmap| Core["DRM 设备和文件入口"]
    Core -->|查找、引用与共享| Obj["GEM / PRIME<br/>缓冲对象和共享 fd"]
    Core -->|驱动定义的提交 ioctl| Job["调度和同步<br/>依赖、任务、fence"]
    Core -->|显示类驱动| KMS["KMS<br/>显示管线和模式设置"]
    Obj --> Driver["设备驱动<br/>内存布局、命令和寄存器"]
    Job --> Driver
    KMS --> Driver
```

### 1.2 常见模块和术语

| 模块 | 先记住什么 | 继续深入时看什么 |
| --- | --- | --- |
| **DRM Core / accel** | 管设备节点、每次打开的文件状态和 ioctl 分发。 | `drm_device` 是设备实例，`drm_file` 对应一次打开，`drm_driver` 是驱动交给框架的能力和回调。 |
| **GEM** | 管 BO 对象、handle、引用与 mmap 支持。 | GEM 全称 Graphics Execution Manager。GEM shmem helper 能用普通内存支撑 BO，驱动也能给 GEM 对象提供自己的显存 backing。 |
| **PRIME** | DRM 侧的共享接口，把 GEM handle 和 dma-buf fd 互相转换。 | DMA-BUF 属于 Linux 通用框架。DRM 设备可用它和其他 DRM 设备或摄像头等子系统共享缓冲区。 |
| **`drm_mm`** | 在指定数值范围内找连续空闲区间。 | 它记录区间的起点和长度。驱动可以让这些数字表示显存偏移，实际字节的位置与用途由驱动决定。 |
| **GPUVM** | 在驱动的软件数据结构里管理 GPUVA 与 BO 的关联。 | `drm_gpuvm` 帮忙维护区间和对象关系。设备页表内容、更新顺序和 TLB 失效仍由各驱动实现。 |
| **DRM Scheduler** | 管任务排队、依赖等待和调用时机。 | `drm_sched_entity` 组织一个客户端的任务流，驱动实现 `.run_job`、`.timedout_job`、`.free_job`。 |
| **fence / syncobj** | 表达任务完成并让其他任务或应用等待。 | `dma_fence` 是内核的完成对象，`dma_resv` 为缓冲区记录相关 fence，DRM syncobj 可引用一个 fence 或 timeline 上的完成点，`sync_file` 可以把 fence 交给用户态。 |
| **KMS** | 面向显示，管理把哪块像素内容送到哪个屏幕。 | `plane` 提供图层输入，`CRTC` 管合成输出和扫描时序，`connector` 表示显示连接端点。 |
| **TTM** | 供需要的驱动管理 BO 在不同内存域的放置和迁移。 | 大型 GPU 驱动可用它做驻留、迁移与驱逐策略。驱动可以按硬件需求选取这些 DRM 基础模块。 |

常见的混淆是把地址、对象编号和完成通知都叫成「GPU 的 fd」。可以用下面的问法区分它们。 **设备 fd** 回答「跟哪个打开的设备文件通信」。**GEM handle** 回答「那个文件中的哪块 BO」。**GPUVA** 回答「GPU 指令从哪个地址取数据」。**dma-buf fd** 表示可以传递的缓冲区引用。**sync_file fd** 表示可等待的完成条件。 [DRM 内存管理](../../../../linux-7.2/Documentation/gpu/drm-mm.rst) · [Linux DMA-BUF 与同步](../../../../linux-7.2/Documentation/driver-api/dma-buf.rst) · [KMS 对象](../../../../linux-7.2/Documentation/gpu/drm-kms.rst)

### 1.3 用户态怎么用 DRM

以支持 GPUVM 的计算设备为例，一次程序可以按下面的顺序读。项目中的 API 名只是这一套 UAPI 的例子，各驱动可以定义自己的分配、绑定和提交请求。

| 应用动作 | Linux 接口 | 本项目的请求 |
| --- | --- | --- |
| 打开设备、问它支持什么 | `open()` 后 `ioctl()` 查询能力 | `gpgpuOpen()` 与 `GPGPU_QUERY` |
| 准备数据与代码缓冲区 | 在设备 fd 上分配 BO 获得 handle | `GPGPU_BO_CREATE` |
| 让 CPU 写数据 | 申请 mmap 偏移并 `mmap()`，按协议同步 | `BO_MMAP_OFFSET` 与 `CPU_PREP/FINI`，普通 UMD 上传使用 SYSTEM staging |
| 让 GPU 寻址 | 将 BO 范围映射到 GPUVA，声明权限 | `GPGPU_VM_BIND` |
| 发任务、等待结果 | 提交计算或拷贝，等完成对象，检查返回状态 | `GPGPU_SUBMIT` / `GPGPU_COPY`，syncobj 与 `sync_file` |
| 完成后回收 | 撤地址映射、解除 CPU mmap、关闭 handle 和 fd | runtime 用 `gpgpuFree()`、`gpgpuClose()` 等封装 |

应用通常拿不到寄存器或 DMA 地址，也无须自己维护设备 ring。内核分发 ioctl 以后，驱动仍须检查 BO 归属、范围和读写权限。譬如 `VM_BIND` 结构里的操作数组由用户提供指针，框架交付固定参数后，由驱动继续复制并验证数组。应用关 handle 时撤销的是名字，仍在映射或执行中的对象可以由独立引用保活。 [Linux ioctl 分发](../../../../linux-7.2/drivers/gpu/drm/drm_ioctl.c#L834) · [项目 UAPI](../../../include/uapi/drm/gpgpu_accel.h) · [应用和 ioctl 对照](20-当前GPGPU-从应用需求到UMD与accel-KMD实现.md)

### 1.4 内核驱动怎么接入 DRM

驱动要先选自己提供的能力，再把对应的回调交给框架。下面几组对象适合按生存时间来理解。

| 对象 | 什么时候建立 | 框架和驱动怎么配合 |
| --- | --- | --- |
| `struct drm_driver` | 编写驱动时定义，所有实例复用这一套回调。 | 这里声明 `driver_features`，填 `.open`、`.postclose`、`.ioctls` 和 PRIME 等入口。 |
| `struct drm_device` | 每块设备绑定时建立一个实例。 | 通过 `devm_drm_dev_alloc()` 初始化，设备准备好后 `drm_dev_register()` 发布用户节点。 |
| `struct drm_file` | 独立 `open()` 时建立。 | DRM 管理文件级对象。驱动的 `.open` 可在 `driver_priv` 放自己的私有 context。 |
| `struct drm_gem_object` | 某个 BO 创建或导入时进入 GEM 对象生命周期。 | 驱动决定数据和引用放哪，并安装 `.free`、`.mmap`、`.export` 等对象回调。 |

接入的顺序通常是先通过总线把设备准备好，初始化内存与执行资源，再注册用户入口。提交路径则先检查请求，准备 BO 引用与 job，等待依赖，由设备回调真正下发。关闭和解绑时，先让新操作停止，再保障在途访问结束，最后按引用归还对象。这样应用看到的节点已经具备可用状态，也允许 fd 或共享缓冲比 PCI 绑定活得更久。 [Linux DRM 设备注册](../../../../linux-7.2/drivers/gpu/drm/drm_drv.c#L1059) · [项目 GEM 对象回调](../../../gpgpu-accel/gpgpu_gem.c#L386)

## 第二章 项目 KMD 的整体设计和实现

### 2.1 KMD 在系统里的位置

项目里有两代驱动。阶段 2 的 `gpgpu-kmd/gpgpu_drv.c` 通过 misc 字符设备暴露 `/dev/gpgpu0`，维护自己的 BO 编号、job 和 `WAIT / REAP`。阶段 3 起的 `gpgpu-accel/` 把设备接入 DRM，当前计算路径用 `/dev/accel/accel0`，声明 `DRIVER_COMPUTE_ACCEL | DRIVER_GEM | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE`。这使计算设备可以复用 GEM、PRIME 和同步对象。 [阶段 2 注册入口](../../../gpgpu-kmd/gpgpu_drv.c#L533) · [当前能力声明](../../../gpgpu-accel/gpgpu_drv.c#L287)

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
    subgraph User["Buildroot Guest 用户态"]
        App["应用 / 算子"] --> UMD["gpgpu-runtime"]
    end
    subgraph Kernel["Buildroot Guest 内核"]
        DRM["DRM Core / accel<br/>/dev/accel/accel0"]
        K["gpgpu-accel KMD"]
        GEM["GEM / PRIME / GPUVM"]
        Sch["Scheduler / syncobj"]
        PCI["PCI / DMA / IRQ API"]
        DRM -->|设备回调| K
        K --> GEM
        K --> Sch
        K --> PCI
    end
    UMD -->|Linux UAPI| DRM
    PCI <-->|MMIO、PCI DMA、MSI-X| Dev["宿主 QEMU<br/>模拟 PCI GPGPU"]
```

上面的 **UAPI** 规定应用怎样向 Linux 提请求，比如 `DRM_IOCTL_GPGPU_SUBMIT`。下面的**设备 ABI** 规定驱动怎样把命令写给 QEMU，例如描述符布局、BAR4 门铃和页表位定义。`gpgpu-accel` 在 Guest 内核中把这两端接起来。CPU 运行 UMD 和驱动时使用 Linux 接口，QEMU 里的设备模型只观察模拟硬件状态。 [accel 用户接口](../../02-接口协议/03-gpgpu-accel-uapi-v1.md) · [设备 GPUVM ABI](../../02-接口协议/04-gpgpu-device-abi-v2.md) · [全文件调用地图](08-GPGPU-accel架构与函数调用详解.md)

### 2.2 从 PCI 枚举到 accel 节点

同一块设备在驱动里同时有两种身份。`struct pci_dev *pdev` 用来找 PCI 资源和 DMA 设备。`struct drm_device drm` 管 DRM 设备实例和用户入口。它们都收在 `struct gpgpu_accel` 里。

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant Q as QEMU 设备
    participant P as Guest PCI Core
    participant K as gpgpu-accel
    participant D as DRM Core
    P->>Q: 读 PCI 配置空间<br/>枚举 1234:1337
    P->>K: 匹配 PCI ID，调用 probe
    K->>P: enable / iomap<br/>映射 BAR0、BAR2、BAR4
    K->>Q: 读 BAR0，核对设备能力
    K->>P: 设置 DMA mask
    K->>K: 初始化 GEM 显存区间
    K->>P: 启用 Bus Master
    K->>K: 分配 coherent ring
    K->>P: 申请 MSI-X，注册 IRQ 回调
    K->>K: 初始化 DRM Scheduler
    K->>D: drm_dev_register
    D-->>K: 发布 accel 设备节点
```

`gpgpu_probe()` 先启用 PCI decode、映射 BAR，然后建立带有 `drm_device` 的 `gpgpu_accel`，再读设备 ABI 和容量。容量必须落在 BAR2 窗口内，后续用 `dma_set_mask_and_coherent()` 确定设备 DMA 地址能力。GEM 管理区间初始化后，驱动执行 `pci_set_master()`，再在 `gpgpu_sched_init()` 中分配 coherent ring、注册 MSI-X 处理函数并初始化 scheduler。启用迁移功能时还要完成相应初始化。最后才发布 DRM 节点。 [设备对象](../../../gpgpu-accel/gpgpu_drv.h#L51) · [PCI probe](../../../gpgpu-accel/gpgpu_drv.c#L311) · [ring、IRQ 和 scheduler](../../../gpgpu-accel/gpgpu_sched.c#L748)

从应用打开设备时又是另一条路。`accel_open()` 找到 DRM minor，`drm_open_helper()` 准备 `drm_file`，再由 `gpgpu_open()` 建 `gpgpu_file`，记录逻辑 context、GPUVM 和 scheduler entity。两次独立 `open()` 得到各自的一套对象和地址映射。**没加载驱动时 `lspci` 也能看到卡，因为 PCI 枚举先发生。驱动成功绑定并注册后，应用才有 accel 节点可打开。** [accel open](../../../../linux-7.2/drivers/accel/drm_accel.c#L117) · [项目 open](../../../gpgpu-accel/gpgpu_drv.c#L51)

### 2.3 从 drm_mm_init 到 BO 分配

你现在选中的代码是 `gpgpu_gem_init()` 中这两行。第二个参数是**起点**，第三个参数是**长度**，都以字节计。`gpu->vram_bytes` 是一块卡报告并通过 BAR2 校验的逻辑显存容量。

```c
/* 把低地址的一页留作保留区，从下一页开始管理 VRAM 偏移。 */
drm_mm_init(&gpu->vram_mm, GPGPU_ACCEL_PAGE_SIZE,
            gpu->vram_bytes - GPGPU_ACCEL_PAGE_SIZE);
```

若容量是 64 MiB，`start = 0x1000`，`size = 0x03fff000`。分配器管理 `[0x1000, 0x04000000)`，右端点不计入，最后可用字节是 `0x03ffffff`。这组数字从 **VRAM 起点**算。Linux `drm_mm_init()` 初始化链表和索引树，把整个范围登记成一个空洞。QEMU 那边的模拟显存已经由设备初始化。调用 `drm_mm_init()` 只建立内核的区间记录。 [项目初始化](../../../gpgpu-accel/gpgpu_gem.c#L866) · [Linux drm_mm_init](../../../../linux-7.2/drivers/gpu/drm/drm_mm.c#L929) · [QEMU VRAM backing](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vram.c#L14)

```text
刚初始化（采用左闭右开区间）
  0x0000      0x1000                                  0x04000000
    | 保留 4 KiB |---------------- 一个空洞 ----------------|

假设先分 8 KiB 给 A，再分 4 KiB 给 B
  0x0000      0x1000           0x3000     0x4000      0x04000000
    | 保留页    | A · 8 KiB      | B · 4 KiB |--- 大空洞 ---|

当 A 最后一份引用释放，drm_mm_remove_node() 归还 A 的区间
  0x0000      0x1000           0x3000     0x4000      0x04000000
    | 保留页    | 小空洞 · 8 KiB | B · 4 KiB |--- 大空洞 ---|
```

后续再请求 4 KiB 时，`DRM_MM_INSERT_BEST` 会优先尝试较小且合适的空洞，结合 4 KiB 对齐找到位置。对齐后，一个请求要落在**同一段连续空洞**中，所以空闲总量超过申请量时，仍可能因为碎片返回 `ENOSPC`。allocator 的搜索和修改由项目的 `memory_lock` 保护，BO 清零在拿到独占区间后、发布 handle 前完成。 [分配调用](../../../gpgpu-accel/gpgpu_gem.c#L583) · [内核区间搜索](../../../../linux-7.2/drivers/gpu/drm/drm_mm.c#L515)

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
    C["gpgpu_bo_create<br/>验证域、尺寸和对齐"] --> Choice{"选择 backing"}
    Choice -->|VRAM| V["gpgpu_vram_create<br/>drm_mm 找区间，清零"]
    Choice -->|SYSTEM| S["drm_gem_shmem_create<br/>Guest RAM 页和 DMA SG 表"]
    V --> H["drm_gem_handle_create<br/>给当前 DRM 文件一个 handle"]
    S --> H
```

**GEM 与 `drm_mm` 是怎么组合的？** GEM 提供统一对象身份和引用计数。VRAM BO 使用 `struct gpgpu_vram_bo` 包住 GEM 基类和一个 `drm_mm_node`，把区间的 `start`、`size` 记在对象上。SYSTEM BO 则用 GEM shmem 管数据页与 DMA 映射。两类 BO 共用 handle 接口，但回收动作依对象类型而定。最后一个 VRAM BO 引用放掉时进 `gpgpu_vram_free()`，才真的把区间还给 `drm_mm`。 [创建与发布 handle](../../../gpgpu-accel/gpgpu_gem.c#L668) · [VRAM 对象释放](../../../gpgpu-accel/gpgpu_gem.c#L448)

### 2.4 从 BO 到 GPUVA

假设 A 的 VRAM BO 从偏移 `0x1000` 起，应用想让 GPU 从 `0x80010000` 读它。`VM_BIND` 把这段 GPUVA、BO 内偏移和访问权限绑定起来。驱动用 `drm_gpuvm` 管软件区间，从最终区间树生成自己的两级页表。页表用 coherent Guest RAM 存放，根寄存器使用 DMA API 返回的地址。设备执行任务时通过 GPUVA 查表。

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
    H["GEM handle + BO 内偏移"] --> B["VM_BIND<br/>关联 GPUVA 范围和权限"]
    B --> S["drm_gpuvm<br/>软件区间索引"]
    S --> P["emit_pte<br/>生成设备两级页表"]
    Q["QEMU 执行时使用 GPUVA"] --> T["查 TLB 或遍历页表"]
    P --> T
    T -->|VRAM 叶| V["VRAM 偏移<br/>访问设备 backing"]
    T -->|SYSTEM 叶| D["DMA 地址<br/>经 PCI DMA 访问 Guest RAM"]
```

候选映射先在驱动里构建，整批验证成功才能提交。队列真正运行时才安装或复用页表根。旧任务引用自己的页表镜像，因此后面重绑同一 GPUVA，也能等前序任务完成后再换根。换根时设备推进代次并失效旧 TLB 条目，避免同一 GPUVA 继续使用旧翻译。 [候选页表](../../../gpgpu-accel/gpgpu_vm.c#L350) · [装根和复用](../../../gpgpu-accel/gpgpu_vm.c#L526) · [QEMU 查表](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c#L71)

**BAR2 的位置在哪？** CPU `mmap()` VRAM BO 时，驱动用 `BAR2 的 Guest 物理基址 + BO 的 VRAM 起点 + BO 内偏移` 定位。假设 BAR2 基址是 `0xf8000000`，对上面的 BO 访问第 `0x18` 字节，BAR2 路径生效的物理地址是 `0xf8001018`。GPU 在自己的地址空间访问 `0x80010018` 时，页表把它翻译成 VRAM 偏移 `0x1018`。两条路访问同一字节。对于 SYSTEM 叶，设备端走的是 DMA 地址，若启用 IOMMU，PCI DMA 还可能需要 IOVA 到 Guest 物理地址的翻译。 [VRAM CPU 映射](../../../gpgpu-accel/gpgpu_gem.c#L468) · [SYSTEM 和 VRAM PTE](../../../gpgpu-accel/gpgpu_vm.c#L310) · [完整地址地图](24-GPGPU显存管理专题.md)

### 2.5 DMA-BUF 怎样进入同一套 KMD

假设设备 A 的进程已生成数据，现在设备 B 要用它。PRIME 是两端进入 GEM 的接口，DMA-BUF 让它们共享底层页。导入端得到的还是 GEM BO，所以后续可以走与普通 BO 同样的 `VM_BIND`、`COPY` 和 `SUBMIT`。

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
    A["设备 A 的 SYSTEM GEM"] -->|PRIME 导出| F["dma-buf fd"]
    F -->|SCM_RIGHTS 跨进程| BF["B 收到的 dma-buf fd"]
    BF -->|PRIME 导入| B["设备 B 的导入 GEM"]
    A --> R["同一份 Guest RAM<br/>同一个 dma_resv"]
    B --> R
    B --> M["B 的 attachment<br/>按 B 的设备做 DMA map"]
    M --> V["B 的 VM_BIND<br/>用自己的 GPUVA 访问"]
```

1. **导出**。DRM core 根据当前 DRM 文件查 handle，调用 `gpgpu_prime_export()`，将 GEM 对象和 `obj->resv` 交给 dma-buf。用户态可通过 Unix socket 的 `SCM_RIGHTS` 传递 fd 引用。 [项目导出](../../../gpgpu-accel/gpgpu_prime.c#L256)
2. **导入**。同设备自导入可以拿原 GEM 引用。跨设备时，DRM helper 建 attachment，再调用 exporter 的 map 回调。项目为 `attach->dev` 生成并映射新的 SG 表，importer 取得已映射的表和原 `dma_resv`。映射表是分开的，数据页仍然共用。 [每设备 DMA map](../../../gpgpu-accel/gpgpu_prime.c#L83) · [Linux PRIME 导入](../../../../linux-7.2/drivers/gpu/drm/drm_prime.c#L968)
3. **提交与交接**。A 写共享 BO 时发布写 fence，B 的读任务可以从 `dma_resv` 取得这个依赖。CPU 读写时还要按 `CPU_PREP/FINI` 或 `DMA_BUF_IOCTL_SYNC START/END` 做缓存交接。fence 回答「前面的任务是否结束」，缓存同步回答「这一端看到的字节是否与 backing 一致」，进程间谁先访问仍由调用方约定。 [依赖与发布](../../../gpgpu-accel/gpgpu_sched.c#L980) · [CPU 同步](../../../gpgpu-accel/gpgpu_prime.c#L142)

共享和导入过程避免另复制一份 backing，这就是本项目这里的零拷贝。设备读取 SYSTEM 页仍消耗 PCI DMA 带宽。普通 UMD 的 H2D/D2H 依然使用 staging，当前 VRAM BO 的 PRIME 导出会返回 `EOPNOTSUPP`。 [VRAM 导出边界](../../../gpgpu-accel/gpgpu_gem.c#L509) · [普通 UMD 拷贝](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [DMA-BUF 专题](25-GPGPU-DMA-BUF共享专题.md)

### 2.6 跟一次任务走到设备并返回

应用已经上传向量 A、B，并绑定了代码和输出 C。此时 `SUBMIT` 请求通过 `drm_ioctl()` 到 `gpgpu_submit_ioctl()`。驱动先检查参数、保留 BO 和页表镜像，再发布 job。GPU kernel 可以动态算地址，当前正式计算会保守地为本份普通映射收集依赖，COPY 则能按源、目的范围收集。和旧驱动的单个 job ID 相比，提交依赖可以来自其他任务、共享 BO 或前序映射更新。 [计算入口](../../../gpgpu-accel/gpgpu_sched.c#L1386) · [访问集的计算](../../../gpgpu-accel/gpgpu_sched.c#L1292)

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant U as Guest UMD
    participant K as accel KMD 与 Scheduler
    participant Q as QEMU GPGPU
    U->>K: SUBMIT<br/>代码、参数和启动形状
    K->>K: 验证请求并加入依赖
    K-->>U: 请求已接受，可等待 fence
    K->>K: 依赖满足，进入 gpgpu_run_job
    K->>K: 安装或复用页表<br/>写 ring，执行 dma_wmb
    K->>Q: 写 BAR4 门铃
    Q->>Q: 取描述符，执行并写 C
    Q-->>K: 更新完成序号，发 MSI-X
    K->>K: 确认终态并通知完成
    K-->>U: sync_file 可读，查询成功或错误
```

驱动里的关键信号按三层读。硬件 fence 对应设备终态，由 `gpgpu_complete()` 根据 IRQ 或轮询结果推进。scheduler 自己的完成 fence 驱动任务收尾。`gpgpu_job_free()` 在清理 userptr 短期访问之后发布独立 done fence，BO 的 `dma_resv` 和用户 syncobj 能观察它。`sync_file` 就绪表示有终态可以读取，UMD 还要检查完成状态。若本笔是 D2H，UMD 在设备完成后才把 staging 的内容写回应用数组。 [硬件完成](../../../gpgpu-accel/gpgpu_sched.c#L258) · [写 ring 和门铃](../../../gpgpu-accel/gpgpu_sched.c#L609) · [完成与归还引用](../../../gpgpu-accel/gpgpu_sched.c#L658) · [UMD 收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

### 2.7 资源何时释放

| 事件 | 当下释放什么 | 还可能留下什么 |
| --- | --- | --- |
| 关闭 GEM handle | 当前文件里的名字和对应计费。 | mmap、DMA-BUF、GPUVA 快照和在途任务可能继续持有对象。 |
| UNMAP 后换根 | 新工作失去旧 GPUVA 的访问入口。 | 设备仍可能使用旧根时，驱动把旧镜像保留到完成或停止确认。 |
| PCI unbind / remove | 关新操作入口，阻止设备继续访问，撤回 IRQ、ring 和 BAR 等硬件资源。 | 旧 fd、共享 backing、任务终态等软件对象按最后的引用回收。 |

PCI 管理的 BAR 映射跟着设备绑定。BO、页表镜像和 `drm_device` 还可能被其他对象持有。`gpgpu_remove()` 先在 BAR 仍有效时处理 PRIVATE 回迁，然后 `drm_dev_unplug()` 阻止新操作并等待受保护的设备访问，再停止 DMA 和撤回 IRQ、ring 等。这样提前把硬件停止和最后一次 `put` 分开，关闭文件或解绑时，异步任务和跨设备缓冲区都有明确的回收路径。 [PCI remove](../../../gpgpu-accel/gpgpu_drv.c#L441) · [停止和回收设备队列](../../../gpgpu-accel/gpgpu_sched.c#L712) · [回收 BO 区间](../../../gpgpu-accel/gpgpu_gem.c#L448)

### 2.8 源码阅读和动手观察

| 第几遍 | 先跳哪些入口 | 读完能画出什么 |
| --- | --- | --- |
| 1 | `gpgpu_probe()` → `gpgpu_open()` | PCI 设备绑定和一次应用打开分别建立哪些对象。 [probe](../../../gpgpu-accel/gpgpu_drv.c#L311) · [open](../../../gpgpu-accel/gpgpu_drv.c#L51) |
| 2 | `gpgpu_gem_init()` → `gpgpu_vram_create()` → `emit_pte()` | VRAM 偏移如何分配，BO 如何变成 GPUVA，CPU 侧 BAR2 又在哪。 [GEM](../../../gpgpu-accel/gpgpu_gem.c#L866) · [PTE](../../../gpgpu-accel/gpgpu_vm.c#L310) |
| 3 | `gpgpu_prime_import()` → `gpgpu_dmabuf_map()` → `gpgpu_prime_sync_locked()` | 同一份数据怎样获得不同设备的访问地址，谁等 fence，谁同步 cache。 [PRIME](../../../gpgpu-accel/gpgpu_prime.c#L279) · [同步](../../../gpgpu-accel/gpgpu_prime.c#L142) |
| 4 | `gpgpu_job_publish()` → `gpgpu_run_job()` → `gpgpu_complete()` → `gpgpu_job_free()` | 从 ioctl 已接受到 QEMU 执行，再到用户拿到终态的时间线。 [提交](../../../gpgpu-accel/gpgpu_sched.c#L891) · [回收](../../../gpgpu-accel/gpgpu_sched.c#L658) |

在已经加载 accel 驱动的测试 Guest 中，可以先看 PCI 与 DRM 是否连到了同一块卡。这里用常见的 `0000:00:04.0` 举例，若 sysfs 链接显示其他 PCI 地址，就换成实际 BDF。

```sh
# 查 PCI ID 与绑定驱动，找到模拟 GPGPU 对应的 BDF。
lspci -nnk -d 1234:1337

# 查看 accel 节点关联的 PCI 设备，链接中应能看到实际 BDF。
ls -l /sys/class/accel/accel*/device

# 如果镜像已部署 QUERY 测试，直接打开节点并查询 GPGPU UAPI。
if [ -x /usr/bin/gpgpu-stage3a-query ]; then
    /usr/bin/gpgpu-stage3a-query /dev/accel/accel0
fi

# 从 debugfs 观察 BO、页表、任务与中断计数。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
grep -E '^(vram_bos|system_bos|vram_bytes|pt_bytes|attachments|jobs|submitted|finished|irq) ' "$D/stats"
```

`lspci` 和 sysfs 证明 PCI 身份与设备绑定。`QUERY` 证明应用实际打开了 DRM 节点并成功取得 UAPI 能力。`stats` 里 BO、页表字节数和在途任务数是存活量，`submitted`、`finished` 和 `irq` 是累计量。观察一笔任务可以先读基线再运行测试，最后比较增量。想从这些结果继续追向 GPUVA、PRIME 或生命周期断言，按相应阶段的验收用例读。 [项目计数器](../../../gpgpu-accel/gpgpu_debugfs.c#L16) · [测试逐项详解](23-GPGPU-accel测试逐项详解.md)

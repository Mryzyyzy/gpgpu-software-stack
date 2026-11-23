# 当前 GPGPU UMD 架构与函数调用详解

[返回学习指南](README.md)

从 [gpgpu-smoke.c 的 main()](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L496) 开始最容易。它先打开设备，再用一套公开 API 做上传、计算、下载和逆序等待。第一次读时只追一条链 `gpgpuOpen → Malloc → MemcpyH2D → LaunchKernel → Wait → MemcpyD2H → Wait → Free → Close`。遇到 `ioctl()` 时，对照下文的内核入口表即可。

本文按软件栈提交 `872d241` 的 **accel runtime** 梳理，主体是 `gpgpu-runtime/gpgpu_runtime.c`。阶段 2 的 UMD 调用图和行号另见对应历史手册。 [当前实现](../../../gpgpu-runtime/gpgpu_runtime.c)、[阶段 2 历史手册](../01-阶段2-KMD与UMD/14-阶段2-UMD架构与函数调用详解.md)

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
    App["Guest 应用、ops 或 LLM"] -->|公开 gpgpu.h API| API
    subgraph UMD["Guest 用户态 · gpgpu_runtime.c"]
        API["gpgpuOpen · 持有 fd"]
        API --> BO["Malloc / StorageMap<br/>管理 BO、GPUVA 与 view"]
        API --> Copy["MemcpyH2D / D2H<br/>准备 SYSTEM staging"]
        API --> Launch["LaunchKernel / LaunchValues<br/>生成独占参数快照"]
        Wait["gpgpuWait<br/>查询终态，D2H 写回"]
    end
    BO -->|BO_CREATE / VM_BIND| KMD
    Copy -->|CPU_PREP / FINI + COPY| KMD
    Launch -->|SUBMIT| KMD
    KMD["Guest 内核 · gpgpu-accel<br/>/dev/accel/accel0"] -->|ring + doorbell| Dev["宿主 QEMU GPGPU"]
    Dev -->|设备完成 / MSI-X| KMD
    KMD -->|独立 sync_file| Wait
    Wait -.->|状态与下载结果| App
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class API,BO,Copy,Launch,Wait focus
```

图中的三条提交支路在同一个设备 fd 汇合。沿 `Copy → KMD → QEMU → Wait` 走一遍，就能找到数据从应用数组到设备再回到 CPU 的每次交接。 [从应用需求到实现](20-当前GPGPU-从应用需求到UMD与accel-KMD实现.md)

## 小目录

- [1. 文件地图与新旧入口](#1-文件地图与新旧入口)
- [2. 设备、BO、GPUVA 和 job](#2-设备bogpuva-和-job)
- [3. Open、分配和 VM_BIND](#3-open分配和-vm_bind)
- [4. H2D、D2H 和 CPU cache](#4-h2dd2h-和-cpu-cache)
- [5. LaunchKernel、LaunchValues 和参数页缓存](#5-launchkernellaunchvalues-和参数页缓存)
- [6. Wait、逆序收尾与设备恢复](#6-wait逆序收尾与设备恢复)
- [7. 大显存 storage 和 view](#7-大显存-storage-和-view)
- [8. Managed、HMM 和 PRIVATE 迁移](#8-managedhmm-和-private-迁移)
- [9. 调试、验证与源码阅读顺序](#9-调试验证与源码阅读顺序)

## 1. 文件地图与新旧入口

~~~text
Buildroot guest 用户态
  gpgpu-chat / gpgpu-llm / gpgpu-ops / 独立 smoke
      └── gpgpu.h 公共 API → gpgpu_runtime.c
            ├── CPU mmap / memcpy，准备参数或 SYSTEM staging
            └── open / ioctl / poll → /dev/accel/accel0
Buildroot guest 内核态
  DRM accel → gpgpu-accel
      ├── GEM BO 与 CPU 访问协议
      ├── 每个打开文件的 GPUVM、映射和 DRM scheduler
      └── 设备命令、DMA、IRQ 和 fence
QEMU
  模拟 gpgpu PCI 设备 → 解释或 fast 执行、地址翻译、DMA
~~~

**UMD 在 guest 用户态。** 它把应用传入的 buffer、偏移和标量变成 DRM 请求，持有资源和完成凭据，并负责将下载的结果写回应用内存。算子的数学逻辑在 kernel 与设备后端，ring/doorbell 和页表由 KMD 管理。 [公共 API](../../../gpgpu-runtime/include/gpgpu.h)、[accel 驱动架构](08-GPGPU-accel架构与函数调用详解.md)、[算子架构](10-GPGPU-ops架构与函数调用详解.md)

| 文件 | 先看什么 |
| --- | --- |
| [include/gpgpu.h](../../../gpgpu-runtime/include/gpgpu.h) | `gpgpu_device`、`gpgpu_buffer`、`gpgpu_storage`、`gpgpu_job`，调用方需要遵守的保活、参数和等待约定 |
| [gpgpu_runtime.c](../../../gpgpu-runtime/gpgpu_runtime.c) | 主体文件。上半部是 fence、BO、拷贝、提交和收尾，后半部是 managed、storage、校验及统计 |
| [gpgpu_runtime_legacy.c](../../../gpgpu-runtime/gpgpu_runtime_legacy.c) | 阶段 2 字符设备后端的兼容实现。显式 `TRANSPORT=legacy` 才编入 |
| [Makefile](../../../gpgpu-runtime/Makefile) | 默认 `TRANSPORT=accel`。这里构建 smoke/managed 测试，其他模块的 Makefile 可直接把 runtime 源文件编入自己的产物 |
| [tests/gpgpu-smoke.c](../../../gpgpu-runtime/tests/gpgpu-smoke.c) | 完整应用入口。普通向量加、ReLU、GEMM、两个提交线程及逆序 Wait |
| [tests/gpgpu-managed-test.c](../../../gpgpu-runtime/tests/gpgpu-managed-test.c) | 用同一批 RV32 算子对照 SYSTEM、显式 PRIVATE 预取和按需迁移 |
| [include/uapi/drm/gpgpu_accel.h](../../../include/uapi/drm/gpgpu_accel.h) | 用户态和 KMD 的 ioctl 结构。追 `DRM_IOCTL_GPGPU_*` 时看这里 |
| [gpgpu-accel/gpgpu_drv.c](../../../gpgpu-accel/gpgpu_drv.c#L256) | 驱动侧 ioctl 注册表，按功能跳转到 GEM、scheduler 和 userptr |

| 读代码时要认出的差异 | 当前 accel | 阶段 2 legacy |
| --- | --- | --- |
| 文件节点 | `/dev/accel/accel0` | `/dev/gpgpu0` |
| 参数槽中的设备地址 | VM_BIND 建立的 file 私有 GPUVA | 受控 VRAM offset |
| GPU 完成凭据 | DRM syncobj 导出的 `sync_file` | 旧 WAIT/REAP 与完成记录 |
| 错误后恢复 | 关闭当前 file，重开后重新创建资源 | 有旧 UAPI 的 reset 路径 |
| 运行时选择 | 编译时选定 accel，打开失败返回错误 | 显式按 legacy 构建 |

## 2. 设备、BO、GPUVA 和 job

| 对象 | 内部记录 | 读代码时注意 |
| --- | --- | --- |
| `gpgpu_device` | 设备 fd、mutex、有序 VA 链、job 链、storage 链、managed 登记、统计和空闲参数页 | 一次 open 对应一个 DRM file，由 KMD 创建逻辑 context、GPUVM 和 scheduler entity。两个 open 即使碰巧分到同一个 GPUVA 数值，也有各自的映射 |
| `gpgpu_buffer` | 所属 device、GEM handle、GPUVA、`size`、`rounded` 和可选 CPU map | `size` 是应用请求长度，`rounded` 是 4 KiB 对齐后的映射长度。只有内部 SYSTEM 临时 BO 在此建立 CPU mmap |
| `gpgpu_storage` | 一个 VRAM GEM handle、物理容量、活跃 view 数 | 可以只持有 backing。view 是复用这个 handle 的 `gpgpu_buffer`，有自己的 GPUVA 和 storage 内偏移 |
| 公开 `gpgpu_job` | 一个 runtime 本地 ID | 同一个 device 的 Wait 会消费该 ID。提交之后真正的凭据留在内部任务记录 |
| 内部 `pending` | ID、独立 fence fd、临时 BO、D2H 目标指针、完成状态 | 临时 BO 由任务持有到终态，D2H 的目标指针由应用保活 |

CPU 指针、GPUVA、GEM handle 和 DMA 地址都可能是整数，但生命周期和解释者不同。普通 API 用 `buffer + offset`，runtime 查该 buffer 的 GPUVA；设备页表再将 GPUVA 翻译到 VRAM 或 SYSTEM backing。SYSTEM DMA 映射由内核管理，应用不会向 COPY/SUBMIT 传 DMA 地址。第 8 节的 managed 路径有意让 **CPU VA 和 GPUVA 数值相同**，仍要经过内核登记和设备翻译。 [内部数据结构](../../../gpgpu-runtime/gpgpu_runtime.c#L32)、[KMD 打开文件](../../../gpgpu-accel/gpgpu_drv.c#L51)、[GPUVM ABI](../../02-接口协议/04-gpgpu-device-abi-v2.md)

## 3. Open、分配和 VM_BIND

~~~text
gpgpuOpen(&d)
├── open(GPGPU_DEVICE 或 /dev/accel/accel0, O_RDWR | O_CLOEXEC)
│   └── KMD gpgpu_open() → file context、scheduler entity、GPUVM
├── DRM_IOCTL_GPGPU_QUERY
│   └── 要求 BO、GPUVM、SCHED、PRIME 能力，32 位 GPUVA 和 4 KiB 页
└── 建 device mutex、初始化 jobs 链，保存 info 快照

gpgpuMalloc(d, bytes, &b)
└── 持 device mutex → buffer_new(..., VRAM)
    ├── 申请长度按页取整，从高半 GPUVA 做首适配
    ├── DRM_IOCTL_GPGPU_BO_CREATE → backing 和当前 file 的 handle
    ├── （SYSTEM 临时 BO 才执行）BO_MMAP_OFFSET → CPU mmap
    ├── bind_one(b, MAP)
    │   ├── sync_create() → 独立 binary syncobj
    │   ├── DRM_IOCTL_GPGPU_VM_BIND → gpgpu_vm_bind_ioctl()
    │   ├── sync_export() → sync_file fd
    │   └── fence_wait() → 等本次绑定完成，再关闭 fd 和 syncobj
    └── 插入 VA 链并把 buffer 交给应用
~~~

`BO_CREATE` 决定“内存在哪里”，`VM_BIND` 决定“GPU 用什么虚拟地址访问它”。device 维护按 GPUVA 排序的区间，在 `[0x80000000, 0x100000000)` 找第一个足够大的空洞，释放链节点后相邻空洞自然连起来。普通 `gpgpuMalloc()` 请求须在 64 MiB 以内。举例，分配 4097 字节时占两个 4 KiB 页，应用检查仍限制在原来的 4097 字节。VRAM MAP 的权限包含 R/W/X，SYSTEM staging 默认 R/W。 [分配](../../../gpgpu-runtime/gpgpu_runtime.c#L251)、[VM_BIND 参数](../../../gpgpu-runtime/gpgpu_runtime.c#L200)、[KMD MAP 接收](../../../gpgpu-accel/gpgpu_sched.c#L1338)

`gpgpuGetInfo()` 返回打开时的快照，其中 `queue_entries` 在 accel 为零。设备 ABI、DRM UAPI 版本和 capability 分属不同层。读算子后端能力用 `gpgpuGetComputeInfo()`，读本次 file 的显存及系统配额用 `gpgpuGetMemoryLimits()`。两者沿原 fd 查询。 [Open/GetInfo](../../../gpgpu-runtime/gpgpu_runtime.c#L392)、[计算和内存查询](../../../gpgpu-runtime/gpgpu_runtime.c#L1006)

## 4. H2D、D2H 和 CPU cache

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
    subgraph H["H2D · 上传"]
        HS["应用输入"] -->|PREP → memcpy → FINI| HT["独立 SYSTEM staging"]
        HT -->|设备 COPY| HD["VRAM 或目的 BO"]
    end
    subgraph D["D2H · 下载"]
        DS["源 BO"] -->|设备 COPY| DT["独立 SYSTEM staging"]
        DT -->|等 fence 后<br/>PREP → memcpy → FINI| DD["应用输出"]
    end
```

~~~text
H2D  gpgpuMemcpyH2D(dst, off, src, n, &job)
└── transfer(read=false)
    ├── 验证范围，先准备 pending 和独占 SYSTEM staging
    ├── cpu_access(CPU_PREP, WRITE) → memcpy(src → staging.mmap) → CPU_FINI
    ├── copy_fence(staging.gpuva → dst.gpuva + off)
    │   └── COPY ioctl → 导出 sync_file → 释放临时 syncobj handle
    └── job_publish()，应用可复用 src，等待 job 后确认设备结果

D2H  gpgpuMemcpyD2H(dst, src, off, n, &job)
├── transfer(read=true)
│   ├── 准备 pending 和独占 SYSTEM staging
│   ├── copy_fence(src.gpuva + off → staging.gpuva)
│   └── 记录 dst 和 n，发布 job
└── gpgpuWait() / gpgpuDeviceSynchronize()
    └── finish_job()
        ├── 等 COPY fence 终态并检查错误
        ├── 成功才 CPU_PREP(READ) → memcpy(staging.mmap → dst) → CPU_FINI
        └── 回收临时 BO，记录收尾结果
~~~

普通上传和下载都经过 staging。H2D 返回前复制的是 CPU 输入快照。D2H 提交返回时，`dst` 仍只是挂在 pending 上的应用指针，调用方要保活到收尾完成。比如从一个临时函数传栈数组给 D2H，必须在离开该函数前完成 Wait 或 Synchronize。 [传输入口](../../../gpgpu-runtime/gpgpu_runtime.c#L442)、[完成收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

### CPU_PREP、CPU_FINI 和 fence 各管什么

`mmap()` 给 CPU 建立可访问地址。读写 staging 时，runtime 还通过 `CPU_PREP` 等待 reservation 上的相关依赖，并交由 KMD 按 backing 做 DMA 缓存同步。CPU 改完数据通过 `CPU_FINI` 结束访问，并按驱动规则交回给设备。COPY fence 则报告那次设备任务的完成与错误。D2H 同时要等 fence、执行 CPU 访问协议、做最后的 CPU memcpy。GEM/PRIME 的具体同步规则在驱动里，当前普通 runtime 不把应用的任意指针直接交给 dma-buf。 [runtime CPU 访问包装](../../../gpgpu-runtime/gpgpu_runtime.c#L298)、[KMD CPU 访问](../../../gpgpu-accel/gpgpu_gem.c#L804)、[KMD COPY](../../../gpgpu-accel/gpgpu_sched.c#L1491)

## 5. LaunchKernel、LaunchValues 和参数页缓存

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
    K["LaunchKernel<br/>参数源是 BO"] --> Read["通过 COPY 读取最新 64 B"]
    V["LaunchValues<br/>参数源是 CPU 传入的 8 个值"] --> Snap["填独占参数页"]
    Read --> Snap
    Snap --> Patch["按 address_arg_mask<br/>把选中槽写成 GPUVA"]
    Patch --> Sub["SUBMIT<br/>参数页由在途任务保活"]
    Sub --> Fin{"等待并完成收尾"}
    Fin -->|成功且可缓存| Cache["参数页归还空闲池"]
    Fin -->|任务失败等边界| Drop["释放或走设备错误清理"]
```

两条普通计算入口共用 `gpgpu_launch_info`。其中 kernel 是已上传的 BO，入口有 4 字节对齐检查。参数固定为 8 个小端 u64 槽。若槽号 `i` 的 mask 位为 1，runtime 用 `arg_bindings[i].buffer->va + offset` 写进该槽，绑定必须属于本 device。举例，向量加可将槽 0/1/2 绑定 A/B/C，槽 3 放长度，`address_arg_mask=0x07`。 [提交结构](../../../gpgpu-runtime/include/gpgpu.h)、[向量加实参](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L170)

~~~text
gpgpuLaunchKernel(d, &info, &job)           参数源是设备上的 args BO
├── 检查 kernel/args/binding、范围和 64B 参数
├── job_new() → buffer_new(SYSTEM, 64B)
├── copy_fence(args BO → 临时参数 BO) → fence_wait()
├── CPU_PREP(READ|WRITE)，只重定位地址槽，CPU_FINI
└── launch_submit_locked() → job_publish()

gpgpuLaunchValues(d, &info, values, &job)    参数源是 CPU 的 8 个值
├── 要求 info.args / args_size / args_offset 清零
├── job_new() → launch_args_acquire()
├── CPU_PREP(WRITE)，逐槽写入 CPU 值或 GPUVA，再 CPU_FINI
├── launch_submit_locked()
│   ├── 填 kernel_gpuva、args_gpuva、grid、block 和 max_cycles
│   ├── DRM_IOCTL_GPGPU_SUBMIT → KMD gpgpu_submit_ioctl()
│   └── sync_export() → 保留本 job 对应的完成 fd
└── job_publish() → 返回 runtime job ID
~~~

`LaunchKernel()` 先 **同步** COPY 64B，再提交 **异步**计算，因为原参数 BO 可能刚被前序 GPU 写过。重定位只发生在副本，原参数保持原样。`LaunchValues()` 针对本来就在 CPU 里的参数，直接做快照。算子库是典型调用方，`gpgpuOperatorEnqueue()` 按 session 的 direct 参数策略在二者之间选择。runtime 的检查能提前报错，kernel 执行中的任意取指、load/store 仍由 KMD 和设备 GPUVM 的 R/W/X 校验。 [LaunchKernel](../../../gpgpu-runtime/gpgpu_runtime.c#L506)、[LaunchValues](../../../gpgpu-runtime/gpgpu_runtime.c#L548)、[算子 Enqueue](../../../gpgpu-ops/operators.c#L106)、[KMD SUBMIT](../../../gpgpu-accel/gpgpu_sched.c#L1386)

内核接到 SUBMIT 后，会固定这次计算使用的 VM image，检查 kernel/args 地址和权限，收集 BO 访问与依赖，再通过 `formal_publish()` 提交给 DRM scheduler。等 scheduler 调用 `gpgpu_run_job()`，驱动才把命令送到设备，完成后沿 fence 通知用户态。这样同样的 UMD 调用不需要知道硬件 ring 槽、doorbell 或 IRQ vector。 [KMD 提交与调度](../../../gpgpu-accel/gpgpu_sched.c#L1323)、[设备执行入口](../../../gpgpu-accel/gpgpu_sched.c#L506)

### 已完成参数页如何复用

~~~text
gpgpuSetLaunchCache(d, capacity)     0–8，默认 0，要求没有未消费 job
  LaunchValues
  └── launch_args_acquire()
      ├── 有空闲参数页 → 出栈，该 job 独占
      └── 无空闲页 → 新建一个 SYSTEM BO

  finish_job()
  └── launch_args_release()
      ├── 成功终态且容量允许 → 页留在 VA 链，归还空闲栈
      └── 错误、LOST、缓存满或关闭 → buffer_delete()
~~~

64 字节快照利用的是一页 SYSTEM 映射。常驻一个空闲页可省掉重复的 CREATE、mmap、MAP 和 UNMAP。复用后仍执行 CPU_PREP/FINI、SUBMIT 和独立 fence。即使容量配置为 1，只要第一份参数仍在途，第二笔提交也会申请另一块；容量限制的是**空闲缓存**。缓存只用于 `LaunchValues()`，不接收普通 COPY staging 或 `LaunchKernel()` 参数。聊天 pooled 启用 1 页。 [取页和归还](../../../gpgpu-runtime/gpgpu_runtime.c#L308)、[缓存配置](../../../gpgpu-runtime/gpgpu_runtime.c#L586)、[聊天 pooled](../../../gpgpu-chat/engine_pooled.c#L8)

## 6. Wait、逆序收尾与设备恢复

### 6.1 一个同步对象怎样变成完成 fd

~~~text
MAP / UNMAP / COPY / SUBMIT
├── sync_create()                     DRM 创建 binary syncobj
├── ioctl(... out_syncobj=h)          驱动将本次 job 的完成 fence 关联到 h
├── sync_export(h)                     导出持有该 fence 的 sync_file fd
└── sync_destroy(h)                    释放临时 handle，fd 继续持有 fence

gpgpuWait(d, id, timeout)
├── 在 pending 链里找到 id
├── 顺序 finish_job() 到指定任务，所有等待共用本次预算
│   ├── 已 done → 直接取缓存结果
│   ├── fence_wait() → poll() → SYNC_IOC_FILE_INFO
│   └── 已终态 → 关 fd，做必要的 CPU memcpy，释放临时 BO，缓存状态
└── 只消费目标 id；其他已完成记录仍可被 Wait
~~~

导出后等待的是这一次提交的 fence，runtime 的 job ID 只用于查自己的链表。单叶 fence 直接查询，一般容器可退到两步查询并读取叶项错误。`poll()` 被唤醒后，还需读 fence 状态来区分成功和设备报错。KMD 内部还使用 scheduler 和硬件 fence，往外只给 apps 需要的完成凭据。 [syncobj 和 fence](../../../gpgpu-runtime/gpgpu_runtime.c#L113)、[Wait](../../../gpgpu-runtime/gpgpu_runtime.c#L611)、[KMD 完成链](08-GPGPU-accel架构与函数调用详解.md#63-三种-fence-为什么都存在)

跟着 smoke 算一次 **逆序 Wait**。假设先提交 `a = D2H(A)`，再提交 `b = D2H(B)`。先 `Wait(b)` 会按链顺序收尾 a 和 b，两个 CPU 目标都已处理，调用返回 b 的结果。a 的完成记录仍在，`Wait(a)` 可取得它的状态并消费它。再次等待已消费的同一 ID 返回 INVALID。 `DeviceSynchronize()` 则收尾全部记录，保留每个终态给后续 Wait。软件链表最多保留 1024 项，这是 runtime 未消费记录上限，驱动也有独立的准入额度。 [逆序 smoke](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L123)、[提交链与上限](../../../gpgpu-runtime/gpgpu_runtime.c#L365)

### 6.2 两种 TIMEOUT 和两个失败边界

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
    W["gpgpuWait · 等 sync_file"] --> Q{"等待结果"}
    Q -->|等待预算用完| Retry["本次等待超时<br/>保留 job 和 fd，可再等"]
    Q -->|fd 可读| F{"查询叶 fence 的终态"}
    F -->|设备执行超时| Fail["返回任务超时<br/>按终态收尾，不写回 D2H"]
    F -->|成功| OK["完成收尾<br/>D2H 写回应用数组"]
    F -->|其他设备错误| FailOther["返回相应失败并收尾"]
```

| 遇到的情况 | 本次怎么返回 | 接下来怎样处理 |
| --- | --- | --- |
| `poll()` 等到 host 调用预算，fence 仍在途 | TIMEOUT，`completed=false` | job/fd/临时 BO 继续保活，同一个 ID 可再等 |
| fence 已终态，叶状态为 `-ETIMEDOUT` | TIMEOUT，`completed=true` | 错误收尾，目标 job 可被消费，runtime 标记 LOST |
| VM_BIND 因 ENOMEM/ENOSPC 在准入前被拒 | NO_MEMORY | 新建 MAP 可以回滚，已拒请求没有发布新绑定，允许之后重试。释放时 UNMAP 失败另有 LOST 保护 |
| ioctl 已接受，导出 `sync_file` 失败，例如 EMFILE | 返回该次操作的错误，runtime 标记 LOST | 此时 job 链可能为空，内核已可能执行了操作，关闭当前 file 后重建 |
| VM_BIND 已接受，完成 fence 返回错误 | 保留该次操作的错误，runtime 标记 LOST | 禁止继续复用该 file 的 VA |

`timeout_ns` 是用户态等待预算，`max_cycles` 是提交给设备的执行预算。Wait 用单调时钟计算剩余时间，中断重试也扣同一个预算。遇到错误要结合**是否准入、是否有完成 fd、是否已终态**，单看一个状态名无法推出能否复用内存。 [等待标志](../../../gpgpu-runtime/gpgpu_runtime.c#L171)、[绑定错误边界](../../../gpgpu-runtime/gpgpu_runtime.c#L200)、[fd 压力测试](../../../gpgpu-runtime/tests/gpgpu-fd-pressure-test.c)

### 6.3 Free、Close 和多线程

~~~text
gpgpuFree(buffer)
├── 持锁 synchronize_locked()
└── buffer_delete()
    ├── bind_one(UNMAP) 并等待；失败则置 LOST
    ├── 从 runtime 的有序 VA 表移除
    └── bo_close() → munmap / GEM_CLOSE（view 只降引用）

gpgpuClose(device)
├── 同步收尾，释放 pending 记录
├── 尝试 USERPTR_UNREGISTER
├── 销毁 buffers（包括 view 和空闲参数页）
├── 关闭 storages，最后 close(device fd)
└── 销毁 mutex 和 UMD device
~~~

同一 device 可被多个提交线程共享，UMD mutex 保证 BO、VA、job 链的修改有序。由于 Wait 也持这把锁，长等待可能阻塞同 device 的其他 API。应用要管理 buffer 的寿命，Free/Close 不能与该对象正在使用的线程并发。accel 的 `gpgpuReset()` 返回 DEVICE_LOST，关闭文件后由内核清理未能在用户态确认的映射，再 Open 并重建需要的 BO 与数据。聊天或 LLM 的逻辑 KV Reset 是更上层的状态操作。 [Free](../../../gpgpu-runtime/gpgpu_runtime.c#L430)、[Close/Reset](../../../gpgpu-runtime/gpgpu_runtime.c#L644)、[LLM 恢复用例](../../../gpgpu-llm/tests/gpgpu-llm-recovery.c)

## 7. 大显存 storage 和 view

~~~text
gpgpuStorageAlloc(d, total_bytes)
├── 查 VRAM_STORAGE 能力和 MEMORY_INFO.max_vram_bo
├── BO_CREATE(VRAM) → 持有大 GEM backing
└── 记录 storage，无 VM_BIND

gpgpuStorageMap(storage, offset64, length, &view)
├── 查 4KiB 对齐、物理范围和高半 GPUVA 空洞
├── 让 view 借用 storage handle，同时保存 64 位 storage_offset
├── bind_one(MAP, bo_offset=storage_offset) → 等 fence
└── views++，view 可以给普通 Memcpy / Launch 使用

gpgpuStorageUnmap(view)
└── 先收尾 job 和 D2H → UNMAP → 归还 VA，views--

gpgpuStorageFree(storage)
└── views==0 才 GEM_CLOSE；仍有 view 返回 BUSY
~~~

例如假设显存配额允许一个大于 4 GiB 的 storage，可以将 `offset=0x100000000` 处的 4096 字节映射到高半 GPUVA 的某个 4 KiB 空洞。这里 `0x100000000` 是 backing 内偏移，kernel 使用的 GPUVA 仍落在 32 位窗口内。UMD 用本 file 的真实配额，不用 BAR 大小直接猜单对象可用量。真实 guest 验证覆盖高位偏移、解除映射再重绑和不同 file 的内容隔离。 [Storage API](../../../gpgpu-runtime/gpgpu_runtime.c#L908)、[高位偏移测试](../../../gpgpu-accel/tests/gpgpu-vram-test.c)、[显存协议](../../02-接口协议/06-gpgpu-vram-v1.md)

读算子输入检查时注意 storage 别名。`gpgpuCheckBufferRange()` 验证应用给出的实际区间，`gpgpuCheckBufferDisjoint()` 比较同一 handle 下的 `storage_offset + 绑定内偏移`。两个 view 即使在两个不同 GPUVA 上，也可能重叠同一物理区间。`gpgpuGetMemoryStats()` 只给 storage backing 记一次账。Qwen resident 权重正是用大 storage 和有限 GPUVA 窗口，在需要时换绑。 [范围与别名检查](../../../gpgpu-runtime/gpgpu_runtime.c#L1018)、[Qwen 窗口](../../../gpgpu-llm/qwen_storage.c#L72)

## 8. Managed、HMM 和 PRIVATE 迁移

### 8.1 两种登记，复用同一条提交链

| 入口 | CPU 指针从哪里来 | 授权和释放 |
| --- | --- | --- |
| `gpgpuManagedAlloc()` | runtime 第一次用 `MAP_32BIT` 建低地址、匿名私有 1 MiB arena，按页首适配分子块 | 登记整块 arena，释放最后一个子块时尝试注销并解除自有 CPU 映射 |
| `gpgpuManagedRegister()` | 应用已有的页对齐、低于 2 GiB 的匿名私有范围，最大 1 MiB | 登记范围，应用保有原 mmap，注销后由它决定何时 munmap |

两种方式在一个 runtime device 中互斥，合规的 CPU VA 可写入 managed kernel 的参数槽。登记通过 `USERPTR_REGISTER` 绑定到 file 的 mm 和授权范围，KMD 还会检查 VMA、页类型和权限。运行时只记录范围，内核用 HMM 和 notifier 管理页与映射的有效期。应用在提交成功至 Wait 之间避免并发修改有关 CPU 数据。 [登记/注销](../../../gpgpu-runtime/gpgpu_runtime.c#L676)、[低地址 arena](../../../gpgpu-runtime/gpgpu_runtime.c#L726)、[KMD USERPTR](../../../gpgpu-accel/gpgpu_userptr.c#L319)

~~~text
ManagedAlloc / ManagedRegister
└── managed_register_locked() → USERPTR_REGISTER

LaunchManaged / LaunchManagedPrivate / LaunchManagedStart
└── launch_managed()
    ├── 校验登记、能力、窗口和 prepare 上限
    ├── 复制 CPU args 到独占 64B SYSTEM 参数 BO
    ├── SUBMIT(flag=MANAGED[,PRIVATE][,PREFETCH_ON_START], userptr_handle)
    │   └── gpgpu_submit_ioctl() → gpgpu_userptr_prepare()
    │       └── 本任务的短期授权与临时 GPUVM image
    └── export sync_file → job_publish() → 沿用普通 Wait

ManagedQuery / ManagedPrefetch
├── Query → MIGRATE QUERY，读取配额、驻留和迁移累计量
└── Prefetch → 检查登记/子块覆盖，再 synchronize_locked()
    └── 按 1/4/16 页切窗口 → MIGRATE TO_VRAM 或 TO_RAM → 汇总逐页结果
~~~

### 8.2 三种容易混在一起的“预取”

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
    A["减少 kernel 访问时的等待"] --> Place["显式 ManagedPrefetch<br/>先改变页的驻留位置"]
    A --> Start["任务启动前准备<br/>发布根表前填叶 PTE"]
    A --> Near["缺页邻页预取<br/>先修必需页，再试邻页"]
    Place -->|数据所在位置| Mem["Guest RAM 或 VRAM"]
    Start -->|只在本任务有效| Table["这笔 job 的临时页表"]
    Near -->|只在本任务有效| Table
```

| 方式 | 何时做 | 实际含义 |
| --- | --- | --- |
| `LaunchManaged(..., prefetch_pages)` | GPU 触发实际 fault 时 | 尝试准备相邻 1/4/16 页。SYSTEM 路径为任务建立访问映射 |
| `LaunchManagedPrivate()` / `ManagedPrefetch(PRIVATE)` | 前者允许任务缺页时尝试迁入，后者在调用时主动迁移 | PRIVATE backing 在 VRAM，配额不足可走 SYSTEM。处理过的页数、当前驻留量和累计迁移字节分别统计。分窗口出错保留已处理结果 |
| `LaunchManagedStart()` | 此任务启动前，在该任务的短期授权内 | 按登记范围预建 PTE，最多 64 页即 256 KiB，利用 SYSTEM 或 PRIVATE 策略 |

`LaunchManagedStart()` 看**登记的长度**，所以普通 Alloc 即使只分 4 KiB，背后的 1 MiB 登记也超过该入口上限。应显式 Register 合规小范围来验证它。成功 Wait 后，若数据仍在 PRIVATE，CPU 读可由正常缺页触发回迁。普通 memcpy 路径的 CPU staging 和 managed 的同址访问机制由两组 API 表达。 [managed 提交](../../../gpgpu-runtime/gpgpu_runtime.c#L782)、[预取循环](../../../gpgpu-runtime/gpgpu_runtime.c#L861)、[Start 入口](../../../gpgpu-runtime/gpgpu_runtime.c#L1068)、[准备和参数合同](../../02-接口协议/07-gpgpu-prefetch-start-v1.md)、[内核缺页与迁移](08-GPGPU-accel架构与函数调用详解.md#7-userptrgpu-缺页和短期映射)

## 9. 调试、验证与源码阅读顺序

### 9.1 按 API 找驱动入口

| 应用症状 | 先跟 UMD | 再跟 KMD |
| --- | --- | --- |
| 打不开或查询能力失败 | `gpgpuOpen()`，检查设备节点和 `GPGPU_DEVICE` | [gpgpu_open()](../../../gpgpu-accel/gpgpu_drv.c#L51)、[gpgpu_query()](../../../gpgpu-accel/gpgpu_drv.c#L146) |
| 分配有 BO，但 MAP 或释放报错 | `buffer_new()`、`bind_one()`、`buffer_delete()` | [gpgpu_bo_create()](../../../gpgpu-accel/gpgpu_gem.c#L668)、[gpgpu_vm_bind_ioctl()](../../../gpgpu-accel/gpgpu_sched.c#L1338) |
| 上传/下载报错 | `transfer()`、`copy_fence()`、`finish_job()` | [gpgpu_copy_ioctl()](../../../gpgpu-accel/gpgpu_sched.c#L1491)、[CPU_PREP/FINI](../../../gpgpu-accel/gpgpu_gem.c#L845) |
| Launch 有 ID，但 Wait 超时或失败 | `launch_submit_locked()`、`fence_wait()`，同时区分 max_cycles 和 timeout_ns | [gpgpu_submit_ioctl()](../../../gpgpu-accel/gpgpu_sched.c#L1386)、[gpgpu_run_job()](../../../gpgpu-accel/gpgpu_sched.c#L506) |
| 只有 managed 失败 | 查登记大小、capability、迁移开关和同一 mm | [gpgpu_userptr_register()](../../../gpgpu-accel/gpgpu_userptr.c#L319)、[gpgpu_migrate_ioctl()](../../../gpgpu-accel/gpgpu_migrate.c#L848) |

`gpgpuGetRuntimeProfile()` 的 `vm_binds/copies/computes` 统计**已被内核接受**的次数。`GetMemoryStats()` 管 runtime 持有的页对齐 BO 和拷贝字节，`reset=1` 还要求无未消费 jobs。对照时用 guest debugfs 观察活跃 job、映射、BO 和页表，用 GPU fence 与 CPU reference 确认执行和结果。VM_BIND 次数下降可证明参数页少绑边界，单凭这个计数无法得到耗时。 [运行时计数](../../../gpgpu-runtime/gpgpu_runtime.c#L602)、[内存计数](../../../gpgpu-runtime/gpgpu_runtime.c#L1054)、[真实参数缓存测试](../../../gpgpu-chat/tests/gpgpu-launch-cache-guest.c)

### 9.2 先跑 host，再进 guest

~~~bash
# WSL host：从当前仓库读取源码，在临时目录构建，避免和 Buildroot 的 .o 混用。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
BUILD=$(mktemp -d /tmp/gpgpu-umd-study.XXXXXX)
mkdir -p "$BUILD/gpgpu-runtime" "$BUILD/gpgpu-kmd"
cp -a gpgpu-runtime/Makefile gpgpu-runtime/*.c gpgpu-runtime/include \
  gpgpu-runtime/tests "$BUILD/gpgpu-runtime/"
cp -a include "$BUILD/"
cp -a gpgpu-kmd/include "$BUILD/gpgpu-kmd/"

# WSL host：跑完成状态、managed 准入、参数快照、缓存、legacy 扩展和 bind 失败的测试。
make -C "$BUILD/gpgpu-runtime" check

# WSL host：交叉编译当前 accel smoke 和 managed 测试，供 Buildroot guest 使用。
make -C "$BUILD/gpgpu-runtime" CC=/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc
~~~

要用现有 3E 部署和启动脚本，可按 runtime README。用普通 smoke 跟上传、提交、等待时，在已经部署 3E 并加载驱动的 Buildroot guest 执行。若手动选择节点，`GPGPU_DEVICE` 指的是该 guest 内的设备文件。上述交叉编译命令只产生二进制，镜像中的程序由部署步骤更新。 [runtime 启动与部署](../../../gpgpu-runtime/README.md)、[各阶段环境](../02-GPGPU环境版本与启动速查.md)

~~~sh
# Buildroot guest：观察 PCI 设备、驱动绑定、当前 accel 节点。
lspci -nnk -s 00:04.0
ls -l /dev/accel/
readlink /sys/bus/pci/devices/0000:00:04.0/driver

# Buildroot guest：按需挂载内核 debugfs，先记录运行前计数。
grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs none /sys/kernel/debug
cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats

# Buildroot guest：运行部署后的 3E 程序，再比较计数与退出后的活跃对象。
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-stage3e-smoke
cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats

# Buildroot guest：镜像带 strace 时，可看到 ioctl 返回成功后仍有 poll 和 fence 查询。
if command -v strace >/dev/null 2>&1; then
    strace -e trace=openat,ioctl,poll,mmap,munmap,close /usr/bin/gpgpu-stage3e-smoke
fi
~~~

后续对照建议用现成验收。SYSTEM/PRIVATE 迁移用 4B56，storage 大于 4 GiB 用 5P，数值与参数缓存用对应阶段 6 的定向测试。各组使用的内核配置、设备能力、QEMU 参数与产物均在原记录中。 [4B56 验收](../../../gpgpu-accel/scripts/运行阶段4B56验收.sh)、[5P 独立验收](../../../gpgpu-accel/scripts/运行阶段5P验收.py)、[参数复用证据](../../实验记录/阶段6性能优化/README.md)

本次实测通过 6 个 Host 检查，并编译了 accel 与 legacy smoke。在独立根盘副本中，用当前源码构建的 accel 模块和 guest 测试通过了下列路径：

| 实测项目 | 观察结果 |
| --- | --- |
| accel smoke | 逆序 Wait、向量加 97 项、ReLU 67 项、8×8 GEMM 与并发参数路径通过 |
| managed | SYSTEM、显式 PRIVATE 和真实 fault 按需迁移均通过功能用例 |
| storage | 8 GiB VRAM 配置下，`4294967296` 字节起点及对象尾部的映射、读写和重绑通过 |
| 参数缓存 | 每轮 64 次计算。缓存从 0 页改为 1 页后，观测窗口内 128 次 VM_BIND 降为 1 次，计算次数和数值对照保持一致。该计数窗口不含轮末主动清缓存 |
| 资源回收 | 最终 context、job、image、SYSTEM/VRAM BO 与页表活跃量均为零 |

这轮 guest 只跑了上述定向功能，legacy 的实际 guest 及完整模型验收沿用既有记录。 [Host 测试集合](../../../gpgpu-runtime/Makefile)、[缓存对照测试](../../../gpgpu-chat/tests/gpgpu-launch-cache-guest.c)、[历史故障恢复](../../03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)

### 9.3 用几个函数把整份代码读通

1. **先把分配拆成 backing 与地址。** 找 `gpgpuMalloc()` 的 `BO_CREATE` 与 `VM_BIND` 两个 ioctl，再读驱动如何为每个 file 建 VM。 [buffer_new()](../../../gpgpu-runtime/gpgpu_runtime.c#L251)
2. **完整追一次下载。** 顺着 `transfer → copy_fence → finish_job` 画出 GPU copy 和 CPU memcpy 的分界。 [transfer()](../../../gpgpu-runtime/gpgpu_runtime.c#L442)
3. **跟一次向量加。** 将 `0x07` 画到三个地址槽，再比较同一计算用 args BO 或 CPU values 时的参数准备。 [smoke 实参](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L231)
4. **算一次逆序 Wait。** 先 Wait 后提交的任务，确认先提交任务的 CPU 收尾也完成，但自己的终态仍可被后续 Wait 取出。再看未完成超时和错误 fence 的不同结果。 [Wait](../../../gpgpu-runtime/gpgpu_runtime.c#L611)、[完成测试](../../../gpgpu-runtime/tests/gpgpu-completion-test.c)
5. **最后读两种高级内存。** 分别画 storage 的“64 位物理偏移 → 32 位 GPUVA 窗口”与 managed 的“同数值 CPU VA → 内核短期授权”。 [storage](../../../gpgpu-runtime/gpgpu_runtime.c#L960)、[managed](../../../gpgpu-runtime/gpgpu_runtime.c#L782)

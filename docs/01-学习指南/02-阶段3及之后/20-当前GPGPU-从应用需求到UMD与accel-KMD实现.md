# 当前 GPGPU 从应用需求到 UMD 与 accel KMD 实现

[学习指南目录](README.md) · [当前 UMD/KMD 功能与函数索引](19-当前GPGPU-UMD与accel-KMD功能与函数索引.md) · [DRM accel UAPI](../../02-接口协议/03-gpgpu-accel-uapi-v1.md)

从应用想完成的事情开始。假设你要让模拟 GPU 做一次向量加法，你需要打开设备，给程序和数组分配内存，上传数据，启动计算，等待并下载结果。设备支持共享、managed 或大显存时，同样可以从应用需要的语义推到对应接口。

本文按当前默认 `TRANSPORT=accel` 的 `gpgpu_runtime.c` 讲解。应用在 Guest 用户态调用 UMD，UMD 通过 `/dev/accel/accel0` 进入 `gpgpu-accel`，宿主 QEMU 执行设备命令。选择 `TRANSPORT=legacy` 会连接阶段 2 的字符设备，旧接口和函数表在第 18 篇。 [构建选项](../../../gpgpu-runtime/Makefile#L6) · [阶段 2 对照](../01-阶段2-KMD与UMD/18-阶段2-从应用需求到KMD实现.md)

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
    App["Guest 应用 · 向量加法 C = A + B"] --> UMD["当前 accel UMD<br/>gpgpu_runtime.c"]
    UMD -->|进入 /dev/accel/accel0| Node["Guest 内核 · DRM accel ioctl"]
    subgraph Needs["沿应用动作找驱动入口"]
        Alloc["分配并取得 GPUVA<br/>Malloc → BO_CREATE / VM_BIND<br/>由 GEM 和 GPUVM 处理"]
        Copy["上传 A / B，下载 C<br/>Memcpy → GPUVA COPY<br/>经 SYSTEM staging"]
        Run["启动计算<br/>LaunchKernel / LaunchValues<br/>参数快照 + SUBMIT"]
        Wait["确认结果<br/>Wait → sync_file<br/>D2H 成功时写回"]
    end
    Node --> Alloc
    Node --> Copy
    Node --> Run
    Alloc -->|页表与 BO 引用| Sched["KMD scheduler<br/>依赖、装根与 ring"]
    Copy --> Sched
    Run --> Sched
    Sched -->|doorbell| Dev["宿主 QEMU GPGPU<br/>查页表后执行"]
    Dev -->|KMD 完成 fence| Wait
    Wait -.->|状态与 C 的数据| App
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Alloc,Copy,Run,Wait focus
```

应用看到的是 `buffer + offset` 和可等待的 job。图里从 GEM/GPUVM 到 scheduler 的箭头，对应 KMD 如何把它们变成带权限的设备访问。 [GPGPU 显存管理专题](24-GPGPU显存管理专题.md)

## 目录

1. [把应用动作对照到驱动接口](#1-把应用动作对照到驱动接口)
2. [顺着向量加法走一遍](#2-顺着向量加法走一遍)
3. [显存共享和异步出错怎么处理](#3-显存共享和异步出错怎么处理)
4. [当前 accel UMD API 参考](#4-当前-accel-umd-api-参考)
5. [直接调用 DRM 时查哪些入口](#5-直接调用-drm-时查哪些入口)
6. [按什么顺序跑测试](#6-按什么顺序跑测试)

## 1. 把应用动作对照到驱动接口

| 应用需求 | 对应的 UMD API | 跨入内核后做什么 |
| --- | --- | --- |
| 知道设备能否运行和操作哪一块卡 | `gpgpuOpen()`、`gpgpuGetInfo()` | `open` 走 DRM 的 `gpgpu_open()`，`QUERY` 由 `gpgpu_query()` 确认基本能力。 |
| 拿到一段设备可访问的显存 | `gpgpuMalloc()`、`gpgpuFree()` | `BO_CREATE` 给 BO backing，`VM_BIND` 给 GPUVA 添加或移除映射，`GEM_CLOSE` 放掉 handle。 |
| 上传程序和输入、下载输出 | `gpgpuMemcpyH2D()`、`gpgpuMemcpyD2H()` | UMD 创建 SYSTEM staging，`CPU_PREP/FINI` 交接 CPU 访问，`COPY` 在两个 GPUVA 间搬运。 |
| 启动 RV32 程序或让它接收八个参数值 | `gpgpuLaunchKernel()`、`gpgpuLaunchValues()` | UMD 准备独立参数快照，`gpgpu_submit_ioctl()` 校验地址和权限，再交 DRM scheduler。 |
| 等结果出来再读数据 | `gpgpuWait()`、`gpgpuDeviceSynchronize()` | KMD 将对外 fence 发布到 syncobj。UMD 导出、等待 sync_file，再做必要的 D2H 写回。 |
| 在进程间或多个设备间共享一份 SYSTEM backing | DRM PRIME 的 handle/fd 互转接口 | `gpgpu_prime_export()` 和 `gpgpu_prime_import()` 接到 dma-buf。不同设备各自建立 DMA 映射，也可以各自绑定 GPUVA。 |
| 用 CPU 原指针参与设备计算 | `gpgpuManagedRegister()`、`gpgpuManagedAlloc()` 和 managed launch 系列 | `USERPTR_REGISTER` 登记范围和 MM 失效通知。managed `SUBMIT` 建本次临时根，按需缺页或提前准备。 |
| 显式选择哪些 CPU 页迁往设备显存 | `gpgpuManagedPrefetch()`、`gpgpuManagedQuery()` | `MIGRATE` 按目标和窗口处理或报告页状态，依赖可用的 DEVICE_PRIVATE 配置及策略。 |
| 大显存以小窗口使用 | `gpgpuStorageAlloc()`、`gpgpuStorageMap()` 等 | 以 `BO_CREATE` 保有物理 backing，`VM_BIND` 只映射当前 view 的 BO 子区间。 |
| 故障后恢复应用工作并释放资源 | 检查状态，`gpgpuClose()` 后重新 `gpgpuOpen()` | scheduler 负责设备错误收尾，DRM handle、VM 与外部 fence 各有独立寿命。当前 accel 的公开 reset 函数给出 `DEVICE_LOST`。 |

### 这几种值各在哪一层

| 值 | 谁分配、谁用 |
| --- | --- |
| `gpgpu_buffer *` | UMD 在进程内创建，应用传回 API。里面有 GEM handle、GPUVA 和逻辑大小。 |
| GEM handle | DRM file 的局部编号，KMD 的 BO、mmap offset 等接口用它查对象。 |
| GPUVA | UMD 为普通 BO 选择区间，经 KMD `VM_BIND` 后可供设备访问。同一个数字可在两个 file 指向不同 BO。 |
| DMA 地址、VRAM 偏移 | KMD 做映射或分配 backing 时获得，写入带地址空间和权限的 PTE。设备按 PTE 访问。 |
| UMD job ID | `job_new()` 生成的进程内编号，`gpgpuWait()` 用它找任务记录。 |
| syncobj handle / sync_file fd | syncobj 供内核发布任务完成 fence，UMD 导出独立 sync_file 后，用 fd 等待这一次任务。 |
| transport seqno | KMD 发布描述符时分配，设备推进完成寄存器后由 KMD 匹配。 |

这就是为什么应用 API 可统一用 C 对象，DRM UAPI 用 handle、GPUVA 和同步对象，到了设备 ABI 才看寄存器、页表和描述符。 [对象定义](../../../gpgpu-runtime/gpgpu_runtime.c#L35) · [UAPI 与地址](../../02-接口协议/03-gpgpu-accel-uapi-v1.md#1-边界与四种地址)

## 2. 顺着向量加法走一遍

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant A as Guest 应用
    participant U as 当前 UMD
    participant K as accel KMD
    participant D as QEMU GPGPU
    A->>U: Malloc 代码、参数、A/B/C
    U->>K: BO_CREATE / VM_BIND<br/>等待绑定完成
    A->>U: 上传代码和输入
    U->>K: SYSTEM staging + GPUVA COPY
    K->>D: 执行 COPY，完成后放行依赖
    A->>U: LaunchKernel 或 LaunchValues
    U->>K: 提交参数快照和 SUBMIT
    K->>D: 装根或复用，执行计算
    A->>U: D2H 下载 C 并 Wait
    U->>K: COPY 到 SYSTEM staging<br/>等待 fence
    K->>D: 执行下载
    D-->>K: 完成
    U-->>A: CPU 写回应用输出 C
```

现有 vector-add 测试分配代码 BO、参数 BO、输入 A/B 和输出 C，向设备上传代码、参数和 A/B。它用两个 block、每个 64 个线程处理 97 个元素，kernel 自己检查尾部范围。下面按应用动作读，第一次可以先跳过 RV32 指令编码。 [测试代码](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L221)

1. **先分配。** `gpgpuMalloc()` 调 `buffer_new()`。普通 buffer 上限 64 MiB，逻辑大小和按页取整后的 backing 大小分别记录。驱动创建 BO 后，UMD 还要 `bind_one()`，等 MAP fence 成功才把 buffer 交给应用。KMD 的 `gpgpu_vm_batch_build()` 用 BO 的设备地址填两级页表。 [UMD 分配](../../../gpgpu-runtime/gpgpu_runtime.c#L251) · [KMD 建表](../../../gpgpu-accel/gpgpu_vm.c#L350)
2. **上传代码和输入。** `transfer()` 用独占 SYSTEM BO 作为 staging。UMD 先 `CPU_PREP`，把应用源字节复制进去，`CPU_FINI` 后发 GPUVA COPY。H2D 返回时源字节已拍快照，设备 COPY 仍可能在执行。测试用 `upload_wait()` 确认数据到位再继续。 [传输实现](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [KMD COPY](../../../gpgpu-accel/gpgpu_sched.c#L1491)
3. **准备参数并启动。** `gpgpuLaunchKernel()` 先用 COPY 取参数 BO 的最新 64 B。原参数 BO 可能刚被别的 GPU 任务写过，直接使用 CPU 影子会拿到旧数据。随后只在独占副本里把被 mask 选中的槽换成 A/B/C 的 GPUVA，再 `SUBMIT`；若八个值本来在 CPU，可用 `gpgpuLaunchValues()`，从 CPU 直接填快照。 [两种 launch 实现](../../../gpgpu-runtime/gpgpu_runtime.c#L506) · [KMD SUBMIT](../../../gpgpu-accel/gpgpu_sched.c#L1386)
4. **设备开始执行。** KMD 在 `gpgpu_job_publish()` 中准备显式、VM 顺序和 BO reservation 依赖。等到 scheduler 回调 `gpgpu_run_job()` 才安装或复用页表根，把命令写入 coherent ring，执行写屏障并敲 BAR4 doorbell。 [提交依赖](../../../gpgpu-accel/gpgpu_sched.c#L891) · [真正下发](../../../gpgpu-accel/gpgpu_sched.c#L506)
5. **等结果可以给 CPU 用。** `gpgpuWait()` 通过 `finish_job()` 收尾。有 D2H 时，设备先把 C 搬到 SYSTEM staging，再由 UMD 通过 `CPU_PREP/FINI` 向应用目标做 CPU memcpy。应用目标要保持有效到成功 Wait 或 Synchronize，再做 CPU reference 比较。 [等待和写回](../../../gpgpu-runtime/gpgpu_runtime.c#L345) · [逐元素比对](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L316)

### 普通、共享与 managed 的数据路径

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
    Ordinary["普通上传 / 下载<br/>CPU 数组 ↔ SYSTEM staging"] --> O["通过 GPUVA COPY<br/>搬入或搬出普通 BO"]
    Shared["共享 SYSTEM BO<br/>dma-buf fd 传已有 backing"] --> S["各设备建 DMA 映射<br/>各 file 用 VM_BIND 建 GPUVA"]
    Managed["managed CPU 指针<br/>登记范围与权限"] --> M["KMD 按需装叶 PTE<br/>SYSTEM 或 PRIVATE"]
    O --> Dev["设备统一从当前 GPUVM 访问数据"]
    S --> Dev
    M --> Dev
```

| 场景 | 数据和地址怎样组织 |
| --- | --- |
| 普通 H2D/D2H | 应用数组与 staging 是两块内存。应用传 CPU 指针，正式 COPY 使用两端已绑定的 GPUVA。 |
| PRIME | 导入和导出共享 SYSTEM backing 以及对应 reservation。各设备拥有自己的 attachment DMA 映射；使用 GPUVA 时各 file 再做 VM_BIND。 |
| Managed SYSTEM | 向 KMD 登记应用的低地址匿名内存，用相同的 CPU VA 数值作 GPUVA 索引。登记时保留范围和通知，任务访问所需页才进入临时根。 |
| Managed PRIVATE | 设备私有页可以驻留在 VRAM，CPU 访问时按 Linux MM 流程回迁。驱动用 maintenance 路径完成搬页，并按需或提前准备设备侧 PTE。 |
| 大显存 view | storage 保有大 BO，view 只把其中的一个页对齐子范围绑进有限 GPUVA，能访问 4 GiB 以上的 BO 偏移。 |

SYSTEM 用户页与 PRIVATE 都受访问权限和寿命约束。普通 GEM 共享与 managed 实际迁移的底层细节可继续读对应入口。 [PRIME 映射](../../../gpgpu-accel/gpgpu_prime.c#L83) · [租期准备](../../../gpgpu-accel/gpgpu_userptr.c#L1217) · [迁移事务](../../../gpgpu-accel/gpgpu_migrate.c#L479) · [storage/view 协议](../../02-接口协议/06-gpgpu-vram-v1.md#runtime-storageview)

## 3. 显存共享和异步出错怎么处理

### 3.1 一次任务有三层完成凭据

1. **硬件 fence**。KMD 等设备序号推进，统一在 `gpgpu_complete()` 中完成或报告错误。
2. **scheduler 的 finished fence**。DRM 用它判断调度任务的终态，任务可能已执行，也可能因依赖失败或代次失效而结束。
3. **对外 done fence**。`gpgpu_job_free()` 先收尾 managed 短租期，再 signal 独立 done fence。它可被外部持有。UMD 用自己的 sync_file 等它，普通 D2H 还要做最后的 CPU 写回。 [KMD 完成和回收](../../../gpgpu-accel/gpgpu_sched.c#L658) · [UMD 等待](../../../gpgpu-runtime/gpgpu_runtime.c#L611)

同一个 UMD device 先发 A 再发 B，先 `Wait(B)` 时会把排在 B 前的 CPU 收尾也做掉。B 的记录被消费，A 的结果仍在，可供后续 `Wait(A)` 取走。`DeviceSynchronize()` 也会逐个收尾，但各 job 状态保留。CPU 通过该 UMD 写回完成后，才能使用 D2H 目标。 [任务收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345) · [逆序等待测试](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L159)

### 3.2 失败发生在哪个时刻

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
    B["提交分配后的 VM_BIND"] --> A{"ioctl 是否接受"}
    A -->|请求被拒绝| N["回滚临时对象<br/>可按错误原因决定是否重试"]
    A -->|已接受| X{"能否拿到并确认完成凭据"}
    X -->|完成成功| OK["交付 buffer，并可提交后续操作"]
    X -->|导出 fd 失败或完成报错| Lost["将上下文标记为 LOST<br/>禁止复用状态未明的 VA"]
```

| 时刻 | 代码如何对待 |
| --- | --- |
| `VM_BIND` 在接受前失败 | 候选计划没有发布，UMD 归还本次准备的 BO，调用者可按实际错误处理。 |
| ioctl 已成功，导出 sync_file 失败 | 内核可能仍在执行。UMD 标记 LOST，后续不继续发任务或复用不确定的 GPUVA。 |
| `VM_BIND` 已接受，之后 fence 报错 | `bind_one()` 返回本次错误并标记 LOST，残留映射由关闭路径回收。 |
| 应用的 Wait 预算到期 | `fence_wait()` 以 `completed=false` 返回，任务记录保留，可以再次等待。 |
| 设备报告终态超时 | 已就绪的 fence 携带负错误。UMD 收尾此任务，并根据完成处理标记 LOST。 |
| device 进入 LOST 后还要继续跑任务 | `gpgpuClose()` 清理原 device，重新 Open 后按工作负载重建设备对象和数据。 |

`timeout_ns` 是应用等待预算，`max_cycles` 是传给设备的执行预算。同样显示 TIMEOUT 时，可以结合完成 fence、debugfs、trace 和设备错误日志定位。显存释放还要考虑 BO、page table、任务和外部 dma-buf 的独立引用。 [等待判定](../../../gpgpu-runtime/gpgpu_runtime.c#L171) · [导出失败](../../../gpgpu-runtime/gpgpu_runtime.c#L125) · [硬件停止与复位](../../../gpgpu-accel/gpgpu_sched.c#L412)

## 4. 当前 accel UMD API 参考

应用包含 `gpgpu-runtime/include/gpgpu.h`。`gpgpu_device *` 对应一次打开和它的 UMD 状态，`gpgpu_buffer *` 对应可提交的 GPUVA 区间，`gpgpu_storage *` 表示存储 backing，`gpgpu_job` 是按本 device 查找的异步任务编号。下面的链接都指向当前 accel 实现。 [公开声明](../../../gpgpu-runtime/include/gpgpu.h)

### 4.1 打开、查询、同步和关闭

| API | 参数与返回 | 实现与下层接口 |
| --- | --- | --- |
| [`gpgpuOpen(&dev)`](../../../gpgpu-runtime/gpgpu_runtime.c#L392) | 成功写出 device。`GPGPU_DEVICE` 可指定要打开的节点。 | 默认 open `/dev/accel/accel0`，发 `QUERY`，检查 BO、PRIME、GPUVM、SCHED、32 位 GPUVA 和 4 KiB 页。 |
| [`gpgpuGetInfo(dev, &info)`](../../../gpgpu-runtime/gpgpu_runtime.c#L416) | 返回打开时的基础快照。 | 直接复制 UMD 结构，accel 的 `queue_entries` 为 0。 |
| [`gpgpuGetComputeInfo(dev, &info)`](../../../gpgpu-runtime/gpgpu_runtime.c#L1006) | 查询设备的计算包 ABI、backend、算子掩码及工作量预算。 | 发 `COMPUTE_INFO`，KMD 核对计算包能力后读设备寄存器。 |
| [`gpgpuWait(dev, job, timeout_ns)`](../../../gpgpu-runtime/gpgpu_runtime.c#L611) | `0` 只做立即就绪检查，`UINT64_MAX` 无限等，有限值是总预算。 | 在同一把 UMD 锁下沿任务链收尾至目标，再消费目标记录。 |
| [`gpgpuDeviceSynchronize(dev)`](../../../gpgpu-runtime/gpgpu_runtime.c#L634) | 等所有已记录任务并完成各自的 CPU 收尾。 | `synchronize_locked()` 逐笔等待，保留供 Wait 查询的终态。 |
| [`gpgpuReset(dev)`](../../../gpgpu-runtime/gpgpu_runtime.c#L663) | 有 device 时返回 `DEVICE_LOST`，空指针返回 `INVALID`。 | 当前 accel 分支直接返回状态。设备复位由 KMD 管理。 |
| [`gpgpuClose(dev)`](../../../gpgpu-runtime/gpgpu_runtime.c#L644) | 返回 `void`，应在所有使用该 device 的线程退出后调用。 | 尝试同步并注销 managed，归还 BO/view/storage，再关闭设备 fd。 |
| [`gpgpuStatusString(status)`](../../../gpgpu-runtime/gpgpu_runtime.c#L668) | 返回可打印的静态状态字符串。 | 在 UMD 内查表。 |

### 4.2 分配、显存窗口、范围与统计

| API | 参数与返回 | 实现与下层接口 |
| --- | --- | --- |
| [`gpgpuMalloc(dev, bytes, &buffer)`](../../../gpgpu-runtime/gpgpu_runtime.c#L422) | 返回普通 VRAM buffer，保留本次申请的逻辑大小。 | `buffer_new()` 进行 `BO_CREATE → MAP → 等 fence`。 |
| [`gpgpuFree(buffer)`](../../../gpgpu-runtime/gpgpu_runtime.c#L430) | 返回 `void`，调用者应先结束所有并发使用。 | 同步，尝试 UNMAP，再归还 GEM handle 或 view 引用。 |
| [`gpgpuStorageAlloc(dev, bytes, &storage)`](../../../gpgpu-runtime/gpgpu_runtime.c#L908) | 申请页对齐的大块显存 backing，容量看设备与 KMD 限额。 | 先查 `MEMORY_INFO`，再发 VRAM `BO_CREATE`，此时不建立整块 GPUVA。 |
| [`gpgpuStorageMap(storage, offset, bytes, &view)`](../../../gpgpu-runtime/gpgpu_runtime.c#L960) | 将页对齐子区间映成可传给 COPY/Launch 的 buffer。 | 使用同一个 handle 和宽 `bo_offset` 发 `VM_BIND`。 |
| [`gpgpuStorageUnmap(view)`](../../../gpgpu-runtime/gpgpu_runtime.c#L990) | 回收这个 view 并返回状态。 | 同步已记录任务和 CPU 写回，解除 view 的 GPUVA，减少 storage 的 view 数。 |
| [`gpgpuStorageFree(storage)`](../../../gpgpu-runtime/gpgpu_runtime.c#L939) | 有存活 view 时返回 BUSY。 | 最后用 `GEM_CLOSE` 关闭 storage handle。 |
| [`gpgpuCheckBufferRange(dev, b, off, n)`](../../../gpgpu-runtime/gpgpu_runtime.c#L1018) | 检查对象归属、非零区间和逻辑大小。 | UMD 本地校验并读取 LOST 状态。 |
| [`gpgpuCheckBufferDisjoint(dev, a, ao, an, b, bo, bn)`](../../../gpgpu-runtime/gpgpu_runtime.c#L1026) | 检查两段区间及 backing 是否相交。 | 比较同一 device 下的 handle 和 storage 偏移，能识别不同 view 的别名。 |
| [`gpgpuGetMemoryLimits(dev, &limits)`](../../../gpgpu-runtime/gpgpu_runtime.c#L1043) | 得到总显存、最大 VRAM BO、file 配额和 SYSTEM 配额。 | 通过当前 fd 发 `MEMORY_INFO`。 |
| [`gpgpuGetMemoryStats(dev, &stats, reset)`](../../../gpgpu-runtime/gpgpu_runtime.c#L1054) | 报告运行时持有的 backing 尺寸、高水位和传输计数。 | 读 UMD 账本。`reset=1` 时要求没有未消费 job，清累计项并按当前值重置峰值。 |

### 4.3 拷贝、计算与快照优化

| API | 参数与返回 | 实现与下层接口 |
| --- | --- | --- |
| [`gpgpuMemcpyH2D(dst, off, src, bytes, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L473) | 复制 CPU 源字节到 buffer，成功返回异步 job。 | CPU 快照到 staging，再发 GPUVA `COPY`。 |
| [`gpgpuMemcpyD2H(dst, src, off, bytes, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L475) | 发起下载，应用保活 dst 到成功 Wait 或 Synchronize。 | 设备先 COPY 到 staging，UMD 在收尾阶段把数据写到应用。 |
| [`gpgpuLaunchKernel(dev, &info, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L506) | 参数 BO 提供当前 64 B 数据，代码、参数和选中 binding 属于同一 device。 | GPU COPY 出最新参数，用 CPU 访问协议改独立副本，随后 `SUBMIT`。 |
| [`gpgpuLaunchValues(dev, &info, values, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L548) | 传八个 u64。原 args BO、offset 和 size 字段留空。 | UMD 直接写快照并重定位，接入同一个 `launch_submit_locked()`。 |
| [`gpgpuSetLaunchCache(dev, capacity)`](../../../gpgpu-runtime/gpgpu_runtime.c#L586) | 容量 0～8。配置时存在未消费任务返回 BUSY。 | 调整空闲参数页栈。只保留成功完成又允许复用的 LaunchValues 参数页。 |
| [`gpgpuGetRuntimeProfile(dev, &profile)`](../../../gpgpu-runtime/gpgpu_runtime.c#L602) | 获取 bind、COPY、COPY 字节数和 COMPUTE 等提交计数。 | 读取 UMD 维护的已接纳操作计数。 |

### 4.4 Managed、缺页和迁移

| API | 参数与返回 | 实现与下层接口 |
| --- | --- | --- |
| [`gpgpuManagedAlloc(dev, bytes, &ptr)`](../../../gpgpu-runtime/gpgpu_runtime.c#L726) | 返回低地址 arena 的子块。范围和设备能力必须满足准入。 | 首次建立低地址匿名映射并 `USERPTR_REGISTER`，之后按页首适配子块。 |
| [`gpgpuManagedFree(dev, ptr)`](../../../gpgpu-runtime/gpgpu_runtime.c#L762) | 释放对应的子块记录。 | 先同步，最后一个子块释放时尝试注销登记并解除 runtime 自有映射。 |
| [`gpgpuManagedRegister(dev, ptr, bytes)`](../../../gpgpu-runtime/gpgpu_runtime.c#L708) | 登记调用者已有的低地址页对齐匿名私有范围。 | 发 `USERPTR_REGISTER`，由 KMD 安装 mmu interval notifier。 |
| [`gpgpuManagedUnregister(dev)`](../../../gpgpu-runtime/gpgpu_runtime.c#L715) | 撤销当前 managed 登记。 | 先同步，再发 `USERPTR_UNREGISTER`；应用自有的 CPU 内存由应用管理。 |
| [`gpgpuLaunchManaged(dev, &info, args, window, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L833) | 八个 u64 中的 managed 指针取已登记范围内的 CPU VA，邻页窗口可选 1/4/16。 | 快照参数，发带 managed 标志及 userptr handle 的 `SUBMIT`，正常从 SYSTEM backing 准备。 |
| [`gpgpuLaunchManagedPrivate(dev, &info, args, window, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L836) | 请求允许私有显存驻留的 managed 执行。 | 同一 managed 提交再带 PRIVATE 标志，设备可按需尝试迁入，策略准入由 KMD 复查。 |
| [`gpgpuLaunchManagedStart(dev, &info, args, target, &job)`](../../../gpgpu-runtime/gpgpu_runtime.c#L1068) | 申请首次设备访问前准备登记范围，可选 SYSTEM/PRIVATE。整个登记最多 64 页。 | 设置 `PREFETCH_ON_START`，等 scheduler 依赖满足后准备 PTE。 |
| [`gpgpuManagedQuery(dev, &stats)`](../../../gpgpu-runtime/gpgpu_runtime.c#L848) | 查询迁移驻留、配额和搬运字节等信息。 | 发送 `MIGRATE(QUERY)`。 |
| [`gpgpuManagedPrefetch(dev, ptr, n, target, window, &stats)`](../../../gpgpu-runtime/gpgpu_runtime.c#L861) | 对已授权整页区间发迁入或回迁请求，输出逐窗口统计的汇总。 | 同步已记录任务，按上限分窗口调用 MIGRATE ioctl，保留已经发生的部分结果。 |

**邻页窗口、启动前准备、显式迁移是三个时间点。** 邻页窗口在实际 fault 后尝试旁边的页。Start 在任务第一次访问前准备临时页表。显式 Prefetch 处理的是物理驻留目标。普通 `ManagedAlloc()` 的 arena 登记为 1 MiB，Start 看整个登记范围，要用它时可独立登记不超过 256 KiB 的合规范围。PRIVATE 和迁移玩法依赖设备、对应内核和模块参数。 [Start 协议](../../02-接口协议/07-gpgpu-prefetch-start-v1.md) · [能力协商](../../../gpgpu-accel/gpgpu_drv.c#L146)

## 5. 直接调用 DRM 时查哪些入口

应用经 UMD 时通常看第 4 节。直接编写 DRM 测试时，可从下面的 20 个驱动自定义 ioctl 找到处理函数。这里省略命令名前缀 `DRM_IOCTL_GPGPU_`。固定 UAPI 结构由 DRM core 交给 handler，嵌套数组如 VM_BIND 的 op 列表仍由对应 handler 处理。 [ioctl 注册表](../../../gpgpu-accel/gpgpu_drv.c#L247) · [共享参数定义](../../../include/uapi/drm/gpgpu_accel.h)

| ioctl | KMD 入口及用途 |
| --- | --- |
| `QUERY` | [`gpgpu_query()`](../../../gpgpu-accel/gpgpu_drv.c#L146)，基础能力、版本与容量。 |
| `COMPUTE_INFO` | [`gpgpu_compute_info()`](../../../gpgpu-accel/gpgpu_drv.c#L218)，计算包接口和预算。 |
| `MEMORY_INFO` | [`gpgpu_memory_info()`](../../../gpgpu-accel/gpgpu_gem.c#L560)，内存容量和额度。 |
| `BO_CREATE` | [`gpgpu_bo_create()`](../../../gpgpu-accel/gpgpu_gem.c#L668)，创建 SYSTEM 或 VRAM BO。 |
| `BO_INFO` | [`gpgpu_bo_info()`](../../../gpgpu-accel/gpgpu_gem.c#L728)，按 handle 查对象信息。 |
| `BO_MMAP_OFFSET` | [`gpgpu_bo_mmap_offset()`](../../../gpgpu-accel/gpgpu_gem.c#L746)，取得 CPU mmap 用偏移。 |
| `CPU_PREP` | [`gpgpu_cpu_prep()`](../../../gpgpu-accel/gpgpu_gem.c#L845)，同步依赖、交接 CPU 访问。 |
| `CPU_FINI` | [`gpgpu_cpu_fini()`](../../../gpgpu-accel/gpgpu_gem.c#L850)，结束 CPU 访问。 |
| `VM_BIND` | [`gpgpu_vm_bind_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1338)，MAP/UNMAP/REMAP 批次。 |
| `SUBMIT` | [`gpgpu_submit_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1386)，正式 COMPUTE 请求。 |
| `COPY` | [`gpgpu_copy_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1491)，正式 GPUVA COPY。 |
| `CONTEXT_STATUS` | [`gpgpu_context_status()`](../../../gpgpu-accel/gpgpu_sched.c#L1537)，上下文、错误和代次诊断。 |
| `TEST_JOB` | [`gpgpu_test_submit()`](../../../gpgpu-accel/gpgpu_sched.c#L1089)，受控旧 NOP/COPY 验收。 |
| `USERPTR_QUERY` | [`gpgpu_userptr_query()`](../../../gpgpu-accel/gpgpu_userptr.c#L669)，userptr 能力与限制。 |
| `USERPTR_REGISTER` | [`gpgpu_userptr_register()`](../../../gpgpu-accel/gpgpu_userptr.c#L319)，登记同址 CPU 范围。 |
| `USERPTR_UNREGISTER` | [`gpgpu_userptr_unregister()`](../../../gpgpu-accel/gpgpu_userptr.c#L394)，取消登记及相关访问。 |
| `USERPTR_COPY` | [`gpgpu_userptr_copy()`](../../../gpgpu-accel/gpgpu_userptr.c#L468)，主动准备或按需缺页的短租期 COPY。 |
| `PRIVATE_SPIKE` | [`gpgpu_private_ioctl()`](../../../gpgpu-accel/gpgpu_private.c#L359)，单页真实迁移实验。 |
| `MIGRATE` | [`gpgpu_migrate_ioctl()`](../../../gpgpu-accel/gpgpu_migrate.c#L848)，查询或批量迁移。 |
| `MIGRATE_POLICY` | [`gpgpu_migrate_policy_ioctl()`](../../../gpgpu-accel/gpgpu_migrate.c#L967)，采样、配额压力和策略诊断。 |

`DRM_IOCTL_GEM_CLOSE`、`DRM_IOCTL_PRIME_HANDLE_TO_FD`、`DRM_IOCTL_PRIME_FD_TO_HANDLE` 和 syncobj 系列属于 DRM core 接口，驱动通过 GEM、PRIME 回调和任务中的 fence 对接。普通应用运行数值 smoke 时会走 BO、VM_BIND、COPY 和 SUBMIT，进阶测试再覆盖 PRIME 和 userptr。 [GEM/PRIME 实现](08-GPGPU-accel架构与函数调用详解.md#4-gemprime-和-cpu-访问)

## 6. 按什么顺序跑测试

先在宿主跑 UMD 接口和失败回滚的模拟测试。再在已启动且部署了 **3E 普通 GPUVA** 的 Buildroot Guest 跑真正的 smoke。

```sh
# WSL 宿主机，验证 UMD 的完成、快照、绑页错误与兼容接口。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
make -C gpgpu-runtime check
```

```sh
# 下面在 Buildroot Guest 中运行。以 root 登录，按需加载调度器和 accel 模块。
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel

# 先看 PCI 绑定，再读正式 device 的能力。
lspci -nnk -s 00:04.0
/usr/bin/gpgpu-stage3a-query /dev/accel/accel0

# 挂载内核 debugfs。镜像带 GPGPU 诊断项时，记下测试前的计数。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
if [ -r "$D/stats" ]; then
    cat "$D/stats"
else
    echo '当前镜像没有 GPGPU stats，继续跑数值测试'
fi

# 运行真实 UMD → KMD → QEMU 路径，再读计数做前后对照。
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-stage3e-smoke
if [ -r "$D/stats" ]; then
    cat "$D/stats"
fi
```

`stats` 由驱动注册。用 3E 镜像可以先看 PCI 绑定、QUERY 和算子结果。要观察任务生命周期，可以使用带诊断模块的 3F 镜像。在一次 3F 诊断 Guest 的实测中，`submitted`、`run`、`finished` 从 `0` 增到 `130`，测试退出后 `jobs` 回到 `0`。这些计数分别说明驱动接受、下发、收尾了多少任务，以及还有多少任务对象存活。单次应用调用还可能生成 VM_BIND 和 COPY 等内部任务。 [3F 启动方式](../02-GPGPU环境版本与启动速查.md#3-启动各阶段验收或聊天) · [计数字段](../../../gpgpu-accel/gpgpu_debugfs.c#L14)

读源码时可以先做 `gpgpuOpen() → QUERY`，再做 `Malloc → H2D → Wait`，最后读完整 vector-add 的提交、下载和比对。之后根据能力逐个进入 PRIME、userptr 缺页、PRIVATE 迁移和大显存 view。每一步的现有测试见第 19 篇。 [测试对照](19-当前GPGPU-UMD与accel-KMD功能与函数索引.md#4-功能和测试对照) · [3E 启动和部署](../../../gpgpu-runtime/README.md#构建与验收) · [HMM 与 5P Guest 实操](08-GPGPU-accel架构与函数调用详解.md#10-在-guest-里调试验证)

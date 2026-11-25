# 当前 GPGPU UMD 与 accel KMD 功能与函数索引

[学习指南目录](README.md) · [从应用需求到 accel 实现](20-当前GPGPU-从应用需求到UMD与accel-KMD实现.md) · [accel UAPI](../../02-接口协议/03-gpgpu-accel-uapi-v1.md)

本文顺着当前 `gpgpu-runtime/gpgpu_runtime.c` 和 `gpgpu-accel/` 的实现读，入口是 Guest 的 `/dev/accel/accel0`。先看总图和各文件的职责，再选一条调用链跟读。最后的逐函数索引包括静态辅助函数、头文件内联函数和条件编译分支，适合遇到陌生函数时回查。

## 目录

1. [总体框架与入口](#1-总体框架与入口)
2. [按功能选源码文件](#2-按功能选源码文件)
3. [五条主线怎么连起来](#3-五条主线怎么连起来)
4. [功能和测试对照](#4-功能和测试对照)
5. [逐函数索引](#5-逐函数索引)

## 1. 总体框架与入口

```mermaid
flowchart TD
    APP["Guest 应用<br/>smoke、算子库、LLM"]
    UMD["Guest 用户态 · gpgpu_runtime.c<br/>BO 对象、staging、参数快照、完成 fd"]
    ENTRY["Guest 内核 · DRM accel<br/>gpgpu_open() / ioctl 表"]
    BO["GEM / PRIME<br/>gpgpu_bo_create() · gpgpu_cpu_access()"]
    VM["GPUVM<br/>gpgpu_vm_batch() · gpgpu_vm_install()"]
    SCHED["调度 · gpgpu_sched.c<br/>gpgpu_job_publish() → gpgpu_run_job()"]
    DEVICE["宿主 QEMU · GPGPU 设备<br/>取命令、查 GPU 页表、执行 COPY / COMPUTE"]
    IRQ["Guest 内核<br/>gpgpu_irq() / gpgpu_poll() → gpgpu_complete()"]
    DONE["gpgpu_job_free()<br/>收尾并 signal 对外 done fence"]
    WAIT["Guest 用户态 · gpgpuWait()<br/>等 sync_file，D2H 时写回应用数组"]
    FAULT["缺页 worker / userptr / 迁移<br/>补 PTE、恢复或终止访问"]

    APP --> UMD
    UMD -->|"open / ioctl"| ENTRY
    ENTRY -->|"BO / CPU 访问"| BO
    ENTRY -->|"VM_BIND / COPY / SUBMIT"| SCHED
    SCHED -->|"准备和安装映射"| VM
    SCHED -->|"Guest RAM 描述符 · BAR4 doorbell"| DEVICE
    DEVICE -->|"完成或错误"| IRQ
    IRQ --> DONE
    DONE -->|"sync_file 就绪"| WAIT
    DEVICE -->|"REPLAY fault queue"| FAULT
    FAULT -->|"RESUME 或停止"| DEVICE
```

先找这四处入口。文件名叫 `gpgpu_drv.c` 或函数名叫 `gpgpu_open()` 时，记得看所在目录，本项目有阶段 2 和 accel 两套实现。

| 入口 | 看什么 |
| --- | --- |
| [`gpgpuOpen()`](../../../gpgpu-runtime/gpgpu_runtime.c#L392) | 应用如何打开 accel 节点，`QUERY` 回来的能力如何决定 runtime 能否使用该设备。 |
| [`gpgpu_open()`](../../../gpgpu-accel/gpgpu_drv.c#L51) | DRM 回调如何为每次打开创建 file 私有队列、GPUVM、完成 fence 时间线。 |
| [`gpgpu_ioctls`](../../../gpgpu-accel/gpgpu_drv.c#L247) | `DRM_IOCTL_GPGPU_*` 注册到了哪个驱动函数。系统通用的 GEM、PRIME 和 syncobj 操作由 DRM core 处理。 |
| [`gpgpu_sched_init()`](../../../gpgpu-accel/gpgpu_sched.c#L748) | 驱动怎样准备命令 ring、硬件 IRQ 和 DRM scheduler。 |

## 2. 按功能选源码文件

| 你想知道什么 | 文件与第一站 |
| --- | --- |
| UMD 如何处理 fd、BO 包装和 job ID | [`gpgpu_runtime.c`](../../../gpgpu-runtime/gpgpu_runtime.c#L42) 中的 `gpgpu_device`、`gpgpu_buffer`、`pending`，再读 `gpgpuOpen()`。 |
| 设备怎样上线、打开与解绑 | [`gpgpu_drv.c`](../../../gpgpu-accel/gpgpu_drv.c#L311) 的 `gpgpu_probe()`、`gpgpu_open()` 和 `gpgpu_remove()`。 |
| 普通显存、系统内存、CPU mmap 和缓存交接 | [`gpgpu_gem.c`](../../../gpgpu-accel/gpgpu_gem.c#L668) 的 `gpgpu_bo_create()`、`gpgpu_gem_mmap()` 和 `gpgpu_cpu_access()`。 |
| 两个驱动设备如何共享同一份 SYSTEM backing | [`gpgpu_prime.c`](../../../gpgpu-accel/gpgpu_prime.c#L256) 的 `gpgpu_prime_export()`、`gpgpu_prime_import()` 和 attachment 的 DMA map。 |
| GPUVA 怎样变成 SYSTEM DMA 地址或 VRAM 偏移 | [`gpgpu_vm.c`](../../../gpgpu-accel/gpgpu_vm.c#L350) 的 `gpgpu_vm_batch_build()`、`emit_pte()` 和 `gpgpu_vm_install()`。 |
| COPY/COMPUTE 如何等待依赖、发布 ring、完成 | [`gpgpu_sched.c`](../../../gpgpu-accel/gpgpu_sched.c#L891) 的 `gpgpu_job_publish()`、`gpgpu_run_job()`、`gpgpu_complete()` 和 `gpgpu_job_free()`。 |
| CPU 地址怎样登记为 managed GPUVA | [`gpgpu_userptr.c`](../../../gpgpu-accel/gpgpu_userptr.c#L319) 的 `gpgpu_userptr_register()`、`gpgpu_userptr_prepare()` 和 `gpgpu_userptr_finish()`。 |
| GPU 访问空页表项后怎样续跑 | [`gpgpu_fault.c`](../../../gpgpu-accel/gpgpu_fault.c#L63) 的 `fault_work()`，再看 [`gpgpu_userptr_repair()`](../../../gpgpu-accel/gpgpu_userptr.c#L1106)。 |
| CPU RAM 和设备私有显存之间怎样真实搬页 | [`gpgpu_private.c`](../../../gpgpu-accel/gpgpu_private.c#L312) 是单页实验，[`gpgpu_migrate.c`](../../../gpgpu-accel/gpgpu_migrate.c#L479) 提供批量迁移、CPU 回迁和压力策略。 |
| 任务卡住时怎样找现象 | [`gpgpu_debugfs.c`](../../../gpgpu-accel/gpgpu_debugfs.c#L44) 的状态与计数，加上 [`gpgpu_trace.h`](../../../gpgpu-accel/gpgpu_trace.h#L11) 的追踪事件。 |

## 3. 五条主线怎么连起来

### 3.1 加载和打开

```text
gpgpu_init → pci_register_driver → gpgpu_probe
  → 检查设备能力，初始化 GEM、scheduler、可选设备私有页池
  → drm_dev_register → /dev/accel/accel0
gpgpuOpen → open → DRM core → gpgpu_open
  → 初始化 file 私有 entity 和 VM
  → QUERY → gpgpu_query → 返回实际可用的 accel_caps
```

### 3.2 BO 和两级页表

```text
gpgpuMalloc → buffer_new → BO_CREATE → gpgpu_bo_create
  → 选高半区 GPUVA → bind_one → VM_BIND → gpgpu_vm_bind_ioctl
  → gpgpu_vm_batch_build → emit_pte → 构造新的映射与页表快照
  → gpgpu_run_job → gpgpu_vm_install → 安装或复用设备根
```

`planned` 保存后续任务引用的逻辑映射，`active_image` 是设备当前在用的根。创建页表时用 BO backing 生成叶 PTE，根索引与 L2 索引各取 10 位，余下 12 位是页内偏移。先在候选快照完成构建，再发布任务。旧根引用要等设备完成或停止并确认失效才归还。 [建表](../../../gpgpu-accel/gpgpu_vm.c#L350) · [安装根](../../../gpgpu-accel/gpgpu_vm.c#L526)

### 3.3 COPY、SUBMIT 与完成

```text
UMD transfer / launch_submit_locked
  → gpgpu_copy_ioctl / gpgpu_submit_ioctl
  → formal_publish → gpgpu_job_publish → drm_sched_entity_push_job
  → 依赖就绪 → gpgpu_run_job → BAR4 doorbell
  → 设备消费 → gpgpu_irq / gpgpu_poll → gpgpu_complete
  → 硬件 fence 就绪 → scheduler 收尾 → gpgpu_job_free
  → 对外 done fence 就绪 → UMD finish_job
```

普通拷贝中，两端 COPY 都用 GPUVA。H2D 先把应用字节拷到 SYSTEM staging。D2H 则在 GPU COPY 后由 `finish_job()` 从 staging 写回应用指针。KMD 的用户可见 done fence 经过 `syncobj → sync_file fd` 交给 UMD。 [任务发布](../../../gpgpu-accel/gpgpu_sched.c#L891) · [回收](../../../gpgpu-accel/gpgpu_sched.c#L658) · [用户态收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

### 3.4 managed 与真实迁移

```text
ManagedRegister → USERPTR_REGISTER → 保存 owner mm 和 notifier
LaunchManaged → SUBMIT → gpgpu_userptr_prepare → 临时 VM 根
  → 访问未映射页 → fault_work → gpgpu_userptr_repair → repair_page
  → 建 SYSTEM DMA 映射或使用 PRIVATE 页 → 写 PTE → RESUME
job_free → gpgpu_userptr_finish → 撤掉设备可达性 → 归还页资源
```

若启用设备支持和模块策略，PRIVATE 可以通过批量迁移把数据实际搬进显存。CPU 再访问时可能从 `to_ram()` 回迁。REGISTER、按需补页、启动前准备和物理迁移分别发生在不同的时刻。 [准备租期](../../../gpgpu-accel/gpgpu_userptr.c#L1217) · [真实迁移](../../../gpgpu-accel/gpgpu_migrate.c#L479)

### 3.5 出错、复位与退出

先在 `gpgpu_complete()`、`gpgpu_timeout()` 或 fault 路径看错因，再跟 `gpgpu_device_reset()` 或 `gpgpu_sched_unplug()` 确认设备访问停止。最后看 `gpgpu_job_free()` 和 file 的异步析构。UMD 接到终态错误或丢失完成 fd 后会按代码进入 LOST 路径，清理时由 KMD 保住仍可能被设备访问的对象。 [复位](../../../gpgpu-accel/gpgpu_sched.c#L412) · [解绑收尾](../../../gpgpu-accel/gpgpu_sched.c#L712) · [UMD fence 导出](../../../gpgpu-runtime/gpgpu_runtime.c#L125)

## 4. 功能和测试对照

| 学习目标 | 看哪个测试 |
| --- | --- |
| 确认能力、ABI 和 accel 节点 | [`gpgpu-query.c`](../../../gpgpu-accel/tests/gpgpu-query.c) 与 [`gpgpu-uapi-layout.c`](../../../gpgpu-accel/tests/gpgpu-uapi-layout.c)。 |
| GEM、SYSTEM mmap、PRIME、配额 | [`gpgpu-bo-test.c`](../../../gpgpu-accel/tests/gpgpu-bo-test.c)。同时对照导入后的共享对象和 file 私有 handle。 |
| GPUVA、映射权限、COPY 和 context 隔离 | [`gpgpu-vm-test.c`](../../../gpgpu-accel/tests/gpgpu-vm-test.c) 与 [3E Guest 验收](../../../gpgpu-accel/scripts/guest阶段3E验收.sh)。 |
| UMD 端到端和逆序等待 | [`gpgpu-smoke.c`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L807)。accel 分支跑 vector-add、ReLU、GEMM 和并发。 |
| timeout、完成 fd 生命周期、解绑 | [`gpgpu-lifecycle-test.c`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c)、[`gpgpu-fd-pressure-test.c`](../../../gpgpu-runtime/tests/gpgpu-fd-pressure-test.c) 与 [3F Guest 验收](../../../gpgpu-accel/scripts/guest阶段3F验收.sh)。 |
| userptr 登记、REPLAY、撤销 | [`gpgpu-userptr-test.c`](../../../gpgpu-accel/tests/gpgpu-userptr-test.c)、[`gpgpu-userptr-fault-test.c`](../../../gpgpu-accel/tests/gpgpu-userptr-fault-test.c)、[`gpgpu-userptr-race-test.c`](../../../gpgpu-accel/tests/gpgpu-userptr-race-test.c)。 |
| PRIVATE、批量迁移、managed 计算 | [`gpgpu-private-test.c`](../../../gpgpu-accel/tests/gpgpu-private-test.c)、[`gpgpu-migrate-test.c`](../../../gpgpu-accel/tests/gpgpu-migrate-test.c)、[`gpgpu-managed-test.c`](../../../gpgpu-runtime/tests/gpgpu-managed-test.c) 与 [4B56 Guest 验收](../../../gpgpu-accel/scripts/guest阶段4B56验收.sh)。 |
| 大显存 storage/view | [`gpgpu-vram-test.c`](../../../gpgpu-accel/tests/gpgpu-vram-test.c) 与 [5P 验收入口](../../../gpgpu-accel/scripts/运行阶段5P验收.py)。 |
| UMD 参数快照、完成、缓存的本地回归 | [runtime Makefile 的 check](../../../gpgpu-runtime/Makefile#L25)。这些用例替换部分系统调用，适合先在宿主跑。 |

先从 3E Guest 的 smoke 观察一轮，再转向功能更高的场景。各阶段需要的内核、镜像和模块参数见 [环境版本与启动速查](../02-GPGPU环境版本与启动速查.md) 和 [accel 调试实操](08-GPGPU-accel架构与函数调用详解.md#10-在-guest-里调试验证)。

## 5. 逐函数索引

各表按源码出现顺序排列。条件编译的真实路径和回退定义合在同一行，链接分别标出。测试程序按上节入口查。函数名前的 `static` 只意味着当前编译单元可见，定位该函数时先找到所在文件。

### `gpgpu_runtime.c` UMD 设备、内存和任务

遇到普通应用调用时查这里。优先从 Open、Malloc、H2D 和 Wait 找入口。

<details>
<summary>查看 60 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`status_errno()`](../../../gpgpu-runtime/gpgpu_runtime.c#L94) | 把内核 errno 转为公开状态，区分 BUSY、TIMEOUT、DEVICE_LOST 等。 |
| [`range()`](../../../gpgpu-runtime/gpgpu_runtime.c#L108) | 用减法校验 buffer 的逻辑字节区间。 |
| [`sync_create()`](../../../gpgpu-runtime/gpgpu_runtime.c#L113) | 申请一个 binary DRM syncobj。 |
| [`sync_destroy()`](../../../gpgpu-runtime/gpgpu_runtime.c#L120) | 关闭临时 syncobj handle。 |
| [`sync_export()`](../../../gpgpu-runtime/gpgpu_runtime.c#L125) | 将 syncobj 导出成独立 sync_file。已接受工作却导出失败时标记 LOST。 |
| [`now_ns()`](../../../gpgpu-runtime/gpgpu_runtime.c#L138) | 读取单调时钟，用于计算总等待预算。 |
| [`fence_status()`](../../../gpgpu-runtime/gpgpu_runtime.c#L144) | 查询 sync_file 的终态，优先走单叶查询，也支持多叶错误。 |
| [`fence_wait()`](../../../gpgpu-runtime/gpgpu_runtime.c#L171) | 用 poll 等完成 fd，按统一预算处理长等待与 EINTR，同时返回是否已终态。 |
| [`bind_one()`](../../../gpgpu-runtime/gpgpu_runtime.c#L200) | 组装一次 GPUVA MAP/UNMAP，等待对应输出 fence。 |
| [`account()`](../../../gpgpu-runtime/gpgpu_runtime.c#L229) | 维护 SYSTEM/VRAM 对象的当前用量、峰值与创建次数。 |
| [`bo_close()`](../../../gpgpu-runtime/gpgpu_runtime.c#L237) | 关闭 CPU 映射和 GEM handle，按对象的所有权解除计费或减少 view 数。 |
| [`buffer_new()`](../../../gpgpu-runtime/gpgpu_runtime.c#L251) | 分配 BO、寻找高半 GPUVA 空洞，按域处理 SYSTEM mmap，再 MAP。 |
| [`buffer_delete()`](../../../gpgpu-runtime/gpgpu_runtime.c#L286) | 先尝试 UNMAP，失败则标记 LOST，再摘链表并清理 BO。 |
| [`cpu_access()`](../../../gpgpu-runtime/gpgpu_runtime.c#L298) | 用 CPU_PREP/CPU_FINI 交接暂存 BO 的 CPU 访问权。 |
| [`launch_args_acquire()`](../../../gpgpu-runtime/gpgpu_runtime.c#L308) | 从空闲缓存借一页参数 BO 或新建 SYSTEM BO。 |
| [`launch_args_release()`](../../../gpgpu-runtime/gpgpu_runtime.c#L318) | 成功完结且允许复用时归还缓存，其余走释放。 |
| [`copy_fence()`](../../../gpgpu-runtime/gpgpu_runtime.c#L327) | 提交 GPUVA COPY 并导出这一笔任务的独立完成 fd。 |
| [`finish_job()`](../../../gpgpu-runtime/gpgpu_runtime.c#L345) | 收完 GPU fence，执行 D2H 的 CPU 写回，释放或归还临时 BO，再记录终态。 |
| [`synchronize_locked()`](../../../gpgpu-runtime/gpgpu_runtime.c#L365) | 依次收尾全部记录并汇总错误，保留各 job 终态供之后 Wait 消费。 |
| [`job_new()`](../../../gpgpu-runtime/gpgpu_runtime.c#L380) | 在用户态任务额度内预分配记录和新 ID。 |
| [`job_publish()`](../../../gpgpu-runtime/gpgpu_runtime.c#L387) | 把已有完成 fd 的任务挂进用户态链表并交付 ID。 |
| [`gpgpuOpen()`](../../../gpgpu-runtime/gpgpu_runtime.c#L392) | 打开 accel 节点、QUERY，确认必需能力，创建 UMD 设备对象。 |
| [`gpgpuGetInfo()`](../../../gpgpu-runtime/gpgpu_runtime.c#L416) | 复制打开时保存的基础能力快照。 |
| [`gpgpuMalloc()`](../../../gpgpu-runtime/gpgpu_runtime.c#L422) | 在 VRAM 分配公开 buffer 并同步完成 MAP。 |
| [`gpgpuFree()`](../../../gpgpu-runtime/gpgpu_runtime.c#L430) | 同步待收尾工作，再释放 buffer，关闭时机由调用方协调。 |
| [`transfer()`](../../../gpgpu-runtime/gpgpu_runtime.c#L442) | 实现 H2D 和 D2H 共用逻辑，建立独占 SYSTEM staging，发布拷贝任务。 |
| [`gpgpuMemcpyH2D()`](../../../gpgpu-runtime/gpgpu_runtime.c#L473) | 在函数返回前快照 CPU 源字节，再让设备异步 COPY 到目标 BO。 |
| [`gpgpuMemcpyD2H()`](../../../gpgpu-runtime/gpgpu_runtime.c#L475) | 异步下载到 SYSTEM staging，将应用目标留给 Wait/Synchronize 写回。 |
| [`launch_submit_locked()`](../../../gpgpu-runtime/gpgpu_runtime.c#L481) | 使用已准备好的独立参数 BO 提交 COMPUTE，并导出该任务的 fence。 |
| [`gpgpuLaunchKernel()`](../../../gpgpu-runtime/gpgpu_runtime.c#L506) | 先同步 COPY 参数 BO 的最新 64 字节到独立副本，再异步启动。 |
| [`gpgpuLaunchValues()`](../../../gpgpu-runtime/gpgpu_runtime.c#L548) | 从调用者的八个 u64 生成独立快照，再复用提交逻辑。 |
| [`gpgpuSetLaunchCache()`](../../../gpgpu-runtime/gpgpu_runtime.c#L586) | 在无未消费任务时更新参数页缓存容量，缩容时释放多余页。 |
| [`gpgpuGetRuntimeProfile()`](../../../gpgpu-runtime/gpgpu_runtime.c#L602) | 读取 runtime 统计的已接纳 bind、copy、compute 计数。 |
| [`gpgpuWait()`](../../../gpgpu-runtime/gpgpu_runtime.c#L611) | 按 job ID 收尾到目标为止，消费目标记录并保留前序的状态。 |
| [`gpgpuDeviceSynchronize()`](../../../gpgpu-runtime/gpgpu_runtime.c#L634) | 等待并收尾全部用户态任务记录。 |
| [`gpgpuClose()`](../../../gpgpu-runtime/gpgpu_runtime.c#L644) | 同步任务，注销 managed，释放 buffers、storages 和设备 fd。 |
| [`gpgpuReset()`](../../../gpgpu-runtime/gpgpu_runtime.c#L663) | accel 的兼容入口，有 dev 时返回 DEVICE_LOST，NULL 返回 INVALID。 |
| [`gpgpuStatusString()`](../../../gpgpu-runtime/gpgpu_runtime.c#L668) | 把公开状态码转成静态字符串。 |
| [`managed_register_locked()`](../../../gpgpu-runtime/gpgpu_runtime.c#L676) | 校验并登记低地址 CPU 范围，记录该范围由谁负责 munmap。 |
| [`managed_unregister_locked()`](../../../gpgpu-runtime/gpgpu_runtime.c#L693) | 同步任务后注销授权，再归还 runtime 自己拥有的映射及链表。 |
| [`gpgpuManagedRegister()`](../../../gpgpu-runtime/gpgpu_runtime.c#L708) | 登记由应用拥有的既有 CPU 内存区间。 |
| [`gpgpuManagedUnregister()`](../../../gpgpu-runtime/gpgpu_runtime.c#L715) | 加锁注销当前登记，若 arena 由 runtime 持有则连同 CPU 映射和子块记录清理。 |
| [`gpgpuManagedAlloc()`](../../../gpgpu-runtime/gpgpu_runtime.c#L726) | 首次建立低地址 arena，再从有序子块记录里首适配分配。 |
| [`gpgpuManagedFree()`](../../../gpgpu-runtime/gpgpu_runtime.c#L762) | 同步后释放 arena 子块，按实现处理最后一个子块的注销。 |
| [`launch_managed()`](../../../gpgpu-runtime/gpgpu_runtime.c#L782) | 检查 managed/PRIVATE/启动准备能力，为八槽参数建立 SYSTEM 快照并提交。 |
| [`gpgpuLaunchManaged()`](../../../gpgpu-runtime/gpgpu_runtime.c#L833) | 提交以 SYSTEM 作为基础访问策略的 managed 计算。 |
| [`gpgpuLaunchManagedPrivate()`](../../../gpgpu-runtime/gpgpu_runtime.c#L836) | 提交可在缺页时尝试使用 PRIVATE 页的 managed 计算。 |
| [`migration_snapshot()`](../../../gpgpu-runtime/gpgpu_runtime.c#L842) | 从 MIGRATE ioctl 响应提取驻留、配额和累计数据搬运统计。 |
| [`gpgpuManagedQuery()`](../../../gpgpu-runtime/gpgpu_runtime.c#L848) | 查询私有迁移统计。 |
| [`gpgpuManagedPrefetch()`](../../../gpgpu-runtime/gpgpu_runtime.c#L861) | 等待既有任务，对授权区间按窗口请求迁入或回迁，并保留逐页结果。 |
| [`gpgpuStorageAlloc()`](../../../gpgpu-runtime/gpgpu_runtime.c#L908) | 检查配额，创建宽偏移 VRAM backing，不占 GPUVA 窗口。 |
| [`gpgpuStorageFree()`](../../../gpgpu-runtime/gpgpu_runtime.c#L939) | 没有活跃 view 时关闭 storage handle 并退账。 |
| [`gpgpuStorageMap()`](../../../gpgpu-runtime/gpgpu_runtime.c#L960) | 把 storage 的页对齐片段绑定到 GPUVA，创建复用 handle 的 view。 |
| [`gpgpuStorageUnmap()`](../../../gpgpu-runtime/gpgpu_runtime.c#L990) | 同步设备任务及 CPU 收尾，再解除 view 的映射。 |
| [`gpgpuGetComputeInfo()`](../../../gpgpu-runtime/gpgpu_runtime.c#L1006) | 从同一个 fd 查询计算包 ABI、后端与计算预算。 |
| [`gpgpuCheckBufferRange()`](../../../gpgpu-runtime/gpgpu_runtime.c#L1018) | 校验 buffer 归属和逻辑范围。 |
| [`gpgpuCheckBufferDisjoint()`](../../../gpgpu-runtime/gpgpu_runtime.c#L1026) | 检验区间并根据 handle 和实际 backing 偏移识别 view 别名。 |
| [`gpgpuGetMemoryLimits()`](../../../gpgpu-runtime/gpgpu_runtime.c#L1043) | 查询当前 file 的显存、SYSTEM 和 BO 限额。 |
| [`gpgpuGetMemoryStats()`](../../../gpgpu-runtime/gpgpu_runtime.c#L1054) | 读取 UMD 内存与传输计数，可在无未消费 job 时清高水位及累计项。 |
| [`gpgpuLaunchManagedStart()`](../../../gpgpu-runtime/gpgpu_runtime.c#L1068) | 启用有界的启动前整范围 PTE 准备，再复用 managed 提交。 |

</details>

### `gpgpu_drv.c` PCI 与 DRM 入口

先读 probe 和 open，再对照 ioctl 表。

<details>
<summary>查看 12 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_open()`](../../../gpgpu-accel/gpgpu_drv.c#L51) | 创建 DRM file 私有上下文、entity、GPUVM 和 done fence 时间线。 |
| [`gpgpu_file_release_work()`](../../../gpgpu-accel/gpgpu_drv.c#L102) | 在可睡眠的回收队列销毁 context，归还 DRM、mm 与模块引用。 |
| [`gpgpu_file_release()`](../../../gpgpu-accel/gpgpu_drv.c#L117) | 最后一份上下文引用消失时安排析构 work。 |
| [`gpgpu_file_put()`](../../../gpgpu-accel/gpgpu_drv.c#L126) | 归还 file 私有上下文的一份 kref。 |
| [`gpgpu_postclose()`](../../../gpgpu-accel/gpgpu_drv.c#L133) | 收尾 userptr 和 entity，归还 file 自己的上下文引用。 |
| [`gpgpu_query()`](../../../gpgpu-accel/gpgpu_drv.c#L146) | 读取基础设备信息，并按 GPUVM、REPLAY、硬件和模块配置回填 accel 能力。 |
| [`gpgpu_compute_info()`](../../../gpgpu-accel/gpgpu_drv.c#L218) | 从设备寄存器读取计算包能力和资源预算。 |
| [`gpgpu_ids_fini()`](../../../gpgpu-accel/gpgpu_drv.c#L304) | 回收硬件 context 号分配器。 |
| [`gpgpu_probe()`](../../../gpgpu-accel/gpgpu_drv.c#L311) | 验证 PCI 与设备协议，初始化 GEM、scheduler、迁移资源并注册 DRM 设备。 |
| [`gpgpu_remove()`](../../../gpgpu-accel/gpgpu_drv.c#L441) | 关闭设备对外入口并依次停止设备活动，回收驱动绑定期资源。 |
| [`gpgpu_init()`](../../../gpgpu-accel/gpgpu_drv.c#L474) | 初始化最终引用回收队列并注册 PCI 驱动。 |
| [`gpgpu_exit()`](../../../gpgpu-accel/gpgpu_drv.c#L487) | 注销 PCI 驱动并销毁回收队列。 |

</details>

### `gpgpu_gem.c` GEM、BO 与 CPU 映射

以 BO_CREATE 为中心，按 SYSTEM 和 VRAM 分别追到最后释放。

<details>
<summary>查看 37 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_bo_dma_span()`](../../../gpgpu-accel/gpgpu_gem.c#L25) | 为旧 DMA 路径查偏移对应的一个连续 SYSTEM DMA 段或 VRAM 段。 |
| [`gpgpu_bo_dma_pages()`](../../../gpgpu-accel/gpgpu_gem.c#L56) | 逐页迭代 BO 的设备地址，供 PTE 写入回调使用。 |
| [`gpgpu_fault_set()`](../../../gpgpu-accel/gpgpu_gem.c#L118) | 更新 BO 分配或 PRIME 导入测试计数。 |
| [`gpgpu_fault_get()`](../../../gpgpu-accel/gpgpu_gem.c#L132) | 在相同锁下读取测试计数。 |
| [`gpgpu_fault_take()`](../../../gpgpu-accel/gpgpu_gem.c#L153) | 在实际分配或导入路径消耗一次注入计数。 |
| [`gpgpu_fail_import()`](../../../gpgpu-accel/gpgpu_gem.c#L165) | 判断本次 PRIME 导入是否命中测试故障。 |
| [`gpgpu_cpu_direction()`](../../../gpgpu-accel/gpgpu_gem.c#L171) | 把 CPU 读写意图转换为设备视角的 DMA 方向。 |
| [`gpgpu_file_find()`](../../../gpgpu-accel/gpgpu_gem.c#L180) | 按 GEM 对象查某个 file 的 handle 计费和 CPU 访问记录。 |
| [`gpgpu_handle_open()`](../../../gpgpu-accel/gpgpu_gem.c#L193) | 创建或导入 handle 时核对 file 的字节和数量额度并计费。 |
| [`gpgpu_system_sync()`](../../../gpgpu-accel/gpgpu_gem.c#L227) | 在持有 reservation 锁时同步本设备的 SYSTEM DMA 映射。 |
| [`gpgpu_cpu_end()`](../../../gpgpu-accel/gpgpu_gem.c#L242) | 按 VRAM、导入对象或本地 SYSTEM 类型结束 CPU 访问。 |
| [`gpgpu_handle_close()`](../../../gpgpu-accel/gpgpu_gem.c#L268) | 撤掉一个 handle 的 file 计费，最后一个名字收尾遗漏的 CPU_FINI。 |
| [`gpgpu_system_free()`](../../../gpgpu-accel/gpgpu_gem.c#L294) | 最后引用释放时归还 SYSTEM backing、预算和设备引用。 |
| [`gpgpu_system_fault()`](../../../gpgpu-accel/gpgpu_gem.c#L316) | 处理 SYSTEM 子范围 CPU 缺页，将正确的普通页插入 VMA。 |
| [`gpgpu_system_vm_open()`](../../../gpgpu-accel/gpgpu_gem.c#L335) | 把 SYSTEM VMA 打开交给 GEM shmem helper。 |
| [`gpgpu_system_vm_close()`](../../../gpgpu-accel/gpgpu_gem.c#L340) | 把 SYSTEM VMA 关闭交给 GEM shmem helper。 |
| [`gpgpu_system_mmap()`](../../../gpgpu-accel/gpgpu_gem.c#L353) | 校验共享子范围并建立 SYSTEM VMA。导入对象沿 exporter 的 mmap。 |
| [`gpgpu_is_system()`](../../../gpgpu-accel/gpgpu_gem.c#L401) | 按对象回调表判定是否是 SYSTEM 类型。 |
| [`gpgpu_system_alloc()`](../../../gpgpu-accel/gpgpu_gem.c#L408) | 为 GEM shmem helper 分配本驱动的派生 BO。 |
| [`gpgpu_system_activate()`](../../../gpgpu-accel/gpgpu_gem.c#L423) | 保活设备并对本地 SYSTEM backing 计账，导入对象沿用原有 backing。 |
| [`gpgpu_vram_free()`](../../../gpgpu-accel/gpgpu_gem.c#L448) | 最后引用释放时归还显存区间及相应统计。 |
| [`gpgpu_vram_fault()`](../../../gpgpu-accel/gpgpu_gem.c#L468) | CPU 触碰 VRAM VMA 时插入 BAR2 PFN，守住范围与解绑边界。 |
| [`gpgpu_vram_mmap()`](../../../gpgpu-accel/gpgpu_gem.c#L495) | 建立共享、不可执行的 write-combine 显存映射属性。 |
| [`gpgpu_vram_export()`](../../../gpgpu-accel/gpgpu_gem.c#L510) | 拒绝 VRAM dma-buf 导出请求。 |
| [`gpgpu_zero_bo()`](../../../gpgpu-accel/gpgpu_gem.c#L527) | 通过独立设备邮箱分段清零显存，校验序号与 epoch。 |
| [`gpgpu_memory_info()`](../../../gpgpu-accel/gpgpu_gem.c#L560) | 返回显存容量、BO 上限和 file/SYSTEM 配额。 |
| [`gpgpu_vram_create()`](../../../gpgpu-accel/gpgpu_gem.c#L583) | 从 drm_mm 分配 VRAM 区间，清零并建立 mmap 索引后返回 BO。 |
| [`gpgpu_gem_mmap()`](../../../gpgpu-accel/gpgpu_gem.c#L621) | 从 GEM fake offset 查有权对象，分派到相应 mmap 回调。 |
| [`gpgpu_header_ok()`](../../../gpgpu-accel/gpgpu_gem.c#L659) | 检查 GEM ioctl 的 size/version/flags 通用头。 |
| [`gpgpu_bo_create()`](../../../gpgpu-accel/gpgpu_gem.c#L668) | 校验 domain、大小和额度，创建 SYSTEM 或 VRAM BO 并发布 handle。 |
| [`gpgpu_bo_info()`](../../../gpgpu-accel/gpgpu_gem.c#L728) | 查询指定 handle 的 BO 元数据。 |
| [`gpgpu_bo_mmap_offset()`](../../../gpgpu-accel/gpgpu_gem.c#L746) | 把对象 mmap offset 交给获准的 DRM file。 |
| [`gpgpu_cpu_access()`](../../../gpgpu-accel/gpgpu_gem.c#L765) | 查 handle、核对 PREP/FINI 配对，等待依赖并切换 backing 的 CPU 访问状态。 |
| [`gpgpu_cpu_prep()`](../../../gpgpu-accel/gpgpu_gem.c#L845) | CPU_PREP 的 ioctl 入口。 |
| [`gpgpu_cpu_fini()`](../../../gpgpu-accel/gpgpu_gem.c#L850) | CPU_FINI 的 ioctl 入口。 |
| [`gpgpu_memory_release()`](../../../gpgpu-accel/gpgpu_gem.c#L857) | 在 DRM 管理的析构路径收尾显存分配器。 |
| [`gpgpu_gem_init()`](../../../gpgpu-accel/gpgpu_gem.c#L866) | 初始化内存管理与显存区间分配池。 |

</details>

### `gpgpu_prime.c` PRIME 与 dma-buf

从导出与导入入口追到每个 attachment 的映射和 CPU 同步。

<details>
<summary>查看 14 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_export_bo()`](../../../gpgpu-accel/gpgpu_prime.c#L29) | 从 dma-buf 私有数据还原导出的 GEM shmem 派生对象。 |
| [`gpgpu_dmabuf_attach()`](../../../gpgpu-accel/gpgpu_prime.c#L36) | 建立每个 importer 的 attachment 记录并保住 backing。 |
| [`gpgpu_dmabuf_detach()`](../../../gpgpu-accel/gpgpu_prime.c#L66) | 移除 attachment 并归还对应页和记录。 |
| [`gpgpu_dmabuf_map()`](../../../gpgpu-accel/gpgpu_prime.c#L83) | 为 attachment 准备 SG 并建立该设备自己的 DMA 映射。 |
| [`gpgpu_dmabuf_unmap()`](../../../gpgpu-accel/gpgpu_prime.c#L119) | 按方向撤销 attachment 的 DMA 映射并归还 SG 资源。 |
| [`gpgpu_prime_sync_locked()`](../../../gpgpu-accel/gpgpu_prime.c#L142) | 在 reservation 锁内同步本地和已映射 attachment 的 DMA 视图。 |
| [`gpgpu_dmabuf_cpu_sync()`](../../../gpgpu-accel/gpgpu_prime.c#L176) | 保护设备生命周期，在锁内执行 exporter 的 cache 同步。 |
| [`gpgpu_dmabuf_begin_cpu()`](../../../gpgpu-accel/gpgpu_prime.c#L194) | 等待相应读写依赖，再进入 CPU 访问。 |
| [`gpgpu_dmabuf_end_cpu()`](../../../gpgpu-accel/gpgpu_prime.c#L208) | 结束共享 backing 的 CPU 访问并同步设备视图。 |
| [`gpgpu_dmabuf_mmap()`](../../../gpgpu-accel/gpgpu_prime.c#L215) | 让导出的 SYSTEM backing 接续 GEM mmap。 |
| [`gpgpu_prime_begin_cpu_access()`](../../../gpgpu-accel/gpgpu_prime.c#L244) | 处理本地 BO 的 CPU_PREP 等待和 cache 交接。 |
| [`gpgpu_prime_export()`](../../../gpgpu-accel/gpgpu_prime.c#L256) | 为本地 SYSTEM 对象导出共享 reservation 的 dma-buf。 |
| [`gpgpu_prime_import()`](../../../gpgpu-accel/gpgpu_prime.c#L279) | 经 DRM core 导入共享对象，处理失败和设备保活。 |
| [`gpgpu_prime_import_sg()`](../../../gpgpu-accel/gpgpu_prime.c#L310) | 从 attachment 提供的 SG 建立 importer 的 shmem GEM 视图。 |

</details>

### `gpgpu_vm.c` GPUVM 与两级页表

从候选映射构建追到设备换根或复用。

<details>
<summary>查看 26 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`pt_alloc()`](../../../gpgpu-accel/gpgpu_vm.c#L25) | 核算页表预算，分配并清零符合设备对齐的 coherent 表。 |
| [`pt_free()`](../../../gpgpu-accel/gpgpu_vm.c#L64) | 按页表页引用计数归还内存与预算。 |
| [`image_free()`](../../../gpgpu-accel/gpgpu_vm.c#L76) | 释放 VM 快照的根和 L2 表，归还设备引用。 |
| [`mapping_free()`](../../../gpgpu-accel/gpgpu_vm.c#L90) | 移除软件映射并归还所持 BO。 |
| [`image_release()`](../../../gpgpu-accel/gpgpu_vm.c#L99) | 快照最后引用释放时清映射树，再 put DRM GPUVM。 |
| [`gpgpu_vm_get()`](../../../gpgpu-accel/gpgpu_vm.c#L111) | 获取页表快照引用。 |
| [`gpgpu_vm_put()`](../../../gpgpu-accel/gpgpu_vm.c#L118) | 归还快照引用。 |
| [`mapping_alloc()`](../../../gpgpu-accel/gpgpu_vm.c#L126) | 从 MAP 描述分配软件节点并持有 BO。 |
| [`mapping_insert()`](../../../gpgpu-accel/gpgpu_vm.c#L140) | 核对节点上限、插入无重叠映射，失败则释放节点。 |
| [`unmap_step()`](../../../gpgpu-accel/gpgpu_vm.c#L158) | DRM GPUVA 框架回调，删除完整旧映射。 |
| [`remap_step()`](../../../gpgpu-accel/gpgpu_vm.c#L168) | 部分 UNMAP 时保留左右残片的原 BO 偏移和权限。 |
| [`image_new()`](../../../gpgpu-accel/gpgpu_vm.c#L211) | 建零根和空的软件 GPUVA 树，L2 按需分配。 |
| [`gpgpu_vm_file_init()`](../../../gpgpu-accel/gpgpu_vm.c#L237) | 为 file 分配硬件槽号、私有 resv 和空计划。 |
| [`gpgpu_vm_hw_clear()`](../../../gpgpu-accel/gpgpu_vm.c#L263) | 摘下当前 active image，清硬件驻留记录并移交旧引用。 |
| [`gpgpu_vm_file_fini()`](../../../gpgpu-accel/gpgpu_vm.c#L275) | 销毁该 file 的驻留槽，归还快照、依赖 fence 和槽号。 |
| [`emit_pte()`](../../../gpgpu-accel/gpgpu_vm.c#L310) | 用逐页回调把 SYSTEM DMA 地址或 VRAM 偏移编码到带权限的 PTE。 |
| [`gpgpu_vm_batch_build()`](../../../gpgpu-accel/gpgpu_vm.c#L350) | 克隆 planned 映射，在候选快照应用一批绑定操作并生成设备页表。 |
| [`gpgpu_vm_batch()`](../../../gpgpu-accel/gpgpu_vm.c#L470) | 统计建表用时，返回候选快照或构建错误。 |
| [`gpgpu_vm_range()`](../../../gpgpu-accel/gpgpu_vm.c#L481) | 检查已知 GPUVA 区间是否完整映射且拥有所需权限。 |
| [`gpgpu_vm_copy_overlap()`](../../../gpgpu-accel/gpgpu_vm.c#L501) | 按 backing 和真实偏移识别 COPY 别名重叠。 |
| [`gpgpu_vm_install()`](../../../gpgpu-accel/gpgpu_vm.c#L526) | 运行前选择复用、同槽换根或切换硬件槽，移交旧 active 引用。 |
| [`gpgpu_vm_userptr()`](../../../gpgpu-accel/gpgpu_vm.c#L571) | 为本次用户地址访问构建含临时叶的任务快照。 |
| [`gpgpu_vm_userptr_page()`](../../../gpgpu-accel/gpgpu_vm.c#L608) | 给临时根的目标 VA 写 SYSTEM DMA 叶。 |
| [`gpgpu_vm_userptr_private()`](../../../gpgpu-accel/gpgpu_vm.c#L622) | 给临时根的目标 VA 写设备私有显存叶。 |
| [`gpgpu_vm_userptr_clear()`](../../../gpgpu-accel/gpgpu_vm.c#L633) | 清除一段临时 userptr PTE。 |
| [`gpgpu_vm_revoke_userptr()`](../../../gpgpu-accel/gpgpu_vm.c#L647) | 使已撤销的临时根对设备不可达，并处理停止确认与引用。 |

</details>

### `gpgpu_sched.c` 调度、ring 与完成

从三个正式 ioctl 追到统一发布、运行、完成和异步析构。

<details>
<summary>查看 45 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_sched_module_init()`](../../../gpgpu-accel/gpgpu_sched.c#L59) | 创建用于最后引用释放的模块工作队列。 |
| [`gpgpu_sched_module_exit()`](../../../gpgpu-accel/gpgpu_sched.c#L65) | 排空并销毁最终回收队列。 |
| [`gpgpu_release_queue()`](../../../gpgpu-accel/gpgpu_sched.c#L70) | 把可睡眠的最终析构移到回收队列。 |
| [`start_gate_free()`](../../../gpgpu-accel/gpgpu_sched.c#L108) | 释放同步 userptr COPY 的发布门闩对象。 |
| [`gpgpu_fence_driver()`](../../../gpgpu-accel/gpgpu_sched.c#L135) | 提供 fence 的驱动名称。 |
| [`gpgpu_fence_timeline()`](../../../gpgpu-accel/gpgpu_sched.c#L136) | 提供 fence 的时间线名称。 |
| [`gpgpu_done_alloc()`](../../../gpgpu-accel/gpgpu_sched.c#L142) | 预分配独立对外 fence 所需的对象。 |
| [`hw_read()`](../../../gpgpu-accel/gpgpu_sched.c#L152) | 读取 BAR0 中队列或控制寄存器。 |
| [`hw_write()`](../../../gpgpu-accel/gpgpu_sched.c#L157) | 写入 BAR0 中队列或控制寄存器。 |
| [`gpgpu_ring_reset()`](../../../gpgpu-accel/gpgpu_sched.c#L163) | 停止并重置设备队列，重装 coherent ring 的基址、容量和 IRQ 配置。 |
| [`gpgpu_fault_live()`](../../../gpgpu-accel/gpgpu_sched.c#L188) | 校验故障记录的 epoch、context、seqno、token 与当前硬件任务。 |
| [`gpgpu_fault_matches()`](../../../gpgpu-accel/gpgpu_sched.c#L203) | 核对 fault 记录身份与当前硬件任务或租期。 |
| [`gpgpu_fault_snapshot()`](../../../gpgpu-accel/gpgpu_sched.c#L213) | 保存当前任务 fault 处理所需的身份与进度。 |
| [`gpgpu_fault_job_start()`](../../../gpgpu-accel/gpgpu_sched.c#L235) | 校验将要启动的临时根仍属于有效租期，标记租期已启动。 |
| [`gpgpu_complete()`](../../../gpgpu-accel/gpgpu_sched.c#L258) | 从设备状态判定完成或错误，摘掉 pending 并 signal 硬件 fence。 |
| [`fault_abort_entered()`](../../../gpgpu-accel/gpgpu_sched.c#L337) | 在持有设备访问保护时停止匹配临时根的硬件访问。 |
| [`gpgpu_fault_abort()`](../../../gpgpu-accel/gpgpu_sched.c#L356) | 为 fault 错误或超时取得设备访问保护并停止任务。 |
| [`gpgpu_fault_abort_record()`](../../../gpgpu-accel/gpgpu_sched.c#L374) | 核对故障记录和当前任务后执行停止。 |
| [`gpgpu_fault_capture()`](../../../gpgpu-accel/gpgpu_sched.c#L398) | 在锁内取得当前 pending 的 fence 引用，供故障队列异常路径稳定选择停止对象。 |
| [`gpgpu_fault_cancel()`](../../../gpgpu-accel/gpgpu_sched.c#L403) | 在租期取消路径停止相应设备访问。 |
| [`gpgpu_device_reset()`](../../../gpgpu-accel/gpgpu_sched.c#L412) | 区分引擎复位或全复位，推进 epoch 并重建队列，遵守迁移页状态门禁。 |
| [`gpgpu_irq()`](../../../gpgpu-accel/gpgpu_sched.c#L463) | 处理设备 IRQ，分别驱动完成处理或 fault worker。 |
| [`gpgpu_poll()`](../../../gpgpu-accel/gpgpu_sched.c#L485) | 周期读取完成与故障状态，为漏中断提供兜底。 |
| [`gpgpu_run_job()`](../../../gpgpu-accel/gpgpu_sched.c#L506) | 依赖就绪后检查 epoch、准备临时页、安装 VM，写 ring 并敲门铃。 |
| [`gpgpu_timeout()`](../../../gpgpu-accel/gpgpu_sched.c#L630) | DRM scheduler 的超时回调，触发设备停止或复位收尾。 |
| [`gpgpu_job_release()`](../../../gpgpu-accel/gpgpu_sched.c#L645) | 最终归还 scheduler job 持有的外层引用。 |
| [`gpgpu_job_free()`](../../../gpgpu-accel/gpgpu_sched.c#L658) | 处理终态和租期资源，signal 对外 done fence，再回收 job。 |
| [`gpgpu_sched_fini()`](../../../gpgpu-accel/gpgpu_sched.c#L703) | 回收 scheduler 对象。 |
| [`gpgpu_sched_unplug()`](../../../gpgpu-accel/gpgpu_sched.c#L712) | 停接新任务并停止设备 DMA，排空异步硬件路径，归还 IRQ、FQ 和 ring 等资源。 |
| [`gpgpu_sched_init()`](../../../gpgpu-accel/gpgpu_sched.c#L748) | 创建 coherent ring、fault 基础资源、MSI-X 和 DRM scheduler。 |
| [`gpgpu_job_object()`](../../../gpgpu-accel/gpgpu_sched.c#L797) | 汇集任务引用的 BO，合并重复对象及访问用途。 |
| [`gpgpu_job_desc()`](../../../gpgpu-accel/gpgpu_sched.c#L824) | 在任务自己的暂存批次中追加一个 descriptor。 |
| [`gpgpu_prepare_copy()`](../../../gpgpu-accel/gpgpu_sched.c#L839) | 为旧受控 COPY 路径按 DMA span 分段、生成描述符。 |
| [`gpgpu_job_publish()`](../../../gpgpu-accel/gpgpu_sched.c#L891) | 锁定相关 resv，收集依赖、发布完成 fence，入软件队列。 |
| [`gpgpu_test_submit()`](../../../gpgpu-accel/gpgpu_sched.c#L1089) | 受权限与模块参数控制的旧 NOP/COPY 验收入口。 |
| [`formal_abort()`](../../../gpgpu-accel/gpgpu_sched.c#L1211) | 撤销尚未发布的 GPUVA task 并归还准备阶段引用。 |
| [`formal_alloc()`](../../../gpgpu-accel/gpgpu_sched.c#L1236) | 按 file 额度预分配正式任务和所需完成对象。 |
| [`formal_object()`](../../../gpgpu-accel/gpgpu_sched.c#L1274) | 记录正式任务对一个 GEM 对象的访问要求。 |
| [`formal_accesses()`](../../../gpgpu-accel/gpgpu_sched.c#L1292) | 从可信 VM 快照汇总任务可能访问的 BO 与隐式依赖所需权限。 |
| [`formal_publish()`](../../../gpgpu-accel/gpgpu_sched.c#L1323) | 填正式批次协议字段及终止 FENCE，再交公共任务发布。 |
| [`gpgpu_vm_bind_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1338) | 复制绑定操作、构建候选 planned image，并通过 scheduler 发布。 |
| [`gpgpu_submit_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1386) | 校验 COMPUTE 与映射权限，按需准备 managed 租期后交 scheduler。 |
| [`gpgpu_copy_ioctl()`](../../../gpgpu-accel/gpgpu_sched.c#L1491) | 校验 GPUVA COPY 两端的 R/W 权限和 backing 别名，发布任务。 |
| [`gpgpu_context_status()`](../../../gpgpu-accel/gpgpu_sched.c#L1537) | 回填 file 的诊断状态，包括 epoch、队列或 VM 相关状态。 |
| [`gpgpu_userptr_copy_job()`](../../../gpgpu-accel/gpgpu_sched.c#L1573) | 为短租期 userptr 提交 COPY，并在有界等待后返回执行结果。 |

</details>

### `gpgpu_userptr.c` userptr 与短期访问权

先找登记及租期收尾，再读按需补页和启动前准备。

<details>
<summary>查看 30 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_userptr_trace()`](../../../gpgpu-accel/gpgpu_userptr.c#L35) | 记录带租期、设备身份和地址的 managed 事件。 |
| [`remember_trace()`](../../../gpgpu-accel/gpgpu_userptr.c#L45) | 保存设备运行身份，供之后撤销或收尾事件关联。 |
| [`gpgpu_userptr_unpin()`](../../../gpgpu-accel/gpgpu_userptr.c#L58) | 解除少量 SYSTEM 页的 DMA 映射，按方向处理脏页并 unpin。 |
| [`gpgpu_userptr_release_pages()`](../../../gpgpu-accel/gpgpu_userptr.c#L70) | 归还租期名下的 SYSTEM 页和 PRIVATE 页引用。 |
| [`gpgpu_userptr_supported()`](../../../gpgpu-accel/gpgpu_userptr.c#L108) | 核对平台、4 KiB 页、HMM、GPUVM 和 DMA 一致性前提。 |
| [`invalidate()`](../../../gpgpu-accel/gpgpu_userptr.c#L119) | MM notifier 回调，处理 CPU 区间失效并协调设备访问撤销。 |
| [`gpgpu_userptr_probe_nonblock()`](../../../gpgpu-accel/gpgpu_userptr.c#L218) | 对通知回调的 nonblock 分支做受控诊断。 |
| [`validate_span()`](../../../gpgpu-accel/gpgpu_userptr.c#L238) | 检查地址区间覆盖的匿名 VMA 及其读写权限和映射属性。 |
| [`validate_vmas()`](../../../gpgpu-accel/gpgpu_userptr.c#L260) | 用 validate_span 检查整个已登记区间。 |
| [`gpgpu_userptr_overlap()`](../../../gpgpu-accel/gpgpu_userptr.c#L266) | 检查 GPUVA 范围是否撞上已登记 userptr。 |
| [`lookup()`](../../../gpgpu-accel/gpgpu_userptr.c#L278) | 按当前上下文的登记 ID 查 userptr 对象。 |
| [`range_free()`](../../../gpgpu-accel/gpgpu_userptr.c#L288) | 释放登记对象的最后一份引用。 |
| [`release_range()`](../../../gpgpu-accel/gpgpu_userptr.c#L296) | 停止新使用并撤销 notifier，清理登记范围。 |
| [`gpgpu_userptr_register()`](../../../gpgpu-accel/gpgpu_userptr.c#L319) | 验证 owner mm、地址和权限，装 interval notifier 并发布 userptr ID。 |
| [`gpgpu_userptr_unregister()`](../../../gpgpu-accel/gpgpu_userptr.c#L394) | 从 file 中撤销指定登记并处理其在途访问。 |
| [`gpgpu_userptr_fini()`](../../../gpgpu-accel/gpgpu_userptr.c#L448) | file 关闭时收尾所有登记范围。 |
| [`gpgpu_userptr_copy()`](../../../gpgpu-accel/gpgpu_userptr.c#L468) | USERPTR_COPY 入口，根据模式准备主动映射或进入 DEMAND 路径。 |
| [`gpgpu_userptr_query()`](../../../gpgpu-accel/gpgpu_userptr.c#L669) | 返回 userptr 能力、限制和查询信息。 |
| [`control64()`](../../../gpgpu-accel/gpgpu_userptr.c#L689) | 把一个 64 位值按低高两半写进设备控制邮箱。 |
| [`control_identity()`](../../../gpgpu-accel/gpgpu_userptr.c#L697) | 在控制邮箱填写 fault 对应的 context、epoch、seqno 和 token。 |
| [`control_command()`](../../../gpgpu-accel/gpgpu_userptr.c#L709) | 提交一条维护控制命令并检查同步状态。 |
| [`gpgpu_fault_quiesce()`](../../../gpgpu-accel/gpgpu_userptr.c#L720) | 暂停相关任务，使旧临时页失去设备可达性，取得必要确认。 |
| [`gpgpu_fault_resume()`](../../../gpgpu-accel/gpgpu_userptr.c#L767) | 在核对租期与暂停身份后执行恢复路径。 |
| [`repair_page()`](../../../gpgpu-accel/gpgpu_userptr.c#L831) | 准备一个页的 SYSTEM DMA 或 PRIVATE backing，复查代次后更新临时 PTE。 |
| [`gpgpu_userptr_prefetch_start()`](../../../gpgpu-accel/gpgpu_userptr.c#L1076) | 依赖满足后，在首次发布硬件任务前为有界范围准备页表。 |
| [`gpgpu_userptr_repair()`](../../../gpgpu-accel/gpgpu_userptr.c#L1106) | 先补必需页，再在限额内准备邻页，核对身份后 RESUME。 |
| [`gpgpu_userptr_demand()`](../../../gpgpu-accel/gpgpu_userptr.c#L1150) | 为同步按需 COPY 创建带空叶的临时根，并负责返回前撤销。 |
| [`gpgpu_userptr_prepare()`](../../../gpgpu-accel/gpgpu_userptr.c#L1217) | 为异步 managed SUBMIT 建立短租期、占 fault slot、构建临时根。 |
| [`gpgpu_userptr_finish()`](../../../gpgpu-accel/gpgpu_userptr.c#L1277) | 在任务完成后撤根、归还短期映射和页引用，再释放租期。 |
| [`gpgpu_userptr_stop_async()`](../../../gpgpu-accel/gpgpu_userptr.c#L1309) | 解绑时在停止设备访问后收回已发布异步租期的 DMA 资源。 |

</details>

### `gpgpu_fault.c` 故障队列与 worker

重点看排空队列和核实故障身份。

<details>
<summary>查看 8 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_fault_reset()`](../../../gpgpu-accel/gpgpu_fault.c#L21) | 在旧 DMA 停止后重新配置设备 FQ 基址、大小和消费计数。 |
| [`gpgpu_fault_gate()`](../../../gpgpu-accel/gpgpu_fault.c#L39) | 为诊断受控地暂停 fault worker，达到期限或解绑时放行。 |
| [`gpgpu_fault_take_injection()`](../../../gpgpu-accel/gpgpu_fault.c#L58) | 原子消费当前匹配的单次测试注入。 |
| [`fault_work()`](../../../gpgpu-accel/gpgpu_fault.c#L63) | 消费故障记录，验证任务归属，调用补页或错误终止。 |
| [`gpgpu_fault_kick()`](../../../gpgpu-accel/gpgpu_fault.c#L162) | 在 REPLAY 在线时调度 fault work。 |
| [`gpgpu_fault_init()`](../../../gpgpu-accel/gpgpu_fault.c#L168) | 初始化租期基础资源，为 REPLAY 分配 coherent 故障队列。 |
| [`gpgpu_fault_fini()`](../../../gpgpu-accel/gpgpu_fault.c#L184) | 排空 worker 和相关租期后释放故障队列内存。 |
| [`gpgpu_fault_detach()`](../../../gpgpu-accel/gpgpu_fault.c#L206) | 从设备摘掉指定租期并等待 worker 放手。 |

</details>

### `gpgpu_private.c` 单页 PRIVATE 实验

带 DEVICE_PRIVATE 的实现及该内核配置关闭时的回退入口。

<details>
<summary>查看 15 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`maintenance()`](../../../gpgpu-accel/gpgpu_private.c#L54) | 通过独立维护邮箱搬单页或执行实验设备操作。 |
| [`private_folio_free()`](../../../gpgpu-accel/gpgpu_private.c#L87) | DEVICE_PRIVATE folio 归还后更新单页实验状态。 |
| [`back_copy()`](../../../gpgpu-accel/gpgpu_private.c#L99) | 为实验私有页回迁准备 RAM 目标并从 VRAM 复制到其中。 |
| [`private_to_ram()`](../../../gpgpu-accel/gpgpu_private.c#L117) | CPU 访问实验私有页时触发的回迁回调。 |
| [`drain_locked()`](../../../gpgpu-accel/gpgpu_private.c#L162) | 尝试把仍驻留在实验槽的数据迁回 RAM。 |
| [`destroy_private()`](../../../gpgpu-accel/gpgpu_private.c#L186) | 释放单页实验的显存、页和 pgmap 等对象。 |
| [`quarantine_cleanup()`](../../../gpgpu-accel/gpgpu_private.c#L203) | 在保留的私有页释放后异步回收隔离对象。 |
| [`gpgpu_private_init()`](../../../gpgpu-accel/gpgpu_private.c#L210) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L428) | 在实验能力和开关满足时建立单页槽及回迁资源。 |
| [`gpgpu_private_enabled()`](../../../gpgpu-accel/gpgpu_private.c#L258) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L431) | 查询单页实验路径是否在线。 |
| [`gpgpu_private_reset_lock()`](../../../gpgpu-accel/gpgpu_private.c#L262) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L432) | 阻止与驻留实验页冲突的复位。 |
| [`gpgpu_private_reset_unlock()`](../../../gpgpu-accel/gpgpu_private.c#L270) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L433) | 归还单页实验的复位互斥锁。 |
| [`gpgpu_private_stop()`](../../../gpgpu-accel/gpgpu_private.c#L273) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L429) | 停接新访问并尝试回迁实验页。 |
| [`gpgpu_private_fini()`](../../../gpgpu-accel/gpgpu_private.c#L294) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L430) | 销毁安全可归还对象，或将尚被页引用的状态留待隔离回收。 |
| [`migrate_one()`](../../../gpgpu-accel/gpgpu_private.c#L312) | 组织单页 migrate_vma 迁移，并发布真实 PRIVATE 页。 |
| [`gpgpu_private_ioctl()`](../../../gpgpu-accel/gpgpu_private.c#L359) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_private.c#L434) | 4B-0 单页实验请求入口。 |

</details>

### `gpgpu_migrate.c` 批量迁移与驻留策略

从迁移入口或 CPU 回迁入手，再看池和槽的最后释放。

<details>
<summary>查看 32 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`owner_key()`](../../../gpgpu-accel/gpgpu_migrate.c#L119) | 用 mm 和 VA 页号生成所有者索引的哈希键。 |
| [`lookup_mm()`](../../../gpgpu-accel/gpgpu_migrate.c#L126) | 按实际 mm/VA 在所有者表中查槽记录。 |
| [`from_page()`](../../../gpgpu-accel/gpgpu_migrate.c#L138) | 核对 DEVICE_PRIVATE 页属于本 pgmap，再按 PFN 找槽。 |
| [`migration_copy_page()`](../../../gpgpu-accel/gpgpu_migrate.c#L151) | 通过同步维护邮箱在普通 RAM 页与显存偏移之间真实搬运。 |
| [`page_free()`](../../../gpgpu-accel/gpgpu_migrate.c#L194) | 更新槽状态、在驻量和空闲位图，必要时安排隔离对象清理。 |
| [`prepare_return()`](../../../gpgpu-accel/gpgpu_migrate.c#L213) | 选用保底 RAM 页，复制成功后形成 MM 的回迁目标。 |
| [`to_ram()`](../../../gpgpu-accel/gpgpu_migrate.c#L236) | CPU 触碰 PRIVATE 页时的回迁回调。 |
| [`replenish()`](../../../gpgpu-accel/gpgpu_migrate.c#L295) | 补齐可用槽的回迁保底页。 |
| [`injection_for()`](../../../gpgpu-accel/gpgpu_migrate.c#L319) | 消费指定页位置的一次测试注入配置。 |
| [`allocate_slot()`](../../../gpgpu-accel/gpgpu_migrate.c#L331) | 从空闲 bitmap 选择具备回迁保障的槽。 |
| [`supported_vma()`](../../../gpgpu-accel/gpgpu_migrate.c#L342) | 检查匿名 VMA 属性和不支持的特殊映射。 |
| [`sample_access()`](../../../gpgpu-accel/gpgpu_migrate.c#L351) | 读取设备访问位图，用采样更新冷热顺序。 |
| [`return_slot()`](../../../gpgpu-accel/gpgpu_migrate.c#L380) | 对单个目标 PFN 发起回迁，处理源页竞争和保底资源。 |
| [`reclaim_pressure()`](../../../gpgpu-accel/gpgpu_migrate.c#L403) | 超过高水位时有界扫描较冷槽，尽力回到低水位。 |
| [`fallback_page()`](../../../gpgpu-accel/gpgpu_migrate.c#L421) | 将允许回退的成功结果标为 SYSTEM。 |
| [`xor_owned()`](../../../gpgpu-accel/gpgpu_migrate.c#L433) | 诊断时验证实际页所有者、代次和写权限，再操作已确认的 PRIVATE 内容。 |
| [`migrate_chunk()`](../../../gpgpu-accel/gpgpu_migrate.c#L479) | 对一个连续 VMA 窗口组织 migrate_vma 三阶段，并生成逐页结果。 |
| [`gpgpu_migrate_page_offset()`](../../../gpgpu-accel/gpgpu_migrate.c#L628) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1028) | 确认页属于当前私有池后取得设备显存偏移。 |
| [`gpgpu_migrate_fault_page()`](../../../gpgpu-accel/gpgpu_migrate.c#L644) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1029) | 为 GPU 补页路径准备 PRIVATE backing 或保留 SYSTEM 退路。 |
| [`drain()`](../../../gpgpu-accel/gpgpu_migrate.c#L680) | 尝试回迁仍占用槽的全部驻留页。 |
| [`destroy()`](../../../gpgpu-accel/gpgpu_migrate.c#L693) | 释放批量池对应的页、设备引用、显存及元数据。 |
| [`cleanup()`](../../../gpgpu-accel/gpgpu_migrate.c#L717) | 隔离池的最终异步销毁回调。 |
| [`gpgpu_migrate_init()`](../../../gpgpu-accel/gpgpu_migrate.c#L724) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1030) | 建立有界 PRIVATE 槽池、VRAM 区间、pgmap 与回迁保障。 |
| [`gpgpu_migrate_enabled()`](../../../gpgpu-accel/gpgpu_migrate.c#L789) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1033) | 查询批量迁移池当前是否在线。 |
| [`gpgpu_migrate_reset_lock()`](../../../gpgpu-accel/gpgpu_migrate.c#L794) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1034) | 串行化复位与迁移并拒绝有驻留页的冲突复位。 |
| [`gpgpu_migrate_reset_unlock()`](../../../gpgpu-accel/gpgpu_migrate.c#L803) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1035) | 释放迁移池的复位保护锁。 |
| [`gpgpu_migrate_stop()`](../../../gpgpu-accel/gpgpu_migrate.c#L808) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1031) | 停止接收新迁移，尝试有界回迁。 |
| [`gpgpu_migrate_fini()`](../../../gpgpu-accel/gpgpu_migrate.c#L830) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1032) | 拆除批量池或隔离仍由 MM 拥有的私有页资源。 |
| [`gpgpu_migrate_ioctl()`](../../../gpgpu-accel/gpgpu_migrate.c#L848) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1036) | 校验迁移请求、调用窗口批处理并回填每页结果。 |
| [`gpgpu_migrate_policy_enabled()`](../../../gpgpu-accel/gpgpu_migrate.c#L960) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1037) | 判断当前池及访问采样策略是否可用。 |
| [`gpgpu_migrate_policy_ioctl()`](../../../gpgpu-accel/gpgpu_migrate.c#L967) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1038) | 查询、配置或触发有界的迁移策略操作。 |
| [`gpgpu_migrate_debug()`](../../../gpgpu-accel/gpgpu_migrate.c#L1019) · [未启用 DEVICE_PRIVATE 时](../../../gpgpu-accel/gpgpu_migrate.c#L1039) | 补充 debugfs 中的迁移池观测。 |

</details>

### `gpgpu_debugfs.c` 调试节点

stats、contexts、vm_mappings 供只读观测，control 用于权限受控的诊断。

<details>
<summary>查看 10 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`counter_read()`](../../../gpgpu-accel/gpgpu_debugfs.c#L32) | 按高低高顺序读取设备 64 位计数以防中途进位。 |
| [`stats_show()`](../../../gpgpu-accel/gpgpu_debugfs.c#L44) | 输出累计任务统计、当前资源量及可用设备计数。 |
| [`contexts_show()`](../../../gpgpu-accel/gpgpu_debugfs.c#L107) | 枚举 file context 的 VM 与生命周期快照。 |
| [`stats_open()`](../../../gpgpu-accel/gpgpu_debugfs.c#L132) | 保活设备并接到 stats 的 seq_file show。 |
| [`contexts_open()`](../../../gpgpu-accel/gpgpu_debugfs.c#L142) | 保活设备并接到 contexts 等节点共用的 show。 |
| [`info_release()`](../../../gpgpu-accel/gpgpu_debugfs.c#L153) | 释放 seq_file 状态和持有的 DRM 设备引用。 |
| [`control_open()`](../../../gpgpu-accel/gpgpu_debugfs.c#L168) | 打开 root 诊断节点，取得设备引用。 |
| [`control_release()`](../../../gpgpu-accel/gpgpu_debugfs.c#L175) | 关闭诊断文件并归还设备引用。 |
| [`control_write()`](../../../gpgpu-accel/gpgpu_debugfs.c#L183) | 检查权限后解释有界的诊断指令。 |
| [`gpgpu_debugfs_init()`](../../../gpgpu-accel/gpgpu_debugfs.c#L240) | 在 DRM 设备目录下创建 stats、contexts、vm_mappings 和 control。 |

</details>

### `gpgpu_drv.h` 驱动内联函数

设备转换和计数相关的内联入口。

<details>
<summary>查看 3 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`to_gpgpu()`](../../../gpgpu-accel/gpgpu_drv.h#L142) | 从嵌入的 drm_device 取回本驱动设备对象。 |
| [`gpgpu_peak()`](../../../gpgpu-accel/gpgpu_drv.h#L162) | 用原子更新维护统计高水位。 |
| [`gpgpu_count()`](../../../gpgpu-accel/gpgpu_drv.h#L171) | 对驱动计数器增加指定值。 |

</details>

### `gpgpu_fault.h` 租期内联函数

释放设备租期名额的内联帮助函数。

<details>
<summary>查看 1 个函数</summary>

| 函数 | 作用 |
| --- | --- |
| [`gpgpu_fault_slot_put()`](../../../gpgpu-accel/gpgpu_fault.h#L46) | 按租期自身的 slot 状态归还设备上的唯一 fault 名额。 |

</details>

### 追踪点、回调表与声明

| 定义 | 作用 |
| --- | --- |
| [`trace_gpgpu_accel_event()`](../../../gpgpu-accel/gpgpu_trace.h#L11) | 宏生成的任务事件入口，记录发布、运行、完成与复位等边界。 |
| [`trace_gpgpu_accel_memory()`](../../../gpgpu-accel/gpgpu_trace.h#L36) | 宏生成的用户页和租期事件入口，记录缺页、准备、撤销及恢复等阶段。 |
| [`gpgpu_ioctls`](../../../gpgpu-accel/gpgpu_drv.c#L247) | 驱动自定义命令到处理函数的入口表。 |
| [`gpgpu_system_funcs`](../../../gpgpu-accel/gpgpu_gem.c#L386) · [`gpgpu_dmabuf_ops`](../../../gpgpu-accel/gpgpu_prime.c#L231) | GEM 与 dma-buf 的对象、映射和 CPU 访问回调。 |
| [公开 UMD 头](../../../gpgpu-runtime/include/gpgpu.h) · [DRM UAPI 头](../../../include/uapi/drm/gpgpu_accel.h) | 分别给应用和 DRM 用户态调用者查声明、参数类型和接口版本。 |

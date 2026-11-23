# GPGPU accel 测试逐项详解

[学习指南目录](README.md) · [accel 架构与函数调用](08-GPGPU-accel架构与函数调用详解.md) · [当前 UMD 与 accel KMD 函数索引](19-当前GPGPU-UMD与accel-KMD功能与函数索引.md)

`gpgpu-accel/tests` 有 18 个 C 测试文件和 6 个 Python 测试文件。大部分 C 程序在 Buildroot Guest 里打开 `/dev/accel/accelN`，编排 BO、映射、任务和完成对象，再观察数据、错误和资源变化。其中两份 C 程序检查协议布局。读第一遍可以先跑 `QUERY`，再看一个 BO 怎样通过 `VM_BIND → COPY → 等 fence → CPU 读结果`。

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
    Layout["宿主 C layout 测试<br/>核对 ioctl 结构及设备字段"] -.->|用户到 KMD 的 UAPI| Node
    Layout -.->|KMD 到 QEMU 的设备 ABI| Dev
    subgraph Guest["Guest 设备验收 · 真实 ioctl"]
        Core["3A–3F<br/>QUERY / BO / PRIME<br/>VM、fence 与生命周期"]
        Managed["4A / 4B<br/>用户页与可恢复缺页<br/>迁入 VRAM 与 CPU 回迁"]
        Big["5P<br/>大显存与高位 storage/view"]
        Core --> Node
        Managed --> Node
        Big --> Node
        Node["Guest 内核 · gpgpu-accel<br/>/dev/accel/accelN"]
        Check["比对数据与 fence<br/>核对 debugfs / trace<br/>输出验收结果"]
        Node -->|完成后读取状态| Check
    end
    Node <-->|ring、DMA、IRQ 与 fault| Dev["宿主 QEMU GPGPU"]
    Check -->|Guest 串口日志| Runner["宿主验收工具<br/>启动、解析与汇总"]
    Unit["宿主 Python 单测<br/>合成日志和测试输入"] -.->|检查工具自身| Runner
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Layout,Core,Managed,Big,Check,Unit focus
```

读测试时先辨认它在检查哪一层。layout 检查字节协议，Guest 程序检查设备与驱动行为，Python 单测检查验收工具怎样判定成功或失败。

## 目录

1. [文件范围与公共接口](#1-文件范围与公共接口)
2. [查询、GEM、调度和正式 GPUVA](#2-查询gem调度和正式-gpuva)
3. [异常恢复、生命周期和性能](#3-异常恢复生命周期和性能)
4. [userptr 登记、缺页和异步计算](#4-userptr-登记缺页和异步计算)
5. [PRIVATE 迁移、驱逐和大显存](#5-private-迁移驱逐和大显存)
6. [宿主机 Python 测试](#6-宿主机-python-测试)
7. [怎样编译和运行](#7-怎样编译和运行)
8. [失败时先看哪里](#8-失败时先看哪里)

## 1. 文件范围与公共接口

| 文件 | 在哪里运行 | 看什么 |
| --- | --- | --- |
| `gpgpu-uapi-layout.c`、`gpgpu-device-abi-v2-layout.c` | 宿主机，UAPI 布局也会在 Guest 验收中检查 | 用户与 KMD 的 ioctl 结构，以及 KMD 与 QEMU 的描述符和缺页协议。 |
| `gpgpu-query.c`、`gpgpu-bo-test.c`、`gpgpu-sched-test.c`、`gpgpu-vm-test.c` | 3A–3E Guest | 能力协商、GEM/PRIME、调度与 fence，以及正式 GPUVA 提交。 |
| `gpgpu-lifecycle-test.c`、`gpgpu-perf-test.c` | 3F Guest、3P 性能组 | 故障、复位、资源释放，以及数据往返性能。 |
| `gpgpu-userptr-test.c`、`gpgpu-userptr-fault-test.c`、`gpgpu-userptr-race-test.c`、`gpgpu-managed-lifecycle-test.c` | 4A Guest | 登记用户地址、按需补页、并发撤销以及异步 managed COMPUTE。 |
| `gpgpu-private-test.c`、`gpgpu-migrate-test.c`、`gpgpu-policy-test.c`、`gpgpu-private-compute-test.c`、`gpgpu-private-review-test.c` | 4B Guest | 单页和批量迁移、访问热度、驱逐、PRIVATE PTE 失效与复审证据。 |
| `gpgpu-vram-test.c` | 5P Guest | 超过 4 GiB 的显存偏移、storage/view 和异常清理。 |
| `test_*.py` | 宿主机 | 用合成串口日志或临时文件系统检查验收工具。第 6 节逐个说明。 |
| `gpgpu-test.h`、`Makefile` | 供编译使用 | 共用 ioctl 辅助函数与宿主机的测试入口。 |

目录中的 `.gitignore` 列出部分原地编译产生的文件名。浏览源码时认准 `.c`、`.py` 和 `.h` 后缀。 [忽略规则](../../../gpgpu-accel/tests/.gitignore)

### gpgpu-test.h 怎样把一个测试写短

| 辅助函数 | 实际做的事 |
| --- | --- |
| `INIT()`、`REQUIRE()` | 填 UAPI 结构大小和版本。断言失败时打印源码行号、条件和 `errno`，用非零状态退出。 |
| `create()`、`destroy()` | 创建并 CPU mmap 一个 SYSTEM BO，退出时解除 mmap 并关闭 GEM handle。`struct bo` 保存 handle、CPU 映射和大小。 |
| `cpu()` | 发 `CPU_PREP` 或 `CPU_FINI`。PREP 等待相关设备访问并做 CPU 接管同步，FINI 结束这段访问。 |
| `mapping()`、`bind_async()`、`bind_wait()` | 构造以 GPUVA、BO handle、范围、权限描述的 MAP，必要时组成批次，并用 syncobj 等绑定完成。 |
| `copy_async()` | 发送正式 `COPY`，两个端点用 GPUVA，返回这笔任务的同步对象 handle。 |
| `wait_sync()` | 将独立的 binary syncobj 导出成 `sync_file`，用 `poll()` 等终态，再查叶 fence 的错误，最后销毁 fd 和 syncobj handle。 |

**看清三种值再跟代码。** GEM handle 让 KMD 在当前 file 查 BO，`bo.map` 是 CPU 用来读写的虚拟地址，`mapping()` 赋予的 GPUVA 由设备在本 context 的页表中查找。`poll()` 就绪只意味着有终态可读，任务成功还要看 `wait_sync()` 读出的状态。3C 的调度测试有另一套 timeline 辅助函数，便于验证同一条时间线的多个等待点。 [共用头文件](../../../gpgpu-accel/tests/gpgpu-test.h#L19) · [3C timeline 等待](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L95)

### 两个 layout 程序各检查哪份协议

- **`gpgpu-uapi-layout.c` 检查应用与 KMD 的 ioctl 结构。** `_Static_assert` 对照 `sizeof`、`offsetof` 和部分标志位。例子包括 `QUERY` 为 72 B 且 `vram_bytes` 在偏移 48，`SUBMIT` 为 96 B 且 managed 的 `userptr_handle` 在偏移 92。字段布局一旦变化，编译就会报错。运行时打印 `GPGPU UAPI 布局检查通过`。实际 ioctl 的准入、语义和兼容性由行为测试验证。 [UAPI 布局断言](../../../gpgpu-accel/tests/gpgpu-uapi-layout.c#L6)
- **`gpgpu-device-abi-v2-layout.c` 检查 KMD 与 QEMU 的设备协议。** 断言 v2 描述符为 64 B、payload 从偏移 24 开始、两级表覆盖 32 位 GPUVA、PTE 地址位和保留位不重叠。还检查 v3 的 ABI `1.2`、64 B 缺页记录及 FQ、邮箱与 MSI-X 的边界。编译通过说明这些协议常量对得上，实际执行看 Guest 和设备 QTest。 [设备 ABI 布局断言](../../../gpgpu-accel/tests/gpgpu-device-abi-v2-layout.c#L8)

## 2. 查询、GEM、调度和正式 GPUVA

### gpgpu-query.c 检查节点、版本和能力

**目的。** 检查新节点能打开，驱动能给出与这一代设备相符的能力，并且两次 `open()` 建立独立 context。它是带条件断言的验收程序，适合先在默认 64 MiB 的 3A–4A 镜像观察。

1. 传入节点，或自动选择找到的第一个 `/dev/accel/accel*`。发 `QUERY`，查看设备 ABI、能力位、显存和 context ID。
2. 检查当前程序接受 ABI `1.0/1.1/1.2` 与 64 MiB 基线。ABI 1.0 应有 BO/PRIME，GPUVA 位数为零。1.1/1.2 应支持正式 GPUVM/调度和 32 位 GPUVA。若启用了 userptr 能力，再发 `USERPTR_QUERY` 检查限制字段。
3. 再 `open()` 一次，要求第二个 context ID 不同。将版本、长度、flags、reserved 和输出字段逐项改坏，要求 `EINVAL`。另外验证空的 `SUBMIT` 失败。
4. 全部通过后打印 `阶段 3A QUERY/负向验收通过`。大显存和更新的设备 ABI 用 5P 对应查询，直接套用本程序的 64 MiB 断言会失败。 [main()](../../../gpgpu-accel/tests/gpgpu-query.c#L17) · [能力与负向断言](../../../gpgpu-accel/tests/gpgpu-query.c#L46)

### gpgpu-bo-test.c 检查 GEM、PRIME 与映射引用

**目的。** 验证显存和 SYSTEM BO 的分配、CPU 映射、跨设备共享和独立引用寿命。需要三个不同的 accel 节点，作为导出设备和两个导入设备。

| 流程 | 关键输入和通过条件 |
| --- | --- |
| [`domain_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L111) | SYSTEM、VRAM 各试一次。建两页 BO，确认全零，分别写两种花纹，子范围 mmap 能读第二页。`fork()` 后两边看见共享修改，关闭 handle 和 fd 后原 VMA 仍能访问。反复释放再分配仍读零。 |
| [`negative_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L178)、[`uapi_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L286)、[`quota_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L250) | 检查空尺寸、越界、跨 file 使用 handle/映射偏移、VRAM PRIME 导出、CPU_PREP/FINI 配对、结构头和配额。达到限额要拒绝，归还对象后再分配要成功。 |
| [`prime_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L364) | 设备 0 导出 SYSTEM dma-buf，同设备重复导入要得到原 handle。关闭原 handle 和设备 fd，通过 `SCM_RIGHTS` 把 dma-buf 交给子进程。子进程在另外两个设备导入，一边写 `0x6d` 一边读，父进程最终通过 dma-buf mmap 校验全部字节。 |
| [`failure_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L452)、[`unplug_test()`](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L506) | 注入 SYSTEM/VRAM 分配、PRIME attachment/map 导入失败，验证下次可恢复。解绑 exporter 后，旧 import 的 FINI 返回 `ENODEV`，触碰旧 VRAM VMA 的子进程收到 `SIGBUS`。关闭最后的引用后重新绑定，能再次分配。 |

通过标记是 `阶段 3B GEM/PRIME 验收通过`。这里的 PRIME 先考查共享同一 backing 和 CPU 接管。共享 BO 上设备任务怎样排序，要看下一项。 [总入口](../../../gpgpu-accel/tests/gpgpu-bo-test.c#L566)

### gpgpu-sched-test.c 检查调度顺序、同步和 ring

**目的。** 借助 3C 特权 `TEST_JOB` 入口确定性地安排延迟、丢 IRQ 和超时。它使用三个设备实例，并用真正的 KMD、PCI DMA 和完成 fence 验证结果。普通应用路径用下一节的正式 ioctl。

| 子测试 | 怎样触发和验收 |
| --- | --- |
| [`copy_test()`](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L174) | 搬 `131089` B，经过 SYSTEM → VRAM → VRAM → SYSTEM，故意让偏移非对齐，最后一笔丢 IRQ。先等末尾点，驱动轮询应补上完成，再按字节校验。 |
| [`reservation_test()`](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L212) | 三台设备导入同一 SYSTEM BO。让前序任务延迟，通过 fence 状态确认读后写、写后读、写后写及多个读者后的写遵守 `dma_resv` 依赖。 |
| [`external_and_error_test()`](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L238) | 导出一个设备的 `sync_file` 给另一个作显式依赖。注入设备错误后，任务与其共享 BO 依赖方报告 `-EIO`。挂起用例检查 `-ETIMEDOUT`、旧 epoch 排队任务 `-ECANCELED`、VRAM 原值保留，以及新任务成功。 |
| [`validation_test()`](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L286) | 检查 binary syncobj，再拒绝重复 timeline 点、未来依赖、保留位等。过大的 job 返回 `E2BIG`，`LAST_SUBMITTED` 保持原值，说明错误提交没发布半份输出点。 |
| [`fairness_test()`](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L330) | RR 下，一个 file 积压 8 个延迟 job，另一个 file 的短 job 要在整批积压结束前完成。再做 160 次 NOP 验证 ring 下标回绕。判据是 job 边界的公平性。 |

通过时打印 `阶段 3C scheduler/sync 验收通过`。要保存旧 timeline 点的准确失败原因，程序会在推进 timeline 前导出独立的 `sync_file`。 [总入口](../../../gpgpu-accel/tests/gpgpu-sched-test.c#L346) · [3C Guest 脚本](../../../gpgpu-accel/scripts/guest阶段3C验收.sh)

### gpgpu-vm-test.c 检查正式 VM_BIND、COPY 和 COMPUTE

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
    A["同一 kernel GPUVA 绑定代码 A"] --> C1["排队 COMPUTE A<br/>用 COPY 保存第一份结果"]
    C1 --> R["排队 REMAP · VA 改指代码 B"]
    R --> C2["排队 COMPUTE B<br/>再排 UNMAP 和 COPY"]
    C2 --> H["关闭两个代码 handle<br/>中途不插 CPU wait"]
    H --> W["逆序等 sync_file"]
    W --> OK["必须读到 17、29<br/>验证旧表与 BO 引用"]
```

**目的。** 检查同一 GPUVA 在不同 context 看到不同 backing，以及页表切换、早关 handle、权限失败都能给出正确的结果。这一组直接走正式 `VM_BIND/COPY/SUBMIT`。

1. [`basic()`](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L7)先在两个 context 用相同 GPUVA 映射不同 BO，复制后检查各自花纹。追加非法 batch，要求整批回滚，旧 COPY 仍读到原值。接着测试中间页 UNMAP、读写权限降级、同 backing 别名、关闭 handle 后映射保持，并逐项核对拒绝码或 COPY 结果。
2. [`compute_bind_order()`](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L120)连续排队 COMPUTE、保存结果、REMAP、第二次 COMPUTE、UNMAP 和第二次 COPY。期间关闭代码 handle，再逆序等完成。两个保存下来的值必须分别是 `17` 和 `29`，验证任务各自持有正确的 VM 快照、BO 和依赖。
3. [GPU 访问权限测试](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L78)在隔离 context 内验证 GPU 未映射地址访问及对只读映射的写请求都进入错误终态，并核对 fault 状态。`main()` 每次错误后重新跑 `basic()`，确认新 context 仍能工作。
4. 传第二个节点时再跑 [`imported_gpuva()`](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L157)。导入 SYSTEM dma-buf 后先关闭 exporter 的 handle、文件和共享 fd，使用 importer 的 GPUVA 做 COPY，每个字节应为 `0x6b`。

通过标记是 `阶段 3E 正式 GPUVA 验收通过`。单设备可以学前半段，跑完整 PRIME/GPUVA 对照时要传第二个不同设备。 [main()](../../../gpgpu-accel/tests/gpgpu-vm-test.c#L182)

## 3. 异常恢复、生命周期和性能

### gpgpu-lifecycle-test.c 检查任务、设备和外部引用何时释放

**目的。** 模拟 reset、SIGKILL、解绑、卸载及容量用尽后的系统行为。每组使用新打开的 context，运行后用 debugfs `clean()` 等待引用归零，并检查累计 `submitted == finished`。`finished` 也包含错误收尾的任务。

| 用例 | 步骤和判据 |
| --- | --- |
| [`reset_semantics()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L102) | 先把 `0x5a` 写到 VRAM。engine reset 后旧 context LOST、VRAM 原值保留。full reset 后状态是 CONTENT_LOST、VRAM 清零，SYSTEM RAM 保留。 |
| [`failures()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L118) | 测试根表/L2 分配失败、丢 IRQ、坏描述符和真实计算预算用完。页表失败要求 `pt_bytes` 回滚且旧映射能继续 COPY，丢中断由轮询完成，其余检查 `-EIO` 或 `-ETIMEDOUT`。 |
| [`prime_cpu_order()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L153) | 在设备 COPY 挂起时让子进程发 `DMA_BUF_IOCTL_SYNC`。`cpu_syncs` 必须保持原值。任务以 `-ETIMEDOUT` 终止后子进程才能完成接管，计数加 1。 |
| [`budgets()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L201)、[`pt_budget()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L260) | 分别命中 64 个 context、每 file 256 个映射、128 个排队任务。暂停 scheduler 后 reset，验证已接纳的旧 job 全部错误终态。另用稀疏 GPUVA 分配真实 L2 表，命中 64 MiB 页表预算，关闭后退账。 |
| [`killed()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L235) | 子进程提交挂起任务并把完成 fd 传给父进程，父进程再 `SIGKILL` 子进程。保留的 fd 应报告错误终态，最终资源全部回收。 |
| [`unplug()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L286) | 分别在设备有 pending 任务和 scheduler 暂停尚未运行时解绑。旧 ioctl、dma-buf 接管与 fence 报 `ENODEV`，旧 VRAM VMA 访问由子进程验证 `SIGBUS`，之后重新绑定可用。普通分支还检查 probe 三处失败的清理。 |
| [`fence_unload()`](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L327) | 另外用 `--fence-unload-only` 启动。只保留成功的 `sync_file` 后卸载整个模块，仍能查询完成状态，然后正常装回。 |

完整模式通过时打印 `阶段 3F 生命周期/恢复/配额验收通过`。`--clean` 只检查资源和计数，`--unplug-only` 单跑 pending 解绑。整套 3F 脚本还会运行并发 smoke、真实 fd 耗尽、trace 和 DMA 32 位回归。 [模式分派](../../../gpgpu-accel/tests/gpgpu-lifecycle-test.c#L353) · [3F 验收顺序](../../../gpgpu-accel/scripts/guest阶段3F验收.sh)

### gpgpu-perf-test.c 测量完整 H2D/D2H 往返

**目的。** 分开比较同一条直接 COPY 路径的 VM 复用策略，以及 accel 和 legacy runtime 的拷贝路径。每个样本都实际搬数据并验证，性能组使用普通内核。

| 模式 | 准备与计时 |
| --- | --- |
| `direct` | 先建 SYSTEM → VRAM → SYSTEM 三个 BO，一次性完成 VM_BIND。计时内串行发两个正式 COPY 并等完成。Guest 脚本写 `reuse_vm=0/1` 切换策略，程序的最后一个参数只标记该样本使用的模式。 |
| `accel` / `legacy` | 用相应的 runtime 构建，H2D、D2H 都按最多 256 KiB 分块，逐块等完成。包含 runtime 各自的暂存、提交和收尾成本。 |

一个 worker 试 4 KiB、64 KiB、1 MiB 和 16 MiB。多个 worker 用 pipe 同时放行，各自打开 context，只测 64 KiB。每组先热身 3 次，再输出 21 条 `BENCH`。数据校验在计时外，要求回读每个字节都是 `0x5a`。日志区分 wall 与进程 CPU 时间，并记录 IRQ、doorbell、TLB、页表等计数差。并发时这些设备计数互相重叠，不能把各 worker 的差值直接相加。direct 的 BO 与绑定已提前准备，对照 runtime 时要考虑这部分工作的位置。 [采样与校验](../../../gpgpu-accel/tests/gpgpu-perf-test.c#L33) · [worker 与尺寸](../../../gpgpu-accel/tests/gpgpu-perf-test.c#L91) · [三轮 Guest 采集脚本](../../../gpgpu-accel/scripts/guest阶段3F性能.sh)

## 4. userptr 登记、缺页和异步计算

这里的 **userptr** 是应用授权给设备使用的 CPU VA 范围。测试中的「页租期」指任务对页、DMA 映射和临时 GPU 页表项的持有时间。4A-3 的 COPY 在运行前主动准备页，4A-4 的 DEMAND COPY 先运行，遇到缺页再由 KMD 修复并恢复任务。4A-6 则用异步 `SUBMIT` 执行 managed kernel，提交成功后交由 fence 报告终态。 [登记入口](../../../gpgpu-accel/gpgpu_userptr.c#L319) · [缺页 worker](../../../gpgpu-accel/gpgpu_fault.c#L63) · [异步 COMPUTE 提交](../../../gpgpu-accel/gpgpu_sched.c#L1386)

### gpgpu-userptr-test.c 验证主动准备的 COPY

**目的。** 验证登记只建立按 file 和 mm 授权的范围，真正 COPY 才建立短期页引用和 DMA 映射，结束后应释放这些资源。

| 用例 | 程序怎么测 |
| --- | --- |
| 01–05，登记、写权限和边界 | 先检查 REGISTER 后 pin/map 为零。读取未触达匿名零页。`fork()` 后设备写要正确触发 COW，子进程不被串写且错误 mm 被拒绝。非对齐跨页 COPY 校验实际字节与 guard，再试与普通 BO GPUVA 冲突、高地址和 EXEC 权限等无效登记。 |
| 06–08，CPU 地址空间变化 | `mprotect()`、`madvise()` 后重新准备当下的 backing。控制任务进入 pending 再改页，检查旧引用有序撤销。构造未完成的外部依赖，验证背压和权限更改不会造成无限等待或使用旧页。 |
| 09–11，注销、munmap 与排队取消 | 注销后旧 ID 失效，只读权限保持约束，`munmap()` 后不会继续用旧页。暂停调度使任务排队，等待超时后检查旧临时根不会重新安装。 |
| 单独的 `reset`、`unbind` 模式 | 让 COPY 挂起并等待 pending 和 DMA 映射出现，再执行 reset 或解绑。要求有界退出、任务报错和资源得到清理。`unbind` 会留下设备未绑定，Guest 验收脚本负责 rebind 及恢复后的 smoke。 |

普通模式打印 `4A3_TOTAL=11 PASS`，两个生命周期模式各自打印 `4A3_LIFETIME_reset=PASS` 或 `4A3_LIFETIME_unbind=PASS`。手工调用时建议显式传入设备节点及 BDF 目录下的 `stats`、`control`，源码的部分默认路径沿用旧的数字目录。 [参数与生命周期](../../../gpgpu-accel/tests/gpgpu-userptr-test.c#L98) · [普通用例起点](../../../gpgpu-accel/tests/gpgpu-userptr-test.c#L185) · [4A3 Guest 调用顺序](../../../gpgpu-accel/scripts/guest阶段4A3验收.sh)

### gpgpu-userptr-fault-test.c 验证按需补页和缺页 IRQ

**目的。** 验证 ABI 1.2/REPLAY 下的缺页修复来自真实设备访问，数据方向、跨页范围和资源归还都正确。

1. 查询 REPLAY、32 位 GPUVA、4 KiB 页和登记上限，保存 `fault_poll_only` 原值。登记后的未触达页要保持未驻留，pin/map 不增长。
2. 用 DEMAND COPY 分别做用户页 → BO、BO → 用户页。全新匿名页在 GPU 写之前刻意保持 CPU 未触达。COPY 完成后先核对页驻留，再读数据和 guard，避免测试自己的 CPU 读取污染页证据。
3. 增加非对齐跨页、交替登记、同一范围下一任务、只读、非法标志与 1 MiB 边界。用 `mincore()`、数据模式和 `fault_repaired` 等计数一起确认只准备访问到的页。超过 1 MiB 的请求要拒绝且地址内容保持不变。
4. 临时开启 `fault_poll_only` 屏蔽缺页 IRQ，分别验证两种方向仍由轮询修复，再恢复 IRQ 模式并观察 `/proc/interrupts` 恢复。最后回归 `flags=0` 的主动 COPY，恢复原参数并检查 range、pin、DMA map 皆为零。

通过标记 `4A4_TOTAL=21 PASS`。外层脚本还断言 sysfs 里确有四个 MSI-X 向量，并在测试前后验证普通算子和重新加载。程序的第 3 个可选参数是兼容保留的 `control` 位置，第 4 个可选参数才是 `fault_poll_only` 的 sysfs 路径。 [用例入口](../../../gpgpu-accel/tests/gpgpu-userptr-fault-test.c#L465) · [缺页轮询对照](../../../gpgpu-accel/tests/gpgpu-userptr-fault-test.c#L625) · [4A4 Guest 脚本](../../../gpgpu-accel/scripts/guest阶段4A4验收.sh)

### gpgpu-userptr-race-test.c 验证真正碰上并发时怎样撤销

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
    A["设备装好页后，CPU 改映射<br/>mprotect 或 munmap"] --> N["Linux MM notifier<br/>与 GPU 访问相遇"]
    N --> W["驱动暂停任务，撤销旧 PTE 和 TLB"]
    W --> ACK["确认设备无法再访问旧页"]
    ACK --> R["释放 DMA map 与 pin<br/>按新状态续跑或失败"]
    R --> Check["核对错误或恢复结果<br/>检查 pin 与 DMA map 归零"]
```

**目的。** 让 CPU VMA 失效、关闭和设备缺页修复在确定的位置相遇。`fault_gate` 先把 worker 停在目标阶段，通过计数确认已到达，再执行另一个线程或进程的操作。这样能检验实际顺序，测试结果无需寄希望于随机调度。

| 用例 | 安排的竞争与断言 |
| --- | --- |
| 01–04，地址代次与续跑 | 分别在任务尚排队、旧页已短 pin、PTE 已安装等阶段改 backing。要求重新取页或撤旧 PTE。第二页已触发缺页时检查第一段已完成数据，恢复时保留前缀。 |
| 05–13，权限与失败 | readonly `mprotect` 的合法读可续跑，写和 `munmap` 后的非法访问要报错。还测 `fork`/COW、主动注销、非阻塞回调拒绝、过期 token、DMA map 失败及停止确认失败。失败终态后核对 pin/map/worker 归零。 |
| 14–20，复位与退出 | engine/full reset 后用新 context 真做 COPY，修复超时应终止。用 `SCM_RIGHTS` 保留 file 而让原 mm 退出，再试提交应失败。另测 SIGKILL、四进程带背压反复缺页，以及 worker 已 pin 时解绑和重新绑定。 |

通过时打印 `4A5_TOTAL=20 PASS`。测试对参数、输出花纹、资源和退出行为都有断言，普通与 KASAN/lockdep 内核都可以由验收脚本驱动。 [用例入口](../../../gpgpu-accel/tests/gpgpu-userptr-race-test.c#L174) · [4A5 Guest 脚本](../../../gpgpu-accel/scripts/guest阶段4A5验收.sh)

### gpgpu-managed-lifecycle-test.c 验证异步 COMPUTE 的所有权

**目的。** 把上面的缺页撤销用到真实的异步 RV32 kernel。测试 kernel 通过传入的 CPU 地址做一次加一，典型输入 `9` 应变为 `10`，被替换成新零页时结果应为 `1`。失败路径也检查原数据和 fence。

| 用例 | 怎么测和怎么判定 |
| --- | --- |
| 01–03，提交、背压、取消 | 停住 worker 后 `SUBMIT` 已返回，导出的 fence 尚未就绪，同设备第二个 managed 或主动 COPY 得 `EBUSY`。放行后计算成功。另测注销和文件关闭时，已导出的 fence 仍能独立报告错误。 |
| 04–09，授权与 mm 生命周期 | `mprotect`、`madvise` 检验过期 PTE，范围外的有效 CPU VA 与只读页应拒绝 GPU 写。测试继承 fd 的不同 mm 以及 `SCM_RIGHTS` 保留设备 file/sync_file 时原 mm 退出。 |
| 10–12，解绑和准入 | 验证运行中、排队空根两类任务遇到 unbind 都能收尾。非法标志、handle 或输出 syncobj 失败后，用合法提交证明租期名额没有泄漏。 |
| 13–17，预取回退和 L2 | 可选邻页 map 失败时必要页仍能计算，安装确认失败时应阻止继续。检查预取在权限边界止步，L2 COW 部分分配出错可退回共享基线，读写授权登记在只读 CPU VMA 上仍只给实际读取开放。 |

通过标记 `4A6_LIFE_TOTAL=17 PASS`。同一个 4A6 Guest 还会另跑 runtime 的 managed 算子与性能组，算子源码在 `gpgpu-runtime/tests`。 [生命周期入口](../../../gpgpu-accel/tests/gpgpu-managed-lifecycle-test.c#L84) · [4A6 Guest 脚本](../../../gpgpu-accel/scripts/guest阶段4A6验收.sh) · [runtime 测试详解](22-GPGPU-runtime测试逐项详解.md#5-managed-api-契约和真实迁移)

## 5. PRIVATE 迁移、驱逐和大显存

4B 把用户页的 backing 从 SYSTEM RAM 实际搬到设备显存，CPU PTE 可成为 `DEVICE_PRIVATE`，CPU 再访问时触发回迁。检验时要把三类证据连起来。迁移 ioctl 报告驻留和字节数，设备真正修改 VRAM，回到 CPU 后逐字校验。只看一个 resident 计数无法确认数据正确。 [驱动迁移入口](../../../gpgpu-accel/gpgpu_migrate.c#L848) · [内存架构详解](08-GPGPU-accel架构与函数调用详解.md#8-device_private-迁移与大显存)

### gpgpu-private-test.c 验证一个页面能完整往返

**目的。** 在 `private_spike=1` 的 4B0 环境先证实单页迁移可行，再验证失败、退出和移除时能保住数据。测试映射三页，只允许迁移中间一页，左右 guard 都要保持原花纹。

1. 查询 pgmap、单槽预算和初始驻留。把中间页迁到 VRAM，让设备改一个 word，然后普通 CPU 访问触发 D2H。校验每个 word，并用计数区分自动 CPU fault 与显式 PFN 回迁。
2. 注入 map/copy/应急 RAM 失败，要求迁移失败时 CPU 仍使用原数据。做 32 次往返验证槽和回迁资源真的能复用，并测试未触达零页迁入时是否清除上一轮内容。
3. 保留 CPU VMA 和 PRIVATE 页，关最后一个设备 file、退出或 `munmap`，检查引用寿命。驻留期间 full reset 必须拒绝丢内容，正常 unbind 应先回迁，再拆 BAR/pgmap 并能重绑。
4. 检查单槽耗尽与非法字段。CPU fault 遇到真实 D2H 失败时由子进程验证 `SIGBUS`，正常返回不能伪造数据。另测临时错误后解绑能够用应急 RAM 完成回迁。

通过标记 `4B0_TOTAL=14 PASS`。4B0 Guest 脚本还跑 HMM selftest 和 pgmap 模块卸载检查。 [单页测试入口](../../../gpgpu-accel/tests/gpgpu-private-test.c#L43) · [4B0 验收脚本](../../../gpgpu-accel/scripts/guest阶段4B0验收.sh)

### gpgpu-migrate-test.c 验证批量迁移逐页提交

**目的。** 通过 `MIGRATE` 看同一批中的每一项 `status/state/generation`，检查一页失败是否会留下邻页的数据和资源一致性。运行环境为 4B1/2 的 2048 页配额，即 8 MiB PRIVATE 预算。

| 用例组 | 实验过程和判据 |
| --- | --- |
| 批量迁入、回迁与幂等 | 一次迁 8 页，要求不同 generation、真实 H2D。重复请求已驻留页，generation 和 H2D 计数不变。让设备修改数据，再分别经 CPU fault 或显式 `TO_RAM` 回迁并检查字节。 |
| 部分成功和权限 | 逐次在固定页注入五类失败，要求该页保持 CPU backing，其他页成功。检查未触达页和零页、只读 VMA、跨权限边界、真实 FOLL_PIN 阻塞一页而其余页成功，以及过期 generation 被拒绝。 |
| 与原路径和地址空间交错 | 原 DEMAND COPY 遇到已迁入页时先安全回迁。对照 `fork` 前后 COW、不同 mm 的同址映射、CPU 读取与 32 次批量来回竞争，验证数据不串。 |
| 容量与关闭 | 先占 PRIVATE，再用普通 BO 吃完剩余 VRAM，下一页应 `ENOSPC`。验证普通 CPU 跨页非对齐写、关闭文件后的页寿命、解绑排空、D2H 失败后重试，以及 `mremap` 后旧 VA 被重用时身份仍正确。 |

通过标记 `4B12_TOTAL=26 PASS`。这一组检查的是逐页结果，调用返回成功仍须读取每一项状态。 [基本批次与注入](../../../gpgpu-accel/tests/gpgpu-migrate-test.c#L120) · [真实配额](../../../gpgpu-accel/tests/gpgpu-migrate-test.c#L277) · [4B12 启动与模块选项](../../../gpgpu-accel/scripts/guest阶段4B12验收.sh)

### gpgpu-policy-test.c 验证采样、驱逐、限额与压力下的数据

**目的。** 把 PRIVATE 池缩到 64 页，用热度采样和较大的实际工作集验证驱逐策略。测试不仅检查统计，也会让设备写数据，再用 CPU reference 和 guard 验证未被错误驱逐或串写。

1. 查询访问跟踪和应急 RAM。拒绝无效阈值或 reserved。比较 H2D 准入与实际设备访问，只有后者应制造热度。采样清除后重复读取不应重复计数。
2. 把热点与冷页放在同一个池里，增加压力观察冷页真的回迁。测试 scan budget、SYSTEM fallback 后真实 COPY、四倍工作集循环驱逐，以及严格请求仍返回 `ENOSPC` 的兼容行为。
3. 对照 1/4/16 邻页窗口与可选预取失败时回退。用 CPU/GPU 短时间交替验证冷却策略，内存紧张时预留给回迁的应急资源仍可用。
4. 制造 CPU fault 与 reset/unbind 的竞争，检查 D2H 错误、`SIGBUS`、最后 file 关闭、SIGKILL、pgmap 隔离清理，以及 4 个 mm 超额访问后的正确结果与资源归零。

通过标记 `4B34_TOTAL=18 PASS`。`--reload-check` 只检查重载后的干净状态，由脚本重载三轮后分别调用。 [策略入口与检查](../../../gpgpu-accel/tests/gpgpu-policy-test.c#L122) · [4B34 Guest 脚本](../../../gpgpu-accel/scripts/guest阶段4B34验收.sh)

### gpgpu-private-compute-test.c 验证 PRIVATE PTE 的撤销顺序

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
    A["迁到 VRAM 并提交<br/>安装 PRIVATE PTE"] --> Hold["RESUME 前暂停<br/>CPU 访问触发回迁"]
    Hold --> Revoke["撤销旧翻译<br/>确认设备已停用旧页"]
    Revoke --> Reclaim["旧页引用归还，CPU 从回迁页读取"]
    Reclaim --> Check["对照 GPU 与 CPU 读值<br/>检查引用计数"]
```

**目的。** 把页放入真实 VRAM，再在 GPU 已安装 PRIVATE PTE、尚未 RESUME 的时刻停住。为了继续迁移，CPU 侧必须先让设备释放对这页的使用。测试把当前 `userptr_private_refs==1` 和 worker 到达门闩同时作为前置证据。

1. 在每轮配置中登记一页、迁入、提交一个真实 RV32 加一任务，并等待 `INSTALL_ROOT` 之后的暂停点。
2. 分别执行 CPU fault、`mprotect`、`madvise`、engine reset、`fork`/COW。核对设备能否安全续跑、原有数据是否保留、新零页是否只执行一次、父子页是否隔离。每轮收尾检查 PRIVATE 引用归零。
3. 另在子进程降权，要求未授权的按需 PRIVATE 提交在发布租期前被拒绝。解绑前先导出完成 fd，解绑后从 fd 读错误，CPU VMA 仍能读原值，释放最后引用后 rebind 成功。

输出 7 个 `4B56_LIFE` 逐项结果和 `4B56_LIFE_TOTAL=7 PASS`。源码先打印第 07 项再跑解绑的第 06 项，宿主机核对编号集合。 [设置与暂停点](../../../gpgpu-accel/tests/gpgpu-private-compute-test.c#L23) · [七项断言](../../../gpgpu-accel/tests/gpgpu-private-compute-test.c#L67)

### gpgpu-private-review-test.c 用 trace 和对照组复审迁移细节

**目的。** 结合公开 UMD API、真实 GPU 运算和 KMD 的内存 trace，证明驻留快路径、回退和失效顺序都发生在应该的位置。

| 用例 | 测试动作与通过条件 |
| --- | --- |
| 01，已有驻留和显式回迁 | 使用已驻留 PRIVATE 页执行，快路径避免冗余迁移准备。第一次 CPU 读取前调用公开 `ManagedPrefetch(SYSTEM)`，D2H 字节数要已经增长。 |
| 02，冷页和 SYSTEM fallback | 观察冷页迁移后的 HMM 重查。用冷却策略构造 SYSTEM fallback，通过 trace 交给宿主机核对先 DMA unmap、再 unpin。 |
| 03，同一槽位被另一地址复用 | 门闩控制在 HMM 取到旧快照、尚未持页引用时。先回迁再让另一页复用槽，旧快照必须失效，最终两个地址的内容互不影响。 |
| 04，只读 VMA 的写拒绝 | 让 kernel 的第一个 managed 访问就是写。要求权限检查先拒绝，迁移准备和实际复制计数保持原值。 |

普通模式另做 6 组驻留页 A/B 性能对照。两种开关各 3 轮、每轮 16 个 job，过程无新增 H2D/D2H，`private_fault_attempts` 每轮应为 16 或 0，最后 CPU 看到 `7+96`。`--diagnostic` 仍执行四项功能和 trace，只跳过计时。正常结束输出 `4AB_REVIEW_TOTAL=4 PASS`，普通内核另输出 `4AB_REVIEW_PERF_TOTAL=6 PASS`。 [trace 设置](../../../gpgpu-accel/tests/gpgpu-private-review-test.c#L29) · [四项功能](../../../gpgpu-accel/tests/gpgpu-private-review-test.c#L83) · [A/B 采样](../../../gpgpu-accel/tests/gpgpu-private-review-test.c#L181)

### gpgpu-vram-test.c 检查大显存容量与大于 4 GiB 的偏移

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
    S["大 storage · BO 内偏移 4 GiB"] --> V["VM_BIND 只映射 4 KiB view"]
    V --> Z["首次下载必须为 0"]
    Z --> C["上传 41、GPU 加一、回读 42"]
    C --> R["撤掉再重绑同一片段<br/>仍须读到 42"]
    R --> N["新 context 重新分配<br/>新 BO 的首次读取应为零"]
```

**目的。** 用小 GPUVA view 访问大 storage 的不同物理偏移，验证 QEMU、KMD 和 UMD 全部正确使用宽偏移。适合在 5P 的 8 GiB Guest 观察。

1. `MEMORY_INFO` 核对 2 MiB 清零块、访问位图容量和 SYSTEM 限额。申请接近整个显存的大 storage，只映射 4 KiB 的 view。尝试在 view 存活时释放 storage，要求 `BUSY`。
2. 对 storage 的起点、64 MiB、4 GiB 与最后一页逐项测试，容量未覆盖的偏移会跳过。每次先下载确认零值，再上传 `41`，运行 GPU kernel 加一，下载检查为 `42`。UNMAP 后重绑同一段仍读到 `42`。
3. 在另一个 context 新分配大 storage，要求第一次访问重新读到零。这验证复用显存清零。普通模式打印每个 `5P_HIGH offset=… PASS` 与 `5P_RUNTIME=PASS`。要学习超过 4 GiB 的路径，可在 8 GiB 组核对 `offset=4294967296`。
4. `--zero-failure` 配合 QEMU 一次性清零失败参数，验证中途出错不发布半初始化 BO，关闭重开后可分配并读零。`--unbind` 保留 view 时解绑，后续数据请求要返回 `DEVICE_LOST`。两种模式各有自己的 PASS 标记。

**4 GiB 在这里是 BO 内的偏移。** 测试一次只把该位置的 4 KiB view 绑进设备 GPUVA，所以能在 32 位 GPUVA 下访问大 backing。 [容量查询与异常分支](../../../gpgpu-accel/tests/gpgpu-vram-test.c#L20) · [偏移循环](../../../gpgpu-accel/tests/gpgpu-vram-test.c#L49) · [5P 启动脚本](../../../gpgpu-accel/scripts/运行阶段5P验收.py)

## 6. 宿主机 Python 测试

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
    G["实际验收<br/>Guest 程序输出结果"] --> P["宿主验收脚本解析并汇总"]
    F["Python 单测<br/>合成正常及异常日志"] --> P
    P --> A{"检查身份、退出状态<br/>证据齐全且断言通过吗"}
    A -->|满足| OK["对完整证据输出通过或报告"]
    A -->|任一不满足| Fail["拒绝伪 PASS，保留失败原因"]
```

这些程序用 `unittest` 验证的是**验收工具自身**。C 程序已经检查了数据和状态，宿主机还要确认每个用例真的跑完、结果归属正确、日志完整且 QEMU 正常退出。Python 用合成数据重现成功和失败情形，适合先在宿主机快速回归。

| 文件与目的 | 怎样构造和运行断言 | 怎么算通过 |
| --- | --- | --- |
| [`test_guest_runner.py`](../../../gpgpu-accel/tests/test_guest_runner.py#L32)，防止串口半行、旧结果或内核告警被判为成功 | 把 UTF-8 字符和 `RESULT` 拆成多个字节块交给 parser，构造错阶段、echo、遗漏、重复、多余后缀、日志截断、非零退出和内核告警。另用可执行的假 QEMU 模拟 CLI 登录和写串口日志，检查真实脚本的进程交互及退出码，以及不同阶段生成的设备数、`-snapshot` 和功能开关。 | 完整正确的日志才通过。`BUG`、非零结果等在后续数据到来后仍然失败。CLI 报告要与 fixture 一致。 |
| [`test_perf_report.py`](../../../gpgpu-accel/tests/test_perf_report.py#L11)，保护 3F 性能汇总 | 喂空记录、错误 checksum 和合法的单条 `BENCH`。合法行应解析出 `368640`，整份报告仍因样本矩阵不全而失败。 | 错 checksum 在解析时抛 `ValueError`，矩阵缺失在汇总前被拒绝。 |
| [`test_4a6_perf.py`](../../../gpgpu-accel/tests/test_4a6_perf.py#L9)，核对 4A6 页表 COW A/B 的完整性 | 构造 COW 关和开两组，每组 108 条 `4A6_PERF`。再删行、重复行、伪造负时间或 SYSTEM 的迁移字节，以及错配分组结束标记。 | 完整输入解析出 216 条样本，汇总为 72 组，篡改的输入均抛 `ValueError`。这里的两组样本与单跑 `managed-test perf` 的一组 108 条有区别。 |
| [`test_kernel_setup.py`](../../../gpgpu-accel/tests/test_kernel_setup.py#L12)，防止错误修改内核构建树或输出到错误位置 | 在临时假内核树制造不完整 Kconfig/Makefile 集成或错误源码链接。再用 Makefile 打印 `BUILD_DIR`，分别输入相对和绝对路径。 | 脚本拒绝不完整或链接错误的树，且保留原链接。相对路径从驱动目录展开，绝对路径原样保留。 |
| [`test_4b56_perf.py`](../../../gpgpu-accel/tests/test_4b56_perf.py#L30)，检查迁移样本与应用门禁 | 构造 972 条主样本和 270 条补充样本，模拟缺样本、重复、非法窗口、资源未归零、SYSTEM 有迁移、缺 GPU 工作、告警。应用门禁另用分块日志验证 7 项生命周期、两种算子模式和普通/诊断分支。 | 主矩阵完整汇总为 324 组，补充样本计数正确。诊断必须明确跳过计时，普通组必须带齐样本，错误和非零退出不能被后续 PASS 掩盖。 |
| [`test_4ab_review.py`](../../../gpgpu-accel/tests/test_4ab_review.py#L30)，防止迁移复审漏判和旧证据被覆盖 | 构造 trace 顺序及 token，交换撤销与释放顺序、改 token、去掉真实迁移、截断日志。再修改性能 A/B 的尝试数与资源计数，并用临时目录验证脚本对旧 `RUN_DIR` 和已有 manifest 的保护。 | 只有边界事件完整、身份一致且 A/B 样本齐全才通过。旧总标记不能顶替新复审，冻结文件要保持原字节。 |

想看一个最小反例，可以先读 `test_perf_report.py` 的第三项。一行 `BENCH` 的格式和 checksum 都对，但这一行只能证明一个样本，汇总器仍应拒绝生成完整报告。 [3F 汇总脚本](../../../gpgpu-accel/scripts/汇总阶段3F性能.py)

## 7. 怎样编译和运行

### 7.1 WSL 宿主机编译与检查

`Makefile` 的 `all` 会编译两份 C 布局检查和大多数 Guest C 测试。`check` 先运行布局检查，并用 `cmp` 对照软件栈与 QEMU 的 v2–v6 ABI 头，再执行六个 Python 测试文件。`gpgpu-perf-test.c` 和 `gpgpu-vram-test.c` 分别由 3F、5P 的镜像部署脚本编译并链接 runtime。真正的设备行为由交叉编译后写入根盘的程序验收。 [测试 Makefile](../../../gpgpu-accel/tests/Makefile#L1) · [3F 构建性能程序](../../../gpgpu-accel/scripts/部署阶段3A镜像.sh#L109) · [5P 构建大显存程序](../../../gpgpu-accel/scripts/部署阶段5P镜像.sh)

```bash
# WSL 宿主机。宿主编译器用于布局检查和 Python 门禁，QEMU 此时不必启动。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
make --no-print-directory -C gpgpu-accel/tests -j4 check

# 想单看串口解析时，从软件栈根目录运行其中一个 Python 文件。
python3 -B gpgpu-accel/tests/test_guest_runner.py
```

用 `make -C` 启动时保留 `--no-print-directory`。本次复跑发现，GNU Make 把目录提示传到嵌套的构建路径测试后，`test_kernel_setup.py` 的两个用例会把 `Entering/Leaving directory` 一并读入，导致路径字符串不相等。从 `gpgpu-accel/tests` 目录直接运行 `make check` 也可避开这个问题。

### 7.2 用已部署镜像跑完整阶段

这些命令在 WSL 宿主机执行。runner 会用独立快照启动 QEMU、登录 Guest、调用该阶段脚本、关机并检查完整串口输出。下列各行可分别运行，`LOG` 只为本轮保存日志。镜像内模块与配套的 Linux `bzImage` 要一起选。3E/3F 的综合脚本需要三个设备实例，4A/4B 多数专项用固定 BDF `0000:00:04.0` 的单设备环境。 [构建目录与模式](../02-GPGPU环境版本与启动速查.md#1-版本和构建目录) · [runner](../../../gpgpu-accel/scripts/运行阶段3B验收.py#L347)

```bash
# WSL 宿主机，在软件栈根目录准备本次串口日志目录。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
LOG=$(mktemp -d /tmp/gpgpu-accel-tests.XXXXXX)

# 3E 覆盖查询、正式 GPUVA 和调度。3F 再覆盖 GEM/PRIME、恢复和压力。
python3 -B gpgpu-accel/scripts/运行阶段3B验收.py --phase 3e --gpuvm --log "$LOG/3e.log"
python3 -B gpgpu-accel/scripts/运行阶段3B验收.py --phase 3f --gpuvm --log "$LOG/3f.log"

# 3P 用含性能程序的普通 3F 镜像，脚本会切换复用策略与旧 runtime，耗时更长。
python3 -B gpgpu-accel/scripts/运行阶段3B验收.py --phase 3p --gpuvm \
  --image gpgpu-accel/build/rootfs-stage3f.ext2 --timeout 600 --log "$LOG/3p.log"

# 4A6 内嵌 4A5、4A4、4A3 门禁，覆盖主动 COPY、缺页、并发和 managed。
bash gpgpu-accel/scripts/运行阶段4A6验收.sh --log "$LOG/4a6.log"

# 4B34 内嵌批量与单页迁移，再检查 LRU、回退、策略和生命周期。
bash gpgpu-accel/scripts/运行阶段4B34验收.sh --log "$LOG/4b34.log"

# 5P 配置 8 GiB，确保走到 4 GiB 以上的 storage 偏移。
python3 -B gpgpu-accel/scripts/运行阶段5P验收.py --size 8G --log "$LOG/5p.log"
```

4B56 的 `gpgpu-private-review-test` 需要含当前复审程序和模块的镜像。早期 `rootfs-stage4b56.ext2` 可能只有 `gpgpu-private-compute-test`。用当前部署脚本写新镜像，再把 `--image` 传给 runner。官方全门禁会同时做其它阶段回归和两种内核，第一次学习可先单跑下面第 7.4 节。 [4B56 部署](../../../gpgpu-accel/scripts/部署阶段4B56镜像.sh) · [4B56 runner](../../../gpgpu-accel/scripts/运行阶段4B56验收.sh) · [历史普通和诊断证据](../../实验记录/阶段4A-4B复审定稿/README.md)

```bash
# 仍在 WSL，使用同一个 LOG 目录。仅在需要从源码重新打包 4B56 时执行。
IMAGE="$LOG/rootfs-stage4b56.ext2" BUILD_DIR="$LOG/modules-4b56" \
  bash gpgpu-accel/scripts/部署阶段4B56镜像.sh

# 运行该镜像的完整 Guest 门禁，含较长的迁移性能矩阵。
bash gpgpu-accel/scripts/运行阶段4B56验收.sh \
  --image "$LOG/rootfs-stage4b56.ext2" --log "$LOG/4b56.log"
```

### 7.3 Guest 内跟一条最短的调用链

下面在已经手工启动的 3E Guest 中以 root 执行。先只查设备，再跑 VM 的单设备基本部分。要跟正式 `COPY` 的同时检验跨设备 PRIME，传入第二个真实 accel 节点。需要手工起显卡时，用配套的 3E 内核、根盘，并加 `experimental-gpuvm=on`。 [手动启动格式](../02-GPGPU环境版本与启动速查.md#2-手动启动和加载驱动) · [3E 设备与模块配置](../../../gpgpu-accel/README.md#3e-正式gpuva验收)

```sh
# 在 3E Buildroot Guest 加载驱动，再通过 PCI BDF 和节点核对自己连到哪块设备。
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
lspci -nnk -s 00:04.0
ls -l /dev/accel/
/usr/bin/gpgpu-stage3a-query /dev/accel/accel0

# 只有一块设备时看基本 VM 流程。支持两台时可将 accel1 加作第二个参数。
/usr/bin/gpgpu-stage3e-vm-test /dev/accel/accel0
```

用调试节点确认状态时，在带诊断项的镜像挂载 debugfs。`stats` 可读 `submitted`、`run`、`finished` 等累计值，`jobs`、`mappings`、`pt_bytes` 等是活跃量。看同一轮的前后差和归零时机。需要改状态的 `control`、unbind 和注入都在独占实验 Guest 使用。 [accel 调试实操](08-GPGPU-accel架构与函数调用详解.md#10-在-guest-里调试验证)

| 要单跑的 3B–3F 测试 | 对应的 Guest 命令和前提 |
| --- | --- |
| GEM/PRIME | `/usr/bin/gpgpu-stage3b-bo-test /dev/accel/accel0 /dev/accel/accel1 /dev/accel/accel2`。使用三个真实节点，测试内部会解绑和重绑。 |
| scheduler | `/usr/bin/gpgpu-stage3c-sched-test /dev/accel/accel0 /dev/accel/accel1 /dev/accel/accel2`。在 3C 实验镜像中用 `modprobe gpgpu_accel enable_test_submit=1` 启用，并按 3C 脚本选择 RR。 |
| 生命周期 | `/usr/bin/gpgpu-stage3f-lifecycle-test /dev/accel/accel0 /sys/kernel/debug/accel/0000:00:04.0/gpgpu`。已挂载 debugfs，源代码中的 BDF 对应当前节点。可加 `--clean` 仅检查引用。 |
| 单 worker 直接 COPY 基准 | `/usr/bin/gpgpu-perf-accel direct /dev/accel/accel0 /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats 1 1`。使用含性能程序的普通 3F 镜像。当最后参数为 `1` 时先按 Guest 性能脚本把 `reuse_vm` 设为 `1`。 |

### 7.4 Guest 内单跑 userptr 与 PRIVATE 测试

在相应版本的独占 Guest 中任选需要的一组。读 `node`、`stats`、`control` 参数时，把设备节点与 PCI BDF 对上。4A3 的主动 COPY 和 4A4 的缺页 COPY 使用不同的测试程序，4A4 需要打开 REPLAY。

```sh
# 已加载 accel 的 4A4 Guest。挂载 debugfs 并传实际 BDF 下的文件。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
/usr/bin/gpgpu-userptr-test /dev/accel/accel0 "$D/stats" "$D/control"
/usr/bin/gpgpu-userptr-fault-test /dev/accel/accel0 "$D/stats" "$D/control" \
  /sys/module/gpgpu_accel/parameters/fault_poll_only

# 查看这轮是否真正修过缺页、短租期资源是否归还。
grep -E '^(fault_received|fault_repaired|userptr_ranges|userptr_pins|userptr_dma_maps) ' "$D/stats"
```

```sh
# 新开的 4B56 Guest，挂载两个调试文件系统，再加载迁移模式和小配额。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
grep -qs ' /sys/kernel/tracing tracefs ' /proc/mounts ||
    mount -t tracefs nodev /sys/kernel/tracing
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel private_migrate=1 migration_pages=64 migration_lru=1

# 第一项包含 unbind/rebind，第二项需要已打包复审程序的镜像。
/usr/bin/gpgpu-private-compute-test
/usr/bin/gpgpu-private-review-test
```

5P 的两个异常分支由项目全门禁分开启动。零化失败组把 `--zero-fail-after 1` 交给 QEMU runner，再给 Guest 程序传 `--zero-failure`。解绑组传 `--unbind`，该 Guest 执行后退出。 [5P 异常分支的实际命令](../../../gpgpu-accel/scripts/运行阶段5P全门禁.sh#L23)

### 7.5 本次核对的结果

宿主机跑过两项布局检查、v2–v6 头文件对照和 71 个 Python 单元用例。QEMU Guest 跑过 3E、3F、3P、4A6 和 4B34。3P 原始串口日志通过性能汇总校验，包含 2772 条 `BENCH` 和 189 条 `OPBENCH`。4A6 的两组页表 COW 对照共 216 条样本。

4B56 使用临时根盘副本，装入当前编译的模块和 `gpgpu-private-review-test`。PRIVATE COMPUTE 的 7 项、复审的 4 项和 6 条 A/B 记录均通过。5P 的 8 GiB 普通、零化失败和解绑模式也已复跑，普通模式确认了偏移 `4294967296` 以及更高的最后一页。

## 8. 失败时先看哪里

| 现象 | 排查方向 |
| --- | --- |
| 宿主机 `check` 通过，Guest 测试却失败 | `check` 的行为程序只完成编译。查 Guest 的 PCI 绑定和设备节点，核对所选内核、镜像及 ABI 能力。 |
| 布局断言或 ABI `cmp` 失败 | 查实际编译包含的两端协议头。定位结构偏移或版本差异，再决定是否需要同步头和重编译。 |
| 三设备测试报参数或打开节点失败 | 检查是否走了 3B/3C/3E/3F 三设备入口，以及三个节点是否属于三个不同 BDF。单设备只适合跑部分 VM、QUERY 和后期单设备专项。 |
| 测试打印 `第 N 行失败` | 先回测试源码找 N 行断言，区分 ioctl 拒绝的 `errno` 与已接纳任务在 fence 上的负错误码。预期的 `ENODEV`、`SIGBUS` 或 `TIMEOUT` 本身也是部分用例的通过条件。 |
| `stats`、`control` 或 `fault_poll_only` 找不到 | 用 `lspci`、`/sys/class/accel` 映射设备，确认 debugfs 挂载、模块版本、功能开关和权限。3F 的生命周期及 4A/4B 的并发测试依赖对应镜像的诊断入口。 |
| 单个程序出现 PASS，runner 最后仍失败 | 查原始串口日志是否缺逐项编号、错阶段、出现告警或非零 `RESULT`。性能组再检查预热之后的样本矩阵是否齐全，trace 组检查缓冲区是否丢行。 |
| 5P 看不到 `offset=4294967296` | 看 `5P_CAPACITY` 和 64 位 BAR 是否成功配置。测试会略过超出 storage 的位置，所以容量较小也可能打印普通通过标记。 |

源码学习可以按 `gpgpu-query → gpgpu-vm-test::basic → gpgpu-bo-test::prime_test → gpgpu-sched-test::reservation_test` 走一遍。这样先理解节点、对象、地址和任务，再深入 userptr 缺页与 PRIVATE 页的持有和撤销。 [KMD 函数总表](19-当前GPGPU-UMD与accel-KMD功能与函数索引.md)

# GPGPU runtime 测试逐项详解

[学习指南目录](README.md) · [UMD 架构与函数调用](09-GPGPU-UMD架构与函数调用详解.md) · [阶段 2 KMD 测试逐项详解](../01-阶段2-KMD与UMD/21-阶段2-KMD测试逐项详解.md)

读这批测试时，先找三件事。程序给 runtime 什么输入，哪一层实际执行，以及最后用什么结果判定通过。最容易上手的是 `gpgpu-smoke.c` 的向量加法。理解 `Malloc → 上传 → Launch → Wait → 下载` 之后，再看参数快照、完成 fence 和 managed 缺页。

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
    subgraph Host["宿主机单元测试 · 无需启动 Guest"]
        Cases["completion / bind / values<br/>cache / managed API"] --> Real["执行真实 accel UMD 逻辑"]
        Real --> Mock["控制 ioctl / poll 返回值<br/>检查状态、快照与清理"]
        Compat["legacy 扩展测试"] --> Legacy["直接链接 legacy UMD<br/>检查符号与状态"]
    end
    subgraph Guest["Guest 集成测试 · 实际设备路径"]
        Program["smoke / fd-pressure<br/>managed 功能测试"] --> API["通过实际 runtime API 发请求"]
        API -->|当前后端| Accel["/dev/accel/accel0 · accel KMD"]
        API -->|legacy 构建的 smoke| Old["/dev/gpgpu0 · 阶段 2 KMD"]
        Assert["检查数据、任务状态<br/>和资源回收"]
    end
    Accel <-->|设备提交与完成| Dev["宿主 QEMU GPGPU"]
    Old <-->|设备提交与完成| Dev
    API -->|Wait、下载与统计| Assert
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Cases,Real,Mock,Compat,Legacy,Program,API,Assert focus
```

宿主单元测试适合看 UMD 如何处理指定错误和边界。Guest 测试可以同时检查 runtime、KMD 和设备行为，向量加法从 `smoke` 入手。

## 目录

1. [九个文件分别验证什么](#1-九个文件分别验证什么)
2. [smoke 运行普通算子](#2-smoke-运行普通算子)
3. [completion、bind 和真实 fd 耗尽](#3-completionbind-和真实-fd-耗尽)
4. [CPU 参数快照、参数页缓存和 legacy 接口](#4-cpu-参数快照参数页缓存和-legacy-接口)
5. [Managed API 契约和真实迁移](#5-managed-api-契约和真实迁移)
6. [从编译到运行](#6-从编译到运行)
7. [失败时怎么看](#7-失败时怎么看)

## 1. 九个文件分别验证什么

| 测试源码 | 执行环境 | 测试要回答的问题 |
| --- | --- | --- |
| [`gpgpu-smoke.c`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L807) | Guest，accel 或 legacy | 应用能否用公开 API 搬数据、算出正确结果，并按 job ID 等待？ |
| [`gpgpu-completion-test.c`](../../../gpgpu-runtime/tests/gpgpu-completion-test.c#L86) | 宿主机 | 等待预算用完与设备报超时，分别该保留还是回收完成 fd？ |
| [`gpgpu-bind-failure-test.c`](../../../gpgpu-runtime/tests/gpgpu-bind-failure-test.c#L36) | 宿主机 | 映射提交前被拒绝与提交后 fence 报错，是否得到不同的可重试状态？ |
| [`gpgpu-fd-pressure-test.c`](../../../gpgpu-runtime/tests/gpgpu-fd-pressure-test.c#L15) | Guest，accel | 真实耗尽 fd 之后，原 context 是否停止接受新分配，重新打开能否恢复？ |
| [`gpgpu-values-test.c`](../../../gpgpu-runtime/tests/gpgpu-values-test.c#L48) | 宿主机 | CPU 传入的八个值是否被正确重定位、独占保存并在完成后释放？ |
| [`gpgpu-launch-cache-test.c`](../../../gpgpu-runtime/tests/gpgpu-launch-cache-test.c#L68) | 宿主机 | 哪些参数页可以复用，两个未收尾的任务会不会共享一页，错误路径会不会误用缓存？ |
| [`gpgpu-legacy-extension-test.c`](../../../gpgpu-runtime/tests/gpgpu-legacy-extension-test.c#L8) | 宿主机，链接 legacy UMD | 共用头文件中的四个扩展 API 在旧后端能否链接并明确拒绝调用？ |
| [`gpgpu-managed-api-test.c`](../../../gpgpu-runtime/tests/gpgpu-managed-api-test.c#L30) | 宿主机 | runtime 是否正确校验范围、编码迁移方向、汇总分窗口结果？ |
| [`gpgpu-managed-test.c`](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L498) | Guest，accel + REPLAY/HMM | 算子能否直接用已登记的 CPU 指针，缺页、驻留、回迁和资源回收能否通过实际检查？ |

五个宿主机测试用 `#define` 临时替换 `ioctl()`、`poll()` 等函数，再 `#include "../gpgpu_runtime.c"`，随后 `#undef` 恢复名字。这样 `finish_job()`、`bind_one()` 等静态函数也在同一个编译单元里，测试可直接调用。**runtime 逻辑是真实代码，内核返回值、时钟或内存映射由测试控制。** 第六个宿主机测试直接链接 legacy 源码。Guest 测试则通过实际设备节点进入 Linux KMD 和 QEMU。 [宿主机构建规则](../../../gpgpu-runtime/Makefile#L25) · [完成测试的替换方式](../../../gpgpu-runtime/tests/gpgpu-completion-test.c#L3)

## 2. smoke 运行普通算子

**目的。** 验证应用只用 `gpgpu.h` 的公开接口就能执行最小计算工作负载，并用独立 CPU 参考逐项核对。文件开头的 `rv_i()`、`rv_r()`、`rv_f()` 等只负责组装 RV32 指令，第一遍可以直接从 `main()` 和 `run_vector_add()` 开始。

```text
gpgpuOpen
  → run_reverse_wait
  → run_vector_add → run_relu → run_gemm
  → accel: run_concurrent
    legacy: run_timeout_reset → 再跑 vector-add
  → gpgpuClose
```

| 子测试 | 怎样安排输入与提交 | 怎样判定通过 |
| --- | --- | --- |
| [`run_reverse_wait()`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L159) | 同一 8 KiB BO 的偏移 `0`、`4096` 各提交一次 H2D，使用不同数据模式。先等第二个 job，再等第一个。 | 两次 Wait 都成功，分别下载后 `memcmp()` 都一致。legacy 必须缓存先被 FIFO REAP 的结果，accel 必须保留前序任务的完结状态供后续 Wait。 |
| [`run_vector_add()`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L221) | 建立 kernel、args、A/B/C 五个 BO。上传代码、参数和两路输入，用 `0x07` 绑定前三个地址槽，启动 `2 × 64` 个逻辑线程处理 97 项。线程超出范围时提前跳到 `ebreak`。 | 下载 C，逐项比较 97 个 FP32 位模式与 CPU 的 `A[i]+B[i]`。这一题检查数值和尾部调度，下一题还会专门检查尾部写入。 |
| [`run_relu()`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L345) | 输入含正值、负值和 `-0.0f`，按 `3 × 32` 个线程处理 67 项。输出连同额外 5 项全部先写 `0xdeadbeef`。 | 有效区逐项等于 CPU 参考，负零按规则得到正零。5 个哨兵保持原值，能发现越界写；有效区的非零哨兵还能发现本应写 `0` 的线程漏写。 |
| [`run_gemm()`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L468) | `8` 个 block 与每 block `8` 个线程枚举矩阵行列。每项输出在 kernel 中循环做浮点乘加。 | 下载 `8 × 8` 结果，与 CPU 三重循环的 64 项结果逐位比较。 |
| [`run_concurrent()`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L632) | accel 下让两个 pthread 共用设备、kernel 和原始 args BO，但把参数里的输出地址绑定到不同 BO。排队下载两份结果与原始参数，再调用 `gpgpuDeviceSynchronize()`。 | 两个输出都等于 `0x12345678`，原始参数一字节也没被改。Synchronize 完成 CPU 写回后，仍能逆序 `Wait` 逐笔领取结果。这验证并发调用的参数和完成隔离，未测设备是否同时执行两个 kernel。 |
| [`run_timeout_reset()`](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L737) | legacy 下上传 `jal x0, 0` 自循环，把设备执行预算设成 `max_cycles=64`。用 `UINT64_MAX` 等设备给出终态。 | 必须收到 `GPGPU_STATUS_TIMEOUT`，随后 `gpgpuReset()` 成功，再跑向量加法且结果再次正确。这里的超时由设备产生。 |

跟向量加法时，可以先只看 `upload_wait()`、`launch_wait()`、`download_wait()`，再跳到 UMD 看 `transfer()` 怎样在 accel 里使用 staging BO。最后一次 D2H 的 Wait 很重要，GPU 搬到 staging 以后，还要由 UMD 把字节写回 CPU 数组。 [上传和下载辅助函数](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L135) · [UMD transfer](../../../gpgpu-runtime/gpgpu_runtime.c#L442) · [D2H 收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

`--bench` 进入单独的算子计时分支。每个算子预热 3 次、输出 21 条 `OPBENCH,算子,样本号,墙钟纳秒,进程CPU纳秒`，三个算子共 63 条。每次仍跑 CPU 参考和校验，墙钟包含分配、上传、提交、等候、下载、对照与释放。这个模式跳过逆序 Wait、并发和复位测试。普通模式成功时最后一行是 `阶段 3E accel smoke 通过…` 或 `阶段 2D UMD smoke 通过…`。 [主函数和 benchmark 分支](../../../gpgpu-runtime/tests/gpgpu-smoke.c#L807)

## 3. completion、bind 和真实 fd 耗尽

accel 的 **fence** 表示异步操作的完成状态。UMD 把它导出为 `sync_file` 文件描述符，用 `poll()` 等它就绪，再用 `SYNC_IOC_FILE_INFO` 看结果。应用拿到错误时，要先知道请求是否已经被驱动接受、是否还有这个完成凭据，以及任务是否已进入终态。三个时刻对应不同的清理动作。 [完成 fd 调用链](09-GPGPU-UMD架构与函数调用详解.md#61-一个同步对象怎样变成完成-fd)

### 3.1 gpgpu-completion-test 检查等待和收尾

**目的。** 用可控的 `poll()`、`SYNC_IOC_FILE_INFO` 和单调时钟，验证相同状态码背后不同的任务状态，以及长时间等待的计算方式。

| 模拟情形 | 断言与原因 |
| --- | --- |
| 调用者用零预算等待，`poll()` 返回 0 | 返回 `TIMEOUT`，保留原 fence fd，`job.done` 和 `d.lost` 均为假。稍后再等同一笔可以成功。 |
| 同一笔已经成功收尾，再调用 `finish_job()` | 返回缓存的成功状态，fd 只关闭一次。 |
| fence 已就绪，叶 fence 带 `-ETIMEDOUT` | 同样返回 `TIMEOUT`，但这笔已经进入终态，关闭 fd、完成收尾并标记 device `LOST`。 |
| `poll()` 第一次返回 `EINTR` | 重试后成功，`poll()` 共调用两次，device 保持可用。 |
| 单叶与多叶 fence | 单叶一次 `FILE_INFO` 就能读到结果。三叶时需要按容量查询并重试，最后一叶的 `-EIO` 也必须报出来。测试分别断言调用次数为 1 和 3。 |
| 等待预算大于 `INT_MAX` 毫秒 | 模拟时钟先走过一整段，接着验证第二段仍以剩余 `1000` 毫秒等待。真实测试运行时无需等待这段长时间。 |
| `BO_CREATE`、`VM_BIND` 已成功，导出完成 fd 返回 `EMFILE` | 首次分配返回 `IO`，无可交付 buffer，标记 `LOST`。再次分配直接拒绝，内核边界的接受次数不再增长。 |
| `DeviceSynchronize()` 遇到 LOST | 若已有记录带确切的 `TIMEOUT`，仍返回那笔的状态。若记录链为空，返回 `DEVICE_LOST`。 |

宿主机通过标记是 `runtime完成单测通过…`。想跟清理函数时，看 `fence_wait()` 如何分别传回状态和 `completed`，然后看 `finish_job()` 如何决定能否释放资源。 [断言入口](../../../gpgpu-runtime/tests/gpgpu-completion-test.c#L86) · [等待边界](../../../gpgpu-runtime/gpgpu_runtime.c#L171) · [收尾](../../../gpgpu-runtime/gpgpu_runtime.c#L345)

### 3.2 gpgpu-bind-failure-test 检查 MAP 和 UNMAP 的错误边界

**目的。** 对真实 `bind_one()` 分别做 MAP、UNMAP，每种重复以下四个场景，共八项。mock 用 `accepted` 记录 VM_BIND ioctl 有没有接受本次操作，用 `d.lost` 验证还能不能继续发请求。

| 失败发生的位置 | runtime 返回 | 测试怎样判断 |
| --- | --- | --- |
| 接受并正常完成 | `OK` | `accepted=1`，`lost=false`。 |
| VM_BIND ioctl 当场拒绝并报 `ENOMEM` | `NO_MEMORY` | `accepted=0`，`lost=false`，允许后续尝试。 |
| 已接受，随后 fence 报 `-EIO` | `DEVICE_LOST` | `accepted=1`，`lost=true`。再次调用直接拒绝。 |
| 已接受，随后 fence 报 `-ETIMEDOUT` | `TIMEOUT` | `accepted=1`，`lost=true`。返回超时细因，后续同样停止发新绑定。 |

输出 `RUNTIME_BIND_FAILURE=PASS cases=8 preaccept_rollback=1 accepted_error_lost=1`。这项用断言验证 UMD 的错误分类和后续调用，页表中的实际映射状态还要从 Guest 的内核路径观察。 [八项断言](../../../gpgpu-runtime/tests/gpgpu-bind-failure-test.c#L36) · [bind_one()](../../../gpgpu-runtime/gpgpu_runtime.c#L200)

### 3.3 gpgpu-fd-pressure-test 在 Guest 实际耗尽 fd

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
    S["降低本进程的 fd 软上限<br/>循环打开 /dev/null 直到 EMFILE"] --> B["gpgpuMalloc<br/>内核已接受 VM_BIND"]
    B --> E["导出完成 fd 失败<br/>断言 IO，buffer 为空"]
    E --> U["释放占位 fd，恢复软上限"]
    U --> Old["旧 device 再申请<br/>仍须返回 DEVICE_LOST"]
    Old --> New["关闭并重新打开<br/>新 context 可分配与释放"]
```

**目的。** 复现「映射已经交给内核，但 UMD 拿不到完成 fd」这一时序。这里用 Linux 的真实进程限制和 accel 驱动。

1. 先 `gpgpuOpen()`。只降低本测试进程的 `RLIMIT_NOFILE` 软上限，最多设为 `64`，循环打开 `/dev/null`，直到 `open()` 真的返回 `EMFILE`。
2. 调 `gpgpuMalloc(4096)`。GEM handle 和 VM_BIND 可先由内核处理，导出 `sync_file` 才需要新的用户 fd。必须返回 `IO` 且 buffer 为空。
3. 关闭占位 fd、恢复软上限。用**原 device** 再分配仍应返回 `DEVICE_LOST`，证明腾出 fd 之后也不会复用状态未明的旧映射。
4. 关掉原 device，重新打开，用新 context 分配和释放 4 KiB 成功。通过提示为 `复审 真实EMFILE/bind接受后导出失败/禁止VA复用/重新open恢复通过`。 [完整流程](../../../gpgpu-runtime/tests/gpgpu-fd-pressure-test.c#L15) · [3F 部署时的编译命令](../../../gpgpu-accel/scripts/部署阶段3A镜像.sh#L102)

## 4. CPU 参数快照、参数页缓存和 legacy 接口

### 4.1 gpgpu-values-test 检查八个值怎样变成参数页

**目的。** 验证 `gpgpuLaunchValues()` 从应用 CPU 数组直接生成独占 SYSTEM 参数页，跟 `gpgpuLaunchKernel()` 从已有 GPU args BO 取数据的路径相区别。

1. 先传两个非法请求。将绑定偏移设到 4 KiB BO 末尾，或者同时传 CPU values 和 `.args` BO，均须在分配前返回 `INVALID`。
2. 合法请求传八个 u64，只重定位第 0 槽。mock 在 `SUBMIT` 处检查页里小端编码的八个值，第 0 槽是 `data.va + 128`，其余值保持原样。还检查 `CPU_PREP/FINI` 配对、`args_bytes=64`，并断言 `COPY` 计数为零。
3. 成功分支在提交后清零原 CPU 数组，检查参数页中值 `2` 仍在。Wait 之前参数页保留，Wait 后临时映射和任务记录都释放。
4. 故障分支让 MAP 的完成 fd 导出成功，等 COMPUTE 已接受再故意报 `EMFILE`。检查返回 `IO`、device `LOST`、临时映射收尾，以及再发请求立即拒绝。 [参数和两条分支](../../../gpgpu-runtime/tests/gpgpu-values-test.c#L48) · [mock 检查参数页](../../../gpgpu-runtime/tests/gpgpu-values-test.c#L27) · [真实 UMD 入口](../../../gpgpu-runtime/gpgpu_runtime.c#L548)

两轮断言全通过后，程序打印 `runtime CPU值快照…PASS`。

### 4.2 gpgpu-launch-cache-test 检查参数页什么时候能复用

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
    A["提交 job A / B，暂不 Wait"] --> I["断言 args GPUVA 不同<br/>两页分别保存 11、22"]
    I --> T["零预算等 A<br/>断言暂未释放或缓存页"]
    T --> W["先等 B 再领取 A<br/>两个状态都可取得"]
    W --> Q["连续提交并等待 4 次"]
    Q -->|缓存容量为 0| N["全程共创建 6 页"]
    Q -->|缓存容量为 1| C["全程只创建最初的 2 页"]
```

**目的。** 对照缓存容量 `0` 和 `1`，验证缓存节省的 BO 创建次数、在途快照隔离，以及失败时不能返还一份不确定的参数页。这里的缓存是 UMD 空闲参数 BO 的缓存，计数来自 mock。

| 测试操作 | 通过条件 |
| --- | --- |
| 传空 device 或容量 `9` | 返回 `INVALID`。 |
| 先提交两个任务，暂时都不 Wait | 两笔的 `args_gpuva` 不同，值分别为 `11`、`22`。存在未消费记录时改容量返回 `BUSY`。 |
| 用零预算等待第一个，然后先等第二个 | 等待超时期间没有释放或缓存页。先等后提交的任务会收尾两个，缓存只保留配置允许的页数，前一个结果仍可单独 Wait。 |
| 连续提交并等待 4 次 | 无缓存总共创建 6 页，单槽缓存总共创建 2 页。前两页来自最初两个同时在途的任务。 |
| SUBMIT 准入报 `ENOMEM` | 返回 `NO_MEMORY`，device 可继续使用，这次的参数页销毁。 |
| 已接受的任务用 `-EIO` 完成 | 标记 `LOST`，错误页不入池，后续不得提交。最终新建与解除映射计数对得上。 |
| 正常将容量从 1 改成 0，再测接受后导出 `EMFILE` | 关闭缓存时释放已缓存的 4 KiB。导出失败时返回 `IO`、置 `LOST`，没有留下缓存页。 |

宿主机的判据是 BO 创建、映射回收和参数值。通过时打印 `launch cache…PASS`。实际 GPU 结果和 VM_BIND 减少多少，可另看阶段 6 中的 Guest 参数缓存测试。 [缓存用例](../../../gpgpu-runtime/tests/gpgpu-launch-cache-test.c#L68) · [缓存申请和归还](../../../gpgpu-runtime/gpgpu_runtime.c#L308) · [Guest 参数缓存对照](../../../gpgpu-chat/tests/gpgpu-launch-cache-guest.c)

### 4.3 gpgpu-legacy-extension-test 检查共享头文件的四个符号

**目的。** 用同一份 `gpgpu.h` 编译旧后端时，上层即使引用新符号，也能完成链接并得到明确的接口返回。

Makefile 直接把测试和 `gpgpu_runtime_legacy.c` 链接起来。测试传入空 device，调用 `gpgpuLaunchValues()`、`gpgpuLaunchManagedStart()`、`gpgpuGetRuntimeProfile()`、`gpgpuSetLaunchCache()`，四次均要求 `INVALID`。若缺失实现会先在链接时报错，行为通过则打印 `5B56_LEGACY_EXTENSIONS=PASS symbols=4 unsupported=explicit`。旧字符设备能否实际搬运、计算和复位由第 2 节的 legacy smoke 验证。 [四个调用](../../../gpgpu-runtime/tests/gpgpu-legacy-extension-test.c#L8) · [legacy 实现](../../../gpgpu-runtime/gpgpu_runtime_legacy.c#L491)

## 5. Managed API 契约和真实迁移

Managed 算子的数组由 `gpgpuManagedAlloc()` 分配或由 `gpgpuManagedRegister()` 登记，其 CPU 指针值能作为 kernel 的 GPUVA。kernel 指令本身仍上传到普通 BO。SYSTEM 路径把用户页映射给设备，PRIVATE 模式还允许页 backing 在系统内存和设备显存之间迁移。两者都要观察任务结束后的短期页引用和 DMA 映射。

### 5.1 gpgpu-managed-api-test 检查请求方向、范围与部分成功

**目的。** 用只接受 `DRM_IOCTL_GPGPU_MIGRATE` 的 mock 检查 UMD 组包。模拟的 arena 有 8 页，其中只有前 4 页已分给应用，便于精确构造范围空洞。

| 场景 | 怎样测与怎样判定 |
| --- | --- |
| 迁回 SYSTEM | 对 3 页按 1 页窗口发 3 次 ioctl。每次是 `TO_RAM`，不带 `ALLOW_SYSTEM`，结果汇总为 3 页 SYSTEM。 |
| 迁往 PRIVATE 与部分成功 | 请求编码 `TO_VRAM` 并带 `ALLOW_SYSTEM`。第二个窗口给出单页 `-ENOMEM`，要求保留第一个窗口的成功、报告第二个失败，第三个窗口不再发送。 |
| 应用没拿到的页和非法输入 | arena 剩余空洞、4095 B 非整页长度、窗口大小 `2` 都返回 `INVALID`。 |
| QUERY | 从 mock 回包提取配额、驻留页数、H2D/D2H 字节；字段与预设值相等。 |
| 设备 LOST | Alloc、Query、Prefetch、Synchronize、LaunchManaged 和 Register 均报告 `DEVICE_LOST`，而且测试确认未发送新的 ioctl。 |
| 启动前准备的输入限制 | 缺能力位、整个登记范围超过 64 页、非法目标均提前拒绝。这里覆盖 `LaunchManagedStart()` 的准入条件。 |
| 内核返回使用条件错误 | `EPERM`、`EXDEV`、`ERANGE`、`EOPNOTSUPP` 都映射为 `INVALID`，device 不进入 LOST。 |

通过时输出 `runtime managed契约通过…`。检查请求头如何清零、如何按窗口累计结果，可从 mock 对 112 B 结构和保留字段的检查反查真实 API。 [模拟应答和断言](../../../gpgpu-runtime/tests/gpgpu-managed-api-test.c#L12) · [ManagedPrefetch()](../../../gpgpu-runtime/gpgpu_runtime.c#L861) · [LaunchManagedStart()](../../../gpgpu-runtime/gpgpu_runtime.c#L1068)

### 5.2 gpgpu-managed-test 验证三种真实功能路径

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
    A["同一组 managed 数组和 CPU 参考"] --> Sys["默认模式<br/>缺页时映射 SYSTEM"]
    A --> Pre["private 模式<br/>先显式迁入 VRAM"]
    A --> Dem["demand 模式<br/>访问时准备 PRIVATE"]
    Sys --> G["同一批 RV32 算子在设备执行"]
    Pre --> G
    Dem --> G
    G --> W["Wait 后从原 CPU 指针读取结果"]
    W --> C["核对结果与尾部哨兵<br/>检查 PTE 与引用回收"]
```

**目的。** 复用同一套计算和 CPU 参考，观察同一批应用指针在 SYSTEM、显式 PRIVATE 预迁移和 GPU fault 按需迁移时的结果。

| 启动方式 | 这次经过什么路径 | 除数值外还看什么 |
| --- | --- | --- |
| 无参数 | `gpgpuLaunchManaged()`，按需建立 SYSTEM 映射。 | 输出直接由 CPU 从原指针读取。 |
| `private` | CPU 填好数据后，`gpgpuManagedPrefetch(PRIVATE)` 先迁移数据，再用 `gpgpuLaunchManaged()` 提交。 | 预取至少有 PRIVATE 页并且没有失败页，任务实际安装 PRIVATE PTE。 |
| `demand` | `gpgpuLaunchManagedPrivate()`，由 GPU 访问时的 fault 触发按需准备。 | `resident_pages` 非零、`private_pte_installs` 增长，说明实际使用私有页。 |

三种模式的基本步骤一样。先分配 managed 的 A/B/C，用 CPU 写输入和哨兵。只把 RV32 代码上传普通 BO，数组地址直接写进八槽参数。`Wait` 成功后读原指针，与 CPU 参考比较。向量加法用 **1057 项**覆盖跨页、多个 block 与尾部 lane，再测 **67 项 ReLU** 的负零和 5 个哨兵，以及 **8×8 GEMM** 的浮点累加。最后释放 arena，登记一页外部低地址匿名映射，重复登记应返回 `BUSY`，让 GPU 将 `41` 加到 `42`，注销后 CPU 仍能读 `42`，由应用自行 `munmap()`。 [三种模式的提交](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L119) · [三个算子](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L138) · [外部内存所有权](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L246)

PRIVATE 两种模式还要求每笔结束时 `userptr_private_refs` 回零。五种运行模式结束前都要求 `userptr_pins`、`userptr_dma_maps` 为零。`stat()` 固定读取 PCI `0000:00:04.0` 下的 accel debugfs，手工设置 `GPGPU_DEVICE` 时也要选这个 PCI 实例对应的节点。默认功能模式最终打印 `4A6_RUNTIME=PASS`，`private` 与 `demand` 还各打印 `4B56_OPERATORS mode=1 PASS` 或 `mode=2 PASS`。 [诊断读取](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L287) · [模式和最终断言](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L498)

### 5.3 gpgpu-managed-test 的两种性能模式

| 模式 | 测试怎么构造 | 怎么判定与解读 |
| --- | --- | --- |
| `perf` | 1 MiB arena，顺序访问 `1/16/256` 页或固定置换访问 `3/26/256` 页，窗口 `1/4/16`，每种配置 3 轮，每轮独立提交两次。每笔 GPU job 对访问页的首个 word 做两遍 `+1`。 | 触及页从 `7` 依次变为 `9`、`11`，未触及页仍是 `7`。窗口为 1 时，每笔修复数等于页数，说明同一笔 job 的第二遍没有再逐页缺页。错误 replay 若重复执行 `+1` 会直接算错。输出 `108` 条 `4A6_PERF`，包含 wall、CPU、fault、HMM、页表和 TLB 计数。 |
| `migration-perf` 主矩阵 | `1/16/32/64/128/256` 页，顺序与置换、SYSTEM/按需 PRIVATE/显式预取、三个窗口、三轮，每轮按 cold、GPU-warm、CPU 写后再提交的顺序取样。 | 第一笔后先让 GPU 再跑一笔，避免 CPU 校验提前触发回迁。之后逐 word 核对增量和未改区，记录执行阶段的 H2D/D2H 和 CPU 验证带来的 `verify_d2h`。打印 `4B56_PERF_TOTAL=972 PASS`。 |
| `migration-perf` 补充组 | 再跑连续整页读写、约 1%/10%/100% 稀疏访问，以及单页上 CPU/GPU 交替 10/100 轮。交替组用 0 和 100 ms 冷却做对照。 | 校验每个 word 的期望增量和 guard，检查页引用清理，记录搬运量与耗时，打印 `4B56_EXTRA_TOTAL=270 PASS`。连续测试按最多 16 页分成多次 dispatch，测量含多次提交和等待。 |

主矩阵里的 `mode=0/1/2` 依次是 SYSTEM、按需 PRIVATE、显式预取后允许 PRIVATE。显式预取的耗时包含在该样本 `wall_ns` 中，另列 `prefetch_ns`。`perf` 窗口测的是 fault 后的邻页补齐，迁移矩阵还测物理驻留。测试本身会比较结果、页资源和诊断计数，耗时会随 QEMU 构建和宿主负载变化。补充组以 root 修改设备全局迁移策略，并在正常结束时设回 `100 ms` 和 `4` 页窗口，适合在独占实验 Guest 中运行。 [SYSTEM 矩阵](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L297) · [迁移主矩阵](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L342) · [补充矩阵](../../../gpgpu-runtime/tests/gpgpu-managed-test.c#L426) · [阶段 4B5/6 运行记录](../../03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)

例如，本次实跑取 `perf` 的 `pattern=2 pages=256 round=0 warm=0` 做对比。窗口从 `1` 增到 `16` 时，`faults` 从 `256` 降到 `16`，两组 `hmm` 都是 `256`。两次需要处理的用户页数相同，窗口变大让一次 fault 能顺手补齐更多邻页。看置换访问时也要单独比较同组字段，顺序组的结果不能直接套过去。

## 6. 从编译到运行

### 6.1 在 WSL 执行六个宿主机测试

```bash
# 宿主机执行。check 会编译和运行六个测试，使用宿主机 C 编译器。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
make -C gpgpu-runtime -j4 check

# 单独研究完成路径时，可以只构建并执行这一项。
make -C gpgpu-runtime gpgpu-completion-test
./gpgpu-runtime/gpgpu-completion-test
```

这些用例使用 `assert()`，构建时保留默认断言。用 Buildroot 工具链构建的 accel `all` 目标会生成 `gpgpu-smoke` 和 `gpgpu-managed-test`，legacy `all` 只构建 `gpgpu-smoke`。已构建的 Guest 程序需要通过部署步骤写入对应根盘。3F 部署脚本单独编译 fd 压力测试。 [Makefile](../../../gpgpu-runtime/Makefile#L6) · [3F 部署](../../../gpgpu-accel/scripts/部署阶段3A镜像.sh#L95)

### 6.2 在已部署的 Guest 执行 smoke 与 fd 压力测试

每一组命令对应一份镜像。加载驱动后，可以用 `lspci -nnk -s 00:04.0` 确认实际绑定，再观察 `/dev/gpgpu0` 或 `/dev/accel/accel0`。

```sh
# 在阶段 2 Buildroot Guest 执行，跟旧 cdev 的计算、超时和复位。
[ -c /dev/gpgpu0 ] || insmod /gpgpu.ko
/gpgpu-smoke
```

```sh
# 在已部署 3F 并启用 GPUVM 的独立 Guest 执行。3E 镜像也可以执行 smoke。
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-stage3e-smoke

# 这一项由 3F 镜像部署，单独验证真实 sync_file fd 耗尽。
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-runtime-fd-test

# 可选，只计时三个算子的完整调用过程，输出保存在 Guest 的 /tmp。
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-stage3e-smoke --bench > /tmp/runtime-opbench.csv
```

阶段 2 启动和部署见第 21 篇。想让脚本自动启动 3F 并覆盖同一个 fd 测试，可以用环境速查中的 3F 普通验收入口。 [阶段 2 编译与启动](../01-阶段2-KMD与UMD/21-阶段2-KMD测试逐项详解.md#7-从编译到运行) · [各阶段启动](../02-GPGPU环境版本与启动速查.md#3-启动各阶段验收或聊天) · [3F Guest 调用](../../../gpgpu-accel/scripts/guest阶段3F验收.sh)

### 6.3 运行 Managed 功能和性能测试

定向手工学习可以用已部署的普通 4B56 根盘。以下命令启动单个 BDF 为 `00:04.0` 的设备，让实验与源码里的 debugfs 路径一致。`-snapshot` 让本轮磁盘写入进入临时层。

```bash
# WSL 宿主机启动普通 4B56 Guest。其内核支持 HMM 和 DEVICE_PRIVATE。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
QEMU=../qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64
KERNEL=../linux-7.2/build-gpgpu-4b0/arch/x86/boot/bzImage
IMAGE=gpgpu-accel/build/rootfs-stage4b56.ext2
GPU=gpgpu,addr=04.0,experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on
TMPDIR=/tmp/ "$QEMU" -M q35,hpet=off -m 2G -smp 2 -nographic \
  -monitor none -serial stdio -nic none -snapshot -kernel "$KERNEL" \
  -append 'console=ttyS0 root=/dev/vda rw nokaslr' \
  -drive "file=$IMAGE,format=raw,if=none,id=rootfs" \
  -device virtio-blk-pci,drive=rootfs -device "$GPU"
```

```sh
# 以 root 登录刚启动的 Buildroot Guest，先挂载 debugfs 并加载带迁移支持的驱动。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel private_migrate=1 migration_pages=64 migration_lru=1
ls -l /dev/accel/accel0

# 前三个只跑基本功能，分别验证 SYSTEM、显式 PRIVATE 和按需迁入。
/usr/bin/gpgpu-managed-test
/usr/bin/gpgpu-managed-test private
/usr/bin/gpgpu-managed-test demand

# 查看任务退出后仍存活的短期映射和页引用，以及累计缺页和私有 PTE 次数。
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
grep -E '^(userptr_pins|userptr_dma_maps|userptr_private_refs|fault_repaired|private_pte_installs) ' "$D/stats"

# 可选的长测试，使用普通内核和独占 Guest。先存日志，方便搜末尾的 PASS。
/usr/bin/gpgpu-managed-test perf > /tmp/managed-system.log 2>&1
/usr/bin/gpgpu-managed-test migration-perf > /tmp/managed-migration.log 2>&1
tail -n 4 /tmp/managed-system.log
tail -n 4 /tmp/managed-migration.log
```

4A6 镜像也能跑 SYSTEM 功能和 `perf`，可用其原有验收入口。完整的 PRIVATE 门禁会继续跑更早的回归项，诊断内核下则跳过迁移性能组。 [4A6 Guest 验收](../../../gpgpu-accel/scripts/guest阶段4A6验收.sh) · [4B56 Guest 验收](../../../gpgpu-accel/scripts/guest阶段4B56验收.sh)

本次用当前源码重新构建运行了六个宿主机测试、两个后端的普通 smoke、accel 的 `--bench`、真实 fd 耗尽和五种 managed 模式。独立 Guest 日志中核对到 63 条算子计时、108 条 SYSTEM 样本、972 条迁移主矩阵样本和 270 条补充样本。终端重定向到文件后，可以直接按 `OPBENCH`、`4A6_PERF`、`4B56_PERF` 和 `4B56_EXTRA` 开头统计样本。

## 7. 失败时怎么看

| 现象 | 先查什么 |
| --- | --- |
| `gpgpuOpen` 失败 | 确认当前是宿主机还是 Guest，再看 `/dev` 节点、`lspci -nnk` 和 `dmesg`。`TRANSPORT=legacy` 与默认 accel 所打开的设备不同。 |
| 程序文件不存在 | 阶段 2 的 smoke 放在 `/`，3E/3F smoke 和 4A/4B managed 放在 `/usr/bin/`。先用 `ls -l` 查镜像里部署的版本。 |
| ReLU 报尾部越界写，或并发报参数与 D2H 收尾失败 | 先区分 GPU 算子结果与 UMD 数据交付。尾部错误看哨兵和 grid/block，参数错误看绑定槽和快照，下载错误看 fence 成功后有没有执行 `finish_job()` 的 CPU 写回。 |
| `Wait` 输出 `TIMEOUT` | 先确认是调用预算用完还是设备的错误 fence。对照 completion 单测，看 fd 是否保留、任务是否已经收尾。Guest 可查 `stats`、中断和 `dmesg`。 |
| `managed line …: f` 或找不到 `stats` | `stat()` 打不开固定 BDF 的 debugfs 路径。先挂载 debugfs，检查 PCI 枚举、模块绑定及 `/sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats`。 |
| PRIVATE 没有驻留或没增加 PTE | 先对照 REPLAY、MAINTENANCE、ACCESS 开关、所用内核、模块参数及迁移配额，再看模式是显式预取还是按需 fault。在 `private` 功能模式中还要给迁移冷却留时间。 |

最值得亲手对照的一组是 `values-test`、`launch-cache-test` 和 accel smoke 的 `run_concurrent()`。前两项让你看到参数页怎么构造、什么时候能复用，后一项让你在 QEMU 里确认两次真实计算写对各自的输出。 [参数和缓存设计](09-GPGPU-UMD架构与函数调用详解.md#5-launchkernellaunchvalues-和参数页缓存) · [现行 API 与 ioctl 查表](20-当前GPGPU-从应用需求到UMD与accel-KMD实现.md)

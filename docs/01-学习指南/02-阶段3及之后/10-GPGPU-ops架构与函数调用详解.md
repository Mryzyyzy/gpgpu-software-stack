# GPGPU ops 架构与函数调用详解

`gpgpu-ops/` 是 **Buildroot guest 用户态的算子库**。它把一个「做向量加法」「算量化矩阵」「跑 attention」的请求，变成登记过的计算包、参数槽和待提交的 BO。它也提供 CPU 上的权重量化、分块计划和小型算子组合。实际设备计算发生在 QEMU 的 RV32 解释器或数值快路径中。

本文以软件栈 `872d241` 为阅读基准。第一次可以先读[第 3 节](#3-跟一次算子调用走完整条链)和[第 6 节](#6-把一次量化矩阵乘法拆开)。前者解释一次提交，后者解释多次提交怎样拼成一个大算子。对侧内核流程见 [GPGPU accel 架构与函数调用详解](08-GPGPU-accel架构与函数调用详解.md)。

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
    App["Guest 应用或 gpgpu-llm<br/>向量、矩阵或 attention"] --> Prep
    Build["离线构建<br/>C / 汇编 → 登记的 RV32 正文"] -->|计算包正文和 ABI| Enqueue
    subgraph Ops["Guest 用户态 · gpgpu-ops"]
        Prep["检查 shape / stride / 别名<br/>按需量化、打包或分块"]
        Prep --> Enqueue["gpgpuOperatorEnqueue<br/>选计算包，填 BO 与标量"]
        Finish["gpgpuOperatorFinish<br/>等完成后交付输出 BO"]
    end
    Enqueue -->|计算包与参数| UMD["UMD 准备 GPUVA 与参数快照"]
    UMD -->|SUBMIT| KMD["Guest 内核 · accel 调度"]
    KMD -->|ring + doorbell| Dev["宿主 QEMU GPGPU<br/>RV32 解释或 fast 执行"]
    Dev -->|写结果并通知完成| KMD
    KMD -->|通过 UMD 等 fence| Finish
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Prep,Enqueue,Finish focus
```

读向量加法时，先沿单次 `Enqueue → SUBMIT → Finish` 追踪。读大矩阵时，回到分块节点看一次上层调用如何拆成多个设备任务。

## 目录

- [1. 总体设计与文件地图](#1-总体设计与文件地图)
- [2. 计算包、参数与数据布局](#2-计算包参数与数据布局)
- [3. 跟一次算子调用走完整条链](#3-跟一次算子调用走完整条链)
- [4. QEMU 怎样真正执行算子](#4-qemu-怎样真正执行算子)
- [5. 权重量化与打包](#5-权重量化与打包)
- [6. 把一次量化矩阵乘法拆开](#6-把一次量化矩阵乘法拆开)
- [7. MLP、attention 和词表归约](#7-mlpattention-和词表归约)
- [8. 构建与调试验证](#8-构建与调试验证)
- [9. 推荐的源码阅读顺序](#9-推荐的源码阅读顺序)

## 1. 总体设计与文件地图

~~~text
离线构建
  kernels/ 的 C / 汇编 → RV32 正文和登记表 → 公共头中的机器码数组
                                                    │
Buildroot 用户态                                     ▼
  应用 / gpgpu-llm → gpgpu-ops → 生成计算包、选参数和 BO
        └── 可选 CPU 准备工作：量化权重、打包 tile、规划激活内存
                       │ gpgpu-runtime：BO / GPUVA / 参数快照 / fence
                       ▼
Buildroot 内核
  gpgpu-accel → ioctl → scheduler → descriptor ring → BAR4 doorbell
                       │
WSL 宿主 QEMU           ▼
  GPUVM 读包和参数 → 验证登记字节 → builtin 或 fast 按步执行 → 写输出 BO
                       │ 完成序号 / IRQ / fence
                       ▼
  应用 Wait，按需要提交下一算子或把结果 D2H 读回
~~~

有三个地方都出现「算子」。`operators.c` 是 **guest 里的提交封装**。`kernels/operators-v1.c` 和 `kernels/stream-v1.c` 是 **将被交叉编译成 RV32 的设备程序**。QEMU 的 `gpgpu_operators.c`、`gpgpu_stream.c` 是 **模拟设备中的数值状态机**。它们使用同一个包和参数合同，可以走不同的执行实现。

| 文件 | 负责什么 | 先看哪一个入口 |
| --- | --- | --- |
| [`include/gpgpu_ops.h`](../../../gpgpu-ops/include/gpgpu_ops.h)、[`contract.c`](../../../gpgpu-ops/contract.c) | tensor 元数据的形状、stride、字节跨度和别名校验 | `gpgpuTensorSpan()`、`gpgpuTensorDisjoint()` |
| [`include/gpgpu_operator.h`](../../../gpgpu-ops/include/gpgpu_operator.h)、[`operators.c`](../../../gpgpu-ops/operators.c) | 公开参数类型、BO 范围验证、算子 session 和提交 | `validate()`、`gpgpuOperatorOpen()`、`gpgpuOperatorEnqueue()` |
| [`include/gpgpu_stream.h`](../../../gpgpu-ops/include/gpgpu_stream.h) | 量化、分块、session、MLP/attention 的公开接口 | `gpgpu_tile_plan`、`gpgpu_stream_options`、`gpgpu_stream_stats` |
| [`quantize.c`](../../../gpgpu-ops/quantize.c) | CPU 上计算权重尺寸、编码/解码、逐行分组量化 | `gpgpuWeightLayout()`、`gpgpuQuantizeRows()` |
| [`stream.c`](../../../gpgpu-ops/stream.c) | 大矩阵拆 tile、调度 QMAT、规划激活空间 | `gpgpuPlanTiles()`、`gpgpuMatmulHost()`、`gpgpuPlanActivations()` |
| [`chains.c`](../../../gpgpu-ops/chains.c) | 组装小型 MLP 和 attention，保留两种实现作对照 | `gpgpuMlpHost()`、`gpgpuAttentionHost()` |
| [`kernels/`](../../../gpgpu-ops/kernels/) | RV32 的入口、数学近似、矩阵与算子正文 | `operator-entry.S`、`operator_main()`、`math-v1.h` |
| [`include/compute/`](../../../include/compute/) | 包头、参数 schema、机器码数组，两侧共享的字节合同 | `gpgpu_kernel_package()`、`gpgpu_operator_layout()`、`gpgpu_stream_layout()` |
| [`config/`](../../../gpgpu-ops/config/) | 冻结的工具链、包登记、测试和测量字段 | `kernel-registry-v1.json`、`rv32-toolchain-v1.json` |
| [`tests/`](../../../gpgpu-ops/tests/)、[`scripts/`](../../../gpgpu-ops/scripts/) | 构建机器码、独立参考、设备直测、完整 guest 验收 | `build_stream.py`、`device_stream.py`、`guest-stream.c` |

`libgpgpu_ops.a` 由 `operators.o`、`contract.o`、`quantize.o`、`stream.o`、`chains.o` 归档。应用还要链接 accel runtime、`pthread` 和 `libm`。静态库里提供的是应用调用的 C 函数，RV32 正文已经以数组形式参与打包，不会在应用调用时运行交叉编译器。 [构建规则](../../../gpgpu-ops/Makefile)

## 2. 计算包、参数与数据布局

### 2.1 一个计算包有什么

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
    Source["登记的 RV32 正文"] --> Code["code BO<br/>64 B 包头 + RV32 正文"]
    Params["应用绑定和标量"] --> Args["独立 64 B 参数块<br/>UMD 为选中槽填 GPUVA"]
    Code -->|取指和核对包身份| Dev["QEMU 设备<br/>按算子 schema 解释参数"]
    Args -->|参数 GPUVA| Dev
    Dev -->|经 GPUVA 访问| Data["输入、权重和输出 BO"]
```

~~~text
写入 code BO 的计算包
├── 前 64 B 头部
│   ├── offset 0：RV32 jal 跳到正文 offset 64
│   ├── offset 4：GGPK magic
│   ├── 版本、头长、包长、算子 ID、schema ID
│   └── flags/reserved
└── offset 64 起：登记过的 RV32 指令和只读常量

另一块 64 B 参数区
└── 8 个小端 u64 槽，按 schema 装 GPUVA / 标量 / 保留零
~~~

包头与执行参数分开，使同一份 code BO 能被反复提交，每次换一份参数。包长由可信登记表按 ID 计算，最大 4096 B。设备检查整个包的实际字节。仓库里记录的 SHA-256 主要供生成脚本和验证用，设备侧的 `gpgpu_kernel_validate()` 是重建预期包后逐字节比较。只改 ID 或 schema，无法把任意机器码当成登记算子。

| ID | 内容 | 阅读线索 |
| --- | --- | --- |
| 1 | DEMO ADD1，最早的 84 B 整数小包 | 包协议的最小例子，由测试直接提交，普通 Operator session 从 2 开始 |
| 2、3、13 | FP32 GEMM、GEMV、向量加 | 矩阵的 B 是 `[K,N]`。ID3 约定 `N=1` |
| 4–12 | RMSNorm、RoPE、Softmax、QK、PV、MLP、Embedding、LM head、Argmax | 固定 schema 的 FP32 算子 |
| 14–19 | QMAT、ONLINE、Gate、SiLU、Multiply、Argmax Merge | 低精度、分块、在线归约和词表归约 |

GPU 设备 ABI、Linux accel UAPI 和 kernel ABI 描述三处边界。这里的 kernel ABI `1.0` 描述的是**这个包和参数**。`gpgpuOperatorOpen()` 用 `gpgpuGetComputeInfo()` 查 kernel ABI、支持 mask、后端和包长等能力。mask 的 bit 对应 `id - 1`。当前普通 Operator session 要求该算子有 builtin 登记，真正使用哪条设备后端由 QEMU 决定。 [包编码与校验](../../../include/compute/gpgpu_kernel_abi.h#L126) · [登记表](../../../gpgpu-ops/config/kernel-registry-v1.json) · [计算包协议](../../02-接口协议/08-gpgpu-kernel-abi-v1.md)

### 2.2 应用传 BO 和偏移，runtime 才填 GPUVA

`gpgpu_operator_params` 是本机 C 结构，含 `scalar[7]`、`binding[7]` 和保留 `flags`。比如向量加 ID13，slot 0、1、2 用 `{buffer, offset}` 描述 A、B、C，`scalar[3]` 是元素数，地址槽对应的 scalar 保持 0。ops 用 schema 算出每段需要几字节，再让 runtime 检查 BO 所属 device、逻辑范围和底层重叠。

两个 storage view 即使 GPUVA 不同，仍可能借用同一个 GEM handle。范围校验用 `storage_offset + argument_offset` 识别这类别名。输入之间允许只读重叠，只要涉及写入就检查冲突。设备也检查参数和 GPUVA 权限。它根据 GPUVA 做地址区间校验，真实读写仍经 GPUVM。

slot 7 由库代管。ID 4–12、14–19 分配一个 8 KiB 栈 BO，把 BO 内偏移 4096 交给 runtime 作为栈顶，栈向下生长使用前 4 KiB。这样栈顶本身也在 BO 里面。RV32 的 `operator-entry.S` 用 `lw sp, 56(a0)` 取它，调用 `operator_main()`，最后用 `ebreak` 结束。ID 2、3、13 的 slot 7 保持 0。 [用户参数类型](../../../gpgpu-ops/include/gpgpu_operator.h) · [运行时别名检查](../../../gpgpu-runtime/gpgpu_runtime.c#L1026) · [RV32 入口](../../../gpgpu-ops/kernels/operator-entry.S)

### 2.3 tensor 描述与算子 schema 各自检查什么

`gpgpuTensorSpan()` 独立检查 rank、shape、字节 stride、offset 和 storage 容量。普通 dtype 支持连续布局或特定的二维转置布局，packed INT4/E2M1 用专门的一维规则。`gpgpuTensorDisjoint()` 在调用方已经确认是同一存储对象时，比较两段字节区间。算子 session 的 `validate()` 直接查该算子的固定 schema 与实际 BO 范围。tensor 描述允许的 layout 也需要满足具体算子的布局要求。 [tensor 边界实现](../../../gpgpu-ops/contract.c#L4)

## 3. 跟一次算子调用走完整条链

### 3.1 从同步接口看 session 的生命周期

~~~text
gpgpuOperatorRun(device, id, params)
├── validate() · 在分配前拦住错误 shape/BO/别名
├── gpgpuOperatorOpen()
│   ├── gpgpuGetComputeInfo() → accel COMPUTE_INFO ioctl
│   ├── gpgpu_kernel_package() · 按 ID 生成包
│   ├── gpgpuMalloc() · code、parameters 和可选 stack
│   └── upload() → gpgpuMemcpyH2D() → gpgpuWait() · 上传代码
├── gpgpuOperatorEnqueue()
│   ├── validate() · 通用 session 提交也独立验证
│   │   ├── 按 ID 选 math/operator/stream schema
│   │   └── gpgpuCheckBufferRange() / gpgpuCheckBufferDisjoint()
│   ├── 准备 64 B 参数及地址槽绑定，grid/block 六维均为 1
│   ├── 默认 → upload(parameters) → gpgpuLaunchKernel()
│   ├── direct args → gpgpuLaunchValues()
│   └── 保存本次 job，标记 pending
└── gpgpuOperatorClose()
    ├── gpgpuOperatorFinish() → gpgpuWait(原 job) · 取终态
    └── gpgpuFree() → 归还栈、参数、代码 → free(session)
~~~

同步 Run 适合读最短闭环，代价是每次重新开 session、分配并上传包。循环调用时可以一次 `Open()`，反复 `Enqueue() → Finish()`，最后 `Close()`，从而复用这三个内部对象。每个 session 只允许一个在途 job，pending 时再次提交或切换参数策略会返回 BUSY。外部输入/输出 BO 由调用方管理，从提交一直保活到终态。提交失败与关闭失败同时发生时，Run 保留提交那次的错误。 [共同验证](../../../gpgpu-ops/operators.c#L15) · [Open](../../../gpgpu-ops/operators.c#L72) · [Enqueue](../../../gpgpu-ops/operators.c#L106) · [Run](../../../gpgpu-ops/operators.c#L165)

### 3.2 两种参数准备如何汇合

~~~text
默认 args BO
└── ops 上传本次标量 → 等 H2D
    └── gpgpuLaunchKernel()
        ├── 给 job 准备独占 SYSTEM 参数区
        ├── COPY 原 args BO 的最新 64 B，等该 COPY 完成
        └── CPU_PREP → 写地址槽 → CPU_FINI

显式 direct args
└── ops 直接传 CPU values[8]
    └── gpgpuLaunchValues()
        ├── 取本 job 独占的参数区，可从 runtime 缓存获取
        └── CPU_PREP → 写所有槽 → CPU_FINI

两条都进入 launch_submit_locked()
├── DRM_IOCTL_GPGPU_SUBMIT → KMD gpgpu_submit_ioctl()
├── 导出 sync_file，形成 runtime job
└── Finish 时等待原 fence，再清理本 job 的临时参数区
~~~

默认路径允许原 args BO 里的标量由前序 GPU 操作写入，所以 runtime 对最新内容做一次独占快照。ops 自己生成的标量已在 CPU 手里，可以显式选择 direct args，省掉参数 H2D 和那次额外的 GPU COPY。这个选项保留相同的包、地址重定位和任务同步。它与 QEMU 的 builtin/fast 开关解决的是不同问题。 **Enqueue 返回表示计算已提交**，这之前的参数或上传准备仍可能同步等待。 [args BO 路径](../../../gpgpu-runtime/gpgpu_runtime.c#L506) · [direct args 路径](../../../gpgpu-runtime/gpgpu_runtime.c#L548) · [内核 SUBMIT](../../../gpgpu-accel/gpgpu_sched.c#L1386)

## 4. QEMU 怎样真正执行算子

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
    Submit["执行 COMPUTE<br/>取代码与参数 GPUVA"] --> Mode{"执行策略与登记资格"}
    Mode -->|builtin / 合法回退| RV["RV32 解释器执行 kernel"]
    Mode -->|fast 且匹配登记包| Fast["进入对应的 fast 数值状态机"]
    Mode -->|包或参数校验失败| Error["按设备错误结束任务"]
    RV --> Finish["经 GPUVM 访问数据<br/>执行到终态"]
    Fast --> Finish
```

~~~text
KMD gpgpu_run_job() → 写 BAR4
    ⋮ QEMU 设备回调和 bottom half
gpgpu_queue_bh() → gpgpu_queue_execute_compute()
└── GPUVA + replay 模式 → gpgpu_replay_begin()
    ⋮ 后续轮次 gpgpu_replay_run()
    ├── builtin 的 step → gpgpu_core_step()
    │   ├── gpgpu_core_contract() · 分阶段验证包/参数
    │   └── gpgpu_core_step_warp() · 解释执行 RV32 正文
    └── fast_step() → fast_run()
        ├── gpgpu_core_contract() · 同样先验包和参数
        ├── 矩阵/向量 ID 2、3、13 → fast_run() 内部标量状态机
        ├── ID 4–12 → gpgpu_operator_step()
        ├── ID 14–19 → gpgpu_stream_step()
        └── 其他合法程序 → builtin 执行
    ⋮ 完成、让出或暂停等待补页
设备更新完成边界 → IRQ / poll → KMD signal fence → runtime Wait
~~~

设备通过 GPUVM 分段读取包和参数。发现正式入口和 magic 后校验包头、登记正文、权限、args schema 及单线程启动条件。每个任务的执行对象记住已读包及参数的游标。补页后继续读未完成的部分，已接受的字节保留。fast 同样检查包的执行权限，并通过设备的 GPUVM API 读写数据。

**builtin** 执行交叉编译出来的 RV32，浮点指令按解释器规则运行。**fast** 对登记的 ID 执行 QEMU 里的有界数值状态机，常规算术用 SoftFloat，省去逐条 RV32 解码和解释的开销。一个设备 step 有工作量和访存量预算，大任务由多轮推进。例如标量快路径在 A、B 都读到以后才推进 K，输出页缺失时保留累加值，下一次只重试写 C。在 replay 能力开启的情况下，短暂缺页由原任务继续，无法恢复的错误才走失败终态。

`compute-native-rne=on` 是 fast 内部的可选 QMAT 分支。它会检查格式、缓存标志以及 INT4 的对齐/整组条件，命中时按最多四列做小批算术，仍按各列原有 K 顺序累加。宿主的 RNE 和浮点环境符合条件时才使用向量运算，遇到特殊输入或中间结果则逐路用 SoftFloat。该选项不改包格式，开启也不代表所有运算都会走 native。在 QEMU 里用宿主 SIMD 模拟设备算术，统计应解读为模拟器行为。 [包快照](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c#L978) · [replay 调度](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_replay.c#L188) · [fast 后端](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_fast.c#L37) · [native QMAT](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream.c#L105)

## 5. 权重量化与打包

~~~text
CPU 上已有 N×K FP32 权重
└── gpgpuQuantizeRows()
    ├── gpgpuWeightLayout() · 算一行字节数和全部 scale 字节数
    ├── 检查容量、区间重叠、有限值和 FE_TONEAREST
    ├── 每个输出行沿 K 每 32 个算一组 scale
    └── gpgpuEncodeOne()
        ├── BF16：保留高位并按 nearest-even 舍入
        ├── FP8/FP4：正值编码单调，二分相邻值，tie 取偶
        └── INT4：对称 [-7,7]，两个 4 位值打成一个字节

设备 QMAT 取打包权重 → 解码 → 乘 scale → 与 FP32 A 相乘并累加
~~~

QMAT 的权重是 output-major `W[N,K]`。每个输出列 `n` 对应权重的第 `n` 行，计算时连续读该行的 K 元素。旧 FP32 GEMM ID2 则读普通 `B[K,N]`，传给两个接口前要确认布局。

| 格式 | 一个输出行的权重 | 同行的 scale |
| --- | ---: | ---: |
| FP32 / BF16 | `4*K` / `2*K` 字节 | 无 |
| E4M3 / E5M2 | `K` 字节 | `4*ceil(K/32)` 字节 |
| E2M1 / INT4 | `ceil(K/2)` 字节 | `4*ceil(K/32)` 字节 |

FP8/FP4/INT4 每组用最大绝对值除以该格式的有限上界得到 scale，零组用 1。INT4 最低码 `-8` 保留，低 nibble 放偶数序号。每一行独立补齐，例如 `K=259` 的一行 INT4 有 130 B 权重和 36 B scale。最后一个字节的高 nibble 留零。量化发生在 CPU，FP32 累加发生在设备。设备按需解码，整个权重不会先展开成一个完整 FP32 副本。 [权重布局](../../../gpgpu-ops/quantize.c#L25) · [单值编码](../../../gpgpu-ops/quantize.c#L77) · [整行量化](../../../gpgpu-ops/quantize.c#L131) · [低精度合同](../../02-接口协议/10-gpgpu-stream-v1.md)

## 6. 把一次量化矩阵乘法拆开

### 6.1 先确定花得起多少显存

`gpgpuPlanTiles()` 不打开设备，输入是容量、形状、格式和策略。它检查显存容量、file 配额、单 BO 上限、SYSTEM staging 预算，以及可选的用户预算。工作空间按实际 BO 的 4 KiB 粒度计入 A、W、scale、共享输出 C、各 session 的 code/args/stack，并为设备和 staging 各留出 1 MiB 余量。放不下时按 N → M → K 的顺序缩小 tile，最后可能返回 NO_MEMORY。

默认候选 M 不超过 4。单行 GEMV 的 N 不超过 32，多行矩阵的 N 不超过 8。K 初始候选在 FP32 为 1024，其余格式为 128，再按实际长度和预算收缩。正常的 K 切块边界对齐到 32 元素，最后一块继续使用真实 K。这保持了原行里的 scale 分组和 nibble 打包边界。 [规划函数](../../../gpgpu-ops/stream.c#L33) · [规划单测](../../../gpgpu-ops/tests/stream-plan-test.c)

### 6.2 分块调度者怎样喂数据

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
    A["确定输出块 C 的范围"] --> Init["准备累加块"]
    Init --> Tile["沿 K 取一个切片<br/>准备 X、打包权重和 scale"]
    Tile --> Calc["提交本块 QMAT<br/>首片初始化，后续片继续累加"]
    Calc --> More{"该输出块还有 K 切片吗"}
    More -->|有| Tile
    More -->|已累加完| Save["取回或继续使用这一块 C"]
    Save -->|继续下一块输出| A
```

~~~text
gpgpuMatmulHost(A, packed W, scales, C, M, N, K, options)
├── 核对输入/输出大小与不重叠 → gpgpuGetMemoryLimits()
├── gpgpuPlanTiles() → 得到 tile M/N/K 与 slot 数
├── 分配一个输出 tile BO，每个 slot 分配 A/W/scale/host 缓冲及 QMAT session
├── 每个输出 tile (m0, n0)
│   ├── 沿 K 顺序遍历 k0
│   │   ├── 选 slot = seq % buffers → gpgpuOperatorFinish() 等旧消费者
│   │   ├── 打包 A 子矩阵、W 的原始编码切片和对应 scale
│   │   ├── H2D 上传各输入并等待
│   │   └── gpgpuOperatorEnqueue(QMAT)
│   │       ├── 第一个 K tile：C 从 0 累加
│   │       └── 后续 K tile：带 ACCUMULATE，读取上个 tile 累加的 C
│   ├── 等所有 slot 完成 → D2H 下载 C tile
│   └── 将 tile 每行写回完整 host C 对应区间
└── 先 Close/Finish session，再释放其 BO 与 host 缓冲
~~~

以 INT4、`M=7,N=9,K=259` 为例，预算足够时初始 tile 为 `4×8×128`。输出分成 2×2 片，每片沿 K 解成 `128 + 128 + 3`，共 12 次 QMAT。最后 K=3 的短片对每个输出行只复制两个权重字节和一个 scale，由参数告诉设备真实长度。源码通过 `k0/2` 找 INT4 字节起点，通过 `k0/32` 找 scale 起点。这个例子正是 guest 尾块测试的形状。

| QMAT 槽位 | 内容 |
| --- | --- |
| 0、1、2、3 | A、打包 W、可选 scale、C 的 BO 绑定 |
| 4 | `(N << 32) \| M` |
| 5 | `(format << 32) \| K` |
| 6 | `ACCUMULATE`、`CACHE_A`、`CACHE_SCALE` 标志 |
| 7 | 库负责的设备侧栈顶 |

输出 tile 共享一个 C BO，依靠同一 file 有序提交和 BO fence 保证 K 片间的读改写顺序。单缓冲做基线，双缓冲准备两套输入 slot 和 session，有机会让 CPU 打包和前个 job 的设备执行重叠。这里仍是单设备引擎，代码也会等待输入上传、参数准备和旧 slot。要判断是否更快需实测。

**cache 标志在这里指设备执行对象里的数值缓存。** `CACHE_A` 允许多个输出列复用先读到的 A，`CACHE_SCALE` 允许组内复用 scale。这些是已接受的值。新的 GPUVA 读写仍通过 GPUVM，不能把它和 CPU cache 同步、GPU 页表/TLB 缓存混为一谈。 [分块调度](../../../gpgpu-ops/stream.c#L77) · [QMAT schema](../../../include/compute/gpgpu_stream_abi.h#L36) · [设备 QMAT](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream.c#L254) · [尾块用例](../../../gpgpu-ops/tests/guest-stream.c#L182)

## 7. MLP、attention 和词表归约

### 7.1 MLP 用一块 arena 放多个激活

~~~text
gpgpuMlpHost()
├── gpgpuPlanActivations() · 按每个临时值的生存期决定 arena offset
├── 上传 X 和三个权重矩阵
├── QMAT(X, Wgate) → G
├── QMAT(X, Wup) → U
├── 门控结果 S
│   ├── 融合：GATE(G,U) → SiLU(G) × U
│   └── 对照：SILU(G) → 临时值 → MULTIPLY(临时值,U)
├── QMAT(S, Wdown) → Y
└── D2H(Y)
~~~

`gpgpuPlanActivations()` 是按起始步稳定排序的 first-fit。每段按 64 B 对齐，给新段尝试最小可行 offset，遇到当前仍活跃的段就跳到其末尾。它使用闭区间 `[begin,end]`，同一步读取和写入的两个激活不能覆盖。比如 G 在门控完成后结束，后续的 Y 可以复用它曾占的空间。失败时不发布半套 offsets。这个规划器有 32 项上限，适合短算子链。

融合模式少一笔 dispatch 和一份独立 SiLU 中间量，复用模式帮助缩小 arena。这两个开关分别解决执行和存储。仓库另有 ID9 的完整 FP32 MLP 包。`gpgpuMlpHost()` 为比较融合/复用，选择 `QMAT + GATE` 或 `QMAT + SILU + MULTIPLY` 的组合，并使用有界小形状。 [组合实现](../../../gpgpu-ops/chains.c#L29) · [生存期规划](../../../gpgpu-ops/stream.c#L216)

### 7.2 Online attention 省去完整 score 矩阵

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
    Q["一个 query"] --> Block["逐个读可见 K / V<br/>计算当前分数"]
    State["运行状态<br/>最大值 m、指数和 l、累积 acc"] --> Update["按新最大值缩放<br/>并合并当前项"]
    Block --> Update
    Update -->|仍有 key| State
    Update -->|该行结束| Out["输出 attention<br/>加权 V ÷ 指数和"]
```

~~~text
gpgpuAttentionHost()
├── online=0：上传 Q/K/V → QK → Softmax → PV → 下载输出
│   └── 为 score 和概率矩阵分配 BO
└── online=1：开 ONLINE session
    ├── 每个 KV head 准备 K/V，并在其 query heads 间复用上传
    ├── 每个 query/head 上传 Q → Enqueue(ONLINE) → Finish()
    │   └── QEMU online() · 在线维护当前一行的 m、l、acc[D]
    └── 每行下载 O，按原布局写回
~~~

只看一个 query。令 `m` 是目前最大分数，`l` 是按该最大值归一化后的指数和，`acc` 是相同权重下的 V 向量累积。新分数为 `s`，则先算 `m_new=max(m,s)`，旧状态乘 `exp(m-m_new)`，新项乘 `exp(s-m_new)`。更新 `l` 和 `acc` 后，最终输出 `acc/l`。首项将旧权重视为 0，整行屏蔽则写零。这样不需要存下所有 `Hq×Tq×Tk` 的分数或概率。

状态机在算完当前 score 后先更新一次 `m/l`，再逐维读 V 更新 `acc`。如果 V 中途缺页，仍处在读 V 的阶段，只继续未完成的维度，避免重复更新分母。CPU 侧逐 query 提交更省显存，也可能比小形状全 score 基线多很多提交和传输。 [链路实现](../../../gpgpu-ops/chains.c#L145) · [设备状态机](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream.c#L336) · [在线数值合同](../../02-接口协议/10-gpgpu-stream-v1.md)

### 7.3 词表太大时，先分段找候选

ID12 在每个词表分段内找局部 argmax。ID19 收到完整 logits、每段的局部候选 ID 和分段信息，从 GPU 上还原全局 ID，比较候选分数，平局取更小的全局 ID。这样完整 Qwen 的最后决策可以在设备上完成，后续只读回一项 token ID。分词、模型权重加载、KV cache 与跨层执行的控制流由 `gpgpu-llm` 和 `gpgpu-chat` 负责。 [设备归约](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream.c#L423) · [模型调用](../../../gpgpu-llm/llm.c#L461)

## 8. 构建与调试验证

### 8.1 先知道每项测试证明什么

| 层级 | 入口 | 能验证什么 |
| --- | --- | --- |
| 宿主 | `make check` | 校验器、量化、tile/activation 计划、别名、RV32 编译、登记字节与 QEMU 公共头的一致性 |
| 设备 QTest | `make check-device` | 直接操作 QEMU 设备，比较 CPU 参考、builtin 与 fast，验证权限、缺页续算、预算和候选归约 |
| Buildroot guest | `gpgpu-operators-test`、`gpgpu-stream-test` | 实际 ioctl、BO、COPY、fence 和数值结果，以及 guest 内资源收尾 |

RV32 构建脚本按已登记工具链逐个编译，检查反汇编指令、无重定位、静态栈上界和包哈希，最终比对生成的公共机器码数组。数学近似也有独立参考。`math-v1.h` 用范围约简和固定阶 Horner 计算 exp，编译关闭浮点 contraction。对照数值要看该算子的误差/特殊值合同。 [工具链冻结](../../../gpgpu-ops/config/rv32-toolchain-v1.json) · [构建脚本](../../../gpgpu-ops/tests/build_stream.py) · [数学实现](../../../gpgpu-ops/kernels/math-v1.h)

```bash
# WSL：进入软件栈，先检查格式并生成供设备测试使用的 RV32 产物。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
make -C gpgpu-ops check
# QTest 直接启动已构建的 QEMU，验证设备数值和恢复。
make -C gpgpu-ops check-device

# 用已有 5A56 镜像跑 guest 验收，日志放在新的临时目录。
# 若需从源码更新该阶段的构建产物，先看本库 README 的 5A56 部署说明。
python3 gpgpu-ops/tests/emit_stream_vectors.py
LOG_DIR=$(mktemp -d /tmp/gpgpu-ops-study.XXXXXX)
python3 gpgpu-ops/scripts/运行阶段5A56验收.py --backend fast --log "$LOG_DIR/fast.log"
# 观察用例结果和是否命中快路径。
grep -E '5A56_(GUEST|BACKEND|TILE_TAIL|COUNTS)' "$LOG_DIR/fast.log"
```

### 8.2 手工进 guest 看绑定、算子结果和后端

以下用现有 5A56 镜像副本手工启动。它已经包含测试程序和对应的模块依赖。QEMU 的 `experimental-kernel-abi=on` 开启正式包能力，`compute-backend=fast` 选择快路径。想跑 builtin 对照时可改成 `compute-backend=builtin`，测试程序分别打印后端 2 或 1。 [已有镜像与部署](../../../gpgpu-ops/README.md)

```bash
# WSL：基础镜像停用时复制一份，guest 写入落在临时盘。
WS=/home/yzy/work/gpgpu
LAB=$(mktemp -d /tmp/gpgpu-ops-guest.XXXXXX)
cp "$WS/gpgpu-software-stack/gpgpu-accel/build/5a56/rootfs.ext2" "$LAB/rootfs.ext2"

# 启动 4B 普通内核和带计算包能力的 64 MiB 模拟设备。
"$WS/qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64" \
  -M q35,hpet=off -global q35-pcihost.pci-hole64-size=64G \
  -m 2G -smp 2 -nographic -monitor none -nic none -no-reboot \
  -kernel "$WS/linux-7.2/build-gpgpu-4b0/arch/x86/boot/bzImage" \
  -append 'console=ttyS0 root=/dev/vda rw nokaslr' \
  -drive "file=$LAB/rootfs.ext2,format=raw,if=none,id=rootfs" \
  -device virtio-blk-pci,drive=rootfs \
  -device gpgpu,addr=04.0,vram_size=64M,experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on,experimental-kernel-abi=on,compute-backend=fast
```

在 `buildroot login:` 输入 `root` 后执行。

```sh
# Guest：加载 DRM helper 与算子镜像内的 accel 驱动。
modprobe gpu-sched sched_policy=0
modprobe drm_exec
modprobe drm_gpuvm
insmod /gpgpu_accel.ko

# 核对 PCI 设备、实际绑定、字符设备和中断。
lspci -nnk -s 00:04.0
ls -l /dev/accel/
grep gpgpu /proc/interrupts

# guest 调试文件系统只在没有挂载时挂一次。
grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts ||
    mount -t debugfs none /sys/kernel/debug
D=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
# 先跑 FP32 算子，再跑低精度、分块和组合算子。
/gpgpu-operators-test
/gpgpu-stream-test
# 查看设备 fast 命中、回退次数，以及 job/页表是否收尾。
grep -E '^(fast_jobs|fallback_jobs|fast_macs|fast_bytes|submitted|finished|errors|jobs|images|pt_bytes) ' "$D/stats"
# 正常退出 guest。
poweroff -f
```

### 8.3 本次验证如何读

我在临时源码副本跑通了 `make check` 和 `make check-device`，又从当前源码重编算子测试、runtime 和 accel 模块，用现有 QEMU 和 4B 普通内核在 64 MiB fast guest 中验收。该次 guest 通过 14 个 FP32 数值用例及 3 组额外行为检查、30 个 stream 数据用例、72 条 benchmark 用例和 2 个尾块用例。收尾观察到 `fast_jobs=488`、`fallback_jobs=0`，`jobs/images/pt_bytes` 均归零。软件 `submitted` 还包含 COPY、绑定等任务，数值比 `fast_jobs` 大是合理的。

实测小形状 attention 中，online 将峰值 VRAM 从 49,152 B 降为 32,768 B，但将计算提交从 3 次增至 16 次，端到端耗时也更长。这个对照说明 online 的设计收益是避免完整 score 面，实际耗时还取决于调度和搬运。在表中看到 MLP/attention 的 `pack_ns=0` 或 `wait_ns=0`，意思是这两项未细分采样。 [统计定义](../../../gpgpu-ops/include/gpgpu_stream.h) · [基准边界](../../02-接口协议/10-gpgpu-stream-v1.md#5-测量边界)

| 遇到的现象 | 从哪层开始查 |
| --- | --- |
| 能列出 PCI 设备，缺少 `/dev/accel/accel0` | 先在 guest 查 `lspci -nnk` 和 `dmesg`，确认 accel 模块完成 probe |
| 设备节点正常，`gpgpuOperatorOpen()` 失败 | 查 COMPUTE_INFO、QEMU 的 kernel ABI 选项、算子支持 mask 与包长 |
| Enqueue 直接返回 INVALID | 看 `validate()` 的 shape、绑定、逻辑范围和同一 storage 重叠检查 |
| 已提交，Finish 才报错 | 查 fence 终态、KMD 的 `last_gpuva/last_reason`，再到设备测试对照包/权限/周期预算 |
| 运行正确但 fast 计数未增加 | 先看当前 backend，再看是否走登记算子。native RNE 是 fast 内部更窄的分支 |
| 开启分块/融合后有提速预期 | 分别看 `dispatches`、H2D/D2H、峰值、pack/wait/elapsed。把 QEMU 单步和 guest 端到端分开读 |

## 9. 推荐的源码阅读顺序

1. **先读一笔最小算子。** 从 [`guest-operators.c` 的 `run_case()`](../../../gpgpu-ops/tests/guest-operators.c#L20) 进入 [`gpgpuOperatorRun()`](../../../gpgpu-ops/operators.c#L165)。弄清楚调用方给的是 BO 引用、标量与偏移，以及哪些资源由 session 持有。
2. **对照相同参数在三层的表示。** 选 QMAT，打开 [`gpgpu_stream_layout()`](../../../include/compute/gpgpu_stream_abi.h#L36)、[`gpgpuOperatorEnqueue()`](../../../gpgpu-ops/operators.c#L106) 与 [`gpgpuLaunchValues()`](../../../gpgpu-runtime/gpgpu_runtime.c#L548)。把一个 slot 从 `binding` 追到参数块里的 GPUVA。
3. **追到设备真正的计算。** 同时看 [`kernels/stream-v1.c`](../../../gpgpu-ops/kernels/stream-v1.c) 和 [QEMU 的 `qmat()`](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream.c#L254)。先读同一个 C 元素如何从旧 C 或 0 开始沿 K 累加，再读故障时哪些游标已经提交。
4. **再放大到完整算子和层。** 把 [`gpgpuMatmulHost()`](../../../gpgpu-ops/stream.c#L77) 的 tile 和 scale 画出来，再看 [`chains.c`](../../../gpgpu-ops/chains.c) 如何组合 MLP 和 attention。最后到 [`gpgpu-llm/llm.c`](../../../gpgpu-llm/llm.c#L93) 看模型怎样长期复用 session。

这套阅读顺序也对应历史演进。5A-1 先确定包的边界，5A-2/3 增加解释器数学与 fast，5A-4 增加固定 FP32 算子，5A-5/6 再解决低精度、有限显存与中间量。5B 追加全词表归约、native QMAT 和参数准备策略，阶段 6 则在完整聊天负载下验证这些后端和调度选择。 [阶段 5 实现记录](../../03-实现与复审/阶段5-算子与模型/README.md) · [阶段 6 性能记录](../../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)

# GPGPU LLM 架构与函数调用详解

[返回学习指南](README.md)

先从 [gpgpuLlmGenerateStep()](../../../gpgpu-llm/llm.c#L628) 跳到 [append_impl()](../../../gpgpu-llm/llm.c#L465)，看一批 token 怎样经过 Embedding、24 层 Decoder、LM Head 和 GPU Argmax。遇到大矩阵就跳到 [projection()](../../../gpgpu-llm/llm.c#L117)，遇到 KV cache 就沿着 `pos` 和 `total` 往下追。掌握这三个位置后，再看资产解析、初始化和测试。

本文按软件栈提交 `872d241` 的源码梳理。主线使用完整 Qwen，tiny 用来练习和验证同一套层执行语义。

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
    Chat["Chat worker 或 Guest 测试"] -->|输入 token ID| Step
    subgraph LLM["Guest 用户态 · gpgpu-llm"]
        Step["gpgpuLlmGenerateStep<br/>prefill 批量 / decode 单步"]
        Weight["GPQ 模型权重<br/>stream 上传 / resident 映射"]
        Step --> Emb["Embedding"]
        Emb --> Decode["24 层循环<br/>Attention + MLP + 残差"]
        Weight -->|供给权重 tile| Decode
        Decode -->|追加本批 K / V| KV["每层常驻 KV cache"]
        KV -->|读取已有前缀| Decode
        Decode --> Head["末位置归一化与 LM Head<br/>logits → GPU Argmax"]
        Head --> Out["返回 next_token<br/>提交模型状态"]
    end
    Decode -->|投影、注意力等算子| Ops["gpgpu-ops → UMD → accel KMD"]
    Head -->|Head 与归约算子| Ops
    Ops <-->|提交与完成| Dev["宿主 QEMU GPGPU"]
    Out -.->|继续生成时可回灌| Chat
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Step,Weight,Emb,Decode,KV,Head,Out focus
```

模型图里的两份长期状态是权重和 KV cache。权重供每次前向使用，KV cache 随成功消费的 token 追加。图中箭头把模型的执行顺序和底层算子的提交路径连在一起。

## 小目录

- [1. 模块定位与文件分工](#1-模块定位与文件分工)
- [2. 前向入口与模型生命周期](#2-前向入口与模型生命周期)
- [3. 一次 forward 的调用树](#3-一次-forward-的调用树)
- [4. Prefill、Decode 与 KV cache](#4-prefilldecode-与-kv-cache)
- [5. 权重资产、投影分块与显存策略](#5-权重资产投影分块与显存策略)
- [6. 显存复用、同步与恢复](#6-显存复用同步与恢复)
- [7. 测试与调试](#7-测试与调试)
- [8. 源码阅读顺序](#8-源码阅读顺序)

## 1. 模块定位与文件分工

| 层 | 数据 | 职责 |
| --- | --- | --- |
| `gpgpu-chat/host/` | 文字、消息历史、token ID | 聊天模板、分词、文字还原、多轮前缀检查，和 guest 通信 |
| `gpgpu-chat/engine.c`、`worker.c` | 输入和输出 token ID | 创建模型、调用单步推理、循环生成，处理 EOS、取消和已消耗的 token 账本 |
| `gpgpu-llm/` | token、权重、激活、KV、logits | 编排 Qwen 的层顺序，管理模型状态和数据的生命周期 |
| `gpgpu-ops/` | 算子 ID、参数、BO 与字节偏移 | 选择算子接口、准备参数并提交 |
| `gpgpu-runtime/` → `gpgpu-accel/` → QEMU | buffer、GPUVA、作业、fence | 提交拷贝与计算，完成地址校验、调度和设备执行 |

LLM 编成 C 静态库 `libgpgpu_llm.a`，由 guest 测试和聊天 worker 使用。GPU 算子沿 runtime、accel 和 QEMU 模拟设备执行。资产整理、整数检查、Embedding 行搬运以及诊断的有限性检查由 guest CPU 负责。Host 的 Python CPU 参考用于独立验证。 [构建入口](../../../gpgpu-llm/Makefile)、[聊天适配层](../../../gpgpu-chat/engine.c)、[算子架构详解](10-GPGPU-ops架构与函数调用详解.md)

| 文件 | 优先看什么 |
| --- | --- |
| [include/gpgpu_llm.h](../../../gpgpu-llm/include/gpgpu_llm.h) | 模型公共类型、tiny API、统计、诊断阶段和回调 |
| [include/gpgpu_qwen.h](../../../gpgpu-llm/include/gpgpu_qwen.h) | 真实资产、精度与驻留选项、CreateArchive / CreateFull / GenerateStep |
| [llm.c](../../../gpgpu-llm/llm.c) | `create_archive()` 初始化，`append_impl()` 编排 forward，`projection()` 做投影，`attention_full()` 串接注意力，`greedy_full()` 选 token |
| [asset.c](../../../gpgpu-llm/asset.c)、[layout.c](../../../gpgpu-llm/layout.c)、[include/gpgpu_tiny_asset.h](../../../gpgpu-llm/include/gpgpu_tiny_asset.h) | tiny 的格式、布局和所有权，重点是 `gpgpuTinyParse()`、`gpgpuLlmLayout()` |
| [qwen_asset.c](../../../gpgpu-llm/qwen_asset.c)、[hash.c](../../../gpgpu-llm/hash.c) | `gpgpuQwenOpen()` 只读 mmap 并检查元数据，`gpgpuQwenVerify()` 通过 SHA-256 和数值检查验证张量 |
| [qwen_storage.c](../../../gpgpu-llm/qwen_storage.c)、[qwen_storage.h](../../../gpgpu-llm/qwen_storage.h) | `gpgpuQwenStoreCreate()` 建立权重块目录，`gpgpuQwenStoreBind()` 返回当前块的 buffer、偏移和 dtype |
| [tools/](../../../gpgpu-llm/tools)、[config/](../../../gpgpu-llm/config) | 生成资产、冻结版本和精度配置、生成 CPU 参考 |
| [tests/](../../../gpgpu-llm/tests)、[scripts/](../../../gpgpu-llm/scripts) | 数值与生命周期测试，以及镜像部署、QEMU 串口驱动、验收检查 |

**token ID** 是词表索引，**logits** 是各候选 token 的原始分数，**greedy** 取分数最高的一项。**BO** 是承载数据的 buffer 对象，算子绑定常写成 `{buffer, offset}`，偏移单位是字节。**KV cache** 保留历史 token 在每层的 Key/Value，**arena** 是多个临时张量共享的 BO。 [模型 API](../../../gpgpu-llm/include/gpgpu_llm.h)、[驱动里的 BO 和 GPUVA](08-GPGPU-accel架构与函数调用详解.md)

## 2. 前向入口与模型生命周期

| 入口 | 模型与规模 | 输出 |
| --- | --- | --- |
| `gpgpuTinyParse()` → `gpgpuLlmCreate()` → `gpgpuLlmAppend()` | 测试用固定随机权重，1/2/4 层，测试配置隐藏宽度 8、词表 17、上下文容量 16 | 末位置的 `next_token`，可选读取本批所有位置的 `[T,Vocab]` logits |
| `gpgpuQwenOpen()` → `gpgpuLlmCreateArchive()` → `gpgpuLlmEvaluate()` | 5B-1/2 常用 Qwen 前 1/2/4 层，保留真实宽度和词表，强制 STREAM，容量不超过 16 | 本批末位置的完整词表 logits |
| `gpgpuQwenOpen()` → `gpgpuLlmCreateFull()` → `gpgpuLlmGenerateStep()` | 完整 24 层，支持 STREAM、RESIDENT 和 AUTO。默认容量为资产上限与 64 的较小值，v2 可配置到资产允许的 256 | 本批末位置的 logits 和 GPU 选出的一个 `next_token` |

完整模型也是 wide 模型，可以用 `Evaluate()` 只取末行 logits。阶段 5 的完整验证使用 Qwen2.5-0.5B Base，阶段 6 对话另有冻结的 Instruct 资产，共用同一执行器。模型主要形状为 batch 1、24 层、隐藏宽度 896、MLP 宽度 4864、14 个 Query 头、2 个 KV 头、每头 64 维、词表 151936。 [tiny 参考](../../../gpgpu-llm/tools/tiny_reference.py#L7)、[执行入口](../../../gpgpu-llm/llm.c#L615)、[完整模型合同](../../02-接口协议/13-gpgpu-qwen-full-v1.md)、[Instruct 配置](../../../gpgpu-llm/config/qwen2.5-0.5b-instruct-v1.json)

### 2.1 完整模型的创建调用树

~~~text
chat_engine_open()
├── file_identity()                          核对整文件 SHA-256
├── gpgpuQwenOpen()                           只读 mmap，校验文件头、目录和元数据
├── gpgpuOpen()                               打开 guest accel 设备
├── gpgpuLlmCreateFull()
│   └── create_archive()
│       ├── gpgpuQwenVerify()                 校验选中的权重张量和 INT4 scale
│       ├── gpgpuGetComputeInfo()             核对 kernel ABI、fast 后端和算子能力
│       ├── gpgpuMalloc() / move()            分配 embedding 临时表，上传小权重
│       ├── gpgpuMalloc()                     每层各一个 K BO 和 V BO
│       ├── gpgpuQwenStoreCreate()            建立大权重的供给策略
│       ├── plan()
│       │   ├── gpgpuPlanActivations()        计算可复用的激活偏移
│       │   └── gpgpuMalloc()                分配一个 arena
│       └── gpgpuMalloc() / gpgpuOperatorOpen()
│                                             token、Argmax 候选和算子 session
├── gpgpuLlmDirectArgs(model, 1)               聊天端显式使用参数优化
└── 分配一行完整 logits 的 CPU 缓冲
~~~

小权重包括 RMSNorm 向量、RoPE cos/sin 表、Q/K/V bias。bias 按上下文容量预先排成多行，方便 forward 直接做逐元素 ADD。tiny 的 `gpgpuLlmCreate()` 通过 `gpgpuLlmLayout()` 核对尺寸和权重数量，再把包括矩阵在内的小模型权重逐项上传。 [聊天创建](../../../gpgpu-chat/engine.c#L32)、[tiny 创建](../../../gpgpu-llm/llm.c#L236)、[真实模型创建](../../../gpgpu-llm/llm.c#L291)

### 2.2 资源由谁持有

| 对象 | 所有权和生命周期 |
| --- | --- |
| `gpgpu_device`、`gpgpu_qwen_archive` | 调用方持有，模型借用。两者应保活到模型销毁返回，底层只读资产保持稳定 |
| tiny 解析资产 | Tiny Create 上传完成后，可由调用方 `gpgpuTinyFree()` |
| 计算 session、权重、KV、arena、token/next、工作区 | 模型持有。先关闭 session，再释放 session 可能引用的存储 |
| store 返回的 tile binding | 借用当前 tile BO 或常驻窗口。当前块的所有消费者完成后才可再次 Bind |
| `tokens`、`logits`、`next_token` | 由调用方管理，一次调用期间保持有效，同一个模型串行访问 |

Create 里的 `goto fail` 走同一个 `gpgpuLlmDestroy()`，因此只创建了一部分的资源也有明确出口。聊天进程在销毁模型之后才关闭 device 和 archive。 [销毁](../../../gpgpu-llm/llm.c#L225)、[tile 生命周期](../../../gpgpu-llm/qwen_storage.h)、[聊天关闭](../../../gpgpu-chat/engine.c#L22)

## 3. 一次 forward 的调用树

设 `T` 为本批新增 token 数量，`pos` 为此前成功消耗的 token 数量，`total = pos + T`。`H`、`F`、`Hq`、`Hkv`、`D` 分别表示隐藏宽度、MLP 宽度、Query 头数、KV 头数和每头维度。

~~~text
gpgpuLlmGenerateStep()                        完整 Qwen
└── append_impl()
    ├── 检查 token、容量和输出缓冲，取 pos / total
    ├── 准备 Embedding 输入
    │   ├── tiny：上传原始 token ID，使用常驻小表
    │   └── Qwen：选出所需权重行，上传临时表和重编号索引
    ├── run(EMBEDDING, 10)                    [T,H] → X0
    ├── 对每一层 l
    │   ├── norm() → RMSNORM(4)               当前 X → N1
    │   ├── projection() × 3                 N1 → Q0、K0、V0
    │   ├── add()                            Q0/K0 加 bias → QB/KB
    │   ├── add()                            V0 + bias → 当前层 V cache 尾部
    │   ├── rope() → ROPE(5)                 QB → QR
    │   ├── rope() → ROPE(5)                 KB → 当前层 K cache 尾部
    │   ├── attention_full()                 循环本批的每个 query
    │   │   ├── run(QK, 7)                   与 K 打分，缩放并应用因果掩码
    │   │   ├── run(SOFTMAX, 6)              沿 key 维归一化
    │   │   └── run(PV, 8)                   加权 V，写入 ATT 的对应行
    │   ├── projection()                     ATT → O
    │   ├── add()                            X + O → R1，第一次残差
    │   ├── norm()                           R1 → N2
    │   ├── projection() × 2                 N2 → GATE、UP
    │   ├── elementwise(GATE, 16)             SiLU(GATE) * UP → ACT
    │   ├── projection()                     ACT → DOWN
    │   └── add() 并交换 X0/X1               R1 + DOWN → 下一层输入
    ├── norm()                               最终归一化
    ├── projection(weight_index=0)           取末行，复用 embedding 权重作 LM Head
    ├── move(D2H) 并逐项 isfinite()          读取并检查该行 logits
    ├── greedy_full()
    │   ├── run(ARGMAX, 12) × 38              每组最多 4096 项，得到组内候选
    │   ├── run(ARGMAX_MERGE, 19)             合并候选，同分选更小的全局 ID
    │   └── move(D2H)                        读回 4 字节 token ID
    └── 发布 valid_tokens、append_calls 和 next
~~~

三种入口都走 `append_impl()`。tiny 与真实少层使用一批 `[Hq,T,total]` 的 QK/Softmax/PV。tiny 的 head 算本批所有位置，随后对末行做一次 ID 12 Argmax。真实少层的 `Evaluate()` 只返回末行 logits。 [主循环](../../../gpgpu-llm/llm.c#L465)、[逐 query 注意力](../../../gpgpu-llm/llm.c#L422)、[分组 Argmax](../../../gpgpu-llm/llm.c#L451)

| 在某一层看到的符号 | 完整 Qwen 的形状 | 含义 |
| --- | --- | --- |
| `X0/X1`、`N1`、`R1`、`N2` | `[T,896]` | 当前/下一层输入、两次 norm 输出、第一次残差 |
| `QB`、`QR` | `[T,14,64]`，连续存储为 `[T,896]` | 加过 bias 的 Q、再应用 RoPE 的 Q |
| `KB`、`V0` | `[T,2,64]`，连续存储为 `[T,128]` | 加过 bias 的 K 和投影得到的 V。之后分别经过 RoPE 和加 bias 进入 KV |
| `SCORE`、`PROB` | 逐 query 时为 `[14,1,keys]` | 前者是 `Q·K / sqrt(D)`，后者沿 key 做 softmax 得到概率 |
| `ATT`、`O` | `[T,896]` | 先把 V 按概率加权，再过输出投影 |
| `G`、`U`、`ACT` | `[T,4864]` | 门控分支、上投影和融合结果。Down 将宽度从 4864 降回 896 |
| `LOGITS` | `[1,151936]` | 末位置对词表中每项打分 |

读到 `norm()` 时，可以把每行理解为先除以 `sqrt(mean(x²) + epsilon)`，再逐元素乘该层权重。RoPE 在每个头内对成对坐标做旋转，位置由 cos/sin 表提供。它应用于 Q 和 K，V 经过 bias 后进入 cache。 [Norm 与 RoPE 参数](../../../gpgpu-llm/llm.c#L164)、[注意力参数](../../../gpgpu-llm/llm.c#L422)、[层内权重布局](../../../gpgpu-llm/layout.c#L6)

完整模型 **用 GPU 选 token，同时每步回读整行 logits** 做有限性检查并填充 API 输出。151936 个 FP32 是 607744 字节。聊天 worker 虽然只发送最终 token，内部也准备这个缓冲。开启 tap 会额外回读中间张量供诊断比对。 [末端数值检查](../../../gpgpu-llm/llm.c#L565)、[聊天单步](../../../gpgpu-chat/engine.c#L53)

### 3.1 一次算子如何走到设备

~~~text
norm() / rope() / projection() / elementwise()
└── run(model, id, &params)
    ├── gpgpuOperatorEnqueue()
    │   ├── 取算子 schema，准备 buffer 绑定与标量
    │   ├── 传统路径：准备参数快照 → gpgpuLaunchKernel()
    │   └── DirectArgs 路径：gpgpuLaunchValues()
    └── gpgpuOperatorFinish()
        └── gpgpuWait()                      等 fence 和 runtime 收尾

move(model, buffer, offset, ptr, bytes, ...)
├── gpgpuMemcpyH2D() 或 gpgpuMemcpyD2H()
└── gpgpuWait()                              等拷贝完成
~~~

`p.binding[]` 是 BO 和字节偏移，`p.scalar[]` 是形状、位置或标志。比如 QK 的 `scalar[3]` 用一个 64 位字段放两个数，高 32 位是 key 数量，低 32 位是 query 数量。读移位时可对照算子 schema。提交之后由底层处理 GPUVA、调度和 fence。 [LLM 包装函数](../../../gpgpu-llm/llm.c#L70)、[算子提交](../../../gpgpu-ops/operators.c#L106)、[算子 ABI](../../02-接口协议/09-gpgpu-operators-v1.md)

## 4. Prefill、Decode 与 KV cache

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant W as Chat worker
    participant L as LLM 单步执行器
    participant K as 各层 KV BO
    W->>L: prefill 一批输入 token
    L->>K: 从原有 pos 起追加本批 K / V
    L->>K: query 只看可见的 key
    L-->>W: 返回预测 token<br/>提交已消费长度
    loop 继续生成
        W->>L: decode 上一步预测的一个 token
        L->>K: 追加一行 K / V<br/>读取已有前缀
        L-->>W: 返回下一个预测 token
    end
```

| 调用 | 调用前 `pos` | 本轮写入的 KV 位置 | 成功后 `valid_tokens` | 本轮预测 |
| --- | ---: | --- | ---: | --- |
| prefill `GenerateStep([A,B,C], 3)` | 0 | 0、1、2 | 3 | D |
| decode `GenerateStep([D], 1)` | 3 | 3 | 4 | E |
| decode `GenerateStep([E], 1)` | 4 | 4 | 5 | 下一项 |

**预测出 D 和消耗 D 是两件事。** 第一次返回 D 时，KV 仍只有 A、B、C。下一次把 D 作为输入才会写入 D 的 K/V。整个生成循环在 `generate_request()`。它在第一步送入本轮输入，后续把上一轮的 `next` 送回去，成功后才将已消耗的 token 加进账本。多轮对话按这份账本检查前缀，匹配时只追加后缀。 [guest 生成循环](../../../gpgpu-chat/worker.c#L216)、[host 前缀检查](../../../gpgpu-chat/host/session.py#L34)

### 4.1 K/V 的地址怎么算

每层存 `K[capacity,Hkv,D]` 与 `V[capacity,Hkv,D]`，本轮写偏移为 `pos * Hkv * D * sizeof(float)`，读时从 BO 的偏移 0 起。K 的 RoPE 输出和 V 的 bias 输出直接写到尾部。以真实 Qwen 为例，`pos=3` 时每个 K/V BO 的写偏移是 `3 * 2 * 64 * 4 = 1536` 字节。 [KV 分配](../../../gpgpu-llm/llm.c#L332)、[偏移及写入](../../../gpgpu-llm/llm.c#L507)

GQA 把 14 个 Query 头分为两组，每 7 个共享一个 KV 头。每层每 token 的 K/V 合计 `2 * 2 * 64 * 4 = 1024` 字节。24 层的逻辑 KV 数据在容量 64 时约 1.5 MiB，容量 256 时是 6 MiB。实际 BO 记账另受对齐和其他资源影响。 [模型合同](../../02-接口协议/13-gpgpu-qwen-full-v1.md)

### 4.2 一个 query 能看到多少个 key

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
    P["历史 pos 个 token<br/>本批新增 T 个 token"] --> Q["选择本批第 j 个 query<br/>绝对位置 pos + j"]
    Q --> K["有效 key 为 0 到 pos + j<br/>可见长度为 pos + j + 1"]
    K --> S["复用一行 SCORE / PROB<br/>掩码或裁剪排除后续 key"]
    S --> Ops["依次提交 QK、Softmax 与 PV"]
    Ops --> O["把当前行写入 ATT 的第 j 行"]
    O -->|还有下一行| Q
```

已有 3 个 token 时再追加 2 个，两个 query 的绝对位置为 3 和 4。第一个看 key 0–3，第二个看 0–4。RoPE 也使用绝对位置，因此整段重算和增量追加有一致的位置编码。

`attention_full()` 默认给每个 query `total` 列并应用因果掩码。启用 `gpgpuLlmCausalBounds()` 且未传入 tap 时，直接把列数裁为 `pos + q + 1`，省掉不可见的尾部。传入 tap 后保留原形状以便对照。当前完整模型逐个提交 QK、Softmax、PV。 [逐 query 实现](../../../gpgpu-llm/llm.c#L422)

## 5. 权重资产、投影分块与显存策略

### 5.1 从文件到张量

~~~text
离线工具
├── tiny_reference.py                  生成 tiny 资产和独立 CPU 参考
├── qwen_assets.py / qwen_full_assets.py
│                                       导出真实 Qwen v1 / v2 资产
└── qwen_reference.py / qwen_full_reference.py
                                        生成真实模型的数值参考

guest
├── gpgpuTinyParse()                    核对长度、CRC、布局和数值，自有一份数据
├── gpgpuQwenOpen()                     只读 mmap，校验元数据 SHA、目录和区间
└── create_archive()
    └── gpgpuQwenVerify()
        ├── 校验选中张量的 payload SHA，检查各 dtype 的数值约束
        └── 校验 INT4 scale 的 SHA 和数值
~~~

前四个权重索引依次是 embedding、final norm、RoPE cos、RoPE sin。其余每层 12 项，索引为 `4 + layer*12 + slot`。完整目录有 292 项。索引 0 同时用于 Embedding 和 LM Head，即权重共享 *tied weights*。Embedding 路径从文件挑出本批所需的行，BF16 只做位拓宽，然后交给 ID 10 查表。LM Head 用 tile 供应器遍历同一张大矩阵。 [tiny 解析](../../../gpgpu-llm/asset.c#L23)、[真实解析](../../../gpgpu-llm/qwen_asset.c#L58)、[v1 资产格式](../../02-接口协议/12-gpgpu-qwen-assets-v1.md)、[v2 资产和低精度](../../02-接口协议/13-gpgpu-qwen-full-v1.md)

### 5.2 一次大矩阵投影如何分块

投影形状是 `X[T,K] × W[N,K]ᵀ → Y[T,N]`。以 Q 投影为例，`K=N=896`。如果权重采用 BF16/INT4，tile 的 N 上限为 256，于是 896 个输出通道分为 256、256、256、128。Down 投影的 `K=4864`，同一块输出还要沿 K 计算多段部分和。

~~~text
projection(..., weight_index, T, N, K)
├── tiny → run(LM_HEAD, 11)，直接用完整的小矩阵
└── Qwen
    ├── gpgpuQwenStoreTiles()                查询此矩阵共几个 tile
    └── N 块外层、K 块内层
        ├── gpgpuQwenStoreBind()
        │   ├── STREAM → pack() → copy() → H2D/fence
        │   └── RESIDENT → window() → 复用当前映射或换窗
        └── 对 T 行分别运行，复用这一次绑定的 W tile
            ├── X 偏移加 (row*K + k0)*4
            ├── Y 偏移加 (row*N + n0)*4
            └── run(QMAT, 14)
                ├── k0 == 0：覆盖目标区域
                └── k0 > 0 ：带 ACCUMULATE，向同一块目标累加
~~~

QMAT 每次只取一行 `M=1`。FP32 tile 最多 `512×1024`，BF16/INT4 最多 `256×1024`。INT4 保留半字节排布以及每 32 个 K 元素的一组 scale。按 N 外层、K 内层可固定累加顺序。一块权重准备完成后服务本批每行，将同一次 pack/upload 或换窗的开销摊到多个 token。 [投影](../../../gpgpu-llm/llm.c#L117)、[权重尺寸和契约](../../../gpgpu-llm/qwen_storage.h)、[建目录和绑定](../../../gpgpu-llm/qwen_storage.c#L105)

把 QMAT 的 `p.scalar[6]` 看成三类开关。投影总是打开 CACHE_A 复用输入向量，后续 K 块打开 ACCUMULATE，INT4 再打开 CACHE_SCALE。CPU 的 `pack()` 复制原始权重位模式和 scale，只清零对齐空隙，反量化与乘加在设备算子中完成。 [QMAT 标志](../../../gpgpu-llm/llm.c#L134)、[打包](../../../gpgpu-llm/qwen_storage.c#L50)

### 5.3 STREAM、RESIDENT 与 AUTO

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
    W["GPQ 资产与权重块目录"] --> M{"权重供给模式"}
    M -->|STREAM| S["分块打包并上传<br/>反复复用工作 BO"]
    M -->|RESIDENT 或 AUTO| Fit{"权重与保留空间<br/>能放进 VRAM 和 file 额度吗"}
    Fit -->|满足| R["预上传到显存 storage<br/>按需映射或复用 view"]
    Fit -->|不足，且为 AUTO| S
    Fit -->|不足，且为 RESIDENT| Error["创建模型时返回内存不足"]
    S --> O["projection 取得当前 tile<br/>BO、偏移与数据类型"]
    R --> O
```

| 策略 | Create 时 | 每次 Bind 时 |
| --- | --- | --- |
| STREAM | 建 tile 目录，准备 2 MiB tile BO | 读资产，CPU 打包，H2D 到同一 tile BO 并等待。占用小，推理重复搬大权重 |
| RESIDENT | 分配物理 VRAM storage，打包并预上传大矩阵 | 查当前 GPUVA view 是否覆盖目标 tile，需要时换窗。启动成本较重，推理时省去重复的大权重 H2D |
| AUTO | 比对布局所需空间、剩余 VRAM 和扣除 VRAM/SYSTEM 后的 file 配额，留 64 MiB 余量再选模式 | 沿用创建时的选择。强制常驻且资源不足会返回错误 |

把常驻的 storage 想成较大的物理显存分配，把 view 想成设备当前可用的一段 GPUVA 映射。FP32 窗口上限为 64 MiB，mixed 从 512 KiB 起按最大 tile 的页对齐跨度扩大，封顶 2 MiB。小窗口能减少相关的页表维护成本。`weight_storage_bytes` 记录全部 tile 布局的空间需求，STREAM 实际为大权重常驻的 tile BO 是 2 MiB。 [拷贝和换窗](../../../gpgpu-llm/qwen_storage.c#L37)、[配额与选择](../../../gpgpu-llm/qwen_storage.c#L105)、[显存协议](../../02-接口协议/06-gpgpu-vram-v1.md)

## 6. 显存复用、同步与恢复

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
    A["层内张量及其最后一次使用"] --> Plan["按张量寿命规划激活 arena 偏移"]
    Plan --> Arena["短期激活<br/>寿命不重叠即可复用"]
    Weight["跨步存活 · 权重"] --> Run["每一步 forward"]
    KV["跨步存活 · 每层 KV BO"] --> Run
    Arena --> Run
    Run -->|成功| Keep["提交已消费长度<br/>保留有效前缀"]
    Run -->|执行中途出错| Err["标记 poisoned，保留旧长度<br/>Reset，或 LOST 后重建"]
```

| 设计 | 跟哪个函数 | 为什么这么做 |
| --- | --- | --- |
| 激活 arena | `plan()`、`view()` | 用生存区间分配并复用一个 BO 内的偏移，X0/X1 交替作层输入，持久的 KV 在独立 BO |
| 逐 query 注意力 | `attention_full()` | SCORE、PROB 各复用 `[Hq,1,capacity]`。QR 和逐行写出的 ATT 保持活跃到最后一个 query 完成 |
| 有界算子 | `elementwise()`、`norm()`、`rope()` | 真实宽度下逐元素分段最多 4096 个，norm/RoPE 分段最多 16 行，约束单次工作量 |
| 同步提交 | `run()`、`gpgpuLlmDirectArgs()` | Enqueue 后 Finish，再复用参数和 tile。切换 DirectArgs 前同步设备 |
| 中间检查 | `tap()` | 将中间结果回读给独立参考，普通路径可关闭。回调失败沿追加失败处理 |

容量 64 时，单个 SCORE 或 PROB 的计划从批量版的 `14*64*64*4 = 224 KiB` 变成 `14*1*64*4 = 3.5 KiB`。逐 query 写 ATT 若照搬旧生命周期，后续 query 可能覆盖之前的 ATT，所以 `plan()` 延长了 QR 和 ATT 的生存区间。缩小的是临时内存，仍需访问因果范围内的 K/V。 [计划与区间](../../../gpgpu-llm/llm.c#L204)、[算子分段](../../../gpgpu-llm/llm.c#L149)、[阶段 5 复审](../../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)

~~~text
Append / Evaluate / GenerateStep
├── 参数校验失败 → INVALID，已有前缀继续有效
├── 执行或诊断回调中途失败
│   ├── 结束当前统计区间
│   ├── poisoned = 1
│   └── 保留旧 valid_tokens
└── 必要计算、检查和输出完成
    └── 更新 valid_tokens、append_calls 和相应输出
~~~

失败前可能已有部分 K/V 尾部写入，logits 缓冲也可能已经被填充，调用方需丢弃本轮输出。`kv_bytes_written` 统计各层已写入的字节数，可能在有效长度不变时增加。`gpgpuLlmReset()` 先查询设备，然后清逻辑长度和 poison 标志，下一轮从位置 0 覆盖旧 KV。若底层已丢失，则由外层关闭并重新打开设备，之后重建模型。 [提交与 poison](../../../gpgpu-llm/llm.c#L565)、[Reset](../../../gpgpu-llm/llm.c#L369)、[恢复测试](../../../gpgpu-llm/tests/gpgpu-llm-recovery.c)

| 慢在哪里 | 优先看什么 |
| --- | --- |
| Create | 整文件身份验证、`verify_ns`，以及 resident 首次 pack/upload/map |
| 第一轮 prefill | 输入 T、projection 的 tile 和行循环、每个 query 的三次 attention 提交 |
| 逐 token decode | op 次数、submit 和 wait、D2H。STREAM 继续查上传，resident 继续查窗口切换 |
| 开诊断后 | tap 的回读量和回调耗时，以及 tap 保留的完整因果诊断形状 |

Profile 桶 0–23 对应模型层，24 是 Embedding，25 是 Head/Greedy。provider 的 pack、upload、map 和窗口次数按生命周期累计，可取推理前后差。wait 包含 fence 与 runtime 收尾，多个层次的计时可能重叠，应分别解读。 [模型剖析](../../../gpgpu-llm/llm.c#L398)、[阶段 6 性能记录](../../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)

两个已经修过的例子可以帮助读代码。早期的成功和 poison 出口有遗漏，导致 profile 的进入与退出不成对。复审用控制流测试捕获，再让分支统一调用 `profile_end()`。另一个例子是 context 能配置到 256，但旧版 norm/RoPE 把长输入塞进一次提交，可能超出执行预算。定位时单独核对行数和预算，再把两个 helper 都按行切分。RoPE 切片还要同步推进绝对位置，cos/sin 表仍从首地址传入。 [控制流与预算问题记录](../../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)、[切片实现](../../../gpgpu-llm/llm.c#L164)

## 7. 测试与调试

| 测试入口 | 能验证什么 |
| --- | --- |
| [asset-test.c](../../../gpgpu-llm/tests/asset-test.c)、[qwen-asset-test.c](../../../gpgpu-llm/tests/qwen-asset-test.c)、[llm-allocation-test.c](../../../gpgpu-llm/tests/llm-allocation-test.c) | 资产格式、坏输入和部分创建的资源回收 |
| [tiny_reference.py](../../../gpgpu-llm/tools/tiny_reference.py)、[gpgpu-tiny-test.c](../../../gpgpu-llm/tests/gpgpu-tiny-test.c) | CPU 独立重算全前缀，逐张量对照，比较完整前缀和增量 KV、greedy 与错误语义 |
| [gpgpu-direct-tiny-test.c](../../../gpgpu-llm/tests/gpgpu-direct-tiny-test.c) | 同一小模型对照旧参数路径与 DirectArgs |
| [gpgpu-qwen-test.c](../../../gpgpu-llm/tests/gpgpu-qwen-test.c) | 真实前 1/2/4 层的张量和 logits |
| [gpgpu-qwen-full.c](../../../gpgpu-llm/tests/gpgpu-qwen-full.c)、[qwen_full_reference.py](../../../gpgpu-llm/tools/qwen_full_reference.py) | 24 层的 teacher-forcing 与 greedy。前者给两边喂同一输入比较分数，后者检验模型自己生成的序列 |
| [gpgpu-llm-recovery.c](../../../gpgpu-llm/tests/gpgpu-llm-recovery.c)、[gpgpu-qwen-bench.c](../../../gpgpu-llm/tests/gpgpu-qwen-bench.c) | 前者查故障、复开和资源寿命，后者对比参数策略和性能拆分 |

验收脚本会启动 QEMU、登录 guest、挂载 debugfs、装驱动、执行测试并关机。最适合入门的是 1 层 tiny。 [部署脚本](../../../gpgpu-llm/scripts/部署阶段5A78镜像.sh)、[验收脚本](../../../gpgpu-llm/scripts/运行阶段5A78验收.py)

~~~bash
# host：在软件栈根目录构建，生成 tiny 权重、独立 CPU 参考并运行 host 检查。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
make -C gpgpu-llm check

# host：5A78 镜像缺失或需要更新时执行；已有镜像可跳过。
bash gpgpu-llm/scripts/部署阶段5A78镜像.sh

# host：使用独立运行快照，启用 64 MiB fast 路径的默认配置。
LOGDIR=$(mktemp -d /tmp/gpgpu-llm-study.XXXXXX)
python3 gpgpu-llm/scripts/运行阶段5A78验收.py \
  --layers 1 --backend fast --size 64M --log "$LOGDIR/tiny.log"

# host：查看 KV、greedy、错误、释放和后端命中。
grep -E '5A78_(KV|GREEDY|STATE|RESOURCE|GUEST)|^(fast_jobs|fallback_jobs) ' "$LOGDIR/tiny.log"
~~~

已准备 5B34 的根盘、内核和模型盘时，可用下面的完整模型最小 greedy 用例。该验收使用冻结的 Base 资产，Instruct 文字对话则从聊天脚本启动。 [5B34 准备](../../03-实现与复审/阶段5-算子与模型/08-阶段5B3-5B4实现记录.md)、[聊天启动](../../../gpgpu-chat/README.md)

~~~bash
# host：从软件栈根目录验证 24 层 mixed 常驻，一组输入、一轮 greedy。
LOGDIR=$(mktemp -d /tmp/gpgpu-qwen-study.XXXXXX)
python3 gpgpu-llm/scripts/运行阶段5B34验收.py \
  --profile mixed --residency resident --vram 4G \
  --mode greedy --rounds 1 --case 0 --log "$LOGDIR/qwen.log"
~~~

### 7.1 在 guest 检查 PCI、驱动和算子计数

在已登录的 Buildroot guest 执行。先用第一条命令找到 BDF，若设备地址有变化，替换下面示例的 `00:04.0`。

~~~sh
# guest：确认设备、BAR 和当前绑定驱动。
lspci -nn -d 1234:1337
lspci -vv -s 00:04.0
ls -l /sys/bus/pci/devices/0000:00:04.0/driver

# guest：检查应用可打开的设备节点和驱动日志。
ls -l /dev/accel/
dmesg | grep -E 'gpgpu|drm|GPUVM' | tail -n 25

# guest：需要时挂载内核的 debugfs，再查看提交和回收的计数。
grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs none /sys/kernel/debug
cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats
~~~

| 观察结果 | 从哪查起 |
| --- | --- |
| 没列出 PCI 设备 | 回 host 检查 QEMU 的 `-device gpgpu,...` |
| 有设备，没有 accel 节点 | 看 driver 链接、内核日志和验收脚本的依赖模块及 `insmod` |
| 有节点，模型 Create 失败 | 查资产 SHA、fast/ABI 能力、context、file 与 VRAM 配额 |
| 只有逐步解码的结果有偏差 | 对照 `5A78_KV`，核对 `pos`、RoPE 位置和 KV 写偏移。必要时用 tap 找首次出错的张量 |
| `fast_jobs` 增加，`fallback_jobs=0` | 说明这轮走了 fast 路径。数值再看独立参考，生命周期再看退出后的 jobs/images/BO/PT |

本次实测通过 Host `make -C gpgpu-llm check`，并在独立 QEMU guest 快照跑通 1/2/4 层 tiny 和 1 层 DirectArgs 对照，共获得 36 条 TRACE 和 12 条 GREEDY 验证。KV、非法输入、poison/reset 与清理均通过，结束时 `fallback_jobs=0`。本文的 24 层结果引用已冻结的验收记录，该用例没有在本次文档核对中重跑。 [24 层冻结证据](../../实验记录/阶段5B34/README.md)、[阶段 5 复审](../../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)

## 8. 源码阅读顺序

1. **先只读一层 forward。** 顺着 `tokens → X → KV → logits → next`，能指出两次残差分别加了谁，再回头看完整 24 层。 [主循环](../../../gpgpu-llm/llm.c#L465)
2. **跟一次真实 Q 投影。** 顺着 `LLM_WQ → projection → StoreBind → binding → run/Finish`。手算一次行和 tile 的字节偏移。 [投影](../../../gpgpu-llm/llm.c#L117)、[StoreBind](../../../gpgpu-llm/qwen_storage.c#L168)
3. **画一次 KV。** 已有三个 token 再输入一个时，标出写偏移、RoPE 位置和成功后长度，再数一数 38 组候选怎么由词表大小得到。 [KV 使用](../../../gpgpu-llm/llm.c#L507)、[Greedy](../../../gpgpu-llm/llm.c#L451)
4. **回头看资源。** 在 Create/Destroy 旁标出 `arena`、`key[]`、`store` 的拥有者和失败路径。 [初始化与释放](../../../gpgpu-llm/llm.c#L225)
5. **跑 tiny 后接回聊天。** 比较 `5A78_KV` 和 TRACE，最后找 worker 循环里哪一行把之前的 `next` 变成下一次输入。 [tiny 测试](../../../gpgpu-llm/tests/gpgpu-tiny-test.c)、[聊天生成循环](../../../gpgpu-chat/worker.c#L216)

自测时可以问三个问题。预测 D 后为什么有效长度仍是 3？常驻模式为什么还有映射成本？第十层写完、第十一层失败后，为什么 `kv_bytes_written` 可增加而有效长度仍旧？分别用第 4、5、6 节的状态和调用树回答。

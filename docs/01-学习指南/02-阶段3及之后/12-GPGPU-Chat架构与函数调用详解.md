# GPGPU Chat 架构与函数调用详解

[返回学习指南](README.md)

读这部分，先抓住两个入口。想知道 **QEMU 在哪里启动、驱动在哪里加载**，看第 2 节。想知道 **一句话怎么送进模型并流式显示出来**，从 `cli.run()` 跟到 `Client.generate()`，然后跳到 guest 的 `generate_request()`。下文基于软件栈提交 `872d241`，以默认的 Qwen2.5-0.5B-Instruct 聊天路径为主。 [前端入口](../../../gpgpu-chat/host/cli.py#L18)、[客户端单轮生成](../../../gpgpu-chat/host/client.py#L138)、[guest 生成循环](../../../gpgpu-chat/worker.c#L216)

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
    subgraph Host["WSL 宿主"]
        Start["启动脚本 → host.demo<br/>launch.py 启动 QEMU"]
        CLI["终端与 Python CLI<br/>模板、分词、流式解码"]
        Link["chat.sock<br/>QEMU virtio-serial"]
        Dev["QEMU 模拟 PCI GPGPU"]
        Log["guest.log · 串口诊断"]
        Start -->|启动 QEMU| Dev
        CLI <-->|GCH1 请求、状态与 token| Link
    end
    subgraph Guest["Buildroot Guest"]
        Init["guest-start.sh<br/>挂模型盘<br/>加载 gpgpu_accel.ko"]
        Worker["worker.c<br/>握手与生成循环"]
        Init -->|启动 worker| Worker
        Worker <-->|token ID / next_token| LLM["engine.c → gpgpu-llm<br/>复用模型和 KV cache"]
        LLM --> Ops["gpgpu-ops → UMD → accel KMD"]
    end
    Dev -->|QEMU 引导 Guest| Init
    Link <-->|guest 端口 gpgpu.chat| Worker
    Ops <-->|PCI 提交与完成| Dev
    Init -.->|启动和驱动日志| Log
    classDef focus fill:#dff4ef,stroke:#327d71,color:#123c34
    class Start,CLI,Link,Init,Worker focus
```

找启动顺序时从 `Popen` 往下看，找问答流程时沿 `CLI ↔ worker ↔ engine` 看。模型就绪看业务通道的 `READY`，启动日志用于定位系统和驱动状态。

## 小目录

- [1. 整体架构与文件分工](#1-整体架构与文件分工)
- [2. 从脚本启动到模型就绪](#2-从脚本启动到模型就绪)
- [3. 一轮问答的完整调用树](#3-一轮问答的完整调用树)
- [4. 多轮历史、KV cache 与上下文](#4-多轮历史kv-cache-与上下文)
- [5. 协议、线程与异常收尾](#5-协议线程与异常收尾)
- [6. 输出排版和性能路径](#6-输出排版和性能路径)
- [7. 调试、验证与阅读路线](#7-调试验证与阅读路线)

## 1. 整体架构与文件分工

~~~text
WSL Host
  终端 ──文字──> Python CLI ──模板和 tokenizer──> token ID
                      │                         │
                      │                  Client / GCH1 帧
                      │                         │
                      │                      chat.sock（Unix socket）
                      │                         │
                      │               QEMU socket chardev
                      │                         │
======================│=================== virtio-serial ===================
                      │                         │
  guest.log <── QEMU 串口                 guest /dev/vport…
                                         gpgpu.chat（端口名）
Buildroot guest                                 │
                                              worker.c  ── token ID 回传
                                                │
                                        engine.c / gpgpu-llm
                                                │
                             gpgpu-ops → runtime → /dev/accel/accel0
                                                │
                                     accel 驱动 → QEMU gpgpu 设备
~~~

**这里有三条不同的路径。** 聊天应用沿 virtio-serial 交换 token 和状态。Linux 启动、驱动与 worker 的诊断输出走串口日志。模型的算子与数据搬运通过 accel 驱动进入模拟 GPU。看见 Buildroot 的 login 提示只说明系统启动到了登录界面，模型是否可用要看业务通道上的 `READY`。 [QEMU 参数](../../../gpgpu-chat/host/launch.py#L77)、[worker 找端口](../../../gpgpu-chat/worker.c#L260)、[LLM 执行链](11-GPGPU-LLM架构与函数调用详解.md)

| 文件 | 负责的事 | 最值得从哪里读 |
| --- | --- | --- |
| [host/demo.py](../../../gpgpu-chat/host/demo.py) | 一键入口、选精度与运行策略、负责本次 QEMU 的生命周期 | `main()` |
| [host/launch.py](../../../gpgpu-chat/host/launch.py) | 准备独立根盘与只读模型盘、保存产物身份、组装 QEMU 参数和建立连接 | `VM.__init__()`、`connect()`、`close()` |
| [host/cli.py](../../../gpgpu-chat/host/cli.py) | 交互循环、斜杠命令、流式输出回调、事件日志 | `run()` |
| [host/session.py](../../../gpgpu-chat/host/session.py) | 文本轮次、整轮裁剪、按 token 比较缓存前缀 | `Conversation.prepare()`、`commit()`、`suffix_for()` |
| [host/text.py](../../../gpgpu-chat/host/text.py) | 验证冻结资产、模板和分词、字节级流式解码 | `ModelText`、`TextStream.put()` |
| [host/client.py](../../../gpgpu-chat/host/client.py) | 管理请求 ID、握手、生成、取消、远端状态和本地 token 账本 | `hello()`、`generate()`、`event_for()` |
| [host/protocol.py](../../../gpgpu-chat/host/protocol.py)、[include/chat_protocol.h](../../../gpgpu-chat/include/chat_protocol.h) | Python/C 共用的帧格式、类型、序号和小端字节布局 | `Reader.feed()`、`frame()`、`chat_head()` |
| [host/terminal.py](../../../gpgpu-chat/host/terminal.py) | 只消费已有事件，展示正文和对齐的状态行 | `Terminal.event()`、`status()`、`write_answer()` |
| [scripts/guest-start.sh](../../../gpgpu-chat/scripts/guest-start.sh) | guest init，挂模型盘、装驱动、按启动模式选择 worker | `chat_mode` 和 worker 分支 |
| [worker.c](../../../gpgpu-chat/worker.c) | 业务收发、准入、单请求调度、模型状态和资源回收 | `main()`、`io_loop()`、`request()`、`generate_request()` |
| [engine.c](../../../gpgpu-chat/engine.c)、[engine_pooled.c](../../../gpgpu-chat/engine_pooled.c)、[include/chat_engine.h](../../../gpgpu-chat/include/chat_engine.h) | 将 Chat 调用接到 LLM，选择参数优化策略 | `chat_engine_open()`、`chat_engine_step()` 及 pooled 的包装函数 |
| [Makefile](../../../gpgpu-chat/Makefile)、[tests/](../../../gpgpu-chat/tests)、[scripts/](../../../gpgpu-chat/scripts) | 构建、部署、准备资产，以及协议、真实 GPU 与数值对照 | `check`、`部署阶段6镜像.sh`、`run_acceptance.py` |

## 2. 从脚本启动到模型就绪

### 2.1 预先构建、部署和每次启动

| 时机 | 入口 | 产物或动作 |
| --- | --- | --- |
| 模型首次准备或重建 | [prepare_assets.py](../../../gpgpu-chat/scripts/prepare_assets.py)、[prepare_reference.py](../../../gpgpu-chat/scripts/prepare_reference.py) | 用独立 Instruct 源锁校验、导出 GPQ、准备 tokenizer/模板、数值参考和启动清单 |
| QEMU 设备代码变更或推理版还没构建 | [构建推理优化QEMU.sh](../../../gpgpu-chat/scripts/构建推理优化QEMU.sh) | 使用独立的 `build-inference/` |
| guest 代码变更或还没有阶段 6 镜像 | [部署阶段6镜像.sh](../../../gpgpu-chat/scripts/部署阶段6镜像.sh) | 编译 accel 模块、交叉编译 worker，把它们与 init 脚本写入 ext2 根盘，将资产做成独立模型盘 |
| 每次用户问答 | [启动聊天演示.sh](../../../gpgpu-chat/scripts/启动聊天演示.sh) | 选择冻结 Python，设置离线变量与框架探测开关，然后 `exec python -B -m host.demo` |

部署时的 host `debugfs -w -R ...` 是编辑 ext2 文件的命令。guest 的 `mount -t debugfs` 挂载的是 Linux 调试文件系统，用来读驱动统计。这两个操作分别位于部署脚本和 guest init 中。 [离线根盘写入](../../../gpgpu-chat/scripts/部署阶段6镜像.sh#L20)、[guest 调试文件系统](../../../gpgpu-chat/scripts/guest-start.sh#L9)

### 2.2 启动调用树

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant H as Host demo / CLI
    participant Q as QEMU
    participant G as Guest init
    participant W as Guest worker
    H->>Q: launch.py 启动 QEMU<br/>附带根盘与模型盘
    Q->>G: 引导 Buildroot
    G->>G: 挂模型盘并加载 accel 驱动
    G->>W: 启动 worker，打开 gpgpu.chat
    H->>W: 经 chat.sock 和 virtio-serial<br/>发送 HELLO
    W-->>H: LOADING
    W->>W: 校验资产、打开 accel、创建模型
    W-->>H: READY，可接收生成请求
```

~~~text
启动聊天演示.sh
└── python -B -m host.demo → demo.main()
    ├── ModelText(..., verify_weights=True)
    │   ├── 对照源码中的冻结索引，检查 JSON、资产和依赖版本
    │   ├── 重建并核对 128 字节启动文件，对整个 boot 求 SHA-256
    │   └── AutoTokenizer.from_pretrained(..., local_files_only=True)
    ├── VM(...)
    │   ├── 复制独立根盘、保留本轮只读模型盘
    │   ├── 保存 attempt.json 和 source.tar.gz
    │   └── subprocess.Popen(QEMU 命令) ← 真正启动 QEMU
    ├── vm.connect() → 连接本轮 chat.sock
    └── cli.run(..., connected_socket=sock)
        └── Client.hello() → 等 LOADING / READY

QEMU guest 启动
└── Buildroot 执行 /etc/init.d/S99gpgpu-chat
    ├── 读取 /proc/cmdline 的 chat_mode
    ├── 挂载 debugfs，把 /dev/vdb 只读挂到 /model
    ├── modprobe gpu-sched sched_policy=0 / drm_exec / drm_gpuvm
    ├── insmod /gpgpu_accel.ko ← 真正加载 GPGPU 驱动
    └── 启动选中的 worker
        ├── main() 校验 boot，open_port("gpgpu.chat")
        ├── pthread_create(..., io_loop, ...)
        └── 收到校验通过的 HELLO
            ├── emit(LOADING)
            ├── chat_engine_open()
            │   ├── file_identity() 校验 GPQ 整文件摘要
            │   ├── gpgpuQwenOpen() 后比对 GPQ 元数据摘要
            │   ├── gpgpuOpen() 打开 accel 设备
            │   ├── gpgpuLlmCreateFull(..., AUTO)
            │   └── gpgpuLlmDirectArgs()，预留 logits 缓冲
            └── creates 加一，发布快照与 READY
~~~

QEMU 的两个 virtio-blk 设备分别给 guest 提供 `/dev/vda` 根盘与 `/dev/vdb` 模型盘。GPGPU PCI 设备挂在 `00:04.0`。QEMU 通过 `-chardev socket` 开 `chat.sock`，再用 `virtserialport,name=gpgpu.chat` 连到 guest；guest 按 `/sys/class/virtio-ports/*/name` 找实际的 `/dev/vport*`。启动时 Host 接通的是同一个后续交给 CLI 的连接。原来探测后关闭的做法会被常驻 worker 当作断连，正式握手时 worker 可能已离开。 [启动参数与 Popen](../../../gpgpu-chat/host/launch.py#L77)、[连接交接](../../../gpgpu-chat/host/demo.py#L38)、[启动问题记录](../../03-实现与复审/阶段6-问答与性能/01-阶段6实现记录.md#33-探测连接再关闭会让常驻worker收到eof)

资产身份也分工。Host 用冻结索引、`chat-model.json`、依赖版本和实际 tokenizer 文件验证文字侧；HELLO 的 32 字节 payload 是 **整个 128 字节 boot 文件** 的 SHA-256，覆盖 context、stop IDs 和资产摘要。guest 核对同一 boot，然后由 `chat_engine_open()` 验证实际打开的模型文件。模型就绪后，多次 GENERATE 共用已经创建的 `device/archive/model`。 [Host 资产验证](../../../gpgpu-chat/host/text.py#L23)、[guest boot 检查](../../../gpgpu-chat/worker.c#L277)、[引擎打开](../../../gpgpu-chat/engine.c#L33)

## 3. 一轮问答的完整调用树

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant C as Host CLI 与 Client
    participant W as Guest worker
    participant L as LLM 模型和 KV cache
    C->>W: GENERATE<br/>附前缀身份和新 token
    W-->>C: START
    W->>L: 新增 token 首次 forward
    L-->>W: 返回第一个预测 ID
    W-->>C: TOKEN，增量解码并显示
    loop 继续生成且未达到停止条件
        W->>L: 把上一个预测 ID 回灌给 decode
        L-->>W: 下一个预测 ID
        W-->>C: TOKEN
    end
    W-->>C: DONE<br/>检查长度和摘要，提交本轮
```

~~~text
Host 主循环  cli.run()
├── Conversation.prepare(question, max_new)
│   └── ModelText.encode()
│       └── tokenizer.apply_chat_template(..., add_generation_prompt=True)
├── 创建 TextStream，注册 on_token 回调
└── Client.generate(tokens, max_new)
    ├── wire.generate() 先做输入与预算检查
    ├── suffix_for() 决定沿用前缀或 RESET 后整段输入
    ├── Client.send(GENERATE, epoch + base + suffix + maximum)
    │   └── frame() → socket.sendall()
    │
    │   guest I/O 线程  io_loop()
    │   └── request()
    │       ├── 验证请求 ID、状态、epoch、前缀摘要、长度与 token
    │       └── 发布 input/job/busy，唤醒计算主线程
    │
    │   guest 计算主线程  generate_request()
    │   ├── snapshot() / emit(START)
    │   ├── 循环，直到 EOS、生成上限、取消或错误
    │   │   ├── 首步送输入 suffix，后续送上一轮 next
    │   │   ├── chat_engine_step()
    │   │   │   └── gpgpuLlmGenerateStep() → append_impl()
    │   │   │       └── GPU forward、logits 检查和 GPU greedy
    │   │   ├── 加入本次成功消耗的输入，核对模型 valid_tokens
    │   │   └── emit(TOKEN) → 有界输出队列，由 I/O 线程写回
    │   └── snapshot(idle=1) → DONE 或 ERROR
    │
    ├── event_for() / receive() / Reader.feed()
    ├── 每个 TOKEN 检查顺序、范围和时间 → on_token()
    │   └── TextStream.put() → Terminal.write_answer()
    └── DONE 核对账本和终态 → CLI flush 解码并校验完整文字
        └── 若未停止，Conversation.commit() 保存本轮
~~~

`TextStream.put()` 将 token 映射回 ByteLevel 字节，再喂给增量 UTF-8 解码器。一个汉字可以跨多个 token，例如 UTF-8 的 `E4 B8 AD` 若分两次收到，第一次可能还没有完整字符可显示。特殊 token 会被过滤，结束时 `finish()` 冲刷剩余字节，CLI 再与完整的 `decode(ids)` 对照。所以 JSONL 的首个 `token` 和 `first_visible_text` 可以相隔一段时间。GPU 的首 token 时延从 worker 请求起点量，`first_visible_text` 从前端开始处理本问量。 [逐 token 回调与收尾](../../../gpgpu-chat/host/cli.py#L91)、[增量解码](../../../gpgpu-chat/host/text.py#L108)、[worker 计时](../../../gpgpu-chat/worker.c#L216)

## 4. 多轮历史、KV cache 与上下文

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
    A["本轮消息和保留历史"] --> T["套聊天模板，重新分词"]
    T --> P{"输入是否严格延长<br/>已消费的完整前缀"}
    P -->|匹配| S["只发新 token 后缀<br/>携带前缀长度、代次与摘要"]
    P -->|不匹配| R["RESET 清旧状态<br/>用完整输入重新 prefill"]
    S --> V["Guest 校验基准，再继续模型生成"]
    R --> V
    V --> D["流式返回 TOKEN<br/>结束时返回 DONE"]
    D --> L["更新已消费 token 账本<br/>末尾未回灌的 token 不计入"]
```

| 状态 | 谁维护 | 保存什么 |
| --- | --- | --- |
| `Conversation.turns` | Host CLI | 成功提交的 `(user, assistant)` 文本轮次 |
| `client.ledger` / `snapshot` | Host RPC | 由输入和输出推导的已消耗 token ID，以及远端长度、代次与摘要 |
| `Worker.ledger[]` / `valid` | guest 计算主线程 | 真正成功送进模型计算的 token，和每次 step 后的模型长度互证 |
| 模型 KV cache | `gpgpu-llm` | 各层对应前缀的 K/V 张量，保存在设备 BO |

假设旧 ledger 为 `[A,B]`，本问 prepare 得到完整输入 `[A,B,C]`，本轮最多生成 2 个 token。

| 时点 | 模型本步实际消费 | 用户收到 | 有效账本 |
| --- | --- | --- | --- |
| 首次后缀计算 | `[C]` | `D` | `[A,B,C]` |
| 下一次 decode | `[D]` | `E` | `[A,B,C,D]` |
| 正常结束 | 没有继续回灌 E | DONE | `base + suffix + ids[:-1]` |

下一问会把保留轮次重新套模板、重新分词，再做严格比较。只有新 token 序列 **严格长于旧账本且完整前缀相同**，才发送未算的后缀。匹配不到时，客户端先 RESET 再重新 prefill。旧账本为空时，任意非空合法输入都匹配空前缀，可直接开始。guest 仍会核对 `epoch + base_count + base_sha`，避免等长但内容不同的 KV 被误用。 [前缀函数](../../../gpgpu-chat/host/session.py#L34)、[客户端核对 DONE](../../../gpgpu-chat/host/client.py#L203)、[guest 准入](../../../gpgpu-chat/worker.c#L118)

正式上下文容量是 256，长度门禁计算 `base_count + suffix_count + max_new - 1 <= context`。例如前缀 200、新输入 25、最多输出 32 时，最后一个输出尚未回灌，已消耗最多是 `200 + 25 + 31 = 256`。如果整段套模板后太长，`prepare()` 逐次移除最早的一整轮 user/assistant 并重新分词，保留 system 与最新问题。只剩最新版问题仍放不下时，在 Host 拒绝，原有有效状态还可继续用。 `/new` 是显式 RESET 再清空文本历史，正常情况下 `creates` 保持 1。 [裁剪和预算](../../../gpgpu-chat/host/session.py#L10)、[发送前检查](../../../gpgpu-chat/host/client.py#L138)、[/new 处理](../../../gpgpu-chat/host/cli.py#L64)

## 5. 协议、线程与异常收尾

### 5.1 一帧包含什么

~~~text
GCH1 头 24 字节，整数小端
[magic 4][version 2][type 2][payload_bytes 4][reserved 4][request_id 8]
后接 payload_bytes 个字节，长度上限 65536
~~~

| 往返 | 用途 |
| --- | --- |
| HELLO → LOADING → READY | 首次握手，核对 boot 身份，完成装载后才允许生成 |
| GENERATE → START → TOKEN… → DONE | 提交输入，流式返回 token，最后带结束原因和 KV 状态 |
| CANCEL → STOPPING | 该控制请求有自己的 ID，payload 填要停止的 GENERATE ID。原生成请求另有 DONE |
| RESET → READY | 安全边界重置逻辑 KV。模型失效时走重开分支 |
| INFO → INFORMATION | 查询已经发布的状态，CLI 的 `/stats` 再补本地上一轮耗时信息 |
| CLOSE → CLOSED | 退出 worker，完成模型释放后发关闭回执 |
| ERROR | 包含错误码、是否需重置及 state，客户端用它判断还能否继续 |

**request ID 属于连接，epoch 属于 KV 状态。** ID 在同一连接不断递增，RESET 不会将它清零。epoch 初始取单调时钟派生值，KV reset 时推进。一次 `GENERATE` 的 payload 带 epoch、前缀 token 数、后缀 token 数、生成上限、前缀 SHA-256 和后缀 token 数组。state 的 SHA-256 按已消耗 token 的 u32 小端字节序计算。 [消息契约](../../02-接口协议/14-gpgpu-chat-v1.md)、[Python 打包与拆包](../../../gpgpu-chat/host/protocol.py#L30)、[C 端布局](../../../gpgpu-chat/include/chat_protocol.h#L11)

socket 和虚拟串口传的是字节流。一次 read 可能读到半帧，也可能读到连续多帧。`Reader.feed()` 和 `io_loop()` 都先校验帧头，再等完整 payload。发送遇到部分写时，guest 只推进当前帧的 `offset`。guest 给未收齐的帧约 30 秒总期限，完整请求的模型计算另有预算。Host 的 `Client.hello()` 默认 1800 秒，生成默认 7200 秒。0.2 秒 socket 轮询用于接收与处理控制，30 秒等待提示只是心跳。 [Host 接收循环](../../../gpgpu-chat/host/client.py#L42)、[协议解析](../../../gpgpu-chat/host/protocol.py#L36)、[guest I/O 循环](../../../gpgpu-chat/worker.c#L151)

### 5.2 为什么 worker 需要两个线程

```mermaid
---
config:
  sequence:
    wrap: false
---
sequenceDiagram
    participant C as Host Client
    participant I as Guest I/O 线程
    participant W as Guest 计算主线程
    C->>I: GENERATE
    I->>W: 交付请求
    W->>W: 等待本步设备任务
    C->>I: 用户 Ctrl-C 后发 CANCEL
    I->>I: 记录取消请求
    W->>W: 下一安全检查点观察取消
    W->>W: 停止生成<br/>重置模型和 token 账本
    W->>I: 排队发送取消终态<br/>附重置后的状态
    I-->>C: 终态，供本轮收尾
```

| 线程 | 接触的数据 | 在一起使用的函数 |
| --- | --- | --- |
| I/O 线程 | 端口、已发布的快照、单项 job 邮箱、停止标记和固定大小输出环 | `io_loop()` → `request()` → `enqueue()` 或唤醒计算线程 |
| 计算主线程 | 独占 `ChatEngine`，真正更新账本、创建/调用/重置/销毁模型 | `main()` → `chat_engine_*`、`generate_request()`、`snapshot()` |

I/O 用同一把 mutex 在准入时设 `busy`，覆盖计算线程尚未取走 job 的窗口，防止下一请求覆写 `input[]`。计算时不持这把锁，I/O 仍能接收取消。完成后 `snapshot(w,1)` 把清 busy/active_id 与写入新 epoch、长度、摘要放在同一个临界区。旧代码曾在两步之间让过期请求被准入，复查用可控暂停的 `worker-publication-test` 重现。 [Worker 字段](../../../gpgpu-chat/worker.c#L21)、[快照发布](../../../gpgpu-chat/worker.c#L77)、[并发回归](../../../gpgpu-chat/tests/worker-publication-test.c)、[真实问题记录](../../03-实现与复审/阶段6-问答与性能/01-阶段6实现记录.md#7-性能会话中断与终态发布窗口复查)

发送环固定 128 个槽，每槽上限 256 字节。计算线程 enqueue 后往 wake 管道写一个字节，唤醒 I/O 的 `poll()`。I/O 同时看输入、可写和唤醒信号，慢端占满环时将连接标为断开、通知停止和退出。这样既不无限累积，也不要求 I/O 线程等待自己把队列排空。 [队列上限](../../../gpgpu-chat/include/chat_protocol.h#L21)、[enqueue 与唤醒](../../../gpgpu-chat/worker.c#L55)

### 5.3 Ctrl-C、错误、断连与退出分别怎么走

~~~text
生成中按 Ctrl-C
├── cli.interrupt() 置 cancel 标记
├── Client.generate() → send(CANCEL, 原 GENERATE 的 ID)
├── worker request() → 匹配 active_id，置 stop，回 STOPPING
└── generate_request() 在 step 安全边界察觉 stop
    ├── chat_engine_reset() / reset_ledger()
    └── 回原 GENERATE 的 DONE(stopped)，前端不提交本轮文本

/quit 或单问结束
├── cli.run() 的 finally → Client.close() → CLOSE
├── worker 停止接单，当前计算收尾 → chat_engine_close()
│   └── gpgpuLlmDestroy() → 关闭设备和资产 → 释放 logits 缓冲
├── 可通信时发送 CLOSED，guest 监督进程另采资源计数
└── demo.main() 的 finally → VM.close() → 回收自己启动的 QEMU
~~~

发出 STOPPING 代表 **接受停止请求**。GPU 还在算时，计算线程先等待该 step 及 fence 完成，才清逻辑 KV、增加 epoch 和返回终态。若 CANCEL 赶在正常 DONE 之后才到，可能收到自己的 BAD_ID。客户端按控制 ID 消化该响应，避免污染下一问。解码或 token 回调异常时也先发 CANCEL 并排空终态，晚到的 CANCEL 若输给正常 DONE，再显式 RESET。 [客户端等待与取消](../../../gpgpu-chat/host/client.py#L158)、[DONE 与回调错误](../../../gpgpu-chat/host/client.py#L203)、[guest 停止边界](../../../gpgpu-chat/worker.c#L216)

协议不可解析或连接断开时，I/O 标记 `disconnected/closing/stop`，主线程在安全边界释放资源。断连后 host 观察不到 CLOSED，验收转而核对 guest 进程退出与驱动资源快照。正常的 CLOSE 等待 CLOSED，关闭途中会消费仍排在前面的旧请求事件。异常时若迟迟无法收到 CLOSED，客户端有关闭期限，外层仍回收自己启动的 QEMU。应用错误与 QEMU 退出码在 `attempt.json` 分开保存。 [断连](../../../gpgpu-chat/worker.c#L146)、[worker 关闭](../../../gpgpu-chat/worker.c#L340)、[客户端关闭](../../../gpgpu-chat/host/client.py#L235)、[VM 回收](../../../gpgpu-chat/host/launch.py#L155)

RESET 还有一种较贵的路径。如果逻辑 reset 时底层设备已失效，worker 在空闲边界销毁旧引擎，再尝试重新打开和创建。重建成功会增加 `creates`。它仍失败时发布 LOST，拒绝新的 GENERATE。`/new` 的提示根据返回的创建次数告诉用户是否重装权重。 [RESET 实现](../../../gpgpu-chat/worker.c#L329)、[/new 的提示](../../../gpgpu-chat/host/cli.py#L64)

## 6. 输出排版和性能路径

### 6.1 右侧等待日志是怎么保留的

~~~text
Client.hello() / Client.generate()
└── 每约 30 秒触发 log("waiting", phase, elapsed_ns)
    ├── cli.log() 先写业务 JSONL
    └── Terminal.event()
        └── Terminal.status()
            ├── 同一个 TTY：算终端宽度、消息宽度、当前正文列
            └── stderr 补空格，追加一整行；下一段正文从左侧继续

Client 收到 TOKEN → CLI on_token() → TextStream.put()
└── Terminal.write_answer()
    ├── stdout 写正文
    └── 同一个 TTY 时更新当前显示列
~~~

状态行的起点是 `max(0, 终端列数 - 1 - 状态文字宽度)`，额外留一列防止折行。如果正文占用太多列，状态另起一行。中文宽字符按两列处理，组合字符等按零列处理。每条等待日志追加一行并保留，没有回退光标或擦除旧行。管道或文件输出退回普通文本，正文在 stdout，显示用空格和状态在 stderr。 `/stats` 属于用户命令结果，终端上是中文表格，非 TTY 为 JSON。 [列宽与日志](../../../gpgpu-chat/host/terminal.py#L23)、[回答输出](../../../gpgpu-chat/host/terminal.py#L96)、[统计显示](../../../gpgpu-chat/host/cli.py#L76)

### 6.2 默认优化分别落在哪一层

| 选择 | 位置 | 改变的成本 |
| --- | --- | --- |
| `--qemu-build optimized` | Host 选择 `build-inference/` | 推理版设备代码用独立优化构建，`debug` 可选原路径 |
| `--queue-scheduling auto` | 优化版解析为 eager，调试版解析为 idle | 带工作时及时安排设备按预算续跑，减轻旧空闲续跑的等待 |
| `--strategy pooled` | guest 选择 pooled ELF | 在 direct 参数和因果裁剪基础上，允许复用一个已完成的 SYSTEM 参数页 |
| `--strategy causal` | guest 选择 causal ELF | DirectArgs 与可见 KV 裁剪，关闭页缓存 |
| `--strategy direct` / `snapshot` | guest 选择基础 ELF 或 snapshot ELF | direct 用值参数，保留完整 Tk 对照。snapshot 再关闭 direct |

`engine_pooled.c` 的 `__wrap_chat_engine_open()` 是链接器 `--wrap=chat_engine_open` 选中的函数。先用 `__real_chat_engine_open()` 建好模型，再开 `gpgpuLlmCausalBounds(...,1)` 和 `gpgpuSetLaunchCache(...,1)`，失败释放引擎。每个算子依然提交并等待 fence，参数页在安全完成之后才可复用。模型的权重驻留由引擎的 AUTO 策略另行决定。`6_REQUEST_PROFILE` 的 `weight_upload_total` 指大权重 provider，runtime 的 `h2d_total` 还含 Embedding、输入等拷贝。 [策略选择](../../../gpgpu-chat/host/demo.py#L17)、[链接方式](../../../gpgpu-chat/Makefile#L16)、[pooled 包装](../../../gpgpu-chat/engine_pooled.c#L8)、[性能原始记录](../../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)

## 7. 调试、验证与阅读路线

### 7.1 从日志判断现在卡在哪一层

~~~bash
# Host 终端 1。已经部署阶段 6 镜像时，指定一个还不存在的运行目录。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
bash gpgpu-chat/scripts/启动聊天演示.sh --run-dir /tmp/gchat-study-chat

# Host 终端 2。观察握手、token、DONE、错误与等待心跳。
tail -F /tmp/gchat-study-chat/chat.jsonl

# 为便于比较，最好在 Host 终端 3 看 guest 串口、权重装载和退出日志。
tail -F /tmp/gchat-study-chat/guest.log
~~~

| 看到的现象 | 从哪里读 |
| --- | --- |
| QEMU 尚未启动 | 先看 Host 终端。ModelText 校验资产发生在 VM 启动前。若已建运行目录，`attempt.json` 提供实际 QEMU 命令、模式、内核和产物摘要 |
| 有 Buildroot 登录提示，暂时无第一个 token | 在 JSONL 区分 LOADING、ready、prefill。装载时看 `6_MODEL_CREATE` 的 tensor verify/pack/upload/map，进入 prefill 后再看 worker 请求时延 |
| JSONL 有首个 token，屏幕还没有字 | 比较 `first_visible_text`，到 TextStream 检查特殊 token 或尚未拼齐的 UTF-8 |
| 第二问很慢 | 对照 `input.base_tokens`、`input.suffix` 和 DONE 的 `reused_tokens`，确认前缀命中情况 |
| 取消后还在等待 | 等 `done.reason=stopped` 或 ERROR，STOPPING 只确认接受停止 |
| 退出是否清理完成 | 串口找 `6_WORKER_CLOSED`、`6_WORKER_EXIT`、`6_WORKER_RESOURCES_END`。实际业务失败再看 `application_outcome` |

业务事件、串口日志、产物身份分别用于上述定位。若只想查 PCI 和通道名，可以在手工启动的 **guest root shell** 中运行下列命令。自动启动的 Host 聊天终端直接用 JSONL 和串口日志。 [运行日志与通道](../../../gpgpu-chat/README.md)、[guest 退出监督](../../../gpgpu-chat/scripts/guest-start.sh#L37)

~~~sh
# Guest：看 GPGPU PCI 设备、BAR 和绑定的 accel 驱动。
lspci -nnk -s 00:04.0
lspci -vv -s 00:04.0
readlink /sys/bus/pci/devices/0000:00:04.0/driver
ls -l /dev/accel/

# Guest：查 gpgpu.chat 对应的虚拟串口。实际 /dev/vport 编号由内核分配。
for name in /sys/class/virtio-ports/*/name; do
    printf '%s ' "$name"
    cat "$name"
done

# Guest：先确保 debugfs 已挂载，再读设备作业和资源统计。
grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs none /sys/kernel/debug
cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats
~~~

### 7.2 先跑哪类测试

| 测试 | 能验证什么 |
| --- | --- |
| [test_demo.py](../../../gpgpu-chat/tests/test_demo.py)、[test_cli.py](../../../gpgpu-chat/tests/test_cli.py) | 同一 socket 交接、启动参数、单次与连续模式、故障后的退出 |
| [test_text_session.py](../../../gpgpu-chat/tests/test_text_session.py)、[test_protocol_worker.py](../../../gpgpu-chat/tests/test_protocol_worker.py) | 模板与分词、Unicode 流式解码、历史截断、半帧/多帧、取消、重新打开。worker 运用 fake engine 复现异常边界 |
| [worker-publication-test.c](../../../gpgpu-chat/tests/worker-publication-test.c) | 确定性检查 `busy` 和 state 同步发布 |
| [run_acceptance.py 的 tiny](../../../gpgpu-chat/scripts/run_acceptance.py#L247) | 真实 QEMU 诊断内核、GPU 小模型、反复 RESET、取消与两次 VM 生命周期 |
| [tiny_disconnect](../../../gpgpu-chat/scripts/run_acceptance.py#L278) | 首 token 后断连接，按 dispatch 证明命中下一步在途窗口，再核对资源清理 |
| [run_acceptance.py 的 chat](../../../gpgpu-chat/scripts/run_acceptance.py#L99)、[engine_verify.c](../../../gpgpu-chat/tests/engine_verify.c) | 完整 Instruct 问答及同量化参考数值。verified ELF 与日常 worker 分开，普通回答由真实模型计算 |

~~~bash
# Host：源码目录下执行。运行本机 socket 协议、文字、并发和控制流检查。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
make -C gpgpu-chat check

# Host：已准备诊断根盘时，在独立目录验证 QEMU 上的 tiny 生命周期和断连。
RUN=$(mktemp -d /tmp/gpgpu-chat-check.XXXXXX)
bash gpgpu-chat/scripts/运行阶段6验收.sh --group tiny --run-dir "$RUN/tiny"
bash gpgpu-chat/scripts/运行阶段6验收.sh --group tiny-disconnect --run-dir "$RUN/disconnect"
~~~

本次核对重跑了 Host 的 33 项 Python 测试和 3 个 C 检查，也用已部署的诊断镜像通过了真实 QEMU tiny 生命周期和在途断连。断连组记录 72 次 fast 作业、0 次 fallback，结束后 13 类活跃资源全部归零。完整 Instruct 问答和性能数字沿用历史冻结记录，本次未重跑。 [阶段 6 验收证据](../../实验记录/阶段6/README.md)、[优化验收证据](../../实验记录/阶段6性能优化/README.md)

### 7.3 推荐源码阅读顺序

1. **只追启动。** 从 `demo.main()` 标出 QEMU 的 `Popen()`，在 guest init 标出 `insmod`，在 worker 标出 HELLO 后的 `chat_engine_open()`。 [启动](../../../gpgpu-chat/host/demo.py#L15)、[驱动加载](../../../gpgpu-chat/scripts/guest-start.sh#L5)、[模型装载](../../../gpgpu-chat/worker.c#L312)
2. **只追一问。** 从 `Client.generate()` 对照 `request()` 和 `generate_request()`，在 [模型执行器手册](11-GPGPU-LLM架构与函数调用详解.md) 接着看单次 forward。 [Client](../../../gpgpu-chat/host/client.py#L138)、[worker](../../../gpgpu-chat/worker.c#L216)
3. **手算两轮。** 用第 4 节的 A–E 算一次 `valid`，然后找第二问 `suffix_for()` 的判断。 [前缀对照](../../../gpgpu-chat/host/session.py#L34)
4. **追一次取消或断连。** 找清楚哪个线程写 stop，哪个线程等 fence，哪里触发 reset 和销毁。 [I/O 接收](../../../gpgpu-chat/worker.c#L98)、[计算收尾](../../../gpgpu-chat/worker.c#L242)
5. **最后看性能和日志。** 对照 `demo.py` 的三个开关、`engine_pooled.c`，然后看 `Terminal.status()`。 [CLI 策略](../../../gpgpu-chat/host/demo.py#L15)、[终端排版](../../../gpgpu-chat/host/terminal.py#L51)、[阶段 6 冻结证据](../../实验记录/阶段6/README.md)

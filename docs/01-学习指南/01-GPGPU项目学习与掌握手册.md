# GPGPU 项目学习与掌握手册

[返回分类索引](README.md) · [返回文档总目录](../README.md)

适用对象：会一些 Linux 命令，能读一点 C，但面对驱动、队列、页表和模型代码还不知道从哪里开始的项目作者。

**推荐起点：先读第1—3节，接着沿第4节完成一个小任务的源码追踪，再按第5节回看历史。** 不必先读完 Linux 内核，也不必从几千行的 `gpgpu_drv.c` 第一行开始背。

这份手册负责把已有资料串成学习路线。具体协议以对应契约为准，问题现场以阶段报告和冻结日志为准。内容依据2026-11-19的代码整理；后续新增功能时，先看各仓库最新提交与能力查询结果。

## 小目录

- [1. 今天从哪里开始](#1-今天从哪里开始)
- [2. 先认清项目地图与关键词](#2-先认清项目地图与关键词)
- [3. 贯穿项目的三张图](#3-贯穿项目的三张图)
- [4. 当前源码的八站阅读路线](#4-当前源码的八站阅读路线)
- [5. 历史版本为什么这样迭代](#5-历史版本为什么这样迭代)
- [6. 怎样用Git读懂历史代码](#6-怎样用git读懂历史代码)
- [7. 深入掌握所有权、同步与错误恢复](#7-深入掌握所有权同步与错误恢复)
- [8. 必须复盘的八个真实问题](#8-必须复盘的八个真实问题)
- [9. 从现象出发的调试方法](#9-从现象出发的调试方法)
- [10. 六个循序渐进的动手实验](#10-六个循序渐进的动手实验)
- [11. 学习安排与掌握标准](#11-学习安排与掌握标准)
- [12. 按问题查文档与内核源码](#12-按问题查文档与内核源码)

## 1. 今天从哪里开始

### 1.1 第一轮只完成三件事

第一件事：读本手册第2—3节，自己画出“用户程序→运行时→驱动→QEMU设备”的图。先能把文件放到正确的层里。

第二件事：打开 [gpgpu-smoke.c](../../gpgpu-runtime/tests/gpgpu-smoke.c)，先只读 `upload_wait()`、`download_wait()` 和 `run_vector_add()`。它们分别回答“怎么送数据进去”“怎么拿回来”“怎么发起一次计算”。机器码编码辅助函数暂时略过。

第三件事：对照第4节第2—4站，追踪一次上传或一次 vector add。每到一层，只记录四件事：**输入是什么、保存了什么状态、交给谁、出错时谁收尾。**

这一轮先不读统一内存迁移，不展开完整 Transformer，不运行几个小时的模型验收。你首先需要一个可以容纳后续知识的骨架。

### 1.2 “掌握”应当有具体产物

读完文档产生熟悉感，还不足以判断自己能不能维护项目。建议保留一个自己的学习笔记，逐步补齐：

| 产物 | 应该写得出来的内容 |
| --- | --- |
| 一张全栈图 | 一次任务经过哪些进程、哪些模块、哪些协议边界 |
| 一张地址图 | CPU指针、DMA地址、GPUVA、VRAM偏移分别由谁解释 |
| 一张生命周期表 | BO、job、页表、fence、模型、KV分别由谁持有和释放 |
| 一份历史说明 | 每阶段解决了上一阶段的什么限制，付出了什么代价 |
| 一次独立排障记录 | 现象、假设、证据、根因、修复、回归六项俱全 |
| 一个小改动 | 能补一个有意义的自有测试或小功能，并解释其兼容与清理路径 |

## 2. 先认清项目地图与关键词

### 2.1 工作区里哪些东西属于哪一层

```text
/home/yzy/work/gpgpu/
├── GPU-guide/                         camp 实验手册、硬件手册和参考资料
├── gpgpu-software-stack/              软件栈正本、协议、测试、学习报告
│   ├── gpgpu-kmd/                    阶段2旧版：misc/cdev驱动
│   ├── gpgpu-accel/                  当前主线：DRM/accel驱动
│   ├── gpgpu-runtime/                用户态内存、提交、等待接口
│   ├── gpgpu-ops/                    算子契约、计算包、算子组织
│   ├── gpgpu-llm/                    层执行器、权重存储、KV、模型接口
│   ├── gpgpu-chat/                   文字问答、host/guest通信、常驻worker
│   ├── include/                      公共UAPI与设备协议头
│   └── docs/                         项目文档总目录
│       ├── 00-项目计划书.md          总体目标和阶段路线
│       ├── 01-学习指南/              概念、源码路线与调试
│       ├── 02-接口协议/              ABI、UAPI、计算与模型合同
│       ├── 03-实现与复审/            按阶段排列的实现与问题记录
│       ├── 04-项目规划/              实现计划、架构决策、交接记录
│       ├── 05-项目总结文档/          阶段复盘、失败分析和面试
│       └── 实验记录/                 原始日志与冻结证据
├── qemu-camp-2026-exper-Mryzyyzy/
│   ├── hw/gpgpu/                     被模拟的GPU设备与执行器
│   └── tests/qtest/                  设备行为测试
├── linux-7.2/                        guest内核及其框架实现
└── buildroot-2025.02/                guest根文件系统、交叉编译工具链
```

`GPU-guide`、软件栈和QEMU各有自己的Git历史。Linux、Buildroot负责提供运行环境；是否有本地改动，要在各自目录检查，不能拿一个仓库的HEAD代替整个系统版本。

这里有三个必须记住的区分：

- **旧驱动与当前驱动**：`gpgpu-kmd` 生成旧 `gpgpu.ko`，主要学习入口是 `/dev/gpgpu0`；`gpgpu-accel` 生成当前 `gpgpu_accel.ko`，使用 `/dev/accel/accel*`。两者匹配同一个设备，不应同时接管同一块PCI设备。
- **DRM与accel**：当前驱动使用DRM提供的GEM、同步、调度和GPUVM基础设施，以accel设备节点提供计算能力；项目没有实现显示器、显卡桌面输出那条链。
- **guest CPU与模拟GPU**：guest运行x86_64 Linux；教学GPU执行器解释RV32指令。QEMU设备及fast后端最终仍由宿主CPU执行，当前没有实体GPU加速。

### 2.2 先理解这些词，不要求背缩写

| 词 | 先这样理解 | 项目里的具体对象或动作 |
| --- | --- | --- |
| KMD | 在Linux内核里替应用管理GPU的驱动 | `gpgpu-accel/`，负责权限、内存、提交、同步与恢复 |
| runtime / UMD | 应用调用的用户态封装层 | `gpgpuOpen()`、`gpgpuMalloc()`、`gpgpuWait()` |
| UAPI | 用户态与内核之间约定的数据结构和操作 | `ioctl()`传入的BO创建、VM_BIND、SUBMIT结构 |
| 设备ABI | 驱动与设备之间约定的二进制格式和行为 | MMIO寄存器、descriptor、页表、完成和错误字段 |
| BO | 一份被驱动管理的缓冲区对象 | 权重、输入、输出、代码或参数的存储载体 |
| handle | 当前打开文件中引用BO的编号 | 不是物理地址；不能拿另一个文件里的同号handle直接用 |
| job | 一次被跟踪的工作及其依赖和资源 | COPY、COMPUTE、VM_BIND等接受后的任务 |
| descriptor | 设备能够读取的一条命令记录 | ring中描述DMA、计算等操作的二进制结构 |
| ring | 首尾循环使用的命令数组 | 驱动往guest RAM中写，QEMU通过PCI DMA读取 |
| doorbell | 通知设备“我发布了新命令”的入口 | 向BAR4写32位尾指针；不是把整段数据写进BAR4 |
| queue | 排队与执行的整体机制 | 可以指软件调度队列或设备ring，阅读时要看上下文 |
| fence | 带成功/失败终态的完成凭据 | 等待任务、组织依赖、让外部知道任务已结束 |
| GPUVA / GPUVM | GPU使用的虚拟地址及管理它的机制 | VM_BIND建立GPUVA→SYSTEM或VRAM的映射 |
| backing | 对象真正存放数据的底层存储 | SYSTEM页、显存槽等；对象还在不代表backing始终不变 |
| epoch / generation | 用来辨别旧状态的代次编号 | reset后旧任务、旧KV或旧页表身份不能继续混用 |
| fast backend | 针对已注册计算包的快速执行器 | 仍经过原提交、访存、故障、完成协议；未知包走相应拒绝/回退规则 |

进阶术语放到对应代码旁边学：GEM是DRM的内存对象框架；PRIME/dma-buf让缓冲区通过fd共享；`dma_resv`记录对象相关的同步依赖；HMM协调CPU内存映射与设备访问。后面会逐项用到。

### 2.3 现有老文档该怎样读

[GPGPU代码阅读入门](01-阶段2-KMD与UMD/15-GPGPU代码阅读入门.md)主要讲阶段2：旧UAPI、旧驱动、旧节点与旧WAIT/REAP路径。用它理解基础概念很合适；学习当前主线时，换用本手册的accel路线。

阶段报告中“还没有实现”“下一步开始”的句子描述的是**写报告当时**。判断今天的状态，先看最新状态说明，再看源码、能力查询和对应验收范围。不能把历史报告里的默认值当成当前默认值。

### 2.4 看代码之前，把源码、构建产物和索引分开

`.c/.h`是第一阅读对象，Makefile和脚本解释怎样构建/部署；`.o/.ko/.cmd`、生成头、`compile_commands.json`属于构建与工具链信息。`.cmd`记录编译命令和依赖，通常不需要逐个阅读，但生成clangd数据库时会用到。

驱动产物放在各自 `build/`，Linux使用单独输出目录，QEMU调试与推理构建分开。VS Code可以隐藏产物目录来专注源码；不要为了让目录清爽反复clean当前正在依赖的生成头和索引。

如果F12跳不过去，先检查该C文件对应的真实编译参数和生成头，而不是立即给代码补一个声明。当前accel目录的 `.clangd` 读取 `build/compile_commands.json`；内核源文件还需要内核自己的数据库。已经配置/编译好匹配内核后，可以这样更新驱动索引：

```bash
# host：KDIR必须选实际配套的内核输出目录；此处举阶段4B普通内核为例。
# 目标会先增量编译模块，再从Kbuild的.cmd记录生成驱动clangd数据库。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4b0 compile_commands
```

两份设备协议头也不要误当垃圾文件：QEMU侧在 `hw/gpgpu/`，软件栈公共副本在 `include/hw/`，相应布局/一致性测试维护它们的合同。改协议时沿测试核对双方，不能只改编辑器当前打开的一份。

## 3. 贯穿项目的三张图

### 3.1 一次小计算怎样往下走，又怎样回来

```text
guest测试程序：准备A、B，要求C=A+B
    ↓ 调用C接口
runtime：分配BO、建立GPUVA映射、上传数据、提交计算
    ↓ ioctl：用户态进入内核
DRM/accel驱动：校验参数和访问权限、保存引用、收集依赖
    ↓ DRM scheduler安排任务
驱动：发布descriptor → 更新tail → 写BAR4 doorbell
    ↓ MMIO进入设备模型
QEMU：消费ring → 选择执行后端 → 按GPU页表访问数据
    ↓ 计算完成或发生错误
设备：更新完成/错误状态 → 发送MSI-X通知
    ↓ IRQ或轮询检查完成状态
驱动：使相关fence进入终态，按生命周期回收资源
    ↓ runtime等待并做CPU端收尾
测试程序：得到可读取的C，与CPU reference比较
```

**提交成功、设备执行结束、CPU可以安全读结果，是不同的时刻。** 例如D2H的设备搬运结束后，runtime仍可能需要把暂存区内容交付给调用者。读源码要同时追“执行线”和“清理线”。

MSI-X是设备发出的消息中断；它负责提醒内核来检查。完成是否成功，仍要看完成序号、错误状态和fence终态。不能把“中断来过”直接当成“数据正确”。

### 3.2 地址到底分几种

以一块SYSTEM缓冲区和一块VRAM缓冲区为例：

```text
guest应用的CPU指针
    └─ guest CPU页表 ─→ guest RAM物理页
                          ↑
                 Linux DMA API提供设备可用地址
                          ↑
GPUVA ─→ 本项目GPU页表 ─→ SYSTEM DMA地址
                     └─→ VRAM存储偏移

guest CPU物理地址中的BAR窗口 ─→ QEMU设备MMIO/显存访问入口
```

| 地址或编号 | 由谁解释 | 最容易误用的地方 |
| --- | --- | --- |
| CPU虚拟地址 | 当前guest进程与CPU页表 | 直接写进普通DMA descriptor并不等于设备能访问 |
| guest物理地址 | guest物理资源图、QEMU内存系统 | `/proc/iomem`列的是这类资源，不是应用指针 |
| DMA地址 | Linux DMA API与设备的DMA地址空间 | 可能经IOMMU映射；不能假定等于CPU物理地址 |
| GPUVA | 当前GPU上下文的GPU页表 | 同一数值在不同context可以指向不同BO |
| VRAM offset | 本设备显存存储 | 是存储内部偏移，不等于CPU BAR基址或GPUVA |
| BO handle | 当前DRM文件的对象表 | 是查对象的编号，不可参与地址加减 |
| BAR基址＋寄存器偏移 | guest CPU的MMIO访问 | PCI配置空间不在这个BAR寄存器偏移体系内 |

IOMMU与GPUVM是不同层次的翻译。驱动通过DMA API与平台DMA映射机制衔接；当前普通Q35演示不因此自动证明启用了或测过IOMMU隔离。先学会不混用地址，再研究某次启动是否配置了IOMMU。

另一个关键点：**显存存储容量、GPUVA窗口大小、宿主实际物理内存占用，是三件事。** 当前启动显存可配64MiB—16GiB，宿主backing按访问逐步占用；GPUVA仍有32位窗口约束，通过storage/view分离管理大存储。它不是运行中热扩容，也不代表设置16GiB后所有访问都不需要宿主RAM。

可以手算一个本项目的GPU页表例子：`GPUVA=0x00401234` 的高10位索引是1，中间10位索引是1，页内偏移是 `0x234`。设备先读取 `root + 1×8` 的一级项，再读取二级表 `table + 1×8` 的叶项，检查权限后访问对应页的 `+0x234` 字节。每项8字节、每表1024项，因此表占8KiB；**4KiB数据页不意味着每张页表也必须4KiB**。对照设备ABI v2和page walk代码逐步验证。

### 3.3 一次文字问答怎样用到整个项目

```text
WSL终端输入中文
  → host Python：聊天模板、tokenizer、历史与协议
  → virtio-serial：host/guest之间传消息
  → guest常驻C worker：拥有模型，安排一次生成
  → gpgpu-llm：逐层执行，管理权重、activation和KV
  → gpgpu-ops：把算子组织成计算包与任务
  → runtime → DRM/accel → ring → QEMU fast backend
  → GPU计算logits和选token → worker返回token ID
  → host增量解码UTF-8 → 终端显示文字
```

token是模型使用的文字编号单位，不等于一个汉字。logits是词表中每个候选token的分数；KV是历史token计算得到、后续attention会使用的键和值。

当前展示使用完整24层Qwen2.5-0.5B-Instruct、greedy生成和256上下文。mixed策略包含24个INT4矩阵，其余权重按冻结策略存储；不能说成整个模型全INT4。host负责文字和编排，独立CPU模型用于验收参考，正常问答不会拿参考答案替代GPU结果。

## 4. 当前源码的八站阅读路线

每站都按“先读一个测试→看接口→找实现→回到测试”的顺序。遇到不属于当前问题的分支，先写到待查清单里，避免无限追调用。

### 第1站：设备为什么能被Linux看到

**先读**：[寄存器手册](04-GPGPU寄存器手册.md)、[驱动加载前后对比](05-加载驱动前后PCI状态对比.md)。

**再看源码**：

- QEMU [gpgpu.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c)：设备realize、PCI身份、BAR注册、`msix_init()`。
- QEMU [gpgpu.h](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.h)：设备状态与寄存器命名。
- 当前驱动 [gpgpu_drv.c](../../gpgpu-accel/gpgpu_drv.c)：`gpgpu_probe()`、`gpgpu_open()`及移除/清理路径。

这里先看懂三件事：PCI ID怎么匹配；probe怎样取得设备资源并启用DMA/IRQ；打开accel节点怎样得到本文件的上下文。`pcim_enable_device()`、`pci_set_master()`对配置空间的影响可沿[PCI配置空间与驱动反馈](06-PCI配置空间与驱动反馈.md)追到Linux/QEMU公共实现。

**掌握标准**：能解释为什么没加载驱动也能 `lspci` 看见设备，为什么Mem+不证明模型已运行，以及BAR0/BAR2/BAR4各做什么。

### 第2站：先弄懂一块缓冲区

**先读测试**：[gpgpu-bo-test.c](../../gpgpu-accel/tests/gpgpu-bo-test.c)。第一遍只挑本地BO创建、映射、访问和关闭；PRIME共享稍后再读。

**阅读顺序**：

1. [runtime公共头](../../gpgpu-runtime/include/gpgpu.h)：先认识 `gpgpu_device`、`gpgpu_buffer`和公开函数。
2. [当前UAPI头](../../include/uapi/drm/gpgpu_accel.h)：找到BO创建、MMAP_OFFSET、CPU_PREP/FINI结构。
3. [gpgpu_runtime.c](../../gpgpu-runtime/gpgpu_runtime.c)：`gpgpuOpen()`→`buffer_new()`→`bind_one()`→`gpgpuFree()`。
4. [gpgpu_gem.c](../../gpgpu-accel/gpgpu_gem.c)：实际backing、引用与释放；再看 [gpgpu_prime.c](../../gpgpu-accel/gpgpu_prime.c) 的导出/导入和CPU接管。

分清三个动作：**创建存储、把它映射给CPU、把它绑定到GPUVA**。它们不是一个动作，失败时也不是一个清理动作。

**掌握标准**：handle关闭以后，如果dma-buf、VMA或在途job仍持有引用，能解释为什么BO可能还活着。能说明CPU_PREP/FINI除了“调用一遍函数”还承担什么访问顺序约束。

### 第3站：沿一次COPY跨过用户态与内核

**先读测试**：[gpgpu-smoke.c](../../gpgpu-runtime/tests/gpgpu-smoke.c) 的 `upload_wait()`、`download_wait()`。

在 [runtime](../../gpgpu-runtime/gpgpu_runtime.c) 中沿 `gpgpuMemcpyH2D()` / `gpgpuMemcpyD2H()`→`transfer()`→`copy_fence()`→`gpgpuWait()`→`finish_job()`阅读。注意用户指针、SYSTEM暂存BO、GPUVA和最终目标之间的数据关系。

在 [gpgpu_sched.c](../../gpgpu-accel/gpgpu_sched.c) 中查 `gpgpu_copy_ioctl()`、`formal_publish()`、`gpgpu_job_publish()`、`gpgpu_run_job()`。第一次只追正常COPY，不展开managed、测试门闩和迁移分支。

在QEMU [gpgpu.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c) 中查 `gpgpu_doorbell_write()`→`gpgpu_queue_bh()`→描述符分发及相应COPY/DMA分支→`gpgpu_raise_irq()`。不同版本的命令格式与GPUVA访问路径不同，别强行把当前COPY等同于旧版单个DMA descriptor。

**掌握标准**：画出H2D与D2H的数据箭头，指出谁持有暂存BO、什么时候CPU拿到结果，以及DMA地址在哪一层产生。

### 第4站：跟完一次COMPUTE和完成通知

**先读测试**：还是 `run_vector_add()`；之后再读 [gpgpu-sched-test.c](../../gpgpu-accel/tests/gpgpu-sched-test.c) 和 [gpgpu-completion-test.c](../../gpgpu-runtime/tests/gpgpu-completion-test.c)。

**沿两条线同时阅读**：

| 线 | 入口与关注点 |
| --- | --- |
| 执行线 | runtime `gpgpuLaunchKernel()` / `gpgpuLaunchValues()`→驱动 `gpgpu_submit_ioctl()`→依赖与发布→`gpgpu_run_job()`→设备COMPUTE分支→后端 |
| 终态线 | 设备完成序号/IRQ→驱动 `gpgpu_irq()`、`gpgpu_complete()`→scheduler与独立完成fence→`gpgpu_job_free()`及资源释放→runtime等待/收尾 |

先看 [gpgpu_backend.h](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_backend.h) 的接口，再看 [gpgpu_core.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c) 的builtin执行器。第一次只理解 `addi`、load/store、branch、`mul`、`fmadd.s` 怎样改变一个线程的状态；然后再理解warp与SIMT。

thread是一个逻辑线程，lane是warp内的位置，warp是组织线程一起推进的执行组，block是kernel启动时的一组线程。先用vector add的下标去理解它们，再研究分支和尾部lane。

**掌握标准**：解释为什么“用户拿到了job编号”不等于“任务已经算完”；能区分硬件完成、scheduler的完成和对外completion fence；能指出无限循环、非法指令和非法访存怎样变成可观察的失败。

### 第5站：理解GPUVM与页表事务

**先读**：[设备ABI v2](../02-接口协议/04-gpgpu-device-abi-v2.md)、[gpgpu-vm-test.c](../../gpgpu-accel/tests/gpgpu-vm-test.c)。

**再读**：驱动 [gpgpu_vm.c](../../gpgpu-accel/gpgpu_vm.c) 的image分配、引用、batch建表、范围权限检查；[gpgpu_sched.c](../../gpgpu-accel/gpgpu_sched.c) 的 `gpgpu_vm_bind_ioctl()` 与映射任务发布；设备 [gpgpu_vm.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_vm.c) 的page walk、TLB、SYSTEM/VRAM访问及fault。

image可以先理解成“一份有引用保护的页表快照”。为某个job准备的新映射不能偷偷改变已在运行job的视图；planned、active、job持有的快照需要分别解释。

**掌握标准**：能画一个4KiB页的两级翻译；说明PTE权限、context切换、TLB失效各解决什么问题；能解释VM_BIND为什么也需要终态和错误处理。

### 第6站：从普通BO走到统一内存

这一站分两次读，不要一次把所有迁移策略看完。

第一次读4A：先看 [阶段4A—4B总结](../05-项目总结文档/10-阶段4A-4B任务总结报告.md) 的三条执行链，再看 [gpgpu_userptr.c](../../gpgpu-accel/gpgpu_userptr.c)、[gpgpu_fault.c](../../gpgpu-accel/gpgpu_fault.c)，配合设备 [gpgpu_replay.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_replay.c)。跟踪“访问未映射页→暂停→HMM查询/准备页→建立短租期→换根/恢复→终态撤销”。

短租期是本项目控制设备访问用户页的生命周期约定：在受控时段pin/map并允许GPU访问，结束或撤销后归还。不是Linux提供了一个名字就叫lease的万能API。

第二次读4B：[gpgpu_migrate.c](../../gpgpu-accel/gpgpu_migrate.c)、[gpgpu_private.c](../../gpgpu-accel/gpgpu_private.c)，配合 [gpgpu-migrate-test.c](../../gpgpu-accel/tests/gpgpu-migrate-test.c) 和 [gpgpu-private-compute-test.c](../../gpgpu-accel/tests/gpgpu-private-compute-test.c)。跟踪“页真的迁入DEVICE_PRIVATE→GPU使用显存backing→CPU再次访问触发回迁”。

**掌握标准**：能区分普通BO、SYSTEM镜像、PRIVATE迁移；解释MMU notifier为何要求旧访问停止；说明精确重放为什么需要保存执行游标而不能随意从头再算。当前路径有低地址、范围、并发与预算限制，不应概括成任意进程指针都可直接交给GPU。

### 第7站：把算子变成完整模型

**先读**：[阶段5A—5B总结](../05-项目总结文档/12-阶段5A-5B任务总结报告.md) 第2—4节，再读对应源码。

| 顺序 | 文件 | 第一遍只看什么 |
| --- | --- | --- |
| 1 | [gpgpu_operator.h](../../gpgpu-ops/include/gpgpu_operator.h)、[计算包契约](../02-接口协议/08-gpgpu-kernel-abi-v1.md) | 算子类型、形状、参数与访问范围怎样描述 |
| 2 | [operators.c](../../gpgpu-ops/operators.c) | 校验→组织参数→enqueue→finish |
| 3 | 设备 [gpgpu_fast.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_fast.c) | 已注册包怎样识别，怎样复用原访存和终态机制 |
| 4 | 设备 [gpgpu_operators.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_operators.c)、[gpgpu_stream.c](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream.c) | 一个小矩阵乘的分块、累加、yield与故障恢复 |
| 5 | [llm.c](../../gpgpu-llm/llm.c) | Create→一层数据流→GenerateStep→Reset→Destroy |
| 6 | [qwen_storage.c](../../gpgpu-llm/qwen_storage.c) | 权重storage与当前可访问view的区别，resident/stream策略 |

先画一层：embedding/输入→归一化→Q/K/V→RoPE→attention→输出投影→残差→MLP→残差，再追完整24层和词表head。公式不熟时，先把张量形状、输入输出和复用时刻标清楚。

**掌握标准**：解释权重、activation和KV的生命周期差异；能说明分块如何控制工作量与临时内存，online attention为何不需要保留完整score矩阵；能区分低精度误差、实现数值误差和小模型回答能力。

### 第8站：回到聊天入口与性能

按下面顺序打开文件，回答过去容易困惑的“QEMU到底在哪里启动，驱动在哪里加载”：

1. [启动聊天演示.sh](../../gpgpu-chat/scripts/启动聊天演示.sh)：选择冻结Python环境，进入host入口。
2. [host/demo.py](../../gpgpu-chat/host/demo.py)、[host/launch.py](../../gpgpu-chat/host/launch.py)：选择产物、组织QEMU参数、`Popen()`启动、记录身份、回收自己的VM。
3. [guest-start.sh](../../gpgpu-chat/scripts/guest-start.sh)：作为镜像中的启动脚本挂载模型盘、加载依赖和 `gpgpu_accel.ko`、启动worker。
4. [host/session.py](../../gpgpu-chat/host/session.py)、[host/text.py](../../gpgpu-chat/host/text.py)：模板、token前缀和历史；[worker.c](../../gpgpu-chat/worker.c)：通信与计算线程、请求状态和安全停止。
5. [engine.c](../../gpgpu-chat/engine.c)→`gpgpuLlmGenerateStep()`；[engine_pooled.c](../../gpgpu-chat/engine_pooled.c)：当前聊天显式启用的参数页缓存与可见KV范围策略。

**掌握标准**：能解释连接成功与模型READY的区别；`/new`为什么不重传全部权重；最后返回的token为什么不一定已写入KV；Ctrl-C为什么需要等待安全边界。

随后读 [阶段6性能优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md) 的前3节，回到 `gpgpu_queue_continue()`、runtime参数页缓存和推理构建脚本验证机制。终端右侧日志保留是显示行为，不是计算加速机制。

## 5. 历史版本为什么这样迭代

### 5.1 先建立一条“问题推动设计”的时间线

历史最值得看的不是文件数量增长，而是**上一版本已经会做什么、还缺什么保证、下一阶段新增了哪种抽象**。

下表的 `S` 表示软件栈仓库，`Q` 表示QEMU仓库。提交是阅读锚点，不是每阶段唯一一次提交，也不自动构成可以混搭运行的版本组合。

| 阶段 | 上一阶段的限制→本阶段解决的事 | 新认识的核心对象 | 阅读锚点与学习报告 |
| --- | --- | --- | --- |
| 0 | 先证明设备枚举、BAR、寄存器、SIMT与基本执行正确 | PCI设备、MMIO、解释器 | Q `3e630c9`、`1e7355c`；[阶段0报告](../05-项目总结文档/03-阶段0任务总结报告.md) |
| 1A | 单次寄存器启动难组织连续工作→guest RAM ring、doorbell、DMA、真实MSI-X及边界错误 | descriptor、head/tail、seqno | Q `9e893be`；[阶段1A报告](../05-项目总结文档/04-阶段1A任务总结报告.md) |
| 1B | 能提交不等于能表达实用计算→ISA补全、backend接口、参数契约与基础算子 | kernel args、backend ops | Q `415b88c`；[阶段1B报告](../05-项目总结文档/05-阶段1B任务总结报告.md) |
| 2 | 手工MMIO缺少应用接口与资源管理→树外KMD和runtime闭环 | 文件上下文、BO handle、job、WAIT/REAP | S `3ac02b1`为拆分后初始快照；[阶段2报告](../05-项目总结文档/06-阶段2任务总结报告.md) |
| 3A/3B/3D-1 | 自有cdev框架扩展成本高→DRM/accel、GEM/PRIME和设备两级页表 | GEM、dma-buf、GPUVM | S `bca22ef`、`c969e50`；Q `5612418`；[前半阶段报告](../05-项目总结文档/08-阶段3A-3B-3D1任务总结报告.md) |
| 3C/3D-2/3E | 有对象和页表还缺依赖、事务与正式地址接口→scheduler/fence、多context、VM_BIND与runtime迁移 | dma_resv、syncobj、页表快照 | S `38917f1`、`10d0dc0`；Q `97b55b3`；[后半阶段报告](../05-项目总结文档/09-阶段3C-3F任务总结报告.md) |
| 3F与复审 | 功能通过不覆盖关闭、拔除、超时→恢复、可观察性、外部完成对象寿命修复 | 独立completion、LOST、epoch | S `97ed341`、`f2381a4`；[阶段3完整报告](../05-项目总结文档/07-阶段3任务总结报告.md) |
| 4A | 普通BO不能自动反映进程地址空间变化→HMM镜像、可恢复缺页、并发撤销 | notifier、短租期、replay | S `cdcd653`→`61c9ace`→`b9eb85a`→`0143740`；Q `6372678`；[阶段4报告](../05-项目总结文档/10-阶段4A-4B任务总结报告.md) |
| 4B | 只镜像SYSTEM还不是真实迁移→DEVICE_PRIVATE、CPU回迁、采样和有界策略 | 页所有权、迁移槽、CPU fault-back | S `a9bb21a`→`ab014cf`→`a147ab6`→`caf3949`，复审 `513d503`；[阶段4报告](../05-项目总结文档/10-阶段4A-4B任务总结报告.md) |
| 5前置/5P | 64MiB存储限制真实模型→启动显存配置、稀疏backing、storage/view | 存储容量与地址窗口分离 | S `b436bb9`；Q `a626f56`；[5前置报告](../05-项目总结文档/11-阶段5前置任务总结报告.md) |
| 5A | 逐条解释执行不适合真实模型规模→固定计算包、fast、算子库、量化与tiny层执行 | 有界tile、数值契约、工作区 | S `a3bd9cf`→`92c5ff7`→`cc6b7a2`→`1ecf9f2`→`d2c69aa`；[阶段5报告](../05-项目总结文档/12-阶段5A-5B任务总结报告.md) |
| 5B | 随机tiny不足以证明模型可运行→真实冻结资产、完整Qwen、质量门禁、性能及恢复 | 权重布局、KV、模型提交点 | S `edd913c`→`65e4343`→`408e31e`→`227e9b0`，复审 `a5bb999`；[阶段5报告](../05-项目总结文档/12-阶段5A-5B任务总结报告.md) |
| 6 | token数值验证还不能直接问答→文字层、常驻worker、会话账本与停止协议 | request、epoch、READY/DONE | S `7a1bd2e`；[阶段6报告](../05-项目总结文档/13-阶段6任务总结报告.md) |
| 6后续性能 | 能问答但分钟级开销很大→O2推理构建、有界立即续跑、已完成参数页复用 | 构建身份、BH调度、缓存寿命 | S `c748eaf`；Q `604d0d9`；[性能优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md) |

**未纳入已完成主线的内容**：阶段4.5 Vortex simx按你的要求跳过；RDMA是可选阶段7。阶段4统一内存是有边界的实验实现，不应与生产硬件完整SVA能力画等号。

### 5.2 回看历史的推荐顺序

建立当前全栈图之后，按 `0→1A→1B→2→3→4→5P→5A→5B→6→性能` 看历史。每阶段只做一张卡片：

```text
阶段：
前一版本已能做什么：
新场景暴露什么限制：
本阶段增加的接口/状态/所有权：
一次真实失败与证据：
为什么采用现在的方案，代价是什么：
哪些行为仍未支持：
对应仓库、提交和验证产物：
```

例如阶段3的卡片不应只写“用了DRM框架”。要写明：GEM管理对象、PRIME共享backing、scheduler组织依赖、GPUVM管理映射；这些机制仍需要驱动实现权限、硬件提交、完成回报和清理规则。

### 5.3 旧版要学什么，哪些实现不用照搬

旧cdev版非常适合学“应用→ioctl→BO→DMA→ring→IRQ→等待”的最小闭环。当前accel版适合学习资源共享、同步组合、映射事务与生命周期。先看旧版会更容易理解为什么后来需要框架。

不要把旧WAIT/REAP语义、旧节点路径、阶段1寄存器启动方式直接套到当前聊天。当前模型也没有绕过驱动直接调用设备数学函数；只是设备计算后端从逐指令解释扩展到了已注册的fast执行。

## 6. 怎样用Git读懂历史代码

### 6.1 先选对仓库，再看一个问题

下面全部在**WSL宿主机**执行。先检查工作区，阅读历史不需要改当前分支。

```bash
# 进入软件栈；这里的提交号只解释这个仓库。
cd /home/yzy/work/gpgpu/gpgpu-software-stack

# 查看当前分支与未提交文件；保留正在写的代码和学习笔记。
git status --short --branch

# 按时间顺序看软件栈如何演进，先读标题即可。
git log --reverse --format='%h %s'

# 查看阶段3生命周期修复涉及哪些文件，不先展开全部日志。
git show --stat f2381a4

# 只比较修复前后调度实现；^表示这个提交的父提交。
git diff f2381a4^ f2381a4 -- gpgpu-accel/gpgpu_sched.c

# 只读历史版本中的这个源文件；不会覆盖当前源文件。
git show f2381a4:gpgpu-accel/gpgpu_sched.c | less
```

`less`里按 `/关键词` 搜索、`n`找下一处、`q`退出。看diff时，`-`是旧版本删除的行，`+`是新版本加入的行；先找结构或行为变化，不必逐行数注释。

### 6.2 想知道一个设计什么时候出现

```bash
# 仍在软件栈：查看某个文件的修改历史。
git log --oneline -- gpgpu-runtime/gpgpu_runtime.c

# 查“这个字符串的出现次数发生变化”的提交，定位独立完成fence引入。
git log --oneline -S 'gpgpu_done_alloc' -- gpgpu-accel/gpgpu_sched.c

# 查补丁行中匹配这个表达式的提交，适合找重构和名称变更。
git log --oneline -G 'done_context|done_seqno' -- gpgpu-accel/gpgpu_sched.c

# 看各行最后一次修改；再用git show读原因，不能只凭作者或行号下结论。
git blame -- gpgpu-runtime/gpgpu_runtime.c | less

# 到QEMU仓库看同一阶段的设备变化；软件栈提交号不能在这里混用。
cd /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy
git show --stat 604d0d9
git diff 604d0d9^ 604d0d9 -- hw/gpgpu/gpgpu.c
```

`-S`和`-G`帮助你找候选提交，提交正文、源码和阶段记录一起解释动机。有些阶段总结是在代码完成后才补写，Git作者时间也不等于该次测试实际开始时间。

软件栈拆仓后的初始提交 `3ac02b1` 已经带有阶段2的实现，它不是阶段0的空项目。找早期设备演进要看QEMU历史，找计划演变要看 `GPU-guide`；不能因为新仓库没有旧提交就说旧阶段没有发生。

### 6.3 需要对照整个旧目录时

使用独立worktree可以同时打开旧代码与当前代码。下面只是建立**历史源码阅读副本**，不自动准备匹配的内核、根盘和模型。

```bash
# WSL宿主机：从软件栈仓库建立阶段3修复后的只读学习起点。
cd /home/yzy/work/gpgpu/gpgpu-software-stack

# 目标目录必须尚不存在；--detach不改变当前main分支。
git worktree add --detach ../gpgpu-stack-history-3f f2381a4

# 列出各工作树与对应提交，确认当前开发目录仍在原分支。
git worktree list
```

在VS Code另开这个目录，对照当前实现看。历史worktree仍然可以编辑，“只读学习起点”是使用方式，不是文件系统强制只读。

要**运行**历史版本，至少核对软件栈/QEMU提交、Linux配置与镜像、模块与worker、设备启动属性、模型/布局/参考资产、测试脚本版本。看对应证据中的 `attempt.json`、manifest及实际命令。不能只checkout一个C文件就宣称重现了某次完整模型实验。

模型、镜像、ELF和部分本地源码归档被Git忽略，不会随克隆自动回来。有条件重建时按该阶段记录准备；没有产物时仍可做源码对照，但要把“阅读过”与“实际复现过”分开记录。

## 7. 深入掌握所有权、同步与错误恢复

### 7.1 对每个对象连续追问五次

看一个结构体时，先别背所有成员。问：谁创建？谁持有引用？谁可以修改？什么时候设备不再访问？最后谁释放？

| 对象 | 重点追踪的关系 | 典型错误 |
| --- | --- | --- |
| BO / GEM对象 | handle、VMA、dma-buf、job分别持有引用 | 关handle就释放backing，导致在途访问悬空 |
| DMA mapping | pin、map、设备使用、unmap、unpin成对 | 页还在，但DMA映射已撤销；或只unpin漏unmap |
| 页表image | planned、active、在途job各持有哪份 | 更新新映射时破坏旧job看到的映射 |
| job | 准备、发布、运行、终态与异步释放 | 未发布失败却按已发布扣账；重复signal或遗漏释放 |
| completion fence | 外部fd可以比job、设备和模块活得久 | fence对象还在，回调依赖的scheduler已释放 |
| managed租期 | 用户地址代次、页引用、DMA映射和暂停状态 | 只看到软件引用还在，就误以为硬件已停止旧访问 |
| 模型与KV | 权重常驻，KV随会话有效前缀变化 | 失败后把部分写入当作完整有效历史 |
| 参数缓存页 | 在途独占，成功收尾后才可复用 | 旧job未终态，新任务已经覆盖参数 |

### 7.2 同步要回答“谁必须先发生”

ring使用 `dma_alloc_coherent()` 时，拿到的是CPU访问地址和设备DMA地址两种值。一致性分配减少显式cache维护的需要，发布descriptor仍要遵守内存顺序；它不替你决定“数据先可见，还是doorbell先可见”。`kzalloc()`只提供普通内核内存，合适的缓冲区可以通过正确DMA map协议供设备访问，不能直接把返回指针当DMA地址，也不能把所有普通内存都当成可任意DMA的存储。

建议亲手画这些先后关系：

1. 完成descriptor内容和必要内存顺序保证，才能发布tail并敲doorbell。
2. 设备写完成数据和状态，驱动确认终态后，CPU才能按协议接管结果。
3. GPU旧访问已暂停/停止，才能撤销DMA映射、解除pin或迁移backing。
4. 对外完成状态不能继续依赖即将释放的job/scheduler/模块代码。
5. 依赖收集和资源引用准备完成，才能把job一次发布给执行系统。
6. 全部层、输出和必要校验成功后，才能推进模型有效KV前缀。

`mutex`、spinlock、fence、引用计数分别解决不同问题：锁协调并发修改；fence表达异步任务完成与依赖；引用计数保证对象存活。对象活着不代表内容有效，也不保证设备已经停止访问。

### 7.3 错误应该按接受边界分类

| 失败发生在哪里 | 该怎样思考 |
| --- | --- |
| 参数检查或任务接受之前 | 尚未交给设备，可按合同释放准备资源；不必把所有ENOMEM都判成设备丢失 |
| 内核已经接受，但导出完成fd失败 | 用户态无法再假定“什么都没发生”；当前runtime进入LOST并保留首个错误 |
| 设备已执行部分写入后失败 | 不能把逻辑状态发布成成功；模型需要poison/reset或重新创建 |
| 外部对象仍被持有时设备移除 | 应得到可观察终态，引用与回调寿命必须独立处理 |

LOST表示这个运行时实例不能再安全推断设备/映射状态，不是“再试一次ioctl就一定能修好”。模型Reset、runtime重开和设备reset也不是同一种操作。

### 7.4 算法亮点要连同代价一起讲

| 设计 | 它减少了什么或保证了什么 | 需要同时说明的代价 |
| --- | --- | --- |
| ring与有界BH执行 | 批量承载命令，每轮让出主循环 | 必须处理full/overflow、发布顺序、预算与恢复 |
| 不可变页表快照 | 在途job拥有稳定视图，映射更新可事务化 | 建表/引用/回收有成本，小view和复用策略会影响性能 |
| 每file有序fence时间线 | 同一有序队列的依赖能够归并 | 序号必须按实际发布顺序，不能跨无序entity随意共用 |
| 分块与online attention | 控制工作量、临时存储和可恢复状态 | 分块过小会放大提交/建表开销；误差与累加顺序要受控 |
| 采样LRU与有限预取 | 在预算内尝试改善页面驻留和局部性 | 少fault不保证更快，过度迁移可能反而变慢 |
| 已完成参数页缓存 | 避免频繁创建/绑定/销毁同样大小的参数页 | 要维护成功终态、CPU接管、并发独占和LOST清理 |
| 权重storage/view分离 | 大显存存储可用小GPUVA窗口访问 | 窗口切换、映射与布局策略需要可测量地选择 |

这些设计的共同学习点是：明确机制与策略的边界，先有简单正确的基线，再用有开关、能对照的优化改变局部成本。

## 8. 必须复盘的八个真实问题

读每个案例都写下：**如果只看最后一句PASS，会漏掉什么；哪条证据排除了原来的猜测。** 以下是项目已有记录中的问题，不是要求你在日常聊天VM上重新注入故障。

### 8.1 完成fd还活着，scheduler已经释放

**现象**：应用测试曾打印通过，KASAN却报告 `drm_sched_fence_get_timeline_name` 的use-after-free。

**定位**：专门构造“只剩sync_file”的生命周期：移除设备、关闭其他引用后，再查询完成fd。旧测试仍间接保住scheduler，没覆盖这一边界。

**根因与修复**：外部fd引用了scheduler内部fence，名称回调还访问已经释放的scheduler。改成独立对外completion fence，并处理跨模块卸载的锁与回调寿命。

**还要看后续失败**：最初每job分配context，让依赖大量累积；最终按每file实际发布顺序递增seqno。修复不仅要让指针活着，也要维持同步算法的顺序语义。

阅读：[阶段3C—3F总结第6节](../05-项目总结文档/09-阶段3C-3F任务总结报告.md#6-复审新增问题与修复)、[gpgpu-lifecycle-test.c](../../gpgpu-accel/tests/gpgpu-lifecycle-test.c)、提交 S `f2381a4`。

### 8.2 内核接受了映射，用户态却没拿到fd

**现象**：VM_BIND已接受，导出sync_file时遇真实EMFILE，即当前进程可用fd耗尽。

**错误假设**：用户态分配函数返回失败，就把GPUVA当成没有使用过，继续复用。实际上内核状态可能已经改变。

**修复和验证**：标记runtime LOST，保留原始错误；真实降低fd限额并耗尽fd，验证旧实例拒绝后续使用，新open可恢复。后来阶段5又抓到“已接受bind最终ETIMEDOUT”漏设LOST，按接受边界补齐。

阅读：[runtime fd压力测试](../../gpgpu-runtime/tests/gpgpu-fd-pressure-test.c)、[5B-7/8实现记录](../03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)。学习点是跨边界操作不一定有廉价回滚。

### 8.3 有锁、有引用，撤销仍然可能死锁

**现象**：HMM撤销/设备移除与在途任务竞争，调试内核暴露锁依赖或等待环。

**定位**：分别画出notifier、GPU暂停、worker、SRCU临界区与unbind等待谁。SRCU是一种允许读侧临界区睡眠的同步RCU机制，不能把它简单当作“对象还活着”的布尔标记。

**修复方向**：控制临界区长度、拆分暂停撤销与放行，使用独立维护通道处理被暂停任务需要的恢复动作，避免恢复命令排在它自己阻塞的主队列后面。带租期锁的内存分配还要考虑GFP_KERNEL回收重入。

阅读：[阶段4报告的问题9.2—9.4](../05-项目总结文档/10-阶段4A-4B任务总结报告.md)、[4A-5记录](../03-实现与复审/阶段4-统一内存/04-阶段4A5并发撤销实现记录.md)。学习点是把锁顺序和等待关系放在同一张图上。

### 8.4 实现与测试同时写错，仍然可以全部通过

**现象**：独立检查发现RV32浮点FCSR标志位映射不对；旧测试也按同样的错误布局检查。

**定位与修复**：分别测试单个NV、NX等标志，按独立定义核对，而不只测试几个位恰好重合的组合。修正自有测试，官方camp题保持边界。

阅读：[阶段4报告9.1](../05-项目总结文档/10-阶段4A-4B任务总结报告.md#91-fcsr位映射实现与旧测试犯了同一个错误)。学习点是测试预期需要独立依据；CPU reference与被测实现也不能共享同一份错误逻辑来互相证明。

### 8.5 显存变大以后，模型反而被建表拖慢

**现象**：部分流式模型配置在诊断环境超时，大view没有带来预期收益。

**定位**：同时看实际tile跨度、每次参数提交、页表重建和view范围，而不是只盯矩阵乘。64MiB view在某些路径上放大了建表成本。

**改进**：mixed路径改用满足真实tile需求的较小窗口；之后用CPU值参数快照减少重复COPY和绑定，最近再复用已完成参数页。每一步保留对照与失败记录。

阅读：[阶段5报告第5—6节](../05-项目总结文档/12-阶段5A-5B任务总结报告.md)、[性能优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)。学习点是资源上限、局部性和单次维护成本要一起算。

### 8.6 长prompt失败，不能只把超时调大

**现象**：RMSNorm/RoPE大T触发单次工作预算；阶段6完整长输入还出现过长时间未完成。

**修复路线**：阶段5把长行任务按最多16行分批，保持绝对RoPE位置、原预算和失败提交点；阶段6再区分因果可见KV范围，减少访问不可见尾部的无效工作。

**为什么值得看**：改变分块和可见范围需要证明数学与状态一致，不能通过缩层、换小模型或悄悄放宽验收来宣称原问题解决。

阅读：[阶段5复审记录](../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)、[阶段6总结5.8](../05-项目总结文档/13-阶段6任务总结报告.md#58-最有价值的失败256输入四小时超时)。旧超时与新通过属于各自的配置，不覆盖旧记录。

### 8.7 看似顺序问答，worker仍有状态发布竞争

**现象**：计算线程先清busy，再发布Reset后的epoch/KV状态。I/O线程可能在窗口中按旧账本接受新请求。

**定位与修复**：定向测试用同步条件固定这个窗口；把清busy、active_id与新状态打包放在同一把mutex下发布。验证发布前BUSY拒绝，发布后旧epoch拒绝、新epoch可准入。

阅读：[阶段6总结5.12](../05-项目总结文档/13-阶段6任务总结报告.md#512-并发终态发布先清busy会准入旧epoch)、[worker-publication-test.c](../../gpgpu-chat/tests/worker-publication-test.c)。学习点是终态数据与“可以接下一单”必须一致发布，随机压力不是唯一的并发测试办法。

### 8.8 十几分钟首token，先检查真实构建与重复开销

**三个根因**：原QEMU编译参数最后是 `-O0`；可续跑队列使用idle BH引入等待；64字节参数频繁触发4KiB对象创建、映射和释放。

**对应改变**：独立O2推理构建、仍有预算的普通BH续跑、仅复用成功完成的参数页。先减少无效等待与对象周转，再讨论更复杂的并行或批处理。

**实测边界**：同一29-token短问题三轮，首token中位数从历史889.564秒到新默认129.624秒；相同新构建与eager但无缓存为285.458秒。前者是组合收益，后两组才能较直接比较缓存收益。后续间隔包含EOS样本，不等于长回答稳定吞吐。

阅读：[阶段6性能优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)、[冻结证据索引](../实验记录/阶段6性能优化/README.md)。学习点是既核对产物身份，也核对测量口径；不能把所有耗时都叫“GPU计算时间”。

## 9. 从现象出发的调试方法

### 9.1 先确认你在哪台系统里

**WSL宿主机**负责构建、启动QEMU、host文字处理和保存run日志。**guest Linux**里才有这块模拟PCI设备、`gpgpu_accel`驱动、它的debugfs和 `/dev/accel/accel0`。

普通聊天入口把guest串口写到 `guest.log`，你输入问题的终端是host界面，不是guest root shell。观察PCI时，使用专门的交互guest，或查看该run已经保存的guest快照。交互启动方式见[环境记录](../05-项目总结文档/01-环境搭建问题排查记录.md)，旧阶段参数要与当前驱动/ABI配套。

### 9.2 guest里先做只读检查

下面假设已经进入**专用学习guest的root shell**，GPU被配置在 `00:04.0`。如果BDF不同，替换对应值。

```sh
# 按PCI地址筛选设备；-nn显示数字ID，-k显示绑定驱动。
lspci -nnk -s 00:04.0

# 按厂商:设备ID筛选；-d不能接00:04.0这种PCI地址。
lspci -nn -d 1234:1337

# 查看BAR、BusMaster与MSI-X；它们证明基础配置，不能证明数值正确。
lspci -vv -s 00:04.0

# 查看实际绑定的驱动；当前主线应为gpgpu_accel。
readlink /sys/bus/pci/devices/0000:00:04.0/driver

# 查看BAR起点、终点和属性文本；容量为终点-起点+1。
cat /sys/bus/pci/devices/0000:00:04.0/resource

# 查看guest物理地址资源树；这里不是进程虚拟内存或显存使用率。
cat /proc/iomem

# 比较测试前后中断计数；轮询/合并存在，不要求每token一次IRQ。
cat /proc/interrupts | grep gpgpu

# 查看当前内存与最近内核日志，寻找OOM、fault、KASAN或lockdep报告。
cat /proc/meminfo
dmesg | tail -n 60
```

`resource`是文本；`resource0/resource2`是BAR映射入口，不能拿 `cat resource0` 的I/O错误推断设备坏了。配置空间、BAR MMIO、GPUVA页表也不能混为同一组寄存器。

驱动接管后，它管理队列和状态。手工寄存器写入、reset和错误注入放在独立实验里做；先学只读观察，避免手工操作与在途任务竞争。

### 9.3 查看当前accel驱动的内部状态

```sh
# guest：若debugfs尚未挂载，则挂载一次。
mkdir -p /sys/kernel/debug
grep -q ' /sys/kernel/debug debugfs ' /proc/mounts || mount -t debugfs none /sys/kernel/debug

# guest：按设备BDF选择当前accel诊断目录，不使用旧阶段2的gpgpu0路径。
GPGPU_DEBUG=/sys/kernel/debug/accel/0000:00:04.0/gpgpu

# 查看累计任务、当前资源、fast/fallback和故障统计。
cat "$GPGPU_DEBUG/stats"

# 查看文件上下文与映射快照，建立CPU对象和GPU地址的联系。
cat "$GPGPU_DEBUG/contexts"
cat "$GPGPU_DEBUG/vm_mappings"
```

读计数时分三类：

- **当前存活量**：BO、job、image、页表字节等。要结合仍打开的fd、VMA、模型和缓存理解；完整退出后再查是否归零。
- **累计量**：submitted、finished、fast等。它们记录历史工作，不应该因为释放对象就变回0。
- **峰值**：peak表示曾经用到的最大值，不能拿它判定当前泄漏。

聊天常驻时权重和缓存占用非零是正常状态。`/new`保留权重、清KV；真正模型销毁后再看全局活跃资源。发生超时还要看最早错误，D2H报错可能只是前一个kernel失败的后果。

### 9.4 host里观察问答和QEMU

已准备好阶段6资产、内核与镜像后，可以用现成入口运行一次。首次准备见[聊天README](../../gpgpu-chat/README.md)，不要为了观察重复构建整套系统。

```bash
# host终端1：进入软件栈；下面的目录需尚不存在，第二次实验换个新名字。
cd /home/yzy/work/gpgpu/gpgpu-software-stack

# 一问后退出；max-new限制新token数量，不是汉字数量。
bash gpgpu-chat/scripts/启动聊天演示.sh \
  --run-dir /tmp/gchat-learning-01 \
  --prompt '只回答结果：1+1等于几？' --max-new 16
```

```bash
# host终端2：等目录出现后查看实际命令、二进制与模型身份。
cat /tmp/gchat-learning-01/attempt.json

# 查看真实问题、token、终态与回答；Ctrl-C只结束这个tail。
tail -F /tmp/gchat-learning-01/chat.jsonl

# 需要查内核、驱动和模型装载时，单独查看guest日志。
tail -F /tmp/gchat-learning-01/guest.log

# 列出QEMU进程和资源占用；这是只读检查，不结束任何VM。
ps -eo pid,ppid,pcpu,pmem,etime,args | grep '[q]emu-system'
```

`tail -F`会一直等新内容；同一终端要执行下一条时先Ctrl-C结束tail。普通CLI常见业务日志是 `chat.jsonl`；某些验收run另外保存 `events.jsonl`，按实际run目录看，不能凭文件名相近认定是同一次测量。

### 9.5 不同现象先查哪一层

| 现象 | 第一观察点 | 接下来缩小到哪里 |
| --- | --- | --- |
| lspci没有GPU | 实际QEMU命令与设备类型 | 是否用了含gpgpu的QEMU，是否有 `-device gpgpu` |
| 有PCI设备，没accel节点 | guest dmesg、driver链接、模块依赖 | probe/ABI/内核模块是否匹配 |
| 有节点，QUERY失败 | UAPI size/version、errno | 是否拿旧cdev程序访问新节点 |
| SUBMIT后不结束 | debugfs提交/完成差值、fault、IRQ/poll | 依赖未满足、设备暂停、预算、完成链 |
| 计算值不对 | 最小算子输入/输出与独立reference | 地址权限/布局/参数/数值规则，先别跑完整模型 |
| 完成后崩溃或卸载异常 | KASAN/lockdep、外部fd与引用 | job、fence、模块、BO的寿命是否一致 |
| 问答无文字 | HELLO/READY、输入事件、首TOKEN | 装载、prefill、协议、UTF-8解码分别检查 |
| 回答慢 | 冷装载、首token、后续token分段计时 | 产物O级别、dispatch次数、BH、建表/参数/权重传输 |
| 启动报镜像write lock | 实际进程和run使用的盘路径 | 是否有另一个VM占用；使用各自独立学习镜像，不关闭镜像锁硬抢 |

## 10. 六个循序渐进的动手实验

每个实验都保留“操作前→操作后→我的解释”。先跑较小的边界，再扩大到完整系统；不用每学一个函数就重跑24层模型。

### 实验1：只靠观察画设备地图

在专用guest执行第9.2节，只读记录PCI ID、BDF、BAR大小、驱动、MSI-X和节点。对照寄存器手册，把配置空间与BAR空间画成两块。

**验收**：解释加载前后BusMaster、MSI-X和driver的变化；说明哪些值来自固件/PCI核心，哪些来自本设备realize，哪些由驱动配置。不要手写“配置空间都是gpgpu.c显式赋值”。

### 实验2：把一个vector add缩成可讲清楚的故事

读 `run_vector_add()`，列出代码、参数、输入、输出分别在哪个BO，哪些字段是handle、GPUVA或偏移。按第4节跟到设备完成，再回到测试比较结果。

需要运行时，在包含对应程序的阶段3E学习镜像中使用 `/usr/bin/gpgpu-stage3e-smoke`；其他镜像先查部署脚本里的实际程序名，不假定每张盘都包含同一套测试。

**验收**：能不用看源码口述一次完整执行，并解释97元素等非整齐长度为什么能覆盖多warp、尾部lane问题。

### 实验3：对一个真实历史补丁做代码评审

用第6节命令比较 S `f2381a4` 的调度与生命周期测试。写下旧fence引用链、新fence引用链、首次修复引入的依赖累积问题、最终测试怎样避免旧盲区。

**验收**：不是复述“加了引用计数”，而是明确外部fd到底可以比哪个对象活得更久。

### 实验4：从一张页走到一次迁移

先读 [gpgpu-userptr-fault-test.c](../../gpgpu-accel/tests/gpgpu-userptr-fault-test.c) 的一个小范围例子，再读 [gpgpu-private-test.c](../../gpgpu-accel/tests/gpgpu-private-test.c)。画CPU页表、GPU页表、DMA映射和VRAM槽的变化。

运行必须使用对应4A/4B专用镜像与开关，按阶段记录执行。第一遍从已经保存的真实日志学习也可以，不需要在聊天VM开启迁移压力。

**验收**：指出GPU暂停期间哪些资源必须保留，CPU fault-back怎样找回数据，以及为什么DEVICE_PRIVATE不是“应用直接读BAR”。

### 实验5：弄清楚多轮问答究竟复用了什么

使用连续问答入口，观察一次正常提问、`/stats`、`/new`、再次提问、退出。按 `chat.jsonl`、worker统计与退出快照记录creates、有效KV、epoch、上传量、活跃资源。

**验收**：能区分权重复用、KV前缀复用和参数页复用。`/new`保留权重，却不承诺同一问答的prefill可以继续复用；正常退出再检查活跃资源。

### 实验6：做一次有口径的性能阅读或对照

先从 [已有性能证据](../实验记录/阶段6性能优化/README.md) 中选pooled/eager与causal/eager两组，核对同模型、同输入、同构建、同调度、同轮数，再计算缓存收益。之后有时间再按性能记录复现实测。

**验收**：能区分模型Create、TTFT、首个可见文字、后续token间隔；不把冷装载包含与否不同的数字硬比，不把组合收益说成单一算法收益。

### 常用的小范围验证入口

这些命令是学习时可使用的验证入口；本手册的文档更新本身没有重新执行模型或设备测试。

```bash
# host：只跑runtime的控制流/边界测试；替代设备边界，不证明真实DMA或计算正确。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-runtime check

# host：构建并运行聊天host/C边界测试；不是一次完整Qwen guest验收。
# 需要已有开发编译器、Python和本项目头文件依赖。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-chat check

# host：验证官方camp17题；会使用原调试构建，并可能触发增量构建。
make -C /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy -f Makefile.camp test-gpgpu

# host：验证项目自有阶段1扩展，和官方17题计分分开。
make -C /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy -f Makefile.camp test-gpgpu-stage1
```

QTest不需要启动Linux guest，但同样通过QEMU设备接口检查行为。上述camp入口使用riscv64测试机，不意味着聊天guest也换成RISC-V；这是测试机器与产品guest的区别。

新的回归测试加在项目自有测试里，不修改官方题来让分数通过。看到“0个测试全部通过”要先检查枚举和数量；性能优化曾遇到TAP目录行带 `# `、过滤后空列表的验收器问题。

## 11. 学习安排与掌握标准

### 11.1 一周建立全貌，后续按能力补深度

每天能投入1—2小时，可先按下面顺序获得全貌。时间只是排程建议，不意味着一周就具备维护所有并发与数值路径的能力。

| 时间 | 主任务 | 当天留下的成果 |
| --- | --- | --- |
| 第1天 | 第1—3节，确认当前与旧驱动、host与guest | 全栈地图、十个关键词的自己的解释 |
| 第2天 | 阅读路线第1—3站 | PCI/BAR图、一次COPY的数据与调用链 |
| 第3天 | 第4站和普通VM_BIND | vector add执行/完成图、五种地址对照 |
| 第4天 | 历史阶段0—3及一个fence补丁 | 历史卡片、资源寿命表 |
| 第5天 | 第6站和阶段4问题复盘 | SYSTEM/PRIVATE与fault/replay变化图 |
| 第6天 | 第7—8站 | 一层模型图、聊天启动图、KV账本说明 |
| 第7天 | 性能案例、调试观察和自测 | 三分钟讲解、一个未理解问题清单与后续实验计划 |

第二轮再投入数周，把第8节案例逐个读到源码和测试；选一个小实验真正运行、独立记录。第三轮做一个小改动，经历接口约束、实现、故障测试与回归，才能把阅读理解转成维护能力。

### 11.2 十二个自测问题

先合上文档作答，再按入口核对。答不全时，补对应链条，不要退回去把所有源码重读一遍。

| 自测问题 | 合格答案必须涉及 | 回看入口 |
| --- | --- | --- |
| 1. 为什么有两个驱动目录？ | 阶段2cdev→阶段3DRM/accel，节点与接口变化 | 第2节、第5节 |
| 2. 一句启动聊天命令在哪里启动VM和加载驱动？ | shell→demo/launch→Popen→guest-start→worker | 第4节第8站 |
| 3. 一个BO创建后能立即被GPU访问吗？ | backing、CPU映射、VM_BIND是不同步骤 | 第4节第2/5站 |
| 4. 应用指针能直接当DMA地址吗？ | CPU页表、DMA API、IOMMU可能性、GPU页表分层 | 第3.2节 |
| 5. ring、scheduler、doorbell分别干什么？ | 软件依赖调度、硬件命令存储、发布通知 | 第3.1节、第4节第3/4站 |
| 6. 为什么收到了中断仍不能认定结果正确？ | 完成状态、错误、CPU收尾、数值reference | 第3.1节、第9节 |
| 7. fence有引用计数为什么仍发生UAF？ | 回调依赖的scheduler/模块未必受同一引用保护 | 第8.1节 |
| 8. MMU notifier撤销期间GPU还能用旧页吗？ | 暂停/停止访问、映射撤销、短租期与引用区别 | 第4节第6站、第7节 |
| 9. 4GiB显存为什么不等于4GiB GPUVA全都可用？ | 存储/view、保留范围、32位窗口与宿主backing | 第3.2节、5P报告 |
| 10. `/new`、模型Reset和设备重开有什么差别？ | 权重、KV有效前缀、epoch与LOST边界 | 第4节第8站、第7.3节 |
| 11. fast后端是否绕开了原GPU协议？ | 已注册包与执行优化，原访问/恢复/终态仍适用 | 第4节第7站 |
| 12. 怎么证明优化快且没有偷换任务？ | 实际产物、相同模型/输入、数值门禁、分层计时与样本 | 第8.8节、第10节实验6 |

### 11.3 从理解到能独立维护

- **能说明白**：不依赖文件名猜含义，能在白板上解释一问一答、一个COPY和一个GPU fault。
- **能找到代码**：拿到一个错误，先选对host/guest、当前/历史、用户态/内核/设备，再定位入口。
- **能验证假设**：知道QUERY、QTest、host边界测试、真实guest、KASAN/lockdep、CPU数值参考分别证明什么；能给验收器补一个应当失败的负例。
- **能安全修改**：能为改动说明接口兼容、所有权、错误终态、预算和回归范围，不靠加大超时或隐藏失败让测试通过。
- **能解释取舍**：讲清为什么选择ring、快照、独立completion、有界迁移与fast包，也能说出它们的成本和当前限制。

面试或展示时建议使用一条真实叙事：“从PCI设备最小验证开始，先建立提交与DMA闭环，再接DRM/accel、GPUVM和有界统一内存，最后让完整小模型通过同一计算栈问答，并通过实测优化重复开销。”具体展开一个你已经能对照代码和证据讲清楚的问题。

Vortex、RDMA、实体GPU、任意SVA、所有模型都适配等未实现能力不放进成果。跑通受控小模型问答与真实显卡性能、模型回答质量也是不同维度。

## 12. 按问题查文档与内核源码

### 12.1 不必每次从报告第一页重读

| 当前问题 | 优先入口 |
| --- | --- |
| 当前目标、阶段边界和决策由来 | [项目计划书](../00-项目计划书.md)、[架构决策](../04-项目规划/03-decisions.md) |
| 每阶段具体要做什么 | [阶段0](../04-项目规划/04-阶段0实现计划.md)、[阶段1](../04-项目规划/05-阶段1实现计划.md)、[阶段2](../04-项目规划/06-阶段2实现计划.md)、[阶段3](../04-项目规划/07-阶段3实现计划.md) |
| 统一内存、大显存和模型计划 | [阶段4A—4B](../04-项目规划/08-阶段4A-4B实现计划.md)、[5前置](../04-项目规划/09-阶段5前置-GPGPU动态显存配置实现计划.md)、[5A—5B](../04-项目规划/10-阶段5A-5B实现计划.md)、[阶段6](../04-项目规划/11-阶段6实现计划.md) |
| Linux命令、proc/sys/dev到底是什么 | [Linux与PCIe调试入门](../05-项目总结文档/02-Linux与PCIe调试指令入门.md) |
| RAM、BAR、ECAM和地址空间 | [Linux物理内存与PCIe地址空间入门](03-Linux物理内存与PCIe地址空间入门.md) |
| 每个寄存器与配置空间字段 | [GPGPU寄存器手册](04-GPGPU寄存器手册.md) |
| 旧KMD的DMA/PCI/内核API | [KMD内核子系统与API详解](01-阶段2-KMD与UMD/07-KMD内核子系统与API详解.md)、[阶段2面试复盘](../05-项目总结文档/15-阶段2面试复盘手册.md) |
| 当前UAPI、映射和提交合同 | [accel UAPI](../02-接口协议/03-gpgpu-accel-uapi-v1.md)、[设备GPUVM ABI](../02-接口协议/04-gpgpu-device-abi-v2.md)、[恢复ABI](../02-接口协议/05-gpgpu-abi-v1.2.md) |
| 显存容量与storage/view | [显存ABI](../02-接口协议/06-gpgpu-vram-v1.md)、[5前置总结](../05-项目总结文档/11-阶段5前置任务总结报告.md) |
| 计算包、算子、低精度 | [kernel ABI](../02-接口协议/08-gpgpu-kernel-abi-v1.md)、[FP32算子](../02-接口协议/09-gpgpu-operators-v1.md)、[stream契约](../02-接口协议/10-gpgpu-stream-v1.md) |
| Qwen资产和完整模型 | [冻结资产](../02-接口协议/12-gpgpu-qwen-assets-v1.md)、[完整模型契约](../02-接口协议/13-gpgpu-qwen-full-v1.md) |
| 怎么启动聊天、怎么安全退出 | [聊天README](../../gpgpu-chat/README.md)、[聊天契约](../02-接口协议/14-gpgpu-chat-v1.md) |
| 为什么慢、优化了什么 | [性能优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md) |
| 想找一个阶段踩过的坑 | [阶段总结索引](../05-项目总结文档/README.md)，再顺链接读该阶段实现记录与证据 |

同一概念可能跨几个ABI版本扩展。先看设备能力与该功能契约，不把 `gpgpu_abi_v2.h`、v7等文件名机械理解成“旧文件可以删掉”。后来的协议可能是在保留基础布局上追加能力。

### 12.2 什么时候才去读Linux框架实现

先从项目调用点带着问题进入内核，每次只追一个机制。下面链接是本工作区Linux源码，升级内核后要重新核对实现和API合同。

| 要回答的问题 | 内核入口 | 建议观察内容 |
| --- | --- | --- |
| PCI enable/master怎样改配置？ | [drivers/pci/pci.c](../../../linux-7.2/drivers/pci/pci.c) | 资源使能、Command位、平台/配置访问边界 |
| dma_map与coherent到底保证什么？ | [dma-mapping.h](../../../linux-7.2/include/linux/dma-mapping.h)、[kernel/dma/mapping.c](../../../linux-7.2/kernel/dma/mapping.c) | DMA mask、方向、后端选择、map/unmap与同步合同 |
| GEM handle怎样变成对象引用？ | [drm_gem.c](../../../linux-7.2/drivers/gpu/drm/drm_gem.c) | 文件handle表、lookup、引用与release |
| 外部完成fd怎样保存fence？ | [sync_file.c](../../../linux-7.2/drivers/dma-buf/sync_file.c)、[dma-fence.c](../../../linux-7.2/drivers/dma-buf/dma-fence.c) | fd持有、状态查询、signal、回调与释放 |
| scheduler怎样运行和回收job？ | [sched_main.c](../../../linux-7.2/drivers/gpu/drm/scheduler/sched_main.c)、[sched_fence.c](../../../linux-7.2/drivers/gpu/drm/scheduler/sched_fence.c) | 依赖、run/free回调、内部fence依赖的对象 |
| dma-buf怎样跨文件共享？ | [dma-buf.c](../../../linux-7.2/drivers/dma-buf/dma-buf.c) | exporter/importer、attach、map、CPU access与fence |
| HMM和撤销怎样协调CPU地址空间？ | [hmm.c](../../../linux-7.2/mm/hmm.c)、[mmu_notifier.c](../../../linux-7.2/mm/mmu_notifier.c) | range fault、序列检查、invalidate与并发变化 |
| PRIVATE迁移怎样改变CPU映射？ | [migrate_device.c](../../../linux-7.2/mm/migrate_device.c) | 页迁移阶段、设备页身份、回迁与失败清理 |

读每个API时，把“项目为什么需要它”“调用之前必须成立什么”“成功/失败后资源归谁”“何时可以睡眠”写出来。这样学到的是可以迁移到其他驱动的能力，而不仅是记住本项目的函数名。

# 阶段6：终端问答入口

状态：**阶段6已完成，2026-11-19整合回归通过**；实际范围见[实施记录](../docs/03-实现与复审/阶段6-问答与性能/01-阶段6实现记录.md)。模型为独立锁定的Qwen2.5-0.5B-Instruct；原Base实验不变。

## 小目录

- [怎么启动](#怎么启动)
- [运行时怎么看进度](#运行时怎么看进度)
- [终端排版](#终端排版)
- [资产如何重建](#资产如何重建)
- [代码阅读顺序](#代码阅读顺序)
- [验证和日志](#验证和日志)
- [在guest里观察设备](#在guest里观察设备)

## 怎么启动

下面在**WSL宿主机**执行。需先有已校验的`gpgpu-llm/build/6-chat/{source,mixed,fp32}`、Buildroot交叉编译器，以及现有阶段5普通/诊断内核和基准根盘。脚本不自动下载权重，也不把CPU参考输出当作回答。

```bash
# 进入软件栈；后续路径均以此为起点。
cd /home/yzy/work/gpgpu/gpgpu-software-stack

# 构建独立-O2推理版QEMU；保留原build/调试版，不再沿用末尾-O0的配置。
bash gpgpu-chat/scripts/构建推理优化QEMU.sh

# 构建常驻C worker、KMD及独立根盘/只读模型盘；不覆盖阶段5根盘。
bash gpgpu-chat/scripts/部署阶段6镜像.sh

# 一问后正常关闭；max-new是生成token上限，不是汉字数。
bash gpgpu-chat/scripts/启动聊天演示.sh \
  --prompt '只回答结果：1+1等于几？' --max-new 16

# 省略--prompt进入连续问答；状态在stderr，回答在stdout。
bash gpgpu-chat/scripts/启动聊天演示.sh
```

交互命令：`/help`看说明，`/stats`查worker状态，`/new`清历史及KV但保留权重，`/quit`等待引擎收尾后退出。生成中按Ctrl-C停止**当前问题**；它需要等当前GPU step及fence完成，不代表马上中断GPU。退出只回收脚本自己创建的QEMU。

`/stats`在交互终端中显示对齐的中文统计，分为“会话统计”和“最近一轮”；重定向输出时保留原JSON格式。对应字段速查：

| 字段 | 含义 |
| --- | --- |
| `valid`、`context` | KV中已真正计算的token数、上下文容量 |
| `epoch` | KV会话代次；Reset/失败后旧身份失效 |
| `creates` | 实际模型创建次数；健康多问/Reset应保持1 |
| `dispatches` | 当前模型成功COMPUTE累计次数 |
| `weight_bytes` | 权重storage需求字节数；整个进程/设备显存用量另看debugfs和请求profile |
| `last_request` | 最近一轮生成数、停止原因、预填充/复用token及实测时延 |

前端入口只加载tokenizer，关闭Transformers的CPU模型框架自动导入；独立CPU参考脚本保留原环境，正常问答仍由guest GPU计算。

默认采用独立`-O2`推理版QEMU、`eager`有界续跑、direct参数、可见KV裁剪与单页参数缓存（`--strategy pooled`）。`--strategy causal`关闭缓存保留KV裁剪，`--strategy direct`再保留完整Tk对照，`--strategy snapshot`关闭direct参数。`--queue-scheduling idle`恢复原空闲续跑；`--qemu-build debug`选择原调试版，调度默认自动改回idle。原Base/API默认策略保留。机制、对照命令和完整证据见[性能优化记录](../docs/03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)。

默认2GiB guest、4GiB VRAM、context=256、greedy、最多16个新token；可用`--max-new 1..64`，仍受上下文预算限制。模型是小型模型，回答可能错误或因长度截断。本机同一29-token短问题的新默认三轮首token中位数约129.6秒，后续token间隔约10.5秒；原调试构建+causal记录分别约890秒和51秒。仍是CPU上的软件GPU模拟，不能当作实际显卡速度；不同问题和历史长度不保证相同时延。`--profile fp32`需先以`PROFILE=fp32`部署对应模型盘，guest内存使用8GiB；本轮新性能样本为mixed，不宣称完整FP32重测。

运行目录默认`/tmp/gchat-<随机标识>`，也可用`--run-dir /tmp/我的新目录`明确指定，**目录必须不存在**。其中`chat.jsonl`是业务事件，`guest.log`是内核/worker日志，`attempt.json`记录实际模型/ELF/模块/内核/QEMU摘要、命令和资源。它们可能包含问题与回答，分享前自行检查内容。

## 运行时怎么看进度

启动命令执行时，stderr每30秒显示装载/预填充/生成/安全停止的真实等待时间。没有token返回时不显示虚假的完成百分比。优化后同一短问题约2分10秒返回首token；旧direct约16分钟、旧中文14-token回答约27分钟和旧完整256输入约235分钟的历史记录保留，不能当作新默认时延。本轮没有重新运行完整256-token压力组。

可明确指定一个**从未存在的新目录**，方便在第二个host终端查看：

```bash
# 终端1：指定本次运行目录；不要复用已有目录来覆盖旧记录。
bash gpgpu-chat/scripts/启动聊天演示.sh \
  --run-dir /tmp/gchat-my-first --prompt '只回答结果：1+1等于几？'

# 终端2：等本次目录/日志出现后，持续查看业务事件。
# 此处Ctrl-C只结束tail，不是给终端1的模型发送取消。
tail -F /tmp/gchat-my-first/chat.jsonl

# 单独查看内核启动、权重装载和退出资源快照。
# 不从guest.log里的login提示或dmesg提取模型回答。
tail -F /tmp/gchat-my-first/guest.log
```

JSONL每行是一个事件：`question`保留原问题，`input`显示真实token和KV后缀，`token`记录GPU返回ID，`done`记录原因/时延/账本，`answer`是最终文字。`first_visible_text`记录首个可见UTF-8片段；它可能晚于首TOKEN，因为一个汉字可能跨多个token。

一键入口将guest串口写入`guest.log`，终端1是host聊天界面。下面的guest命令需在另行以`-nographic`交互启动的guest root shell执行；不能直接在host终端查同一路径并把宿主结果当guest设备。可沿用你原先的QEMU启动方式观察PCI，自动验收期间则以只读日志为主。

## 终端排版

在VS Code/WSL交互终端直接启动时，正文从左侧流式输出，每条等待日志在右侧追加一行，按顺序保留。以下仅为排版示意，时间沿用示例：

```text
你 › 你好，直接告诉我1+1等于多少
                                                正在处理问题 · 已等待 30秒
                                                正在处理问题 · 已等待 60秒

千问 ›
1+                                                GPU生成中 · 已等待 150秒
1等于2                                            GPU生成中 · 已等待 181秒
。
```

每条日志都保留，不移动游标回去覆盖或擦除旧行。等待期间左侧可以留空；有部分回答时同一行左侧显示文字、右侧显示日志，下一段文字从下一行左侧继续。长句放不下两个区域时，日志单独占一行。回答完成后，在保留全部日志的同时把耗时摘要放在下面。

中文按显示列宽处理，避免按UTF-8字节数对齐。两个输出指向同一个TTY时计算空格右对齐，全程不使用擦行或游标回退指令；管道/文件使用普通文本，stdout继续只包含回答或命令结果，排版空格和换行写stderr，完整JSONL心跳也保留。token到来时不重复打印上一条日志。无需重新编译或部署guest；退出旧聊天并重新启动即可使用新排版。

## 资产如何重建

先按[阶段5参考环境脚本](../gpgpu-llm/scripts/准备阶段5B参考环境.sh)建立冻结依赖版本的Python环境。下载约1GB原权重，FP32导出约2GB，参考计算另需宿主内存；产物只放build，不入Git。

```bash
# 固定的离线CPU参考环境；本步骤只是定义后续Python位置。
PY=gpgpu-llm/build/reference-venv/bin/python

# 第一次显式联网下载锁定revision；已有文件仍校验摘要。
"$PY" gpgpu-chat/scripts/prepare_assets.py download

# 核对独立Instruct源，不与旧Base目录混用。
"$PY" gpgpu-chat/scripts/prepare_assets.py verify

# 用冻结的Instruct排名导出fp32/mixed（24个MLP矩阵INT4，其余按配置）。
# 已有model.gpq保留；不静默替换权重。
"$PY" gpgpu-chat/scripts/prepare_assets.py export

# 官方CPU模型与同量化参考逐步计算，生成全词表黄金文件/文字和boot清单。
# 这是独立验收，不是产品推理路径；重建结果必须匹配仓库信任锚。
"$PY" gpgpu-chat/scripts/prepare_assets.py reference
```

可额外运行`prepare_assets.py calibrate`重测72个矩阵敏感度；结果放`precision-ranking-recheck.json`，不自动改已冻结的精度选择。最初40个INT4矩阵未过质量门禁的失败记录必须保留。

## 代码阅读顺序

想贯穿启动、生成、取消和退出，可以先看[《GPGPU Chat 架构与函数调用详解》](../docs/01-学习指南/02-阶段3及之后/12-GPGPU-Chat架构与函数调用详解.md)，再用下面的入口逐个打开源文件。

1. [协议契约](../docs/02-接口协议/14-gpgpu-chat-v1.md)：先分清request ID、epoch、已计算token账本和生成token。
2. [host/session.py](host/session.py)：整轮历史、模板后重新分词、严格前缀、超长拒绝。
3. [host/text.py](host/text.py)：官方tokenizer、资产身份、跨token UTF-8输出；不包含模型forward。
4. [host/client.py](host/client.py)：HELLO→GENERATE→TOKEN→DONE；验证尾token未入KV。
5. [worker.c](worker.c)：主线程独占模型，I/O线程只管有界帧和停止标志。
6. [engine.c](engine.c)：已有CreateFull/GenerateStep/Reset/Destroy的薄适配，不另写模型执行器。
7. [host/launch.py](host/launch.py)、[guest-start.sh](scripts/guest-start.sh)：独立QEMU及init自动启动。
8. [tests](tests)：fake用于host协议/内存错误，tiny用于真实GPU诊断，verified用于完整模型全词表对照，snapshot用于参数策略A/B。四者不能混称产品输出。

## 验证和日志

```bash
# 只在host跑协议/模板/解码/历史测试；需要本机Unix socket权限。
make -C gpgpu-chat check

# 原17道camp题与扩展共129题，逐题保存TAP，不修改原测试。
python3 gpgpu-chat/scripts/check_qtest.py --run-dir /tmp/gchat-qtest-new

# 单独构建带真实KASAN/lockdep内核模块的诊断根盘。
DIAGNOSTIC=1 bash gpgpu-chat/scripts/部署阶段6镜像.sh

# 真实GPU tiny诊断；目录新建，不能覆盖旧失败结果。
bash gpgpu-chat/scripts/运行阶段6验收.sh --group tiny --run-dir /tmp/gchat-tiny-new

# 真实完整Instruct单轮/三轮/取消/全词表数值对照，可能很慢。
bash gpgpu-chat/scripts/运行阶段6验收.sh --group chat --run-dir /tmp/gchat-chat-new

# 独立14400秒预算：完整256-token输入，不用短输入冒充长输入。
bash gpgpu-chat/scripts/运行阶段6验收.sh --group long-causal --run-dir /tmp/gchat-long-new

# direct/snapshot/causal各3次相同工作量；保留负收益，不先验声称加速。
bash gpgpu-chat/scripts/运行阶段6验收.sh --group performance --run-dir /tmp/gchat-perf-new
```

同一时刻串行运行模型级验收，避免CPU争用干扰预算。每组含独立`events.jsonl`、`guest.log`和身份；顶层`result.json`保存失败traceback。`--group all`依次跑前缀、long-causal、基线聊天、优化多轮探针、性能、tiny和在途断连；任一失败最终退出非零。长输入超时定位可另用`--group profile`：它对冻结首问的首个step开启逐层profile，不替代256输入，也不用于正式A/B。

`--group long`保留未裁剪未来key的旧基线，其本机正式记录已14400秒超时失败；不要将它与已通过的`long-causal`混为一组。后者使用相同权重、输入、容限和14400秒预算，仅开启可见KV范围策略。

原129QTest与旧Base回归另列，不能用本入口成功代替旧门禁。

## 在guest里观察设备

以下是**guest root shell**中的只读观察；业务端口不是这个串口。在自动验收VM中不要同时启动另一份worker或随意reset设备，否则会破坏在途状态。

```sh
# -s按总线地址选设备；-nn同时显示数字厂商/设备ID。
lspci -nn -vv -s 00:04.0

# 查看驱动绑定；应指向gpgpu_accel相关驱动，而非无驱动状态。
readlink /sys/bus/pci/devices/0000:00:04.0/driver

# 查看BAR分配；这里是CPU物理窗口，不是GPUVA或DMA IOVA。
cat /sys/bus/pci/devices/0000:00:04.0/resource

# 根据端口name找到聊天通道，编号不可写死。
cat /sys/class/virtio-ports/*/name

# 查看MSI-X中断计数；此命令不执行推理。
cat /proc/interrupts | grep gpgpu

# 查看KMD活跃BO、映射、页表和作业；模型常驻期间不应期待全部为0。
cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats

# 查看guest内存剩余量，不能把虚拟4GiB VRAM直接当作已用宿主RSS。
cat /proc/meminfo

# 查看内核驱动日志；业务token不从dmesg解析。
dmesg | tail -40
```

详细地址、内存类型和驱动初始化可对照[寄存器手册](../docs/01-学习指南/04-GPGPU寄存器手册.md)、[PCI配置反馈](../docs/01-学习指南/06-PCI配置空间与驱动反馈.md)。

容量与预算边界：context=256不是“任意256-token对话都能在普通请求7200秒内回答”的保证。完整256输入的数值压力组独立冻结14400秒；日常CLI保留7200秒普通请求预算，复杂/较长问题可能明确超时并关闭本次VM，不自动续期、重放或转CPU。

正式资产包也包含参考文件，并在启动时统一核对SHA；日常产品推理不解析黄金答案表，也不按prompt查答案。`worker-verified`只用于数值验收，普通/causal产品ELF不链接这个比较器，允许提交上下文范围内的用户文字。

恢复长性能验收时，可显式传`--performance-baseline /tmp/旧完整组/perf-direct`，只复用逐项核验已完整退出的direct三轮，其余策略仍在新VM各跑完整三轮。`performance-progress.json`保存每个已结束策略的统计和原始run位置；未完成/不同源码或产物的组不能拼接凑数。

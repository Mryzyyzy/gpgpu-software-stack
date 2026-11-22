# 项目记忆

2026-11-19提交状态：性能优化与右侧逐行日志已本地提交，软件栈`c748eaf`、QEMU`604d0d9`，未push。下方“未提交”保留为各实现步骤当时的历史状态；本次指南同批同步提交。

2026-11-19终端排版最终偏好：用户要求右侧日志按时间逐行保留，允许左侧空白，已取代前版原地刷新。Terminal.status只补齐空格并追加换行，不再有游标保存/恢复、擦行或token重放状态；部分正文可在同一行左侧，后续正文下一行继续。stdout原回答字节保持，TTY及普通日志均保留历史。最终验证以本轮33host和/tmp/gpgpu-terminal-history-preview.py的顺序/右对齐/长中文/无ANSI/原始管道检查为准。下方原地刷新条目是前版历史。

2026-11-19终端排版续记：用户要求生成文字与等待时间分开，时间靠终端右侧。host新增terminal.py，保存/恢复正文游标、按中文显示宽度右对齐；写新token前先清状态，再接回原文，长句无空余时状态另起一行。TTY显示角色/分组统计，管道保留原始回答与JSON。只改host/README，无需重编guest；现有33host及PTY的150/181秒示例、满行中文/自然换行/原始管道检查通过。这里使用模拟状态做排版检查，不冒称新模型性能；上一次性能run的旧CLI源快照保留，不能当成新界面源码。本轮未提交。

2026-11-19性能优化完成：用户反馈十几分钟过慢，定位原QEMU实际末尾`-O0`、每64B参数反复创建/绑定/销毁4KiB SYSTEM页，以及可续跑队列使用idle BH。新增独立`build-inference/-O2`、默认关闭的宿主`x-queue-eager`（预算/故障/看门狗不改），runtime可选0–8空闲参数页缓存，聊天显式单槽。交互默认optimized/eager/pooled；原debug/idle/causal与Base/API默认保留。相同完整模型/29-token问题三轮：129.624秒首token、10.466秒后续间隔；相同优化构建+eager但无缓存三轮285.458/18.624秒。原889.564/50.721秒历史不覆盖，组合约6.86/4.85倍，当前仍非秒回。

本轮两组各162717 fast/fallback0；独立两步全151936 logits、top5全重合；idle/eager各129QTest，真实KASAN/lockdep微基准与13类资源归零、runtime控制/新缓存ASan及33host通过。48个产品C/头、8个实际host模块/runner、29个设备文件与run交叉核验。未重跑完整256或FP32；早期缺Python、>330秒主动结束及TAP枚举0均保留。详见[实现/实测](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)、[证据](../实验记录/阶段6性能优化/README.md)。本轮未commit/push；4.5仍跳过。下方890秒等为优化前历史。

2026-11-19当前主线：阶段6通用文字问答演示已完成。入口为同级软件栈`gpgpu-chat/scripts/启动聊天演示.sh`，Qwen2.5-0.5B-Instruct独立资产、batch1/greedy/context256、2GiB guest/4GiB VRAM；host只做文字/编排，常驻guest通过既有GPU链生成，支持多轮/new/stats/安全停止。默认显式direct+causal范围，Base/API默认完整Tk保留；本机默认TTFT median889.564秒。

四问/三轮/取消恢复65步、优化多轮16步、1/2/4层及完整256输入14090.76秒（原14400秒）通过；三策略各3轮性能、最终32项host及sanitizer/C边界、真实tiny KASAN/lockdep/断连通过，13类资源零。修复busy/state发布窗口和验收器NaN比较；40-INT4失败、旧长输入超时、性能中断保留。QEMU/KMD和原官方题本轮未改；原129题与旧host/资产已过，未新增旧Base完整guest或完整Instruct长组KASAN，范围分列。详见[阶段6计划](11-阶段6实现计划.md)、[学习报告](../05-项目总结文档/13-阶段6任务总结报告.md)。4.5继续跳过，RDMA为可选阶段7；软件栈已提交`7a1bd2e`，指南同步提交，未push。下面的规划/实施中描述均为历史。


2026-11-18新目标：用户要求增加阶段6，实现通用大语言模型问答演示。[阶段6计划](11-阶段6实现计划.md)已编写，状态仅规划。采用首个受控Qwen2.5-0.5B-Instruct、host文字层/CLI、guest常驻C worker、现成virtio-serial和原GenerateStep/GPU链；文字与推理分工、EOS与最后token未回灌KV、严格token前缀、停止安全收尾和256上下文裁剪均列明。原阶段6 RDMA顺延为可选阶段7，4.5继续跳过。本轮未下载新权重、未实现代码、未commit/push；下一步6A-1先冻结身份/契约/预算，再6A-2资产/reference及6B/6C开发。下方旧“不启动阶段6”保留为当时历史。

2026-11-18阶段5整阶段复审完成本轮修复与限定回归：[复审记录](../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)、[新证据](../实验记录/阶段5复审/README.md)。修复tiny/prefix/poison的profile区间闭合；RMSNorm/RoPE沿T最多16行，原1M tick及绝对position/失败提交点不变；pack只清对齐空洞。新增10例host控制流、真实17/31/256行及位置255；普通/真实诊断primitives、tiny、recovery加正常完整context256共7guest通过，完整24层8步/20824fast/fallback0，542.14秒。129QTest、host/142坏资产/88fixture及四组ASan/UBSan/LSan通过；311源码和81证据冻结，旧649份证据SHA不变。完整256-token长prompt的24层端到端压力参考未新增，不能与容量256混称全覆盖；4.5继续跳过。本轮未commit/push，下方为历史。

2026-11-18提交补充：5B-7/8已按用户要求本地提交，软件栈`227e9b0`、QEMU`415d14e`，指南同步提交；305项源码、122份证据与暂存字节核对通过。未push；下方“未提交”为完成时历史，冻结manifest不回填新HEAD。

2026-11-17：5B-7/8限定任务与总验收完成，5A/5B主线闭环。修复已接受VM_BIND终态TIMEOUT的runtime LOST分类、QEMU执行对象OOM终止宿主风险；原数学/ABI/超时预算不变。当前普通/真实KASAN-lockdep各7组共14组通过：模型恢复各11例/128token压力、旧生命周期、准备取消、真实managed、旧HMM/PRIVATE、tiny、完整24层mixed各8步/20824fast/fallback0（472.55/4178.23秒）。142资产负例、88fixture、ASan/UBSan/LSan、129QTest通过；历史9阶段527份证据只读核验。启动source/实际根盘ELF/module与最终source差异保留，早期缺项不倒填；产品C/H在运行期间稳定。见[实现、真实问题与调试](../03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)、[新证据](../实验记录/阶段5B78/README.md)、[整阶段学习报告](../05-项目总结文档/12-阶段5A-5B任务总结报告.md)。本轮未commit/push，Vortex按用户要求跳过；下方为历史。

2026-11-17：按用户要求实施5B-7/8中，尚不提前勾选总完成。修复QEMU执行对象g_new0宿主OOM终止风险（g_try_new0/原队列错误IRQ），真实模型回归抓到runtime已接受VM_BIND终态ETIMEDOUT漏设LOST，按是否接受区分并补8项host契约。普通模型11类错误/恢复与16×8token压力已通过；当前完整24层mixed普通8步通过（20824fast/fallback0，472.55秒），诊断/其他总门禁继续串行运行。历史9个manifest与527份证据只读审计通过；实现和真实问题见软件栈docs/03-实现与复审/阶段5-算子与模型/阶段5B7-5B8实现记录.md，整阶段学习报告已起草。新source/ELF/module/root身份与旧历史分开，不回填旧HEAD；当前不commit/push。下方为历史。

2026-11-17：5B-5/6限定实现与门禁完成。CPU值参数快照与26×20剖析、完整dma_resv同步计数、有界PREFETCH_ON_START（64页/低2GiB/原2秒预算）落地。完整24层mixed模型普通六轮48步fast124944、诊断8步fast20824，fallback均0；2GiB guest/4GiB VRAM、TCG中位总时延393.88→306.15秒，约1.2865×（耗时减22.27%），COPY41680→32；三轮样本/median/p95全部保留。真实Qwen46页片段cold三轮均46fault，SYSTEM/PRIVATE准备后均0fault，CPU回迁、跨job重建及munmap后resident=0通过；正常/诊断取消及单页超时10题、当前direct tiny各5499fast、129QTest/旧HMM/PRIVATE/host sanitizer/legacy符号拒绝回归通过。初版缺栈、门闩窗口、串口回显误判等原始失败和诊断观察器版本差异保留，不回填历史来源。见[实现与问题](../03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)、[冻结证据/性能](../实验记录/阶段5B56/README.md)。未commit/push；5B-7/8未实施，4.5继续跳过。下方为历史。

5B-3/4提交补充（2026-11-17）：软件栈`65e4343`、QEMU`250f855`，指南同步提交；提交前172份源码及176份证据SHA、暂存原始字节核对通过。仅本地commit，未push；冻结manifest保留实施前父HEAD，不回填新提交。下方“未提交”为实施完成时历史。

2026-11-17：5B-3/4限定实现与门禁完成。完整原24层/151936词表，主集合160步、362408次fast dispatch、fallback=0。FP32三prompt各三轮greedy+teacher，2GiB混合三prompt及teacher，FP32/64MiB stream诊断8步、mixed/4GiB VRAM/512KiB view诊断8步通过；后者整轮宿主计时6924.46秒，小于冻结7200秒。129QTest、142资产负例、88fixture、17plan/30storage/4真实UNMAP及ASan/UBSan/LSan、新旧算子/tiny/prefix回归通过。旧混合64MiB并发诊断超时及两次中断单列保留；未关闭watchdog或改阈值。两个CPU reference独立测峰并与冻结JSON/bin精确一致。见[实现/问题/带注释命令](../03-实现与复审/阶段5-算子与模型/08-阶段5B3-5B4实现记录.md)及[证据](../实验记录/阶段5B34/README.md)。未commit/push；5B-5/6及以后未实施，4.5继续跳过。下方为历史。

5B-1/2提交补充：软件栈`edd913c`、QEMU`d4bcb1d`，指南同步提交。提交前llm/ops/runtime检查通过，40份源码、9项产物及冻结证据hash复核通过；暂存文件逐字节核对，日志CRLF/历史父HEAD不改。仅本地commit，未push。

2026-11-16：5B-1/2限定任务完成。固定Qwen2.5-0.5B base资产/tokenizer/reference、全24层CPU原/导出往返；真实前1/2/4层普通/诊断各12case/640tensor、fast8846/fallback0、完整词表top5全重合，64MiB显存峰值3,866,624B，退出资源归零。FP64校核与扩展误差观测补测通过；原129题/算子/host/runtime/旧tiny回归通过。5B-3完整GPU24层/8token尚未开始，4.5继续跳过。 见[实现与调试](../03-实现与复审/阶段5-算子与模型/07-阶段5B1-5B2实现记录.md)。下方旧状态为历史。

最新5A-7/8（2026-11-16）：用户态通用层执行器、受控FP32资产、1/2/4层tiny完成。三类真实guest每类27个case/1152个tensor、完整prefill与增量KV、每模型3次8-token greedy、实际显存耗尽回收、poison/reset与非有限logits拒绝通过；fast各5499命中/fallback0。17步完整5A门禁含原129题、新旧算子/host/runtime、默认设备旧cdev、正常/诊断生命周期与性能报告，全部退出0。见[实现与真实问题](../03-实现与复审/阶段5-算子与模型/06-阶段5A7-5A8实现记录.md)。5A完成仅指本阶段限定门禁；5B真实Qwen/模型资产/tokenizer未启动，4.5继续跳过。本轮已按用户要求本地提交，未push。下方旧状态为历史。

5A-7/8提交补充：软件栈 `d2c69aa`，指南同步提交；QEMU无改动。提交前llm/ops/runtime检查及31份源码、39项产物、32份冻结证据hash复核通过，未push。

最新5A-5/6（2026-11-16）：低精度实际矩阵链与有界tile/online attention/activation复用完成；新154次设备执行、67,212 codec检查、三类真实guest与原129题通过。64MiB设备运行超过总显存的W，工作区峰值155,648B；三轮比较保留负结果。详见[实现与调试](../03-实现与复审/阶段5-算子与模型/05-阶段5A5-5A6实现记录.md)。仅到5A-6，5A-7/真实Qwen未开始；本轮已按用户要求本地提交，未push。下方旧状态是历史。

5A-5/6提交补充：QEMU `1dd2938`、软件栈 `1ecf9f2`；指南同步提交。ops/runtime提交前检查通过，52份源码、29项产物、28份冻结证据hash一致；日志保留原始CRLF，未push。

最后更新：2026-11-16

5A-4提交补充：QEMU `b74c558`、软件栈 `cc6b7a2`，指南同步提交；提交前自测与冻结hash复核通过，未push。

最新5A-4（2026-11-16收尾）：九个FP32算子、真实RV32 C包/4KiB栈、固定footprint/别名、native同步库和SoftFloat状态机已完成。CPU/builtin/fast、SYSTEM/VRAM、边界与恢复；普通/实际诊断guest的14fixture+组合链、命中21/fallback0、退出存活资源归零，旧129/host/runtime通过。详见[实现记录](../03-实现与复审/阶段5-算子与模型/04-阶段5A4实现记录.md)。当前到5A-4，5A-5及后续未开始；本轮已按用户要求本地提交，未push。下方同日期/旧日期记录为历史。


提交补充：用户已授权本地提交5A-2/3，QEMU `73a2d08`、软件栈 `92c5ff7`；指南同步提交。提交前契约/runtime与冻结hash复核通过，未push，后续5A-4仍未启动。

最新实施：5A-2/3完成。SoftFloat最小ISA/数学基础、工具链/白名单/零栈、独立IEEE期望；fast连续FP32 vector/GEMV/GEMM、持久快照和单输出tile/K/提交游标，复用统一GPUVM/replay/fence。普通builtin/fast和实际KASAN/lockdep fast guest、原9项契约、129QTest及host/runtime通过；qNaN默认模式宿主断言已修复，PTE格式与-S时钟测试误设有原始失败记录。见[5A-2/3实现与调试记录](../03-实现与复审/阶段5-算子与模型/03-阶段5A2-5A3实现记录.md)。仅5A-1至3完成；后续5A-4/5B及Vortex未启动，不自动commit/push。下面同日期旧状态属于历史。


最新5A-1（2026-11-15）：计算包ABI1.0、64B头/args、84B DEMO_ADD1、tensor布局/溢出/别名、误差/数据集/基准JSON、只读能力与容量probe已实现。设备仍ABI1.3，cap bit13/实验属性experimental-kernel-abi，驱动bit12与56B COMPUTE_INFO；compute-backend只有builtin，fast明确拒绝且mask0。包识别/完整字节/args检查在replay step通过GPUVM进行，正常/实际KASAN-lockdep的9项guest、缺cap、16GiBprobe与129旧QTest通过。只有ID1执行；浮点和fast尚未实现。详见[5A1记录](../03-实现与复审/阶段5-算子与模型/02-阶段5A1实现记录.md)，下一步5A-2，未commit/push。下文“5A未开始”为此前历史。

5P学习资料补充：新增[阶段5前置任务总结报告](../05-项目总结文档/11-阶段5前置任务总结报告.md)，按容量/地址、七包实现、设备/驱动/runtime调用链、设计取舍、10个问题专题和带注释的host/guest调试组织。区分保存的失败、未完整冻结的早期构建错误、审查发现和故障注入；澄清跨file/跨进程、空闲view解绑/在途PRIVATE解绑等证据边界。本次只编辑文档，未改代码或重跑全门禁。

最新实施：用户授权完成5P，现已完成64MiB–16GiB/Linux64位4KiB限定实现与最终门禁。QEMU匿名稀疏映射、discard/reset失败关闭数据入口、动态位图与ABI1.3/bit12同步清零；KMD大BO先独占再零化发布、容量配额和56B MEMORY_INFO，SYSTEM/PRIVATE应急配额独立。runtime storage/view分离，4GiB以上offset经原GPUVM32位窗口执行；旧Malloc/managed限制仍在。64MiB/1/8/16GiB真实guest、8GiB实际KASAN/lockdep、旧PRIVATE/高端迁移池、错误/解绑、129QTest和host/runtime/兼容构建通过。见[5P实现记录](../03-实现与复审/阶段5-算子与模型/01-阶段5P实现记录.md)。下一步5A-1/2，未启动、未commit/push；下文“先规划”是历史。

最新补充：用户要求先写[阶段5前置-GPGPU动态显存配置实现计划](09-阶段5前置-GPGPU动态显存配置实现计划.md)，不直接写代码。已确认“动态”指启动容量可配且宿主按需分配，非运行中热扩容。5P规划64MiB–16GiB、稀疏匿名backing/reset、安全大BO零化、动态采样位图、容量配额与storage/view；现有32位GPUVA/普通2GiB窗口、managed1MiB不因扩容改变。只改指南文档，设备/驱动/runtime未改；5A开始前先完成5P。

最新执行安排（2026-11-15）：用户明确跳过阶段4.5，已编写[阶段5A–5B实现计划](10-阶段5A-5B实现计划.md)，尚未实现。目标仍是算子阶梯/fast-kernel及完整量化Qwen；CPU reference+builtin作对照，不依赖或宣称Vortex验证。采用同一COMPUTE/64B参数之上的版本化可执行kernel包、有限step与统一GPUVM；64MiB显存/驱动配额下流式加载，managed仍限定1MiB。计划单列最小ISA/数学、INT4、KV/GQA、模型版本锁及有界提交前PTE准备；现有PRIVATE预取不能等同GPU fault减少，跨job短租期不能声称永远warm。下一批建议5A-1/2，需用户另行要求实施。

2026-11-15整阶段复审：4A–4B限定路径完成；本轮修复runtime LOST终态/错误分类、收紧PRIVATE_COMPUTE能力条件，HMM先判断PRIVATE以省去热页迁移准备。新增真实4项竞争/权限/回迁测试、三轮热页A/B、memory trace无丢失/token/撤销先于释放检查；计划中XArray/多等待者合并明确保留为候选。最终门禁及负结果见[复审记录](../03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)。高VA/多范围/非一致性/取消应急RAM等未扩展；历史manifest不改，不自动commit。

学习资料补充（2026-11-15）：[4A–4B任务总结报告](../05-项目总结文档/10-阶段4A-4B任务总结报告.md)现作为整阶段学习入口，含12个重点案例、其他失败索引、带注释的lspci/sysfs/trace与完整单页示例。功能结果引用既有冻结证据，本次不改代码、不重跑完整guest、不改历史manifest。

## 项目定位

这是一个围绕 QEMU camp GPGPU 设备展开的长期 GPGPU 全栈实验。

主线目标是：

camp 基础实验 -> 更完整的 QEMU 设备模型 -> Linux 内核/用户态驱动栈 -> DRM/accel 风格驱动 -> 统一内存/缺页迁移 -> Qwen 推理。

这个项目不只是为了通过 camp 测题。长期价值是把 GPU 软件栈从头到尾讲清楚：PCI BAR/MMIO、DMA、MSI-X、SIMT 执行、命令提交、fence、GPU 虚拟内存、Linux 驱动接入、统一内存和模型推理。

## 重要本地资料

- [camp 实验概览](../../../GPU-guide/index)
- [实验手册](../../../GPU-guide/GPU实验手册)包含基础流程和 QTest 要求。
- [硬件手册](../../../GPU-guide/GPU硬件手册)包含寄存器、BAR、SIMT、DMA、MSI-X 和低精度格式。
- [参考项目](../../../GPU-guide/gpgpu参考项目.md)供设计对照。
- [项目计划书](../00-项目计划书.md)包含完整分阶段技术计划和面试叙事。

相关目录：

- [QEMU/camp 实现目录](../../../qemu-camp-2026-exper-Mryzyyzy/)
- [Linux 内核工作目录](../../../linux-7.2/)
- [Buildroot 与 rootfs](../../../buildroot-2025.02/)
- [软件栈仓库](../../README.md)包含 KMD、UMD、部署脚本、ABI/UAPI 和阶段总结。
- [xv6-riscv](../../../xv6-riscv/)仅在任务明确提到时使用。

## 当前主线

截至2026-11-14，4A-1至4A-7的限定低地址实现已完成。原SUBMIT增加MANAGED flag/注册ID但保持96B，QUERY保持72B并增加USERPTR_COMPUTE bit6；设备ABI1.2不变。runtime低地址arena可放多个数组，一个提交一个范围、全设备一个managed租期，满时EBUSY。异步job拥有heap lease/范围kref，单名额semaphore支持跨线程回收，done signal前撤根ACK/unpin；remove先剥离异步硬件租期，不等外部依赖阻塞的job最终free。1/4/16页补页先必需后可选、VMA边界停止；可选根切换ACK不可信仍必须reset。L2 COW只优化无逻辑bind变化的userptr克隆，普通VM_BIND不变，默认关闭。普通/独立HMM+KASAN/lockdep各三算子、外部Register、17项生命周期和完整20/21/11旧门禁通过；216性能样本、官方17/自有14/49/35、旧accel/cdev通过。真实THP建议EINVAL首次失败及源码审计发现的问题详见软件栈docs/03-实现与复审/阶段4-统一内存/阶段4A6-4A7实现记录.md和D032。当前最大1MiB、低于2GiB；不是任意多范围SVA，当时4B尚未开始；最新4B-0进展见下面补充。下文日期较早的记录为历史。

最新补充（2026-11-14）：4B-5/6完成限定真迁移闭环。驱动bit10 PRIVATE_COMPUTE、SUBMIT bit3 PRIVATE，仍96B；runtime ManagedQuery/Prefetch/LaunchManagedPrivate复用迁移与提交。HMM dev_private_owner仅多页池生效，自有PFN在lease/read_retry后转VRAM offset，PRIVATE持get_page而非GUP/DMA；撤根ACK后put，offset查询不反取pool gate。fault单页迁入复用migrate_chunk且按vma->vm_mm记身份，容量冲突SYSTEM，不在fault内重复淘汰。普通/实际KASAN+lockdep两种PRIVATE三算子、7项CPU MM/reset/COW/unbind/降权、旧全链路通过；129题QTest、57项Python/布局、副本、runtime两组契约、无DEVICE_PRIVATE兼容W=1、旧accel ABI1.0/1.1和legacy cdev本轮真实重跑。普通972+270样本三轮/median/p95；连续1MiB分16页dispatch守超时，16MiB明确拒绝。防抖减少DMA但不保证加速；超售预取有负收益。真实冷却误判、重复旧题标记、解绑后导出fd/ENODEV、整页大任务失败及分片对照均保存。软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B5-4B6实现记录.md及实验记录/阶段4B5-4B6；D036。默认关闭/root/低VA/1MiB/单租期与固定回迁预算不变，不冒称净RAM节省/物理GPU带宽/全局OOM与热拔无损。本轮不自动commit/push，旧冻结manifest不改。

此前补充（2026-11-14）：4B-3/4有界策略/生命周期完成。QEMU显式experimental-access、bit11、BAR0 0x840..84c原子访问集合，真实VRAM数据访问含TLB命中/RMW置位，迁移不标热。KMD migration_lru=1、驱动bit9/136B策略ioctl，旧112B以ALLOW_SYSTEM选择软预取；90%/75%默认水位、128扫描、1/4/16窗口、近期CPU回迁防抖，严格请求仍ENOSPC。gate串行采样/复用，单槽W1C防旧访问遗留，逐窗口finalize后值快照防结果record串用。CPU回迁不GFP/不等原job；真实错误DMA/SIGBUS，持续复制错误三轮后隔离pgmap/模块/DRM到最后VMA回收，资源全局计数可核对旧pool。实际全局RESET遗漏、隔离保活导致minor1和可选提交失败后窗口槽复用三次失败均保留/修复。两内核18项/三次重载、旧26/14/HMM3/4A、129QTest、49host及兼容W=1通过。四倍工作集256/64页实际淘汰208、H2D1048576/D2H851968字节；4页防抖开/关额外H2D0/16384，仅复制量证据。默认关闭，PRIVATE GPU PTE、GPU按需迁入、4B-5/6正式runtime与完整性能矩阵仍未交付；全局OOM/物理热拔不冒称已验证。见软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B3-4B4实现记录.md、实验记录/阶段4B3-4B4及D035。本轮不自动commit/push。

此前4B-1/2验收（2026-11-14）：4B-1/2有界批量真实迁移完成。新增gpgpu_migrate.c/h、PRIVATE_MIGRATE bit8与112B ioctl/16B逐页结果，默认private_migrate=0，与spike互斥。8MiB VRAM/应急RAM保留、64页/VMA分段三阶段、bitmap/PFN索引/(mm,VA)哈希、槽代次/状态/module/mm/DRM引用。零页/COW/权限/真实FOLL_PIN/部分成功与真实BAD_DMA回滚、自通知不跳过别名；CPU回迁不等原job、不GFP分配。初版25题双内核通过后，新增mremap旧VA复用题真实抓到缓存身份误写，修复XOR/INSPECT/幂等判断为实际PTE/PFN，隔离失败UNRESOLVED。最终两内核各26题、旧14/HMM3/完整4A及121题QTest、46项host与兼容W=1通过。固定保留池不是LRU/净节省RAM；PRIVATE GPU PTE/按需迁入/超售/runtime和4B-3至4B-6尚未完成，不自动commit/push。细节与原始失败见软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B1-4B2实现记录.md、实验记录/阶段4B1-4B2及D034。

此前4B-0验收（2026-11-14）：4B-0单页真迁移可行性门禁已通过。QEMU可选MAINT bit10/0x800–0x828独立同步维护DMA（仍ABI1.2），Linux显式private_spike=1才开放64B特权PRIVATE_SPIKE ioctl/驱动bit7。PRIVATE PFN仅身份，真实数据在共用drm_mm的4KiB VRAM槽；CPU migrate_to_ram使用预留RAM目标做D2H，MM提交后源页/目标引用按核心规则收尾，无有效RAM shadow。申请2MiB身份资源实际扩128MiB，struct page估算约2MiB，必须记录成本。普通/独立HMM+DEVICE_PRIVATE+KASAN/lockdep各14项、3项HMM selftest、完整旧4A通过；官方17/自有14/49/35/维护6共121题通过。继续受限真迁移，默认关闭；4B-1至4B-6和SIMT PRIVATE页表/算子未实现。真实错误与接口/锁序/引用/手工观察见软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B0真实迁移可行性报告.md和D033。本轮未commit/push。

阶段 0 已于 2026-09-21 完成：`make -f Makefile.camp test-gpgpu` 为 17/17、score 100/100。

阶段 1A 的第二批工作已完成：ABI v1 ring 现已具备真实 MSI-X、IRQ mask/ACK、PBA pending、轮询恢复、ring 边界检查、stop/reset、timeout 和错误注入恢复。compute、DMA、错误分别使用 MSI-X vector 0/1/2；BAR2 RAM-backed 已完成书面评估，阶段 1A 保持 IO-backed 实现。GPUVM/fault queue 后移到 DRM/GPUVM 阶段，避免范围同时展开。

阶段 1B 已完成：计算入口已统一经过 `gpgpu_backend_ops` 的
`builtin-rv32` 后端；解释器已支持整数 `lb/lbu/lh/lhu/lw/sb/sh/sw`、
`beq/bne/blt/bge/bltu/bgeu/jal/jalr` 和 RV32M `mul`。RV32F 已支持
`flw/fsw`、比较、`fmadd.s`，并把关键算术和转换迁移到 QEMU SoftFloat。阶段 1
固定了 64 字节 kernel args ABI，已用 vector add、ReLU、8x8 GEMM 与 CPU
reference 逐元素比较；97 元素 vector add 覆盖多 warp、多 block 与尾部 lane。
非法访存、非法指令和超时也有 QTest。自有 QTest 当前为 `14/14`，官方 camp
回归仍为 `17/17`、score `100/100`。

阶段 2 已完成，见 `06-阶段2实现计划.md`。KMD 源码位于
`../../gpgpu-kmd/`，作为独立仓库中的树外 Kbuild 模块管理；它动态映射
BAR0/2/4，校验 ABI/capability，分配 coherent command ring，并注册 compute/DMA/error
三路 MSI-X。probe 会实际提交 `NOP -> FENCE -> VRAM DMA`；guest 已验证驱动绑定、
`/dev/gpgpu0`、DMA 中断计数和 `rmmod/insmod` 重载。阶段 2B 也已完成：每文件
`xarray` handle/token、4 KiB best-fit VRAM BO、受限 BAR2 mmap、短期 user-page pin
与 DMA-mapped SG 已接入 `MEMCPY`。2C 已将 `SUBMIT`、64B args 校验、COMPUTE
descriptor、per-file job FIFO、`WAIT/poll/REAP` 接入同一 completed-seqno 路径；guest
回归同时验证 H2D/D2H/COMPUTE、FIFO 回收和非法 submit。2D 已新增最小 `gpgpu-runtime`：
UMD 以 BO capability 绑定替代应用可见的 VRAM 地址，guest smoke 已验证 vector add、ReLU、
8x8 GEMM、timeout -> reset -> 恢复提交和 rmmod/insmod。收尾已实现 `GET_INFO`、debugfs
(`ring/jobs/bos/stats/last_error`) 和 submit/complete/DMA-map/reset tracepoint；guest 自动验收
覆盖双进程 capability 隔离、并发 DMA、`SIGKILL`、close 与重载。64 MiB 基线表明 IO-backed
BAR2 mmap 约 21-22 MiB/s，而分块 DMA 约 1.0-1.1 GiB/s，因此大块数据默认走 DMA（D019）。
阶段 2 总结见 [阶段2任务总结报告.md](../05-项目总结文档/06-阶段2任务总结报告.md)。下一步进入阶段 3，设计 DRM/accel、GEM
与 4 KiB GPUVM/VM_BIND 的迁移边界。

阶段 0 门禁：

```sh
make -f Makefile.camp test-gpgpu
```

目标结果：17 个 QTest 全部通过，且不回退已有行为。阶段 1 自有测试通过命令为 `make -f Makefile.camp test-gpgpu-stage1`。

阶段 0 的可复盘总结见 [阶段0任务总结报告.md](../05-项目总结文档/03-阶段0任务总结报告.md)。

## 阶段 3 当前进度（2026-10-29）

3A、3B、3C、3D-1/3D-2、3E和3F已完成验收。`../../gpgpu-accel/`
已有 QUERY、SYSTEM shmem GEM、VRAM GEM/drm_mm、受限 mmap、CPU_PREP/FINI 和 SYSTEM
PRIME；三设备 guest 验证两个不同 importer attachment、SCM_RIGHTS、配额、故障 unwind、
保留VMA/dma-buf后解绑和模块重载，QEMU exit=0。当前研究ABI1.1的accel caps=0xf，
正式VM_BIND/SUBMIT/COPY已开放；默认ABI1.0仍为BO|PRIME=0x9，GPUVA ioctl返回不支持。

QEMU 的 `gpgpu_vm.[ch]` 已支持统一访存、两级页表、64 context、256项TLB、范围失效/
换根/ID复用、v2 COPY/VM_BIND与保留VRAM的engine reset。显式 `experimental-gpuvm=on`
上报ABI1.1/caps0x37f；默认ABI1.0/caps0x3f不变，fault replay仍关闭。
`make -f Makefile.camp test-gpgpu-gpuvm` 累计49/49（3F新增TLB诊断计数用例），官方仍17/17、阶段1仍14/14。

3C 使用单scheduler/credit=1、每file entity、独立hardware fence、drm_exec/resv、
binary/timeline/sync_file与共享IRQ/poll完成路径。TEST_JOB仅参数开启+CAP_SYS_ADMIN，
只接受BO句柄/偏移，不改变已冻结GPUVA COPY语义；3E正式GPUVA另用生产ioctl接通。
真实问题包括成功状态1误作ERR_PTR、sync_file容器不含叶错误、timeline旧点GC，详见
[阶段3C与3D-2实现记录.md](../03-实现与复审/阶段3-DRM与GPUVM/02-阶段3C与3D-2实现记录.md)。

3E用drm_gpuvm管理VA树，coherent两级页表采用不可变快照，batch失败整体丢弃；
planned/active/job各持根引用，换根ACK或engine停止后才回收旧BO/表。单串行engine
只驻留一个硬件context，同快照任务NOP复用TLB，改映射全根REPLACE，未做范围COW。
compute保守同步所有映射，COPY按双端范围；fault保存地址/原因后推进epoch，旧file
FAULT/LOST需关闭重开，不重放。页表64MiB/设备、映射256/快照、job128/file限额。
runtime默认accel，不自动回退cdev；legacy显式构建。每launch独立args，SYSTEM staging
及binary syncobj/sync_file保留到完成，DeviceSynchronize收尾全部D2H。参数快照COPY
目前同步；没有宣称参数池/低延迟launch。三个算子、线程/双进程、交错计算换根解绑、
恶意kernel隔离、重载guest通过；真实drm_gpuva_find语义误用和ECALL测试错误见
[阶段3E实现记录.md](../03-实现与复审/阶段3-DRM与GPUVM/03-阶段3E实现记录.md)。

3F完成root诊断engine/full reset、CONTENT_LOST、资源当前量/峰值、trace、一次性页表/任务/probe注入。
普通和独立KASAN/lockdep三设备guest通过SIGKILL、pending解绑/VMA/dma-buf、probe unwind、
64context/256mapping/128job/64MiB页表预算、2轮8进程算子压力及重载；旧阶段2单设备guest重跑通过。
设备只读TLB hit/miss/PTE read/驱逐计数位于BAR0 0x0650–0x066c。部署显式设置gpu_sched RR，
修正3B/3E先加载FIFO使3C公平性断言偶发失败。accel debugfs需在注册后显式初始化，本内核不调旧回调。
完整自动脚本在软件栈 `gpgpu-accel/scripts/运行阶段3F完整验收.sh`；原始配置/hash/日志/CSV在
`docs/实验记录/阶段3F/`。三轮性能2772条传输+189条算子；legacy/accel统一256KiB分块，
由非页对齐与碎片SG最坏页段数推导，1MiB可能跨257页而超ring。复用减少PTE读取但未普遍加速；
accel staging/全根重建成本明显，不能伪称已优化为生产性能。真实问题见 `../03-实现与复审/阶段3-DRM与GPUVM/04-阶段3F实现记录.md`；
全阶段总结/阅读路线/面试问答见 [阶段 3 任务总结报告](../05-项目总结文档/07-阶段3任务总结报告.md)。下一阶段4A，fault replay仍关闭。

完整学习报告位于 [阶段3A-3B-3D1任务总结报告.md](../05-项目总结文档/08-阶段3A-3B-3D1任务总结报告.md)，
按源码、真实故障/复查问题、定位与修复、测试证据及 host/guest 手工调试组织，作为本轮复习入口。

## 长期约束

阶段4A已完成4A-1/2及4A-3最小路径（2026-10-30）。设备新增显式ABI1.2，保持v2/64B
descriptor，持久warp/有限step/整访存提交、COPY游标、fault queue/vector3与维护mailbox；
QTest35项和原17/14/49全部通过。Linux最小主动路径仍用ABI1.1，支持低地址匿名私有
register/unregister/QUERY/同步USERPTR_COPY，HMM快照后只pin触及页、DMA-map建立同址
SYSTEM PTE，临时根不进planned，收尾先撤销ACK再unmap/dirty unpin。未完成依赖/锁竞争
EBUSY，等待2秒上限并阻止排队旧image重装；实际11项+reset/unbind、三次三算子和旧cdev
guest通过。当前Linux拒绝设备1.2，不宣称已有4A-4自动补页。真实FCSR位序和旧自有断言
互相掩盖、XOR测试输入超ISA、MMIO DMA重入保护及撤销状态等见
[本轮实现记录](../03-实现与复审/阶段4-统一内存/01-阶段4A1-4A3实现记录.md)。中文注释已覆盖新实现与测试。
本轮普通HMM内核未启用KASAN/lockdep；不借历史3F证据证明新路径。下一步4A-4，4B未启动。

2026-10-29复审补充：原3F测试没有覆盖“仅剩sync_file且scheduler已释放”。新增构造真实
复现`drm_sched_fence_get_timeline_name` KASAN UAF，改为对外独立completion fence，
每file一个context且序号在发布锁内递增。跨模块卸载测试又抓到模块静态lockdep key失效，
改由Linux7.2 `dma_fence_init64(..., NULL, ...)`初始化核心内嵌锁；终态断开无release/wait
的驱动ops。复审同时补真实EMFILE后的runtime LOST、CPU接管晚于fence、32位DMA mask
算子测试、3条正式descriptor分配和单叶完成查询。详细学习/真实失败/调试命令见
[阶段3C-3F任务总结报告.md](../05-项目总结文档/09-阶段3C-3F任务总结报告.md)。新旧验收证据分开保存，
不能用历史全绿代表新增测试已经通过；最终复审结果以报告验收附记为准。本轮不自动提交。

- camp 计分路径要保持干净、可解释。
- guest 侧代码不要硬编码 PCI BAR 物理地址，优先动态发现资源。
- 阶段 0 legacy DISPATCH 只做兼容；后续 KMD/UMD 一律走 ring。
- 严格区分 CPU VA、GPUVA、DMA address/IOVA 和 VRAM offset。
- GPUVM v1 使用 4 KiB 基础页。
- Vortex 是验证后端，fast-kernel 是大模型性能后端。
- 参考项目许可证风险要一直可见：读设计可以，复制 AGPL 代码会带来许可证义务。
- 当硬件手册、QTest 和实现不一致时，记录假设；计分时以 QTest 行为为准。
- 核心差异化部分优先独立实现。

## 待确认问题

- 阶段4A–4B的具体计划见 [阶段4A-4B实现计划.md](08-阶段4A-4B实现计划.md)：4A-1至4A-7限定低地址路径已完成，4B-0单页门禁已通过，4B-1至4B-6限定路径已完成，后续按总计划另行安排。
- 4A按当前RV32/32位GPUVA先做低地址同址；可续跑执行状态与维护mailbox解决精确恢复和暂停任务自依赖；notifier返回前停止旧访问，queued/planned也校验backing代次。参数编号/布局/caps/预算在4A-1冻结。
- 全根重建作为基线，再测8KiB根/L2表COW与批量补页；短期pin在失效/任务结束时撤销，不用永久pin伪造warm-run收益。自动补页需继续设计backing代次与queued/planned的异步撤销。
- 4B先两周验证PRIVATE pgmap、真实VRAM搬运、CPU fault回迁、正常解绑和应急回迁资源；若不可行才按总计划的显式协议fallback交付，明确不是真迁移。采样LRU/防抖须有独立A/B证据。
- cdev UAPI v0 到 DRM/accel 的兼容与弃用说明如何组织？
- RAM-backed BAR2 的迁移、越界语义与性能收益是否值得开启独立实验分支？

## 阶段6当前实施交接

软件栈新建gpgpu-chat，详见其README、docs/03-实现与复审/阶段6-问答与性能/阶段6实现记录.md及[阶段 6 任务总结报告](../05-项目总结文档/13-阶段6任务总结报告.md)。Instruct独立资产与CPU参考就绪；host/C协议、sanitizer、原129QTest和真实tiny诊断通过。完整256-token组14400秒超时FAIL，完整问答/多轮/性能仍在运行，不能称阶段6完成。产品保持原GPU链，没有CPU模型回退；4.5/Vortex仍跳过。当前无commit/push授权。

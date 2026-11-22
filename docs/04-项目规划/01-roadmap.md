# 路线图

2026-11-19提交更新：本轮性能优化与逐行日志已本地提交，软件栈`c748eaf`、QEMU`604d0d9`；指南同步记录，未push。下方未提交表述为实施时历史，阶段目标及4.5跳过安排保持原定范围。

2026-11-19性能更新：交互默认独立O2推理版＋有界立即续跑＋单槽参数缓存，同一完整模型/问题三轮TTFT median129.624秒、后续间隔10.466秒。原889.564/50.721秒保持历史证据；129题两种调度、独立全词表比较、真实诊断/资源零、33host通过。阶段6功能目标不变，未重跑256长组/完整FP32。机制、真实问题与复现见[性能优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)。后续先重新剖析矩阵/小任务固定成本，再评估stride、多行与预算；本轮未提交，4.5继续跳过。

2026-11-19：[阶段6文字问答](11-阶段6实现计划.md)已完成。真实问答/多轮/取消、256输入、三策略九次性能、最终32项host/sanitizer/C边界及真实tiny诊断通过；完整长组14090.76秒，普通演示TTFT median889.564秒。失败、中断及版本边界见[学习报告](../05-项目总结文档/13-阶段6任务总结报告.md)。4.5跳过，RDMA为可选阶段7，软件栈已提交`7a1bd2e`，指南同步提交，未push；下方为历史。

2026-11-18：[5A–5B整阶段复审](../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)修复profile闭合、长行norm/RoPE预算，减少pack重复写并补中文注释。当前7组定向guest、129QTest、host/资产/fixture/四组sanitizer通过；正常完整24层context=256/8步耗时542.14秒、20824fast/fallback0。历史9阶段及5B78证据只读核验，新结果在[独立证据](../实验记录/阶段5复审/README.md)。容量256和完整256-token长prompt端到端压力分开，后者未新增实测；不改变项目目标、不启动阶段6、不接4.5，未commit/push。下方为历史。

2026-11-17：5B-7/8限定任务与总验收完成，5A/5B主线闭环。修复已接受VM_BIND终态TIMEOUT的runtime LOST分类、QEMU执行对象OOM终止宿主风险；原数学/ABI/超时预算不变。当前普通/真实KASAN-lockdep各7组共14组通过：模型恢复各11例/128token压力、旧生命周期、准备取消、真实managed、旧HMM/PRIVATE、tiny、完整24层mixed各8步/20824fast/fallback0（472.55/4178.23秒）。142资产负例、88fixture、ASan/UBSan/LSan、129QTest通过；历史9阶段527份证据只读核验。启动source/实际根盘ELF/module与最终source差异保留，早期缺项不倒填；产品C/H在运行期间稳定。见[实现、真实问题与调试](../03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)、[新证据](../实验记录/阶段5B78/README.md)、[整阶段学习报告](../05-项目总结文档/12-阶段5A-5B任务总结报告.md)。本轮未commit/push，Vortex按用户要求跳过；下方为历史。

2026-11-17：5B-5/6限定实现与门禁完成。CPU值参数快照与26×20剖析、完整dma_resv同步计数、有界PREFETCH_ON_START（64页/低2GiB/原2秒预算）落地。完整24层mixed模型普通六轮48步fast124944、诊断8步fast20824，fallback均0；2GiB guest/4GiB VRAM、TCG中位总时延393.88→306.15秒，约1.2865×（耗时减22.27%），COPY41680→32；三轮样本/median/p95全部保留。真实Qwen46页片段cold三轮均46fault，SYSTEM/PRIVATE准备后均0fault，CPU回迁、跨job重建及munmap后resident=0通过；正常/诊断取消及单页超时10题、当前direct tiny各5499fast、129QTest/旧HMM/PRIVATE/host sanitizer/legacy符号拒绝回归通过。初版缺栈、门闩窗口、串口回显误判等原始失败和诊断观察器版本差异保留，不回填历史来源。见[实现与问题](../03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)、[冻结证据/性能](../实验记录/阶段5B56/README.md)。未commit/push；5B-7/8未实施，4.5继续跳过。下方为历史。

2026-11-17：5B-3/4限定实现与门禁完成。完整原24层/151936词表，主集合160步、362408次fast dispatch、fallback=0。FP32三prompt各三轮greedy+teacher，2GiB混合三prompt及teacher，FP32/64MiB stream诊断8步、mixed/4GiB VRAM/512KiB view诊断8步通过；后者整轮宿主计时6924.46秒，小于冻结7200秒。129QTest、142资产负例、88fixture、17plan/30storage/4真实UNMAP及ASan/UBSan/LSan、新旧算子/tiny/prefix回归通过。旧混合64MiB并发诊断超时及两次中断单列保留；未关闭watchdog或改阈值。两个CPU reference独立测峰并与冻结JSON/bin精确一致。见[实现/问题/带注释命令](../03-实现与复审/阶段5-算子与模型/08-阶段5B3-5B4实现记录.md)及[证据](../实验记录/阶段5B34/README.md)。未commit/push；5B-5/6及以后未实施，4.5继续跳过。下方为历史。

2026-11-16：5B-1/2限定任务完成。固定Qwen2.5-0.5B base资产/tokenizer/reference、全24层CPU原/导出往返；真实前1/2/4层普通/诊断各12case/640tensor、fast8846/fallback0、完整词表top5全重合，64MiB显存峰值3,866,624B，退出资源归零。FP64校核与扩展误差观测补测通过；原129题/算子/host/runtime/旧tiny回归通过。5B-3完整GPU24层/8token尚未开始，4.5继续跳过。 见[实现与调试](../03-实现与复审/阶段5-算子与模型/07-阶段5B1-5B2实现记录.md)。下方旧状态为历史。

最新5A-7/8（2026-11-16）：用户态通用层执行器、受控FP32资产、1/2/4层tiny完成。三类真实guest每类27个case/1152个tensor、完整prefill与增量KV、每模型3次8-token greedy、实际显存耗尽回收、poison/reset与非有限logits拒绝通过；fast各5499命中/fallback0。17步完整5A门禁含原129题、新旧算子/host/runtime、默认设备旧cdev、正常/诊断生命周期与性能报告，全部退出0。见[实现与真实问题](../03-实现与复审/阶段5-算子与模型/06-阶段5A7-5A8实现记录.md)。5A完成仅指本阶段限定门禁；5B真实Qwen/模型资产/tokenizer未启动，4.5继续跳过。本轮已按用户要求本地提交，未push。下方旧状态为历史。

最新5A-5/6（2026-11-16）：低精度实际矩阵链与有界tile/online attention/activation复用完成；新154次设备执行、67,212 codec检查、三类真实guest与原129题通过。64MiB设备运行超过总显存的W，工作区峰值155,648B；三轮比较保留负结果。详见[实现与调试](../03-实现与复审/阶段5-算子与模型/05-阶段5A5-5A6实现记录.md)。仅到5A-6，5A-7/真实Qwen未开始；本轮已按用户要求本地提交，未push。下方旧状态是历史。

最后更新：2026-11-16

最新5A-4（2026-11-16收尾）：九个FP32算子、真实RV32 C包/4KiB栈、固定footprint/别名、native同步库和SoftFloat状态机已完成。CPU/builtin/fast、SYSTEM/VRAM、边界与恢复；普通/实际诊断guest的14fixture+组合链、命中21/fallback0、退出存活资源归零，旧129/host/runtime通过。详见[实现记录](../03-实现与复审/阶段5-算子与模型/04-阶段5A4实现记录.md)。当前到5A-4，5A-5及后续未开始；本轮已按用户要求本地提交，未push。下方同日期/旧日期记录为历史。


最新实施：5A-2/3完成。SoftFloat最小ISA/数学基础、工具链/白名单/零栈、独立IEEE期望；fast连续FP32 vector/GEMV/GEMM、持久快照和单输出tile/K/提交游标，复用统一GPUVM/replay/fence。普通builtin/fast和实际KASAN/lockdep fast guest、原9项契约、129QTest及host/runtime通过；qNaN默认模式宿主断言已修复，PTE格式与-S时钟测试误设有原始失败记录。见[5A-2/3实现与调试记录](../03-实现与复审/阶段5-算子与模型/03-阶段5A2-5A3实现记录.md)。仅5A-1至3完成；后续5A-4/5B及Vortex未启动，不自动commit/push。下面同日期旧状态属于历史。


2026-11-15整阶段复审：4A–4B限定路径完成；本轮修复runtime LOST终态/错误分类、收紧PRIVATE_COMPUTE能力条件，HMM先判断PRIVATE以省去热页迁移准备。新增真实4项竞争/权限/回迁测试、三轮热页A/B、memory trace无丢失/token/撤销先于释放检查；计划中XArray/多等待者合并明确保留为候选。最终门禁及负结果见[复审记录](../03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)。高VA/多范围/非一致性/取消应急RAM等未扩展；历史manifest不改，不自动commit。

## 里程碑概览

| 里程碑 | 阶段 | 目标 | 验收门禁 |
|---|---:|---|---|
| M0 | 0 | camp 基础设备实现（已完成） | `make -f Makefile.camp test-gpgpu` 17/17，100/100 |
| M1A | 1A | ABI v1、ring、doorbell、DMA、MSI-X（已完成） | 扩展 QTest 全绿，baseline 17/17 不回退 |
| M1B | 1B | 计算 ISA v1 与基础算子（已完成） | vector add、GEMM、ReLU 与 CPU reference 一致 |
| M2 | 2 | ring 驱动的 cdev KMD + UMD（已完成） | guest 全链路、双进程隔离和 reset 恢复 |
| M3 | 3 | accel/DRM、GEM、调度、4 KiB GPUVM（已完成） | 3F完整链路、双内核压力与三轮性能证据通过 |
| M4A | 4A | HMM地址镜像和可恢复缺页（限定低地址已完成） | managed三算子、双内核17项生命周期/完整旧门禁、216样本、115项QTest和旧栈 |
| M4B | 4B | 限定DEVICE_PRIVATE迁移、PRIVATE算子、runtime与策略已完成 | 普通/实际KASAN+lockdep、7项PRIVATE生命周期、972+270性能样本、129QTest、57host与旧accel/cdev |
| M4.5 | 4.5 | Vortex simx 多后端验证（本轮按用户要求跳过，未完成） | 本轮不作为M5前置门禁 |
| M5P | 5前置 | 启动可配64MiB–16GiB与按需宿主存储（限定实现完成） | 容量/动态位图、安全零化、高位GPUVM、窗口与RSS证据 |
| M5A | 5A | 算子阶梯、fast-kernel（限定门禁已完成） | CPU/builtin/fast数值、恢复协议与tiny transformer |
| M5B | 5B | 完整Qwen（限定门禁及复审修复完成） | logits/top-k、至少8 token、量化容量与统一内存证据；完整256-token长prefill待补 |
| M6 | 6 | 通用文字问答演示（已完成） | Instruct身份、真实问答/流式、多轮/停止、长输入、三策略性能与最终整合回归通过 |
| M7 | 7 | RDMA 等stretch工作（可选） | 推理与交互主线稳定后再安排 |

## 近期下一步

2026-11-19：阶段6完成后可先用一键CLI学习/演示，并阅读完整学习报告。后续模型规模、低延迟、参数池或可选RDMA需用户另行定范围；不自动启动4.5或新阶段。

2026-11-15：5A-1契约/数据格式/容量probe完成，普通/诊断9题、缺能力、16GiBprobe、host及129QTest通过。仅builtin登记DEMO，fast和其他算子未实现；下一步5A-2数学/最小ISA，不自动开始。见[5A1记录](../03-实现与复审/阶段5-算子与模型/02-阶段5A1实现记录.md)。

2026-11-15实施更新：5P-1至5P-7限定实现与最终全门禁通过。64MiB/1/8/16GiB真实guest、高位COMPUTE/PRIVATE回迁、8GiB KASAN/lockdep、三轮RSS与错误/解绑、129QTest及host/runtime/兼容构建通过。协议为显式ABI1.3/bit12零化、驱动bit11和56B MEMORY_INFO；下一步5A-1/2，未自动开始。过程见[5P实现记录](../03-实现与复审/阶段5-算子与模型/01-阶段5P实现记录.md)。后面的“仅计划”为本次实施前历史。

最新安排：先制订[5P动态显存配置计划](09-阶段5前置-GPGPU动态显存配置实现计划.md)，再实施5A。用户选择启动时指定几GiB、宿主按实际访问分配，不做在线热扩容；本轮明确要求不改代码。64MiB保留压力基线，新增容量感知常驻/视图/流式策略；此前直接开始5A-1/2的建议以本条为准。

2026-11-15用户指定：跳过4.5，先制订[阶段5A–5B实现计划](10-阶段5A-5B实现计划.md)。已完成计划，未开始代码；推荐先5A-1契约与5A-2数学/最小ISA，再接5A-3 fast闭环。总计划目标不变；模型流式权重受64MiB VRAM/驱动配额限制，managed不扩为任意大模型SVA。后面的“另行安排4.5”等句子为此前历史，不覆盖本条最新安排。

4A–4B限定实验路径已完成。4B-5/6补齐PRIVATE GPU PTE、GPU按需迁入和runtime预取；7项真实PRIVATE页表生命周期、普通/诊断及完整新旧链路、972+270性能矩阵通过。负结果保留：防抖减少DMA不等于降低延迟，过量预取在超售时更慢。默认关闭、root、低于2GiB、1MiB范围/单租期、固定VRAM+同量应急RAM预算不变。下一步按项目书另行安排4.5/后续算子，不自动开始。见[4B-5/6记录](../03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。

此前4B-3/4状态：4A与4B-0至4B-4有界实现已完成；下一步4B-5/6未启动。显式访问位图/采样LRU、两水位与有限扫描、1/4/16预取/SYSTEM回退、防抖、CPU fault与reset/remove、应急回迁/复制故障隔离通过两内核各18项和三次重载。旧26/14/HMM3/4A、129项QTest与49项host自测通过。真实RESET清理遗漏、DRM minor保留及窗口结果槽复用问题有原始失败。默认关闭，未声明SIMT PRIVATE PTE/完整runtime/性能矩阵/物理热拔无损。见[4B-3/4记录](../03-实现与复审/阶段4-统一内存/08-阶段4B3-4B4实现记录.md)。下文较早状态为历史。

1. 阶段 2 已完成：UAPI、树外 KMD、最小 UMD、guest 自动验收、debugfs/tracepoint、双进程/并发/异常退出门禁均已落地。
2. BAR2 基线已记录：64 MiB 级 IO-backed mmap 约 21-22 MiB/s，分块 DMA 约 1.0-1.1 GiB/s；主线保持 IO-backed，批量数据走 DMA。
3. 阶段3已完成3A至3F：正式GPUVA/runtime、恢复/共享生命周期、统计trace、真实KASAN/lockdep guest、旧cdev回归、2772条传输与189条算子性能样本全部通过。设备GPUVM49/49，QEMU均exit=0。完整证据和真实失败见软件栈 `../03-实现与复审/阶段3-DRM与GPUVM/04-阶段3F实现记录.md`、`docs/实验记录/阶段3F/`。下一步按阶段4A设计HMM/notifier/可恢复缺页边界，不自动启动；范围COW、参数池和fault replay仍未实现。
4. 保持阶段 1 自有 QTest 14/14 与官方 camp QTest 17/17、score 100/100 作为每个后续实现包的回归门禁。

2026-10-29：已新增 [阶段4A–4B实现计划](08-阶段4A-4B实现计划.md)，不改变总计划目标。
下一实现包为4A-1（契约与配置），随后4A-2精确暂停设备与4A-3 userptr镜像可并行。
4A需验证32位低地址同址、精确恢复、notifier撤销与有界补页；4B需先做两周真迁移spike。
本轮只完成设计文档；HMM、fault replay、private迁移和候选性能优化仍未实现，里程碑不勾完成。

2026-10-30实施更新：4A-1/2和4A-3最小路径已完成。QEMU显式ABI1.2提供持久执行、
fault queue/vector3和维护mailbox，35项自有恢复测试通过；Linux ABI1.1提供主动
USERPTR_COPY，实际HMM快照/局部短pin/DMA/临时SYSTEM根/撤销已验证，11项及reset/unbind
两组guest通过。原17/14/49和旧cdev guest不回退。详见[实现记录](../03-实现与复审/阶段4-统一内存/01-阶段4A1-4A3实现记录.md)。
下一步4A-4：接通自动fault worker和watchdog协调；4A-5真实诊断压力与4A-6 managed runtime/COW
仍未完成，M4A不标整体完成。设备手工恢复和Linux主动镜像不是同一套自动恢复能力。

复审与学习入口：[3C–3F任务总结报告](../05-项目总结文档/09-阶段3C-3F任务总结报告.md)。
完成后的复审新增独立完成fd生命周期、真实EMFILE、CPU cache接管顺序和32位DMA mask门禁；
抓到真实scheduler fence UAF及修复过程中的lockdep问题。历史3F证据不覆盖，复审结果另存，
以报告验收附记区分最终通过与中间失败；本轮不启动阶段4。

## 阶段 0 Checklist

- [x] 确认 QEMU 目录能构建。
- [x] 运行 `make -f Makefile.camp test-gpgpu`。
- [x] 把 17 个测题映射到寄存器、VRAM、执行器和转换逻辑。
- [x] 实现 PCI realize / BAR 注册。
- [x] 实现 MMIO 信息/控制/IRQ 状态/分发寄存器。
- [x] 实现 VRAM 访问。
- [x] 实现 DMA 寄存器和 IRQ 寄存器语义。
- [x] 实现 RV32I/SIMT 执行。
- [x] 实现 RV32F。
- [x] 实现 BF16/FP8/FP4 转换行为。
- [x] 达到 17/17，score 100/100。

阶段 0 不包含真实 DMA 数据搬运、真实 MSI-X 投递或 BAR4 doorbell 语义；这些是阶段 1A 的设备扩展任务。

## 暂存议题

- 阶段 2 UAPI v0 的 ioctl 结构最终字段和错误码。
- KMD module、libgpgpu 和 guest tests 的可重复 rootfs 安装脚本。
- 4 KiB 两级 GPU 页表格式，以及后续 64 KiB large page 编码。
- fault queue ABI。
- `drivers/accel/gpgpu/` 下的 DRM/accel 文件布局。
- `DEVICE_PRIVATE/migrate_vma` 与虚拟 PCI VRAM 的 feasibility。
- Vortex simx 的标准 RV32I/RV32F 桥接范围。
- Qwen 模型大小和量化路径。

阶段6实施续记：文字/协议与常驻worker已落地，原129QTest、host/sanitizer及真实tiny KASAN/lockdep生命周期通过；完整Instruct首步全词表比较通过，余下聊天/性能仍在运行。完整256输入14400秒超时FAIL，整阶段门禁尚未满足，必须保留失败并定位性能，不能按完成归档。

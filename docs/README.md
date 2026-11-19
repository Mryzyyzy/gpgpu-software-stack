# 技术文档索引

2026-11-19性能优化：[阶段6性能优化记录](阶段6性能优化记录.md)与[冻结证据](实验记录/阶段6性能优化/README.md)。同一完整模型/29-token问题，新默认三轮首token中位129.6秒、后续间隔10.5秒；独立O2构建、有界立即续跑及参数页缓存，保留原调试/idle/无缓存对照。

阶段6已完成（2026-11-19）：[聊天入口](../gpgpu-chat/README.md)、[协议契约](gpgpu-chat-v1.md)、[实施记录与问题](阶段6实现记录.md)、[学习报告](../项目总结文档/阶段6任务总结报告.md)。完整数值/会话、三策略性能及最终32项host/sanitizer、真实tiny诊断通过，实际范围与原始失败以记录为准。


2026-11-18：[阶段5A–5B整阶段复审](阶段5A-5B复审记录.md)，包含任务与源码映射、统计闭合/长行预算问题、打包优化、真实回归范围和带中文注释的操作步骤。历史总验收与本轮复审证据分别保存。

2026-11-17：**5A/5B限定阶段任务完成，4.5按用户要求跳过。** 新增[5B-7/8实现、真实问题与调试](阶段5B7-5B8实现记录.md)、[普通/真实诊断14组当前证据](实验记录/阶段5B78/README.md)及[整阶段学习报告](../项目总结文档/阶段5A-5B任务总结报告.md)。当前完整24层mixed正常/诊断各8步、20824fast/fallback0；模型恢复各11例和128token压力、旧链路、129QTest通过；历史9阶段527份证据只读核验。统一入口`gpgpu-llm/scripts/运行阶段5B验收.sh`无skip，保存源码/实际根盘产物与失败。未commit/push；下方进度保留为历史。

5B-5/6限定任务已完成：[合同](gpgpu-prefetch-start-v1.md)、[实现、真实问题与调试](阶段5B5-5B6实现记录.md)、[原始CSV/JSON与性能证据](实验记录/阶段5B56/README.md)。完整24层普通六轮48步/诊断8步、当前direct tiny、真实片段/准备生命周期和原129题均通过。参数策略本机TCG中位393.88→306.15秒（约1.2865×）；三轮片段cold46fault、准备后0fault，PRIVATE驻留预取无fault下降亦保留。5B-7/8仍待后续，4.5跳过，未commit/push。下方为历史。

阶段5B-3/4限定门禁已完成：[完整契约](gpgpu-qwen-full-v1.md)、[实现、真实问题与调试](阶段5B3-5B4实现记录.md)、[冻结证据](实验记录/阶段5B34/README.md)。完整原24层，主集合160步、362408次fast dispatch、fallback=0；FP32三prompt三轮及teacher、2GiB混合普通/诊断路径通过。64MiB混合流式诊断曾超时，最终诊断采用4GiB显存/512KiB view，失败与中断记录单列。5B-5/6尚未实施，4.5继续跳过。下方较早进度保留为历史。

最新5B-1/2：真实Qwen固定资产/独立参考与1/2/4层验证完成；普通/诊断完整矩阵通过，未开始完整GPU生成。见[实现、真实问题与复现](阶段5B1-5B2实现记录.md)。下方旧进度保留为历史。

最新5A-7/8：[层执行器契约](gpgpu-tiny-v1.md)、[实现、真实问题与操作](阶段5A7-5A8实现记录.md)、[完整证据/首版性能](实验记录/阶段5A78/README.md)。1/2/4层随机tiny与三路/真实guest/新旧协议17步门禁完成；5A限定任务完成，5B真实Qwen尚未开始。下方旧进度是历史。

最新5A-5/6：[低精度与有界执行契约](gpgpu-stream-v1.md)、[实现、调试与负结果](阶段5A5-5A6实现记录.md)。BF16/INT4/FP8/FP4实际矩阵链、预算分块、online attention、activation复用和可关闭优化已通过三路与真实guest验证；64MiB设备运行大于总显存的权重。tiny/真实Qwen尚未开始。下面5A-4段落为历史。

最新5A-4：[FP32算子契约](gpgpu-operators-v1.md)、[实现与实际问题](阶段5A4实现记录.md)。九个新算子、三路数值、真实runtime/fence及GQA/共享权重链已完成；量化、在线attention和真实模型未开始。

5A-1入口：[计算契约与容量探针](阶段5A1实现记录.md)，保留当时契约/容量探针记录。历史阶段[5A-2/3数学、fast与恢复调试](阶段5A2-5A3实现记录.md)，含源码路线、真实问题、测试和带注释命令；当时后续算子/模型尚未实现，当前以顶部5A-5/6状态为准。

学习入口：[阶段5前置任务总结报告](../项目总结文档/阶段5前置任务总结报告.md)，重点讲解设计、真实问题的定位修复和可操作的调试验证。

- [动态显存协议](gpgpu-vram-v1.md)：ABI1.3、零化寄存器、容量查询和storage/view。
- [阶段5P实现与调试](阶段5P实现记录.md)：实际失败、验证边界及部署步骤。

这个目录放的是“当前代码仍以此为准”的技术文档：设备 ABI、Linux UAPI、寄存器约定、驱动与 PCIe 行为说明。阶段过程、踩坑记录和面试复盘在 [`../项目总结文档/`](../项目总结文档/README.md)。

阶段3学习主文档：[3A、3B与3D-1任务总结报告](../项目总结文档/阶段3A-3B-3D1任务总结报告.md)，包含设计讲解、问题定位过程和带注释的 host/guest 调试命令。

后半阶段见 [3C–3F任务总结报告](../项目总结文档/阶段3C-3F任务总结报告.md)：补齐调度/同步、页表事务、runtime、生命周期以及完成后的复审；重点记录真实错误证据，而不只列功能。

第四阶段完整学习主文档：[阶段4A–4B任务总结报告](../项目总结文档/阶段4A-4B任务总结报告.md)，包含任务演进、12个重点复盘案例、其他真实问题索引、带注释的调试步骤与完整单页程序；不是只看最后一次review结果。

## 从哪里开始读

| 你的问题 | 优先阅读 | 读完能解决什么 |
| --- | --- | --- |
| 完全看不懂 UAPI、BO、ring、doorbell | [GPGPU代码阅读入门.md](GPGPU代码阅读入门.md) | 建立术语、调用链和源码阅读顺序 |
| 想知道设备有哪些 BAR、寄存器和 PCI 配置空间 | [GPGPU寄存器手册.md](GPGPU寄存器手册.md) | 用 `lspci`、`setpci`、`devmem` 验证硬件状态 |
| 想理解 QEMU 与 KMD 之间的 descriptor/ring 协议 | [gpgpu-abi-v1.md](gpgpu-abi-v1.md) | 理解硬件可见 ABI、doorbell、DMA、完成与错误 |
| 想理解 `/dev/gpgpu0` 的 ioctl、BO、mmap、WAIT/REAP | [gpgpu-uapi-v0.md](gpgpu-uapi-v0.md) | 理解应用、runtime 与 KMD 的边界 |
| 想看阶段3 `/dev/accel/accel*` 新接口 | [gpgpu-accel-uapi-v1.md](gpgpu-accel-uapi-v1.md) | QUERY/GEM/PRIME、正式VM_BIND/SUBMIT/COPY与错误语义 |
| 想看设备两级页表与descriptor v2 | [gpgpu-device-abi-v2.md](gpgpu-device-abi-v2.md) | page walk、context/TLB/reset与KMD用户权限边界 |
| 想理解阶段4A设备暂停和手工缺页恢复 | [gpgpu-abi-v1.2.md](gpgpu-abi-v1.2.md) | fault queue、维护mailbox、精确执行与能力边界 |
| 想看4A-1/2及userptr最小路径怎么实现 | [阶段4A1-4A3实现记录.md](阶段4A1-4A3实现记录.md) | 完成边界、真实错误、修复与115项设备/真实guest验收 |
| 想看Linux如何自动处理GPU缺页 | [阶段4A4缺页闭环实现记录.md](阶段4A4缺页闭环实现记录.md) | FQ/vector3、HMM worker、短租期、换根恢复、真实guest与调试命令 |
| 想看MM变化与GPU任务怎样安全竞争 | [阶段4A5并发撤销实现记录.md](阶段4A5并发撤销实现记录.md) | 暂停撤销继续、generation/kref/SRCU、真实lockdep/SRCU失败、双内核验收 |
| 想看managed kernel和性能优化/全门禁 | [阶段4A6-4A7实现记录.md](阶段4A6-4A7实现记录.md) | 原SUBMIT/fence、heap租期、有限预取、L2 COW、216样本、真实错误与新旧验收 |
| 想检查4A–4B当前完成范围与本轮修复 | [阶段4A-4B复审记录.md](阶段4A-4B复审记录.md) | LOST终态、真实能力、热页A/B、内存事件顺序、失败原文及完整门禁 |
| 想理解PRIVATE页如何真正进出VRAM | [阶段4B0真实迁移可行性报告.md](阶段4B0真实迁移可行性报告.md) | 维护DMA、CPU自动回迁、页/槽/pgmap引用、128MiB元数据区间、真实失败和双内核门禁 |
| 想理解多页所有权和部分成功迁移 | [阶段4B1-4B2实现记录.md](阶段4B1-4B2实现记录.md) | 8MiB预算、逐页状态/代次、零页/COW、真实pin、mremap误写复现与PFN身份修复 |
| 想理解真实PRIVATE算子、runtime预取和性能边界 | [阶段4B5-4B6实现记录.md](阶段4B5-4B6实现记录.md) | HMM自有PFN/VRAM PTE、两种引用、按需迁入、CPU回迁、真实失败与972+270样本 |
| 想理解LRU、SYSTEM回退和迁移故障收尾 | [阶段4B3-4B4实现记录.md](阶段4B3-4B4实现记录.md) | 实际访问位图、两水位/有限扫描、防抖、回迁保底、SIGBUS/隔离和真实问题复盘 |
| 想知道 `pcim_enable_device()`、`pci_set_master()` 的效果 | [PCI配置空间与驱动反馈.md](PCI配置空间与驱动反馈.md) | 从 Linux PCI API 跟到 QEMU 配置空间变化 |
| 想看加载驱动前后 `lspci` 为什么不同 | [加载驱动前后PCI状态对比.md](加载驱动前后PCI状态对比.md) | 理解 Bus Master、MSI-X、IRQ、driver binding |
| 想深入 KMD 的 PCI、DMA、IRQ、锁和引用计数 | [KMD内核子系统与API详解.md](KMD内核子系统与API详解.md) | 把当前代码连接到 Linux 内核子系统原理 |
| 想复盘 GEM/PRIME 与设备页表这一轮的设计和问题 | [阶段3B与3D-1实现记录.md](阶段3B与3D-1实现记录.md) | 区分对象共享、GPUVA访问、真实问题和后续阶段边界 |
| 想复盘调度、fence、共享依赖、TLB与复位 | [阶段3C与3D-2实现记录.md](阶段3C与3D-2实现记录.md) | 看真实失败、根因、同步边界与host/guest验证命令 |
| 想理解页表更新事务、正式GPUVA与runtime | [阶段3E实现记录.md](阶段3E实现记录.md) | planned/active快照、ACK后回收、独立args、实际故障与验收 |
| 想复现生命周期/热拔/reset/诊断内核/性能 | [阶段3F实现记录.md](阶段3F实现记录.md) | 真实失败、KASAN/lockdep、debugfs/trace、原始证据和A/B边界 |
| 想整体复习阶段3并准备面试 | [阶段3任务总结报告](../项目总结文档/阶段3任务总结报告.md) | 完整计算调用链、阅读路线、引用与同步问答 |
| 看不懂 `/proc/iomem`、BAR、ECAM、DMA 地址 | [Linux物理内存与PCIe地址空间入门.md](Linux物理内存与PCIe地址空间入门.md) | 区分虚拟、物理、DMA、MMIO 和 PCI BDF 地址 |

## 运行和验证

完整的 host 部署、QEMU 启动、guest 自动验收与 BAR2 基线流程在 [`../scripts/README.md`](../scripts/README.md)。推荐顺序是：

1. 阅读 `GPGPU代码阅读入门.md`，先建立整体模型。
2. 按脚本 README 部署并启动 QEMU。
3. 在 guest 内运行 `sh /gpgpu-stage2-accept.sh`。
4. 用 `GPGPU寄存器手册.md` 和“加载驱动前后 PCI 状态对比”回看每个可观察状态。

## 文档边界

- `gpgpu-abi-v1.md`：QEMU 设备与 KMD 共用的硬件协议，改动寄存器、descriptor 或 kernel args 时必须同步更新。
- `gpgpu-uapi-v0.md`：用户态可见 ioctl 协议，改动 `include/uapi/linux/gpgpu.h` 时必须同步更新。
- `gpgpu-accel-uapi-v1.md`：新 DRM/accel UAPI，数值正本是 `include/uapi/drm/gpgpu_accel.h`。
- `gpgpu-device-abi-v2.md`：设备 GPUVM 协议，数值正本是 `include/hw/gpgpu_abi_v2.h`；列明默认/研究线的能力边界和3D实现。
- 其他文档用于解释、学习与调试，不替代代码和上述协议的数值定义。

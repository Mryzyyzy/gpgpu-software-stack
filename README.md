# gpgpu-software-stack

**从哪里开始学习整个项目**：[GPGPU项目学习与掌握手册](docs/01-学习指南/01-GPGPU项目学习与掌握手册.md)。先建立当前全栈地图，再追一次小任务；包含阶段0到聊天与性能优化的历史提交、源码路线、真实故障复盘、动手实验和自测标准。

2026-11-19性能优化：[机制、真实问题和复现命令](docs/03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)。默认采用独立O2推理版、有界立即续跑及参数页缓存，同一问题三轮首token中位从原889.6秒降至129.6秒，后续间隔从50.7秒降至10.5秒；129题两种调度、全词表对照、真实诊断与33项host通过。下方890秒是本次优化前的历史记录。

2026-11-19：阶段6已完成：[常驻文字问答入口](gpgpu-chat/README.md)、[协议契约](docs/02-接口协议/14-gpgpu-chat-v1.md)、[实现与真实问题](docs/03-实现与复审/阶段6-问答与性能/01-阶段6实现记录.md)、[学习报告](docs/05-项目总结文档/13-阶段6任务总结报告.md)。真实四问/三轮/取消恢复、完整256输入、三策略各三轮性能、32项host/sanitizer及最终真实tiny诊断通过；默认首token本机中位数约890秒。原129题通过，QEMU/KMD本轮未改，4.5跳过；下方为历史。


2026-11-18：[阶段5A–5B整阶段复审](docs/03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)与[7组当前证据](docs/实验记录/阶段5复审/README.md)。修复统计区间闭合、长prefill的norm/RoPE预算，减少pack重复清零并补中文注释。129QTest、host/sanitizer、普通/诊断长行/tiny/恢复及正常完整24层8步通过；容量256与完整256-token长prompt端到端压力分开，后者未新增实测。未commit/push。

2026-11-17：**5A/5B限定阶段任务完成，4.5按用户要求跳过。** 新增[5B-7/8实现、真实问题与调试](docs/03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)、[普通/真实诊断14组当前证据](docs/实验记录/阶段5B78/README.md)及[整阶段学习报告](docs/05-项目总结文档/12-阶段5A-5B任务总结报告.md)。当前完整24层mixed正常/诊断各8步、20824fast/fallback0；模型恢复各11例和128token压力、旧链路、129QTest通过；历史9阶段527份证据只读核验。统一入口`gpgpu-llm/scripts/运行阶段5B验收.sh`无skip，保存源码/实际根盘产物与失败。未commit/push；下方进度保留为历史。

5B-5/6限定任务已完成：[合同](docs/02-接口协议/07-gpgpu-prefetch-start-v1.md)、[实现、真实问题与调试](docs/03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)、[原始CSV/JSON与性能证据](docs/实验记录/阶段5B56/README.md)。完整24层普通六轮48步/诊断8步、当前direct tiny、真实片段/准备生命周期和原129题均通过。参数策略本机TCG中位393.88→306.15秒（约1.2865×）；三轮片段cold46fault、准备后0fault，PRIVATE驻留预取无fault下降亦保留。5B-7/8仍待后续，4.5跳过，未commit/push。下方为历史。

阶段5B-3/4限定门禁已完成：[完整契约](docs/02-接口协议/13-gpgpu-qwen-full-v1.md)、[实现、真实问题与调试](docs/03-实现与复审/阶段5-算子与模型/08-阶段5B3-5B4实现记录.md)、[冻结证据](docs/实验记录/阶段5B34/README.md)。完整原24层，主集合160步、362408次fast dispatch、fallback=0；FP32三prompt三轮及teacher、2GiB混合普通/诊断路径通过。64MiB混合流式诊断曾超时，最终诊断采用4GiB显存/512KiB view，失败与中断记录单列。5B-5/6尚未实施，4.5继续跳过。下方较早进度保留为历史。

最新5B-1/2：真实Qwen固定资产/独立参考与1/2/4层验证完成；普通/诊断完整矩阵通过，未开始完整GPU生成。见[实现、真实问题与复现](docs/03-实现与复审/阶段5-算子与模型/07-阶段5B1-5B2实现记录.md)。下方旧进度保留为历史。

最新5A-7/8：[层执行器契约](docs/02-接口协议/11-gpgpu-tiny-v1.md)、[实现、真实问题与操作](docs/03-实现与复审/阶段5-算子与模型/06-阶段5A7-5A8实现记录.md)、[完整证据/首版性能](docs/实验记录/阶段5A78/README.md)。1/2/4层随机tiny与三路/真实guest/新旧协议17步门禁完成；5A限定任务完成，5B真实Qwen尚未开始。下方旧进度是历史。

最新5A-5/6：[低精度与有界执行契约](docs/02-接口协议/10-gpgpu-stream-v1.md)、[实现、调试与负结果](docs/03-实现与复审/阶段5-算子与模型/05-阶段5A5-5A6实现记录.md)。BF16/INT4/FP8/FP4实际矩阵链、预算分块、online attention、activation复用和可关闭优化已通过三路与真实guest验证；64MiB设备运行大于总显存的权重。tiny/真实Qwen尚未开始。下面5A-4段落为历史。

最新5A-4：[FP32算子契约](docs/02-接口协议/09-gpgpu-operators-v1.md)、[实现与实际问题](docs/03-实现与复审/阶段5-算子与模型/04-阶段5A4实现记录.md)。九个新算子、三路数值、真实runtime/fence及GQA/共享权重链已完成；量化、在线attention和真实模型未开始。

5A-1入口：[计算契约与容量探针](docs/03-实现与复审/阶段5-算子与模型/02-阶段5A1实现记录.md)，保留当时契约/容量探针记录。历史阶段[5A-2/3数学、fast与恢复调试](docs/03-实现与复审/阶段5-算子与模型/03-阶段5A2-5A3实现记录.md)，含源码路线、真实问题、测试和带注释命令；当时后续算子/模型尚未实现，当前以顶部5A-5/6状态为准。

学习入口：[阶段5前置任务总结报告](docs/05-项目总结文档/11-阶段5前置任务总结报告.md)，重点讲解设计、真实问题的定位修复和可操作的调试验证。

新增[阶段5P动态显存](docs/03-实现与复审/阶段5-算子与模型/01-阶段5P实现记录.md)：启动64MiB–16GiB、宿主按需存储、安全清零与storage/view；协议见[显存ABI](docs/02-接口协议/06-gpgpu-vram-v1.md)。

这是 GPGPU 项目的软件栈仓库，与同级的 GPU-guide 配套使用。

仓库内容：

- gpgpu-kmd/：Linux 树外 PCIe KMD，负责 UAPI、BO、DMA、command ring、MSI-X 和错误恢复。
- [gpgpu-accel/](gpgpu-accel/README.md)：DRM/accel、GEM/PRIME、调度、GPUVM/VM_BIND与独立guest验收。
- gpgpu-runtime/：最小用户态 runtime 和 smoke 测试。
- scripts/：host 部署、QEMU 启动、guest 回归和 BAR2 基准脚本，见 [scripts/README.md](scripts/README.md)。
- docs/：QEMU 设备与 KMD 共用的 ABI/UAPI、寄存器和调试文档，见 [docs/README.md](docs/README.md)。
- docs/01-学习指南/GPGPU代码阅读入门.md：UAPI、BO、queue、ring、DMA 和源码阅读路线。
- docs/01-学习指南/GPGPU寄存器手册.md：QEMU GPGPU 全部 BAR、寄存器、位定义和 devmem 验证方法。
- docs/01-学习指南/PCI配置空间与驱动反馈.md：Linux PCI 驱动启用设备、Bus Master 和 QEMU 反馈路径。
- docs/01-学习指南/加载驱动前后PCI状态对比.md：对比未加载 gpgpu.ko 和驱动上线后的 lspci 输出。
- docs/01-学习指南/KMD内核子系统与API详解.md：从当前 KMD 出发理解 PCI、DMA、IRQ、内存、并发和调试 API。
- docs/01-学习指南/Linux物理内存与PCIe地址空间入门.md：从 `/proc/iomem` 出发理解 RAM、BAR、ECAM、DMA 地址和 PCIe MMIO。
- [项目计划书](docs/00-项目计划书.md)、[项目规划](docs/04-项目规划/README.md)与[项目总结文档](docs/05-项目总结文档/README.md)统一位于 `docs/` 下。
- [阶段3A、3B与3D-1总结学习报告](docs/05-项目总结文档/08-阶段3A-3B-3D1任务总结报告.md)：从代码设计到实际问题、定位过程和手工验收的完整复盘。
- [阶段3C与3D-2实现记录](docs/03-实现与复审/阶段3-DRM与GPUVM/02-阶段3C与3D-2实现记录.md)：调度/fence/TLB/reset设计、真实失败排查及复现命令。
- [阶段3E实现记录](docs/03-实现与复审/阶段3-DRM与GPUVM/03-阶段3E实现记录.md)：事务化页表快照、正式GPUVA/runtime、真实问题与验收命令。
- [阶段3F实现记录](docs/03-实现与复审/阶段3-DRM与GPUVM/04-阶段3F实现记录.md)：异常生命周期、热拔、复位、KASAN/lockdep、统计trace、A/B实测与真实失败。
- [阶段3任务总结报告](docs/05-项目总结文档/07-阶段3任务总结报告.md)：完整设计、源码阅读路线和针对本项目的面试问答。
- [阶段4A–4B总结学习报告](docs/05-项目总结文档/10-阶段4A-4B任务总结报告.md)：从用户指针到HMM/精确恢复/真实迁移，重点记录失败定位、锁与所有权、性能代价，以及可操作的lspci/sysfs/trace实验。
- [阶段3C–3F总结学习报告](docs/05-项目总结文档/09-阶段3C-3F任务总结报告.md)：后半阶段的完整调用链、真实问题排查、复审发现与修复，以及带注释的lspci/sysfs/trace验证步骤。

QEMU 设备源码、Linux 内核、Buildroot 和阶段实现计划位于同级的 GPU-guide 仓库或工作区目录。

阶段4A已完成限定低地址路径：managed异步kernel复用SUBMIT/fence，1/4/16页补页、L2 COW A/B及完整新旧门禁已交付。设计、真实问题、运行命令和证据见[4A-6/7实现记录](docs/03-实现与复审/阶段4-统一内存/05-阶段4A6-4A7实现记录.md)。单范围最多1MiB、一个提交一个范围、全设备一个managed租期，COW默认关闭；4B-0单页真实迁移可行性门禁已通过，实验默认关闭；4B-1/2的8MiB页池、64页批次真实双向迁移已完成；4B-3/4的采样LRU、有限预取和错误生命周期门禁已完成；4B-5/6现已接通PRIVATE GPU PTE、按需迁入及runtime预取；交付与验证见[4B-5/6实现记录](docs/03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。详见[4B-0报告](docs/03-实现与复审/阶段4-统一内存/06-阶段4B0真实迁移可行性报告.md)。

## 快速构建

```bash
# 在工作区根目录执行；KMD 的 .ko/.o/.cmd 都会写入 gpgpu-kmd/build/。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build

# 此处演示旧阶段2配套运行时，必须显式选择legacy；默认构建已迁移到accel。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-runtime \
  TRANSPORT=legacy \
  CC=/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc

# 将模块和 guest 测试程序部署到 rootfs。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh

# 启动 QEMU；guest 启动后可运行 sh /gpgpu-stage2-accept.sh 完整验收。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/启动QEMU-GPGPU.sh
```

QEMU 启动参数、host/guest 脚本边界和常用环境变量见 [scripts/README.md](scripts/README.md)。

批量迁移设计、COW/实际PTE身份和真实mremap失败复盘：[4B-1/2实现记录](docs/03-实现与复审/阶段4-统一内存/07-阶段4B1-4B2实现记录.md)。当时范围默认关闭；后续PRIVATE算子路径见[4B-5/6记录](docs/03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。

采样LRU/压力与真实问题：[4B-3/4实现记录](docs/03-实现与复审/阶段4-统一内存/08-阶段4B3-4B4实现记录.md)，含访问位图、确定性CPU fault竞争、复制失败隔离和窗口结果复用修复。

整阶段复审（2026-11-15）：[4A–4B复审记录](docs/03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)，包含LOST真实失败、能力条件、热PRIVATE页准备优化、内存trace顺序、脚本偶发问题与新旧全门禁；详细中文注释在对应实现及测试中。

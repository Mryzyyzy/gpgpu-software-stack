# 项目总结文档

想把各阶段串起来学习，先读[《GPGPU项目学习与掌握手册》](../docs/01-学习指南/GPGPU项目学习与掌握手册.md)：包括当前源码路线、历史提交对照、重点故障复盘、调试实验与掌握标准，再按问题进入下面的阶段报告。

这个目录统一存放项目推进过程中沉淀下来的总结性文档、环境记录、学习笔记和调试速查。

与 `../docs/` 的分工：

- `../docs/`：当前软件栈的技术事实，例如 ABI/UAPI、寄存器、PCIe 行为、KMD 内核 API 和地址空间说明。
- `./`：阶段过程和学习沉淀，例如环境搭建、Linux/PCIe 调试命令、任务总结和面试复盘。

当前文档：

- [阶段6任务总结报告.md](阶段6任务总结报告.md)：文字CLI、常驻Qwen、token/KV账本、UTF-8、有界协议、性能与安全停止；重点复盘量化/长输入失败、发布窗口、验收器NaN及会话中断，附手工调试与冻结证据。

- [阶段5A-5B任务总结报告.md](阶段5A-5B任务总结报告.md)：从版本化kernel、数值oracle、fast状态机、权重storage/view和KV事务到真实Qwen、性能与错误恢复；展开10个真实问题、源码阅读路线、手工调试与最终证据边界。

- [阶段5前置任务总结报告.md](阶段5前置任务总结报告.md)：从64MiB到可配置大显存的完整学习报告，解释匿名backing/discard、安全BO零化、配额与storage/view；重点复盘真实构建/依赖/错误分类/调试环境问题，附详细host/guest命令、三轮RSS与高位计算证据边界。

- [阶段4A-4B任务总结报告.md](阶段4A-4B任务总结报告.md)：完整学习主文档，串起SYSTEM镜像、精确重放、真实PRIVATE迁移、CPU回迁与策略；重点展开lockdep/SRCU等待环、mremap身份、窗口结果复用等真实问题，附带注释的host/guest调试与可编译单页示例。

- [阶段3C-3F任务总结报告.md](阶段3C-3F任务总结报告.md)：后半阶段学习主文档，按任务调用链解释调度、三层fence、GPUVM快照、runtime与恢复；重点展开真实失败、复审KASAN/lockdep现场、修复过程和带中文注释的手工验证。

- [阶段3任务总结报告.md](阶段3任务总结报告.md)：阶段3完整架构、调用链、亮点与代价、真实问题索引、源码阅读路线和面试问答；配套3F实现记录含手工调试及原始验收证据。

- `环境搭建问题排查记录.md`：Linux + Buildroot + QEMU + gpgpu 设备的环境安排、启动命令和验证流程。
- `Linux与PCIe调试指令入门.md`：面向 Linux 基础阶段的 PCIe、`/proc`、`/sys`、`/dev`、资源查看和调试命令速查。
- `阶段0任务总结报告.md`：camp 基础实验 17/17 的实现设计、调试过程、代码边界和阶段 1 起点。
- `阶段1A任务总结报告.md`：ABI/ring/doorbell/DMA/MSI-X 的实现复盘、8 项自有 QTest，以及 guest 内用 `lspci`、sysfs、`devmem` 做硬件 bring-up 的方法。
- `阶段1B任务总结报告.md`：builtin-rv32 后端、RV32I/M/F 子集、kernel 参数 ABI、vector add/ReLU/8x8 GEMM 与错误回传的实现复盘，以及 guest 手工验证边界。
- `阶段2任务总结报告.md`：树外 KMD、最小 UMD、capability UAPI、DMA/计算闭环、压力恢复、debugfs/tracepoint 与 BAR2 基线的阶段总结。
- `阶段2面试复盘手册.md`：围绕本项目真实设计整理的 DMA、PCIe 队列、MSI-X、KMD/UMD、可靠性与职业方向面试问答。
- [阶段3A-3B-3D1任务总结报告.md](阶段3A-3B-3D1任务总结报告.md)：DRM/accel、GEM/PRIME、两级设备页表的设计与学习复盘；重点展开18个真实失败或源码review问题，附带注释的构建、lspci/sysfs、共享/解绑与QTest调试步骤，并区分历史验收和未验证边界。

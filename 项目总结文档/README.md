# 项目总结文档

这个目录统一存放项目推进过程中沉淀下来的总结性文档、环境记录、学习笔记和调试速查。

与 `../docs/` 的分工：

- `../docs/`：项目管理上下文，例如路线图、决策记录、会话日志、阶段实现计划。
- `./`：学习与复现材料，例如环境搭建、Linux/PCIe 调试命令、后续专题总结。

当前文档：

- `环境搭建问题排查记录.md`：Linux + Buildroot + QEMU + gpgpu 设备的环境安排、启动命令和验证流程。
- `Linux与PCIe调试指令入门.md`：面向 Linux 基础阶段的 PCIe、`/proc`、`/sys`、`/dev`、资源查看和调试命令速查。
- `阶段0任务总结报告.md`：camp 基础实验 17/17 的实现设计、调试过程、代码边界和阶段 1 起点。
- `阶段1A任务总结报告.md`：ABI/ring/doorbell/DMA/MSI-X 的实现复盘、8 项自有 QTest，以及 guest 内用 `lspci`、sysfs、`devmem` 做硬件 bring-up 的方法。
- `阶段1B任务总结报告.md`：builtin-rv32 后端、RV32I/M/F 子集、kernel 参数 ABI、vector add/ReLU/8x8 GEMM 与错误回传的实现复盘，以及 guest 手工验证边界。
- `阶段2任务总结报告.md`：树外 KMD、最小 UMD、capability UAPI、DMA/计算闭环、压力恢复、debugfs/tracepoint 与 BAR2 基线的阶段总结。
- `阶段2面试复盘手册.md`：围绕本项目真实设计整理的 DMA、PCIe 队列、MSI-X、KMD/UMD、可靠性与职业方向面试问答。

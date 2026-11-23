# GPGPU 学习指南

**想先看懂 Linux 驱动，从阶段 2 KMD 开始。** 先用一笔 DMA 把 ioctl、ring、doorbell、MSI-X 和等待串起来，再读当前 DRM/accel 的对象管理、地址映射和调度。

| 入口 | 适合什么时候读 |
| --- | --- |
| [阶段 2 KMD 与 UMD](01-阶段2-KMD与UMD/README.md) | 先看应用提出什么请求，再跟驱动源码、跑测试、抓 trace。 |
| [阶段 3 及之后](02-阶段3及之后/README.md) | 接着学 DRM/accel、现版 UMD、GPUVM、DMA-BUF，再读算子、LLM 和聊天。 |
| [GPGPU 项目学习与掌握手册](01-GPGPU项目学习与掌握手册.md) | 随时查全项目架构、源码地图和版本演进。 |

已经打开第 13 篇时，先跟一笔 `MEMCPY`，再看中断如何唤醒等待方。 [MEMCPY 调用链](01-阶段2-KMD与UMD/13-阶段2-KMD架构与函数调用详解.md#5-跟一次-memcpy-走完整条链) · [IRQ、WAIT、poll 和 REAP](01-阶段2-KMD与UMD/13-阶段2-KMD架构与函数调用详解.md#7-irqwaitpoll-和-reap)

## 环境与 PCIe 调试速查

准备 Guest 时先查 02。驱动绑不上或读 BAR 有疑问时，按现象查下面几篇。

| 文件编号 | 文档 | 什么时候打开 |
| --- | --- | --- |
| 02 | [GPGPU 环境版本与启动速查](02-GPGPU环境版本与启动速查.md) | 确认阶段对应的 QEMU、内核、根盘和驱动。 |
| 03 | [Linux 物理内存与 PCIe 地址空间入门](03-Linux物理内存与PCIe地址空间入门.md) | 读 `/proc/iomem` 和 PCI 资源，理解 BAR 基址与设备窗口。 |
| 04 | [GPGPU 寄存器手册](04-GPGPU寄存器手册.md) | 查 PCI 配置空间、BAR 内寄存器偏移和位定义。 |
| 05 | [加载驱动前后 PCI 状态对比](05-加载驱动前后PCI状态对比.md) | 对照实际 `lspci` 输出，核实驱动绑定、BusMaster 和 MSI-X。 |
| 06 | [PCI 配置空间与驱动反馈](06-PCI配置空间与驱动反馈.md) | 追 `pcim_enable_device()`、`pci_set_master()` 与 QEMU PCI 核心的关系。 |

基础命令与环境排查见 [Linux 与 PCIe 调试指令入门](../05-项目总结文档/02-Linux与PCIe调试指令入门.md) 和 [环境搭建问题排查记录](../05-项目总结文档/01-环境搭建问题排查记录.md)。

查字段、位定义和约束时看 [接口协议](../02-接口协议/README.md)。看某个设计怎么演进、当时怎么验证时查 [实现与复审](../03-实现与复审/README.md)。

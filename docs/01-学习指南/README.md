# 学习指南：按顺序入门

[返回文档总目录](../README.md)

## 推荐阅读顺序

| 顺序 | 文档 | 适合什么时候读 |
| --- | --- | --- |
| 01 | [GPGPU项目学习与掌握手册](01-GPGPU项目学习与掌握手册.md) | 第一入口：项目地图、八站源码路线、历史迭代与实验 |
| 02 | [GPGPU环境版本与启动速查](02-GPGPU环境版本与启动速查.md) | 挑选 QEMU、内核和根盘，启动各阶段并加载驱动 |
| 03 | [Linux物理内存与PCIe地址空间入门](03-Linux物理内存与PCIe地址空间入门.md) | 分不清CPU地址、DMA地址、BAR和GPUVA时 |
| 04 | [GPGPU寄存器手册](04-GPGPU寄存器手册.md) | 查配置空间、BAR寄存器、地址与功能 |
| 05 | [加载驱动前后PCI状态对比](05-加载驱动前后PCI状态对比.md) | 把lspci输出与驱动probe对应起来 |
| 06 | [PCI配置空间与驱动反馈](06-PCI配置空间与驱动反馈.md) | 深入enable/master、配置空间和设备模型的反馈 |
| 07 | [KMD内核子系统与API详解](07-KMD内核子系统与API详解.md) | 理解PCI、DMA、IRQ、内存、并发及底层机制 |
| 08 | [GPGPU accel 架构与函数调用详解](08-GPGPU-accel架构与函数调用详解.md) | 从 BO、VM_BIND、COPY/SUBMIT 追到 fence，再读缺页、迁移和销毁 |
| 09 | [当前 GPGPU UMD 架构与函数调用详解](09-GPGPU-UMD架构与函数调用详解.md) | 用 accel runtime 追 BO、GPUVA、参数快照、独立 fence、大显存与 managed |
| 10 | [GPGPU ops 架构与函数调用详解](10-GPGPU-ops架构与函数调用详解.md) | 从计算包和 session 追到设备执行，再看量化、分块、MLP 和 attention |
| 11 | [GPGPU LLM 架构与函数调用详解](11-GPGPU-LLM架构与函数调用详解.md) | 从 token 追到 24 层 forward、KV cache、权重供应和 GPU Argmax |
| 12 | [GPGPU Chat 架构与函数调用详解](12-GPGPU-Chat架构与函数调用详解.md) | 从启动 QEMU 追到流式问答、多轮状态、异步取消和收尾 |
| 13 | [阶段 2 KMD 架构与函数调用详解](13-阶段2-KMD架构与函数调用详解.md) | 沿 BO、DMA、COMPUTE、IRQ 和 reset 的调用树读懂 `gpgpu-kmd/` |
| 14 | [阶段 2 UMD 架构与函数调用详解](14-阶段2-UMD架构与函数调用详解.md) | 沿历史提交 `9146f2a` 阅读应用 API、参数绑定、WAIT/REAP 和 smoke |
| 15 | [GPGPU代码阅读入门](15-GPGPU代码阅读入门.md) | 学习阶段2旧cdev闭环；节点和提交接口与当前accel不同 |

Linux基础命令另见[Linux与PCIe调试指令入门](../05-项目总结文档/02-Linux与PCIe调试指令入门.md)，构建与启动另见[环境记录](../05-项目总结文档/01-环境搭建问题排查记录.md)。

读完概念后，转到[接口协议](../02-接口协议/README.md)与[阶段实现记录](../03-实现与复审/README.md)，沿一个真实任务追源码。

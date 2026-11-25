# 阶段 3 及之后学习路线

[返回学习指南总览](../README.md) · [回看阶段 2 KMD 与 UMD](../01-阶段2-KMD与UMD/README.md)

1. [当前 DRM/accel 与 UMD](#1-当前-drmaccel-与-umd)
2. [GPU 内存与 DMA](#2-gpu-内存与-dma)
3. [从算子读到模型问答](#3-从算子读到模型问答)

## 1. 当前 DRM/accel 与 UMD

当前驱动入口是 `/dev/accel/accel0`（只有一个 accel 设备时通常为这个编号）。带着阶段 2 的经验，重点看谁管理 BO、谁管理 GPUVA、谁调度任务、谁通知完成。如果刚读完阶段 2，先看 [28 的继承/替换表](28-从阶段2到阶段3-KMD继承与新增.md)，再进入 26 和 08。

| 文件编号 | 文档 | 这一步学什么 |
| --- | --- | --- |
| 28 | [从阶段 2 到阶段 3 KMD：继承、改写与新增](28-从阶段2到阶段3-KMD继承与新增.md) | 先看阶段 2 的哪些对象、函数和 ABI 被保留、替换或新增，再进入 DRM 细节。 |
| 26 | [DRM 入门与 GPGPU KMD 详解](26-DRM入门与GPGPU-KMD详解.md) | 先理解 DRM/accel、GEM、PRIME、GPUVM、scheduler 和 fence 各管什么。 |
| 20 | [当前 GPGPU 从应用需求到 UMD 与 accel KMD 实现](20-当前GPGPU-从应用需求到UMD与accel-KMD实现.md) | 沿一个应用操作看 API、ioctl 和设备动作怎么对上。 |
| 08 | [GPGPU accel 架构与函数调用详解](08-GPGPU-accel架构与函数调用详解.md) | 看当前内核驱动怎样绑定 PCI、管对象、提交任务，以及处理完成和错误。 |
| 09 | [GPGPU UMD 架构与函数调用详解](09-GPGPU-UMD架构与函数调用详解.md) | 看 runtime 怎样分配空间、映射 GPUVA、上传、提交与回收。 |
| 23 | [GPGPU accel 测试逐项详解](23-GPGPU-accel测试逐项详解.md) | 找当前内核驱动的 BO、VM、同步和生命周期测试。 |
| 22 | [GPGPU runtime 测试逐项详解](22-GPGPU-runtime测试逐项详解.md) | 对照用户态 API 的测试流程与断言。 |
| 19 | [当前 UMD 与 accel KMD 功能与函数索引](19-当前GPGPU-UMD与accel-KMD功能与函数索引.md) | 知道自己要找哪项功能时，用它直接定位函数。 |

## 2. GPU 内存与 DMA

| 文件编号 | 文档 | 这一步学什么 |
| --- | --- | --- |
| 27 | [GPGPU 内存访问与 DMA 路径详解](27-GPGPU内存访问与DMA路径详解.md) | 先区分 CPU 走 BAR2、设备执行 COPY、计算核访问 VRAM 或 Guest RAM 这几条数据路径。 |
| 24 | [GPGPU 显存管理专题](24-GPGPU显存管理专题.md) | 跟踪 BO 的分配与回收，再看两级页表、TLB、缺页迁移和大显存映射窗口。 |
| 25 | [GPGPU DMA-BUF 共享专题](25-GPGPU-DMA-BUF共享专题.md) | 看多个参与方如何引用同一份内存，以及 attach、DMA 映射、fence 和 CPU 缓存同步如何配合。 |

## 3. 从算子读到模型问答

| 文件编号 | 文档 | 这一步学什么 |
| --- | --- | --- |
| 10 | [GPGPU ops 架构与函数调用详解](10-GPGPU-ops架构与函数调用详解.md) | 看上层算子怎样分块并转成设备可执行的任务。 |
| 11 | [GPGPU LLM 架构与函数调用详解](11-GPGPU-LLM架构与函数调用详解.md) | 看权重加载、KV cache、prefill 和 decode 怎样使用算子。 |
| 12 | [GPGPU Chat 架构与函数调用详解](12-GPGPU-Chat架构与函数调用详解.md) | 看宿主端、Guest 服务与推理执行器怎么接成多轮问答。 |

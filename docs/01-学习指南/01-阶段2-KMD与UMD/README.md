# 阶段 2 KMD 与 UMD 学习路线

[返回学习指南总览](../README.md)

阶段 2 用 `gpgpu.ko` 提供 `/dev/gpgpu0`。先跟一次 DMA 从用户态 ioctl 走到 KMD 写 ring、敲 doorbell、设备搬运和 MSI-X 完成，再对照测试观察这条调用链。

## 1. 先学阶段 2 KMD

表格从上到下是建议阅读顺序。第一遍读 **15 → 18 → 13 → 30**，想深入 DMA 建表和 ring 描述符匹配接 **31**，想深入中断接 **32**；动手时接 **21** 和 **16**，**17、14、07** 按需查。

| 文件编号 | 文档 | 这一步学什么 |
| --- | --- | --- |
| 15 | [GPGPU 代码阅读入门](15-GPGPU代码阅读入门.md) | 先认识 UAPI、BO、ring、doorbell、DMA 和 MSI-X，再看两条最短调用链。 |
| 18 | [阶段 2 从应用需求到 KMD 实现](18-阶段2-从应用需求到KMD实现.md) | 从应用的分配、上传、计算、等待和下载，理解驱动为什么提供这些接口。 |
| 13 | [阶段 2 KMD 架构与函数调用详解](13-阶段2-KMD架构与函数调用详解.md) | 跟一笔 H2D 走完 ioctl、pin、SG、ring、doorbell、MSI-X 和 WAIT/REAP；第 2、5、7 节画对象、ring 和 job 生命周期。 |
| 30 | [阶段 2 KMD 内存与 DMA 地址详解](30-阶段2-KMD内存与DMA地址详解.md) | 分清 guest RAM、模拟 VRAM、BAR0/BAR2、ring 的 coherent 缓冲区、VRAM 偏移和 DMA 地址；第 5 节讲 BO 分配、gen_pool 和 IDA/XArray。 |
| 31 | [阶段 2 KMD DMA 建表与 Ring 描述符匹配详解](31-阶段2-KMD-DMA建表与Ring描述符匹配详解.md) | 跟用户页 pin、SG 表、dma_map_sgtable 到 ring 描述符的两遍合并，理解 seqno/FENCE 与资源释放。 |
| 32 | [阶段 2 KMD 中断与 MSI-X 详解](32-阶段2-KMD中断与MSI-X详解.md) | 看三路 MSI-X 怎么注册、顶半部/线程化下半部各做什么，以及 IRQ 如何驱动 WAIT/poll、ring 等待和 reset。 |
| 17 | [阶段 2 KMD 功能与函数索引](17-阶段2-KMD功能与函数索引.md) | 按文件和功能查全部函数；读完主线后当索引使用。 |
| 21 | [阶段 2 KMD 测试逐项详解](21-阶段2-KMD测试逐项详解.md) | 在 Guest 跑 `/gpgpu-info` 和 `/gpgpu-2b-test`，把设备查询、BO、DMA 和计算结果对应回源码。 |
| 16 | [GPGPU Trace 与 ftrace 调试入门](16-GPGPU-Trace与ftrace调试入门.md) | 在 Guest 抓一笔 DMA，对照提交、ring 发布、IRQ 和完成事件。 |
| 14 | [阶段 2 UMD 架构与函数调用详解](14-阶段2-UMD架构与函数调用详解.md) | 看应用侧的分配、上传、启动和等待如何包装 ioctl；含 12 个 legacy API 速查。 |
| 07 | [KMD 内核子系统与 API 详解](07-KMD内核子系统与API详解.md) | 遇到 DMA、IRQ、mmap、引用计数等内核 API 时查其语义和使用场景。 |

**第一轮动手**只做两件事：用 `/gpgpu-info` 确认能打开设备并查询 ABI，用 `/gpgpu-2b-test` 看驱动如何把一份数据上传显存并读回验证。需要重新准备镜像时，按测试文档第 7 节操作。 [设备查询](21-阶段2-KMD测试逐项详解.md#2-gpgpu-info-查询设备) · [BO、DMA 和计算](21-阶段2-KMD测试逐项详解.md#3-gpgpu-2b-test-验证-bodma-和计算) · [从编译到运行](21-阶段2-KMD测试逐项详解.md#7-从编译到运行)

**什么时候可以进入下一组？** 能自己说清一笔上传的数据从哪里来、写到哪块 BO、谁敲门铃、谁推进完成序号，以及应用如何通过 `WAIT` 获得状态、通过 `REAP` 回收记录，就已经掌握了阶段 2 的主线。并发、复位和错误路径可以在读对应测试时继续补。

读完这条路径，就可以对照当前版本的 BO、GPUVA 和任务调度。先看 [从阶段 2 到阶段 3 KMD：继承、改写与新增](../02-阶段3及之后/28-从阶段2到阶段3-KMD继承与新增.md)，再进入 [阶段 3 及之后](../02-阶段3及之后/README.md)。

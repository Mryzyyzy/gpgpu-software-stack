# GPGPU Software Stack

这是一套面向 **QEMU 模拟 PCIe GPGPU** 的 Linux 软件栈，包含内核驱动、用户态 runtime、算子库、模型执行器和终端问答。可以从一笔 DMA 搬运或 kernel 提交学起，也可以跑通 **Qwen2.5-0.5B-Instruct 多轮问答**，观察上层请求怎样变成设备命令。

## 整体架构

```text
应用与 Guest 用户态
  聊天前端 → Guest 推理服务 → gpgpu-llm → gpgpu-ops → gpgpu-runtime
          普通计算应用也可以直接调用 gpgpu-runtime ──────────┘
                                                        │
                        open / ioctl / mmap / sync_file │
                                                        ▼
Guest Linux · /dev/accel/accelN
  DRM core 分派文件操作与 ioctl，gpgpu-accel 实现设备回调
  │
  ├─ 设备接入    PCI probe → 映射 BAR → 配 DMA mask、Bus Master 和 MSI-X
  │
  ├─ 缓冲管理    DRM GEM → handle、引用、mmap 偏移
  │                ├─ 本地 SYSTEM BO → GEM shmem helper → Guest RAM 页
  │                │                                  └─ DMA API → 设备 SG 表
  │                └─ VRAM BO        → drm_mm → 设备 VRAM 区间，CPU 可经 BAR2 访问
  │
  ├─ 共享与同步  DRM PRIME → dma-buf → 共享 SYSTEM backing 和 dma_resv
  │                ├─ 导入设备建立自己的 DMA 映射
  │                └─ CPU_PREP/FINI 等待冲突访问并做缓存交接
  │
  ├─ GPU 地址    VM_BIND → drm_gpuvm 软件区间 → 两级 GPU 页表
  │                └─ GPUVA → SYSTEM DMA 地址 / VRAM 偏移
  │
  ├─ 执行与完成  DRM entity → scheduler → run_job → ring → BAR4 门铃
  │                └─ IRQ / 轮询 → 硬件 fence → DRM finished → 对外 done
  │
  └─ 观测        debugfs 统计与上下文，tracepoint 跟踪任务阶段
                        │
         PCI 设备 ABI    │ BAR0 配置与状态、BAR2 显存窗口、BAR4 门铃
         Guest RAM       │ 命令 ring、GPU 页表、本地 SYSTEM BO 数据页
                        ▼
宿主 QEMU · 模拟 PCI GPGPU
  DMA 取描述符 → GPU MMU 查两级页表 / TLB → COPY 或 COMPUTE
                                        ├─ SYSTEM 走 PCI DMA 访问 Guest RAM
                                        └─ VRAM 走设备内部显存偏移
  执行完成 → 更新 BAR0 的 QUEUE_COMPLETED → MSI-X 通知 Guest
```

普通计算程序也可以直接调用 runtime。驱动用 **GEM** 管 SYSTEM 和 VRAM 缓冲，用 **shmem** 提供本地 SYSTEM 页、用 **`drm_mm`** 分配 VRAM 区间。**GPUVM** 建立从 GPUVA 到数据页的映射。**DRM scheduler** 把任务送入设备 ring，驱动确认完成序号后，通过硬件 fence 和对外 done 传递执行结果。SYSTEM BO 可通过 **PRIME / DMA-BUF** 共享。

## 仓库目录

| 目录 | 主要内容 |
| --- | --- |
| [gpgpu-accel/](gpgpu-accel/README.md) | 当前 Linux 内核驱动。负责 PCIe 接入、BO 和 GPU 页表管理、任务调度、同步与错误恢复。 |
| [gpgpu-kmd/](gpgpu-kmd/README.md) | 最初版kmd字符设备驱动，提供 `/dev/gpgpu0`。从这里看基础的 BO、DMA、命令 ring 和 MSI-X。 |
| [gpgpu-runtime/](gpgpu-runtime/README.md) | 用户态接口。负责缓冲分配、GPUVA 绑定、上传下载、kernel 提交及等待。默认走 accel，阶段 2 通过 `TRANSPORT=legacy` 构建。 |
| [gpgpu-ops/](gpgpu-ops/README.md) | GPU 算子与计算 kernel，包括矩阵乘法、归一化和注意力。 |
| [gpgpu-llm/](gpgpu-llm/README.md) | 模型执行器，组织权重、KV cache、预填充和逐 token 生成。 |
| [gpgpu-chat/](gpgpu-chat/README.md) | 终端聊天前端、Guest 常驻推理服务和镜像部署脚本。 |
| [include/](include/) | 公共头文件。`uapi/` 定义用户态与驱动接口，`hw/` 定义驱动与模拟设备协议，`compute/` 存放计算契约。 |
| [scripts/](scripts/README.md) | 阶段 2 部署、QEMU 启动、Guest 验收和 BAR2 基准脚本。其他阶段的脚本随对应模块存放。 |
| [docs/](docs/README.md) | 项目计划、学习指南、接口协议、实现记录、阶段总结和实验数据。 |

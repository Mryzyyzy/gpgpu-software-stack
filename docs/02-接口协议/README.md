# 接口协议：按边界与演进阅读

[返回文档总目录](../README.md)

UAPI约定应用与Linux驱动怎样通信；设备ABI约定驱动与QEMU设备怎样通信；计算和模型合同约定更上层的数据布局、数值与生命周期。先分清边界，再看字段。

## 1. 设备基础与历史接口

| 顺序 | 文档 | 作用 |
| --- | --- | --- |
| 01 | [设备ABI v1](01-gpgpu-abi-v1.md) | 阶段1的ring、descriptor、doorbell、DMA、完成与错误 |
| 02 | [旧Linux UAPI v0](02-gpgpu-uapi-v0.md) | 阶段2旧cdev节点的BO、SUBMIT、WAIT/REAP；用于历史学习 |

## 2. 当前驱动、GPUVM与统一内存

| 顺序 | 文档 | 作用 |
| --- | --- | --- |
| 03 | [DRM/accel UAPI](03-gpgpu-accel-uapi-v1.md) | 当前BO、PRIME、CPU访问、VM_BIND、SUBMIT/COPY等用户接口 |
| 04 | [设备GPUVM ABI v2](04-gpgpu-device-abi-v2.md) | 两级页表、context、TLB、权限与descriptor扩展 |
| 05 | [设备恢复ABI v1.2](05-gpgpu-abi-v1.2.md) | fault queue、维护mailbox、暂停与精确恢复 |
| 06 | [显存配置ABI](06-gpgpu-vram-v1.md) | 容量、零化、storage/view与GPUVA窗口 |
| 07 | [提交前PTE准备合同](07-gpgpu-prefetch-start-v1.md) | 有界预取、依赖顺序、撤销与终态 |

## 3. 计算包、算子与模型

| 顺序 | 文档 | 作用 |
| --- | --- | --- |
| 08 | [kernel计算包ABI](08-gpgpu-kernel-abi-v1.md) | 包身份、参数、范围校验、能力与执行规则 |
| 09 | [FP32算子合同](09-gpgpu-operators-v1.md) | 布局、算子语义、数值和访问要求 |
| 10 | [低精度与stream合同](10-gpgpu-stream-v1.md) | 量化存储、有界分块、在线计算与工作区 |
| 11 | [tiny模型合同](11-gpgpu-tiny-v1.md) | 小模型层执行器、KV和验证边界 |
| 12 | [真实Qwen资产合同](12-gpgpu-qwen-assets-v1.md) | 模型身份、资产布局、摘要和独立参考 |
| 13 | [完整Qwen合同](13-gpgpu-qwen-full-v1.md) | 完整模型、权重策略、存储、KV与质量门禁 |
| 14 | [聊天协议](14-gpgpu-chat-v1.md) | host/guest消息、READY、会话、停止与错误 |

这些合同存在基础与扩展关系，不是只读文件名版本最高的一份就够了。使用某项功能前，核对当前能力位、参数版本和对应代码；历史验收结果见[实验索引](../实验记录/README.md)。

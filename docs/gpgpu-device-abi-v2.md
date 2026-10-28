# GPGPU 设备 ABI v2 / GPUVM 协议（阶段 3A 冻结）

> **状态**：这是 3D 将实现的硬件契约。当前 QEMU 报 ABI `1.0`、未置 `GPGPU_CAP_GPUVM`；任何 v2 描述符和以下新寄存器现在都**不可用**。正式常量见 [gpgpu_abi_v2.h](../include/hw/gpgpu_abi_v2.h)，现有 v1 实现见 QEMU `hw/gpgpu/gpgpu_abi.h`。

## 1. 版本与兼容

设备实现后上报 `ABI_VERSION=0x00010001`、`CAP_GPUVM=bit6` 才允许 `descriptor.version=2`。v1 descriptor 保持 64B、version=1、context 0、COMPUTE 里的地址仍是 VRAM offset、DMA 仍显式 SYSTEM/VRAM 空间。v2 的 COMPUTE/COPY 地址全部改为 GPUVA，只在非零受信 context 可用；旧 privileged ring 和 legacy DISPATCH 不通过新 DRM ioctl 暴露。`CAP_FAULT_REPLAY` 仍为 0。未知 version、opcode、flags、非零 reserved 或 size !=64 必须返回描述符错误而不执行。

## 2. GPUVA 与页表

GPUVA 宽 32 位，合法 `[0x00010000, 0x100000000)`；低 64KiB 留空。页内 12 bits，中间 10 bits、顶部 10 bits。两级各 1024 个 little-endian u64 项，每张表恰 8KiB 且 8KiB 对齐；数据页 4KiB。根和目录指向的二级表都是 coherent DMA 地址。页表不能位于 VRAM，用户也不能 mmap 页表或 ring。

| 位 | 一级目录项 | 二级叶项 |
| --- | --- | --- |
| 0 | VALID | VALID |
| 1 | TABLE=1 | 必须为 0 |
| 2–4 | 必须为 0 | R/W/X |
| 5 | 必须为 0 | TARGET：0 SYSTEM DMA，1 VRAM offset |
| 6–11 | 必须为 0 | 必须为 0 |
| 12–63 | 二级表 DMA base，8KiB 对齐 | 页 DMA base 或 VRAM offset，4KiB 对齐 |

无效项必须整体为零。leaf 至少一个权限，W 必须同时有 R；地址越 DMA mask/VRAM 容量、未知位或目录对齐错误都产生格式/范围 fault。SYSTEM 页由 `pci_dma_read/write` 访问，VRAM leaf 才索引 `vram_ptr`。4KiB 边界必须拆开再翻译；取指用 X，load 用 R，store 用 W。禁止在 GPUVM context 翻译失败时回退到原始 VRAM offset。设备可缓存 `(context,page,generation)`，每次命中仍检查权限；局部 bind 仅删范围，reset 清所有项。

## 3. BAR0 寄存器与描述符

0x0600–0x0644 不与现有 0x0500 队列区或 0xfe000 MSI-X table/PBA 重叠。均为 32 位 MMIO；64 位值分低/高寄存器。只有 host KMD 可配置这些寄存器。

| BAR0 偏移 | 名称 | 语义 |
| ---: | --- | --- |
| `0x0600` | CTX_SELECT | 选择 context 槽，写入时验证范围 |
| `0x0604/08` | CTX_ROOT_LO/HI | 8KiB 对齐 coherent DMA 根地址；仅未运行时修改 |
| `0x060c` | CTX_CTRL | CREATE/DESTROY 命令，完成前不得复用槽 |
| `0x0610` | CTX_STATUS | 有效/故障/停止及确认 |
| `0x0614/18` | CTX_FAULT_LO/HI | 最近一次故障 GPUVA |
| `0x061c` | CTX_FAULT_INFO | R/W/X、原因、engine 的编码 |
| `0x0620/24` | CTX_EPOCH_LO/HI | context 代次；reset 时递增 |
| `0x0628/2c` | CTX_FAULT_SEQ_LO/HI | 最近故障描述符的 seqno |
| `0x0640` | ENGINE_RESET | 写 RESET_REQ 请求停止 engine |
| `0x0644` | ENGINE_STATUS | RESET_DONE ACK；异步完成 |

`CTX_STATUS` 的 bit0–3 依次是 VALID、FAULT、STOPPED、BUSY；CREATE 完成后 VALID=1，DESTROY 完成后 VALID=0，KMD 等待有界 ACK。`CTX_FAULT_INFO` 的 bit1:0 是访问类型（0=R、1=W、2=X），bit15:8 是原因（1=未映射、2=PTE 格式、3=权限、4=PCI DMA、5=VRAM 越界），bit23:16 是 engine（1=COMPUTE、2=COPY）；其他位为零。`ENGINE_STATUS` bit0 为 RESET_DONE、bit1 为 BUSY，KMD 等待 DONE 后方可重建上下文。

v2 描述符沿用 v1 头：`version:u16, opcode:u8, flags:u8, size:u16, reserved:u16, context_id:u32, reserved:u32, seqno:u64`，剩余 `payload[40]`。COMPUTE 字段偏移与 v1 相同，但 kernel/args 解释为 GPUVA；参数块中的地址也为 GPUVA。COPY opcode=5：payload 0/8/16 为 `src_gpuva:u64`、`dst_gpuva:u64`、`bytes:u32`，20–39 全零。VM_BIND opcode=4：payload 0/8/16 是 `gpuva:u64`、`length:u64`、`root_dma:u64`；24 是 `op:u32`，28 是 `flags:u32=0`，32 是 `generation:u64`。`op` 为 PUBLISH/INVALIDATE/REPLACE。范围长度非零、4KiB 对齐且不越 4GiB；root_dma 必须匹配该 context 的受信根。绑定批处理仍由 KMD 在 CPU 侧写 PTE，descriptor 只负责有序发布、范围失效及完成 ACK，不携带用户提供的原始页表地址。

## 4. 顺序、错误和 reset

KMD 在发布 VM_BIND 前写 PTE 并执行 DMA 写屏障；设备收到 descriptor 后失效范围内 TLB，完成 seqno/IRQ 才允许 KMD 释放旧 BO、SG 映射和二级表。失败必须给出 queue error + context/fault 信息，不能跳过 ACK 或假装映射生效。正常 engine reset 停止新取指，等待/错误完成在途 job，清队列/TLB/context 并递增 epoch；**VRAM 内容保留**，但 GPUVM 映射和用户 context 失效，应用要按 LOST 处理。设备模型全局 reset 与 guest 重新枚举另属初始化流程，不能偷用全局 reset 代替保留 VRAM 的 engine reset。

## 5. 3D 设备测试门禁

必须覆盖：SYSTEM/VRAM leaf、跨页取指与整数/浮点访存、权限 R/W/X、目录和叶格式错误、0/4GiB 边界、坏 DMA 地址、VRAM 越界、多个 context 同 GPUVA 隔离、范围失效不污染别的 context、旧 v1 descriptor 回归、reset 保留 VRAM 与 epoch 变化、错误 job 有界结束。以上**尚未执行**，3A 不得据此声称 GPUVM 已实现。

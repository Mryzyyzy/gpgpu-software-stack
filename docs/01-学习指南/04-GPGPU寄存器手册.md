# QEMU GPGPU 寄存器与地址手册

[返回分类索引](README.md) · [返回文档总目录](../README.md)

5B-3/4新增ID19 `ARGMAX_MERGE`（schema `0x113`），bit18表示支持；旧ID及包字节保持。[完整词表归约与数值/预算契约](../02-接口协议/13-gpgpu-qwen-full-v1.md)。

5A-1新增只读计算信息BAR0 `0x08c0–0x08dc`、设备cap bit13，完整地址/版本/支持mask见[计算包ABI](../02-接口协议/08-gpgpu-kernel-abi-v1.md)。当前5B-3/4支持builtin_mask=0x7ffff、fast_mask=0x7fffe，BACKEND=1/2。

2026-11-15新增显式ABI1.3/设备cap bit12：独立清零邮箱BAR0 `0x0880–0x08a0`，完整地址/功能/状态表见[可配置显存协议](../02-接口协议/06-gpgpu-vram-v1.md)。`VRAM_SIZE_LO/HI`支持64MiB–16GiB；ACCESS_WORDS按实际容量返回，64MiB为512、8GiB为65536，不再固定64MiB覆盖范围。默认旧ABI/64MiB不变。

本文记录当前 QEMU GPGPU 模拟设备的 PCI BAR、寄存器偏移、位定义和实际功能。
寄存器定义以 QEMU 源码为准：

- 设备状态和 legacy 寄存器：`qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.h`
- 队列和 descriptor ABI：`qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_abi.h`
- 读写行为：`qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c`

## 0. 一页总表：先查地址，再看后文

下面先把 PCI 配置空间和设备自定义寄存器全部列出来。表中的 BAR0/BAR2/BAR4
是 PCI 配置空间里记录的 BAR 编号；寄存器地址是相对于对应 BAR 基地址的偏移。

### 0.0 5A计算诊断速查（当前到5A-4）

以下均BAR0只读偏移，完整含义见[计算包协议](../02-接口协议/08-gpgpu-kernel-abi-v1.md#8-fast恢复数学范围与诊断)。它们是设备MMIO，不是PCI配置空间。新算子参数、数值子步骤单位见[FP32算子契约](../02-接口协议/09-gpgpu-operators-v1.md)。

| BAR0偏移 | 宽度 | 功能 |
| --- | --- | --- |
| 0x08c0 | 4B | 计算包ABI1.0 |
| 0x08c4/0x08c8 | 8B | builtin支持mask=0x7ffff |
| 0x08cc/0x08d0 | 8B | fast支持mask=0x7fffe |
| 0x08d4/0x08d8/0x08dc | 各4B | 包上限4096B、scratch上限256KiB、选择后端1/2 |
| 0x08e0/0x08e8 | 各8B | fast命中次数/fast回退builtin次数 |
| 0x08f0/0x08f8/0x0900 | 各8B | step次数/成功数据字节/数值工作子步骤（依包定义） |
| 0x0908/0x0910 | 各8B | 固定执行对象字节/最大step宿主ns |
| 0x0918/0x091c | 各4B | 当前输出提交游标/内层归约i或k游标 |
| 0x0920/0x0924 | 各4B | 当前阶段（新算子stage*8+phase）、当前包ID |

u64采用低地址LO、高地址HI。累计计数engine reset保留/full reset清零；进度随当前job释放归零。耗时不是GPU硬件周期，对象大小不是显存/RSS；原SUBMIT/IRQ/fence没有换协议。

### 0.1 PCI 配置空间地址总表

这是 PCI 标准配置空间的前 64 字节和当前 QEMU 设备实际使用的能力区。它和
BAR0 里的 GPGPU 自定义寄存器不是同一套地址。

#### PCI Type 0 配置空间布局图

下面按照 PCI 配置空间的真实布局绘制：每一行 4 字节，左侧是高位字节
`31:24`，右侧是低位字节 `7:0`，最右边是该行的 offset。字段横跨几列，表示
它占用多个字节，而不是多个寄存器。

<table>
<thead>
<tr><th>31:24</th><th>23:16</th><th>15:8</th><th>7:0</th><th>Offset</th></tr>
</thead>
<tbody>
<tr><td colspan="2">Device ID</td><td colspan="2">Vendor ID</td><td>00h</td></tr>
<tr><td colspan="2">Status</td><td colspan="2">Command</td><td>04h</td></tr>
<tr><td colspan="3">Class Code</td><td>Revision ID</td><td>08h</td></tr>
<tr><td>BIST</td><td>Header Type</td><td>Latency Timer</td><td>Cache Line Size</td><td>0Ch</td></tr>
<tr><td colspan="4">BAR0 低 32 位，含控制窗口基地址的低地址位及 BAR 属性</td><td>10h</td></tr>
<tr><td colspan="4">BAR0 高 32 位（BAR1）</td><td>14h</td></tr>
<tr><td colspan="4">BAR2 低 32 位，含 VRAM 窗口基地址的低地址位及 BAR 属性</td><td>18h</td></tr>
<tr><td colspan="4">BAR2 高 32 位（BAR3）</td><td>1Ch</td></tr>
<tr><td colspan="4">BAR4：queue doorbell MMIO 地址</td><td>20h</td></tr>
<tr><td colspan="4">BAR5：未使用</td><td>24h</td></tr>
<tr><td colspan="4">CardBus CIS Pointer：未使用</td><td>28h</td></tr>
<tr><td colspan="2">Subsystem ID</td><td colspan="2">Subsystem Vendor ID</td><td>2Ch</td></tr>
<tr><td colspan="4">Expansion ROM Base Address：未使用</td><td>30h</td></tr>
<tr><td colspan="3">Reserved</td><td>Capabilities Pointer</td><td>34h</td></tr>
<tr><td colspan="4">Reserved</td><td>38h</td></tr>
<tr><td>Max Latency</td><td>Min Grant</td><td>Interrupt Pin</td><td>Interrupt Line</td><td>3Ch</td></tr>
</tbody>
</table>

这里的排版与 PCI 规范中的 Type 0 Configuration Space Header 一致。注意图中的
`00h` 是一行的起始 offset，不是 Vendor ID 只有一个字节；Vendor ID 位于这一行
的低 16 位，也就是 offset `0x00-0x01`。

**每个偏移都要带上它所属的空间。** 上图的偏移从 PCI 配置空间起点算，
`GPGPU_REG_*` 的偏移从 BAR0 窗口基址算。PCI 配置空间中 BAR0/BAR1 两个
32 位槽位共同编码控制窗口的 64 位地址和属性。映射该窗口后，驱动才用
`gdev->bar0 + offset` 访问 GPGPU 寄存器。 [查看两个空间的同偏移对照](#vram_size_lohi-怎么读)

| 配置空间偏移 | 字段 | 访问 | 功能 |
|---:|---|---|---|
| `0x00-0x01` | Vendor ID | RO | 厂商 ID，当前为 `0x1234` |
| `0x02-0x03` | Device ID | RO | 设备 ID，当前为 `0x1337` |
| `0x04-0x05` | Command | RW | PCI I/O、Memory、Bus Master、INTx 等开关 |
| `0x06-0x07` | Status | RO/RW1C | PCI 设备状态和能力列表存在标志 |
| `0x08` | Revision ID | RO | 当前为 `0x01` |
| `0x09-0x0b` | Class Code | RO | 当前为 `0x030200`，3D controller |
| `0x0c` | Cache Line Size | RW | PCI cache line 配置 |
| `0x0d` | Latency Timer | RW | PCI 延迟计时器 |
| `0x0e` | Header Type | RO | 普通 endpoint 设备头 |
| `0x0f` | BIST | RW | PCI 自检控制/状态 |
| `0x10-0x13` | BAR0 | RW | 控制寄存器 MMIO，大小 1 MiB |
| `0x14-0x17` | BAR1 | RW/保留 | BAR0 64 位地址的高半部，通常不单独列为区域 |
| `0x18-0x1b` | BAR2 | RW | VRAM MMIO，默认大小 64 MiB |
| `0x1c-0x1f` | BAR3 | RW/保留 | BAR2 64 位地址的高半部 |
| `0x20-0x23` | BAR4 | RW | queue doorbell MMIO，大小 64 KiB |
| `0x24-0x27` | BAR5 | RW/未使用 | 当前没有注册第五个设备区域 |
| `0x28-0x2b` | CardBus CIS | RO | 当前设备不使用 |
| `0x2c-0x2f` | Subsystem ID | RO | QEMU/机器类型提供的子系统标识 |
| `0x30-0x33` | Expansion ROM BAR | RW | 当前未用于 GPGPU 固件 ROM |
| `0x34` | Capabilities Pointer | RO | 指向 MSI-X/MSI capability 链表 |
| `0x35-0x3b` | Reserved | - | PCI 标准保留区域 |
| `0x3c` | Interrupt Line | RW | legacy INTx 路由到的 IRQ 号 |
| `0x3d` | Interrupt Pin | RO | 当前为 INTA#，QEMU 设置为 1 |
| `0x3e` | Min Grant | RO | PCI 传统仲裁参数 |
| `0x3f` | Max Latency | RO | PCI 传统延迟参数 |
| `0x40` | MSI-X capability | RW | MSI-X enable、vector table 和 PBA 配置 |
| `0x4c` | MSI capability | RW | 传统 MSI 配置；当前主要使用 MSI-X |

这里的 `0x00-0x01` 是一个**包含首尾的地址范围**，也就是两个字节：

```text
0x00 -> 第 1 个字节
0x01 -> 第 2 个字节
```

一个十六进制数字占 4 bit，`0x1234` 一共有 4 个十六进制数字，因此是
`4 × 4 = 16 bit = 2 byte`，刚好可以放进 `0x00-0x01`。PCI 配置空间通常使用
小端序，所以用 `lspci -xxxx` 看到的原始字节顺序是：

```text
地址 0x00: 34
地址 0x01: 12

组合后：0x1234
```

同理，`0x04-0x05` 是 2 字节的 Command 寄存器，`0x06-0x07` 是 2 字节的
Status 寄存器；`0x08` 只有一个字节，因此只能表示 `0x00` 到 `0xff`。

### 0.1.1 MSI-X capability（当前从 `0x40` 开始）

| 配置空间偏移 | 字段 | 功能 |
|---:|---|---|
| `0x40` | Capability ID | `0x11`，表示 MSI-X |
| `0x41` | Next Capability Pointer | 指向下一项 capability，当前链到 MSI |
| `0x42` | Message Control | vector 数量、Function Mask、MSI-X Enable |
| `0x44` | Table | MSI-X vector table 的 BAR 指示和偏移 |
| `0x48` | PBA | Pending Bit Array 的 BAR 指示和偏移 |

当前 QEMU 输出通常表示：vector table 位于 `BAR0 + 0xfe000`，PBA 位于
`BAR0 + 0xff000`。QEMU 设备实际使用 vector 0、1、2，分别对应 kernel、DMA、
error；vector 3 保留。

### 0.1.2 MSI capability（当前从 `0x4c` 开始）

| 配置空间偏移 | 字段 | 功能 |
|---:|---|---|
| `0x4c` | Capability ID | `0x05`，表示 MSI |
| `0x4d` | Next Capability Pointer | capability 链表指针 |
| `0x4e` | Message Control | MSI Enable、64 位地址能力等 |
| `0x50` | Message Address Low | MSI 目标地址低 32 位 |
| `0x54` | Message Address High | 64 位 MSI 目标地址高 32 位 |
| `0x58` | Message Data | MSI 消息数据 |
| `0x5c` | Mask/Pending | 由 capability 控制位决定是否存在 |

### 0.1.3 为什么这些值不在 `hw/gpgpu/gpgpu.c` 里逐个出现

MSI-X capability 是 QEMU PCI 通用框架自动生成的，不是 GPGPU 自己实现一套配置
空间读写函数。GPGPU 代码只提供初始化参数：

```c
/* qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c */
msix_init(pdev, GPGPU_MSIX_VECTORS,
          &s->ctrl_mmio, GPGPU_MSIX_TABLE_BAR,
          GPGPU_MSIX_TABLE_OFFSET,
          &s->ctrl_mmio, GPGPU_MSIX_PBA_BAR,
          GPGPU_MSIX_PBA_OFFSET,
          GPGPU_PCI_CAP_AUTO_POS, errp);
```

这段调用的含义是：

| 参数 | 含义 |
|---|---|
| `GPGPU_MSIX_VECTORS` | 创建 4 个 MSI-X vector |
| `&s->ctrl_mmio, 0, 0xFE000` | vector table 位于 BAR0 + `0xfe000` |
| `&s->ctrl_mmio, 0, 0xFF000` | PBA 位于 BAR0 + `0xff000` |
| `errp` | 初始化失败时返回 QEMU 错误 |

真正生成配置空间字段的代码在 QEMU 通用实现中：

```text
hw/pci/msix.c: msix_init()
  -> pci_add_capability(dev, PCI_CAP_ID_MSIX, ...)
  -> 填写 Capability ID、Next Pointer、Message Control、Table、PBA
  -> 把 capability 挂入 PCI 配置空间链表
```

其中 `PCI_CAP_ID_MSIX` 的值 `0x11` 来自 QEMU 的 PCI 标准头文件，
`PCI_CAP_ID_MSI` 的值 `0x05` 也是同理。`0x40` 和 `0x4c` 是 QEMU 在当前能力
组合下分配出的 capability 起始偏移，不是 GPGPU 代码中固定写死的两个寄存器地址。
如果以后增加 PCI capability，起始偏移可能变化，所以驱动应通过 capability 链表
或 `lspci` 查找，不能永久假设 MSI-X 一定在 `0x40`。

MSI capability 由下面的调用自动创建：

```c
/* qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c */
msi_init(pdev, 0, 1, true, false, errp);
```

而真正发送中断时，GPGPU 代码只调用：

```c
msix_notify(pdev, GPGPU_MSIX_VEC_KERNEL);
msix_notify(pdev, GPGPU_MSIX_VEC_DMA);
msix_notify(pdev, GPGPU_MSIX_VEC_ERROR);
```

因此阅读这部分代码时要分三层：

```text
GPGPU gpgpu.c
  -> msix_init() / msi_init()：声明和初始化能力
  -> QEMU hw/pci/msix.c、msi.c：生成 PCI 配置空间字段
  -> guest lspci / Linux PCI 子系统：读取并配置这些字段
```

当前项目的完成通知路径使用 MSI-X；MSI capability 是 QEMU 同时注册的兼容能力。

能力区的精确链表位置和字段由 QEMU PCI/MSI-X 框架生成，最可靠的查看方式是：

```sh
# 查看标准 PCI 配置空间中所有 256 字节，-xxxx 表示完整配置空间。
lspci -xxxx -s 00:04.0

# 将原始配置空间解析成可读的 PCI capability、BAR 和中断信息。
lspci -vv -s 00:04.0
```

### 0.2 BAR0 自定义寄存器地址总表

| BAR0 偏移 | 寄存器 | 功能 |
|---:|---|---|
| `0x0000` | `DEV_ID` | GPGPU 设备魔数 |
| `0x0004` | `DEV_VERSION` | 设备版本 |
| `0x0008` | `DEV_CAPS` | 设备能力位图 |
| `0x000c` | `VRAM_SIZE_LO` | VRAM 容量低 32 位 |
| `0x0010` | `VRAM_SIZE_HI` | VRAM 容量高 32 位 |
| `0x0014` | `ABI_VERSION` | command ring ABI 版本 |
| `0x0018` | `QUEUE_COUNT` | queue 数量 |
| `0x001c` | `DESC_SIZE` | descriptor 大小 |
| `0x0100` | `GLOBAL_CTRL` | enable、soft reset |
| `0x0104` | `GLOBAL_STATUS` | ready、busy、error |
| `0x0108` | `ERROR_STATUS` | 设备错误，W1C |
| `0x0200` | `IRQ_ENABLE` | 中断使能掩码 |
| `0x0204` | `IRQ_STATUS` | pending 中断 |
| `0x0208` | `IRQ_ACK` | 清除 pending 中断 |
| `0x0300` | `KERNEL_ADDR_LO` | legacy kernel 地址低半部 |
| `0x0304` | `KERNEL_ADDR_HI` | legacy kernel 地址高半部 |
| `0x0308` | `KERNEL_ARGS_LO` | legacy args 地址低半部 |
| `0x030c` | `KERNEL_ARGS_HI` | legacy args 地址高半部 |
| `0x0310` | `GRID_DIM_X` | legacy grid X |
| `0x0314` | `GRID_DIM_Y` | legacy grid Y |
| `0x0318` | `GRID_DIM_Z` | legacy grid Z |
| `0x031c` | `BLOCK_DIM_X` | legacy block X |
| `0x0320` | `BLOCK_DIM_Y` | legacy block Y |
| `0x0324` | `BLOCK_DIM_Z` | legacy block Z |
| `0x0328` | `SHARED_MEM_SIZE` | legacy 共享内存大小 |
| `0x0330` | `DISPATCH` | legacy kernel 启动命令 |
| `0x0400` | `DMA_SRC_LO` | legacy DMA 源地址低半部 |
| `0x0404` | `DMA_SRC_HI` | legacy DMA 源地址高半部 |
| `0x0408` | `DMA_DST_LO` | legacy DMA 目标地址低半部 |
| `0x040c` | `DMA_DST_HI` | legacy DMA 目标地址高半部 |
| `0x0410` | `DMA_SIZE` | legacy DMA 长度 |
| `0x0414` | `DMA_CTRL` | legacy DMA 控制值，读写回显 |
| `0x0418` | `DMA_STATUS` | legacy DMA 状态值，读写回显 |
| `0x0500` | `QUEUE_CONTEXT_ID` | queue context，当前为 0 |
| `0x0504` | `QUEUE_BASE_LO` | ring guest DMA 地址低半部 |
| `0x0508` | `QUEUE_BASE_HI` | ring guest DMA 地址高半部 |
| `0x050c` | `QUEUE_SIZE` | ring 槽位数量 |
| `0x0510` | `QUEUE_HEAD` | 设备消费位置 |
| `0x0514` | `QUEUE_TAIL` | 驱动发布位置 |
| `0x0518` | `QUEUE_CTRL` | enable、stop、reset |
| `0x051c` | `QUEUE_STATUS` | queue 状态 |
| `0x0520` | `COMPLETED_SEQ_LO` | 完成 seqno 低半部 |
| `0x0524` | `COMPLETED_SEQ_HI` | 完成 seqno 高半部 |
| `0x0528` | `QUEUE_ERROR` | queue 错误，W1C |
| `0x052c` | `QUEUE_TIMEOUT` | kernel 执行预算 |
| `0x1000` | `THREAD_ID_X` | threadIdx.x |
| `0x1004` | `THREAD_ID_Y` | threadIdx.y |
| `0x1008` | `THREAD_ID_Z` | threadIdx.z |
| `0x1010` | `BLOCK_ID_X` | blockIdx.x |
| `0x1014` | `BLOCK_ID_Y` | blockIdx.y |
| `0x1018` | `BLOCK_ID_Z` | blockIdx.z |
| `0x1020` | `WARP_ID` | 当前 warp 编号 |
| `0x1024` | `LANE_ID` | 当前 lane 编号 |
| `0x2000` | `BARRIER` | 线程到达屏障通知 |
| `0x2004` | `THREAD_MASK` | 活跃 lane 掩码 |

### 0.2.1 阶段 3D GPUVM 研究线寄存器

以下地址属于 **BAR0 偏移**，不是 PCI 配置空间偏移。只有 QEMU 显式配置
`-device gpgpu,experimental-gpuvm=on` 时开放，默认设备不开放，也不宣告完整 GPUVM
capability。研究线已完成 3D-1/3D-2，支持 context=1–64、COMPUTE/COPY/VM_BIND、TLB 和 engine reset；普通 DRM 用户不能直接配置。

| BAR0 偏移 | 寄存器 | 访问 | 当前功能 |
| ---: | --- | --- | --- |
| `0x0600` | CTX_SELECT | RW | 选择 context 1–64；0 留给 v1，不允许选择 |
| `0x0604` | CTX_ROOT_LO | RW | 页表根 PCI DMA 地址低 32 位；停 queue、槽未创建时可写 |
| `0x0608` | CTX_ROOT_HI | RW | 页表根 PCI DMA 地址高 32 位；根要求 8 KiB 对齐 |
| `0x060c` | CTX_CTRL | WO | CREATE=bit0、DESTROY=bit1，命令单独写，停 queue 后执行 |
| `0x0610` | CTX_STATUS | RO | VALID/FAULT/STOPPED/BUSY 分别为 bit0/1/2/3 |
| `0x0614` | CTX_FAULT_LO | RO | 第一次故障 GPUVA 低 32 位 |
| `0x0618` | CTX_FAULT_HI | RO | 第一次故障 GPUVA 高 32 位 |
| `0x061c` | CTX_FAULT_INFO | RO | 访问类型 bit1:0，原因 bit15:8，engine bit23:16 |
| `0x0620` | CTX_EPOCH_LO | RO | context 创建/销毁/换根/reset 代次低 32 位 |
| `0x0624` | CTX_EPOCH_HI | RO | 代次高 32 位 |
| `0x0628` | CTX_FAULT_SEQ_LO | RO | 故障 descriptor seqno 低 32 位 |
| `0x062c` | CTX_FAULT_SEQ_HI | RO | 故障 descriptor seqno 高 32 位 |
| `0x0630` | CTX_COUNT | RO | 非零 context 槽数量，64 |
| `0x0634/0x0638` | RESET_EPOCH_LO/HI | RO | 全局 engine reset 代次 |
| `0x0640` | ENGINE_RESET | WO | 写 bit0 请求 engine reset，保留 VRAM |
| `0x0644` | ENGINE_STATUS | RO | bit0=DONE、bit1=BUSY；当前 BQL 下同步 ACK |
| `0x0650/0x0654` | TLB_HITS_LO/HI | RO | 64位累计TLB命中，命中仍检查权限 |
| `0x0658/0x065c` | TLB_MISSES_LO/HI | RO | 合法GPUVA的TLB缺失次数 |
| `0x0660/0x0664` | PTE_READS_LO/HI | RO | PCI DMA读取PDE/PTE尝试次数，含失败 |
| `0x0668/0x066c` | TLB_EVICT_LO/HI | RO | invalidate驱逐的有效entry数，不是命令数 |

3F诊断计数仍是BAR0相对偏移，64位按HI/LO/HI读取；engine reset保留，full reset清零。
驱动上线后通过debugfs的 `tlb_hits/tlb_misses/pte_reads/tlb_evictions` 观察，不用devmem改写驱动管理区。

fault 的 R/W/X 编码为 0/1/2；原因 1–5 分别是未映射、页表格式、权限、PCI DMA、
VRAM 越界；engine=1 表示 COMPUTE、2 表示 COPY。页表叶项的 R/W/X 位和 fault 中的访问
类型**不是同一种编码**。完整规则见 [设备 ABI v2](../02-接口协议/04-gpgpu-device-abi-v2.md)。

根地址不是 GPUVA，更不是 BAR2 offset。SYSTEM 页表项通过 PCI DMA 访问 guest RAM，
VRAM 页表项才访问显存；32 位 GPUVA 的每次跨 4 KiB 页访问都会重新翻译。
页表测试应运行 QTest，不应使用 `devmem` 猜测 guest DMA 地址或改写正在工作的页表。

### 0.2.2 阶段4A设备ABI1.2寄存器

仅 `experimental-gpuvm=on,experimental-replay=on` 启用。地址仍是BAR0内偏移；
默认ABI1.0及仅GPUVM的ABI1.1不开放这些寄存器。完整记录格式/状态机见
[ABI1.2说明](../02-接口协议/05-gpgpu-abi-v1.2.md)。Linux现已通过FQ/vector3和HMM worker接通
DEMAND COPY自动补页，见[4A-4记录](../03-实现与复审/阶段4-统一内存/03-阶段4A4缺页闭环实现记录.md)；主动路径仍兼容ABI1.1。

| BAR0偏移 | 寄存器 | 访问 | 功能 |
| --- | --- | --- | --- |
| `0x0700/0x0704` | FQ_BASE_LO/HI | RW | fault queue的guest RAM DMA基址 |
| `0x0708` | FQ_SIZE | RW | 2–64项、2的幂，每项64字节 |
| `0x070c` | FQ_PRODUCER | RO | 设备已完整写入的记录计数 |
| `0x0710` | FQ_CONSUMER | RW | 驱动已消费记录计数 |
| `0x0714` | FQ_CTRL | RW | bit0启用；空闲写0关闭并清队列状态 |
| `0x0718` | FQ_STATUS | RO | bit0配置/满队列/DMA错误 |
| `0x071c` | STEP_BUDGET | RO | 每次片段256条lane指令尝试 |
| `0x0720` | REPAIR_TIMEOUT | RO | 1000ms修复期限 |
| `0x0724` | TASK_TIMEOUT | RO | 5000ms总期限 |
| `0x0740` | CONTROL_CMD | WO | 1暂停、2装根/失效、3恢复、4中止 |
| `0x0744` | CONTROL_CONTEXT | RW | 在途任务的硬件context |
| `0x0748/0x074c` | CONTROL_EPOCH_LO/HI | RW | 任务开始时context代次 |
| `0x0750/0x0754` | CONTROL_SEQ_LO/HI | RW | 原descriptor序号 |
| `0x0758/0x075c` | CONTROL_TOKEN_LO/HI | RW | 本次暂停身份token |
| `0x0760/0x0764` | CONTROL_ROOT_LO/HI | RW | 新页表根DMA地址 |
| `0x0768/0x076c` | CONTROL_GEN_LO/HI | RW | 新PTE代次，严格递增 |
| `0x0770` | CONTROL_STATUS | RO | 成功/身份/状态/参数错误 |
| `0x0774/0x0778` | TOKEN_LO/HI | RO | 当前有效暂停token |
| `0x0780` | EXEC_STATUS | RO | bit0在途、bit1暂停、bit2缺页 |

IRQ bit3对应MSI-X vector3；IRQ ACK、消费fault记录和RESUME互相独立。
控制参数先写完整再写CMD，64位根地址不能写一半就使用。恢复从原指令/lane/COPY游标
继续；暂停不推进普通ring完成序号。不要用devmem改写已由驱动管理的mailbox或页表。

### 0.2.3 阶段4B-0可选维护DMA寄存器

必须显式启用 `experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on`。
设备ABI仍1.2，DEV_CAPS增加bit10；默认设备不开放。下面全部是BAR0内偏移，均为32位小端。
数据地址只接受SYSTEM PCI DMA地址或VRAM内部offset，PRIVATE PFN不是其中任何一种。

| BAR0偏移 | 寄存器 | 访问 | 功能 |
| --- | --- | --- | --- |
| `0x0800/0x0804` | MAINT_DMA_LO/HI | RW | 系统RAM端DMA地址，不能传CPU VA/PRIVATE PFN |
| `0x0808/0x080c` | MAINT_VRAM_LO/HI | RW | 显存内部offset，不是BAR2物理基址 |
| `0x0810` | MAINT_LENGTH | RW | 1–4096字节；迁移使用完整4096 |
| `0x0814` | MAINT_VALUE | RW | 设备VRAM XOR32的mask |
| `0x0818` | MAINT_COMMAND | WO | 1=H2D、2=D2H、3=VRAM XOR32 |
| `0x081c` | MAINT_STATUS | RO | 0初始，1成功，2参数错误，4DMA错误 |
| `0x0820/0x0824` | MAINT_BYTES_LO/HI | RO | 成功H2D/D2H字节累计，64位 |
| `0x0828` | MAINT_XORS | RO | 设备维护RMW执行次数 |

独立同步命令最多一页，返回时已经结束，不排在暂停的普通command ring后面；不会修改
原PC/token/completed。先写参数、dma_wmb、写COMMAND，再读STATUS；失败不允许提交CPU页表。
XOR32仅用于单页可行性验证，不能称为SIMT kernel支持PRIVATE页。详细协议与测试见
[4B-0报告](../03-实现与复审/阶段4-统一内存/06-阶段4B0真实迁移可行性报告.md)。驱动使用时不要用devmem并发改维护寄存器。

### 0.2.4 阶段4B-3可选访问位图

在维护能力之外显式启用`experimental-access=on`，新增DEV_CAPS bit11，设备ABI仍1.2。
正本为`gpgpu_abi_v5.h`；下列均为BAR0内32位小端寄存器，不是CPU物理地址。

| BAR0偏移 | 名称 | 访问 | 功能 |
| --- | --- | --- | --- |
| `0x0840` | ACCESS_INDEX | RW | 选择位图字0..511，非法索引不能影响合法字 |
| `0x0844` | ACCESS_DATA | RO | 原子取走并清零所选32位访问集合 |
| `0x0848` | ACCESS_WORDS | RO | 512字，覆盖64MiB的4KiB物理VRAM页 |
| `0x084c` | ACCESS_CLEAR | WO/W1C | 写1只清该槽旧位，保留邻槽访问 |

实际GPUVM读写及TLB命中、设备维护XOR置位；probe、H2D/D2H迁移和CPU直接BAR访问不置位。
KMD是唯一采样消费者，驱动接管后不要用devmem读取DATA抢走访问记录。集合没有同批时间全序，
只能称为采样LRU。槽复用清位、全局RESET以及冷热淘汰见[4B-3/4记录](../03-实现与复审/阶段4-统一内存/08-阶段4B3-4B4实现记录.md)。

### 0.3 其他 BAR 地址总表

| BAR | BAR 内偏移 | 名称 | 功能 |
|---|---:|---|---|
| BAR2 | `0x00000000` 到 `vram_size - 1` | VRAM window | 读写模拟显存字节数组 |
| BAR4 | `0x0000` | `DOORBELL_QUEUE0` | 写入新的 queue tail |

后文仍然按照功能解释每个寄存器的位定义、读写规则和使用场景；查地址时优先看上面三张总表。

## 目录

- [1. 地址计算方法](#1-地址计算方法)
- [1.1 PCI 配置空间](#11-pci-配置空间)
- [2. PCI BAR 总览](#2-pci-bar-总览)
- [3. BAR0 设备信息寄存器](#3-bar0-设备信息寄存器)
- [4. BAR0 全局控制和状态寄存器](#4-bar0-全局控制和状态寄存器)
- [5. BAR0 中断寄存器](#5-bar0-中断寄存器)
- [6. BAR0 legacy 内核分发寄存器](#6-bar0-legacy-内核分发寄存器)
- [7. BAR0 legacy DMA 寄存器](#7-bar0-legacy-dma-寄存器)
- [8. BAR0 command queue 寄存器](#8-bar0-command-queue-寄存器)
- [9. BAR0 SIMT 上下文寄存器](#9-bar0-simt-上下文寄存器)
- [10. BAR2 VRAM 地址空间](#10-bar2-vram-地址空间)
- [11. BAR4 doorbell](#11-bar4-doorbell)
- [12. 复位和错误行为](#12-复位和错误行为)
- [13. 使用 devmem 手工验证](#13-使用-devmem-手工验证)

## 1. 地址计算方法

表格中的 `偏移` 是 BAR 内偏移，不是固定的 CPU 物理地址。

```text
实际访问地址 = PCI BAR 基地址 + 寄存器偏移
```

例如，guest 中执行：

```text
00:04.0 Region 0: Memory at fea00000 [size=1M]
```

说明 BAR0 基地址是 `0xfea00000`。访问 `DEV_ID`：

```text
# BAR0 基地址是 0xfea00000，DEV_ID 偏移是 0x0000。
devmem 0xfea00000 32

# 访问 GLOBAL_STATUS，偏移是 0x0104。
devmem 0xfea00104 32
```

BAR 基地址会随 QEMU 启动参数、机器内存布局和 PCI 地址分配变化，不能把
`0xfea00000` 永久写死在驱动中。Linux 驱动应通过 `pci_resource_start()` 获取。

所有 BAR0 寄存器按当前实现使用 **32 位、小端序、4 字节对齐访问**。BAR2 支持
1、2、4、8 字节访问；BAR4 doorbell 只接受 32 位访问。

### 1.1 PCI 配置空间

PCI 配置空间由 PCI 总线和 QEMU PCI 框架管理，不是 `gpgpu_ctrl_read()` 处理的
BAR0 自定义寄存器。它主要用于：

- 识别设备：Vendor ID、Device ID、Class Code；
- 开启设备访问：Command 寄存器中的 Memory Space、Bus Master；
- 找到 BAR：BAR0、BAR2、BAR4 给出设备 MMIO 地址；
- 找到中断能力：MSI-X、MSI capability；
- 查看 PCI 错误和能力状态。

你可以把两类地址这样区分：

```text
PCI 配置空间 0x10       -> BAR0 的“地址寄存器”，由 PCI 枚举设置
BAR0 + 0x0100           -> GPGPU 的 GLOBAL_CTRL，自定义设备寄存器
BAR4 + 0x0000           -> GPGPU 的 queue 0 doorbell，自定义设备寄存器
```

常用查看方法：

```sh
# 以可读形式查看 Vendor/Device、Command/Status、BAR、MSI-X 和 MSI。
lspci -vv -s 00:04.0

# 以十六进制查看完整 PCI 配置空间；-xxxx 请求扩展配置空间读取。
lspci -xxxx -s 00:04.0

# 读取配置空间 0x00 处的 Vendor ID 和 Device ID，16 位小端值。
setpci -s 00:04.0 00.w

# 读取 Command/Status，Command 是低 16 位，Status 是高 16 位。
setpci -s 00:04.0 04.w

# 读取 BAR0、BAR2、BAR4 的配置空间原始值。
setpci -s 00:04.0 10.l
setpci -s 00:04.0 18.l
setpci -s 00:04.0 20.l
```

在 `lspci -vv` 中，下面几项尤其重要：

| 输出字段 | 对应配置空间概念 | 对当前设备的意义 |
|---|---|---|
| `Control: I/O+ Mem+ BusMaster+` | PCI Command | 设备可以响应 MMIO，并能发起 DMA |
| `Status: Cap+` | PCI Status | 配置空间存在 capability 链表 |
| `Region 0` | BAR0 | 访问控制寄存器 |
| `Region 2` | BAR2 | 访问 VRAM 窗口 |
| `Region 4` | BAR4 | 写 queue doorbell |
| `Capabilities: MSI-X` | MSI-X capability | 设备有多个消息中断向量 |
| `Capabilities: MSI` | MSI capability | 设备还注册了传统 MSI 能力 |
| `Interrupt: pin A routed to IRQ ...` | Interrupt Pin/Line | legacy INTx 路由信息；MSI-X 启用后主要看 MSI-X |

PCI 配置空间中的 BAR 是一组“地址窗口声明”，不是实际的 VRAM 数据，也不是
BAR0 内的 `DEV_ID`。操作系统完成 PCI 枚举后，驱动通过 `pci_iomap()` 或
`devm_ioremap_resource()` 把这些 BAR 映射到内核虚拟地址。

### 1.2 Command 寄存器是谁设置的

你在 `qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c` 中找不到类似
`config[0x04] = ...` 的代码，这是正常的。PCI 配置空间由 QEMU 的 PCI 框架和
guest 操作系统共同管理，GPGPU 设备模型只负责声明设备能力和 BAR，不能在设备
创建时替 guest 强行打开访问权限。

可以按照下面的时间顺序理解：

```text
QEMU 创建 GPGPU
    |
    |  初始化 PCI 配置空间；Command 默认不开启
    v
guest Linux PCI 总线枚举设备
    |
    |  分配 BAR 地址，读取 Vendor/Device/Class
    v
gpgpu_probe()
    |
    +-- pcim_enable_device(pdev)
    |       开启 Command.Memory Space / I/O Space
    |
    +-- pci_set_master(pdev)
            开启 Command.Bus Master，允许设备发起 DMA
```

当前 KMD 的对应代码在
`gpgpu-software-stack/gpgpu-kmd/gpgpu_drv.c`：

```c
/* 让 PCI 核心打开设备的 MMIO/I/O 解码。对应 Command 的 Mem+/I/O+。 */
ret = pcim_enable_device(pdev);
if (ret)
	goto err_put;

/* 允许设备作为总线主设备发起 DMA。对应 Command 的 BusMaster+。 */
pci_set_master(pdev);
```

Linux PCI 核心内部会根据这两个调用读改写 PCI 配置空间的 `0x04-0x05`
Command 字段。不同 Linux 版本的内部函数名可能略有差异，但逻辑都是：读取
原值、设置需要的位、通过 PCI 配置访问接口写回设备。

Command 中常见的位可以先记住这几个：

| 位 | 名称 | `lspci -vv` 中的显示 | 当前用途 |
|---:|---|---|---|
| bit 0 | I/O Space | `I/O+` | 允许设备响应 I/O 端口访问 |
| bit 1 | Memory Space | `Mem+` | 允许设备响应 BAR MMIO 访问 |
| bit 2 | Bus Master | `BusMaster+` | 允许设备发起 DMA 读写 |
| bit 8 | SERR Enable | `SERR+` | 允许报告系统错误 |
| bit 10 | INTx Disable | `DisINTx+` | 禁用传统 INTx，通常由 MSI/MSI-X 接管 |

因此，你之前看到的：

```text
Control: I/O+ Mem+ BusMaster- ...
```

表示 MMIO 和 I/O 已经开启，但设备还不能发起 DMA；加载阶段 2A 驱动后看到：

```text
Control: I/O+ Mem+ BusMaster+ ...
```

就说明 `pcim_enable_device()` 和 `pci_set_master()` 都已经生效。

这和 BAR0 中的 GPGPU 自定义控制寄存器是两套不同层次的东西：

```text
PCI 配置空间 0x04-0x05
    -> PCI Command，由 PCI 框架和 guest 驱动控制

BAR0 + 0x0100（GPGPU_REG_GLOBAL_CTRL）
    -> GPGPU 自定义控制，由驱动通过 MMIO 读写
```

也就是说，PCI `Command.Memory` 开启，只代表设备可以响应 BAR0/BAR2/BAR4 的
MMIO；它不等于 GPGPU 内部已经执行 `GLOBAL_CTRL.ENABLE`。后者仍然要按照 GPGPU
自己的 ABI 和寄存器规则设置。

### 1.3 如何单独验证 Command

`devmem` 读取的是 BAR 映射出来的 MMIO 物理地址，不能用它读取 PCI 配置空间的
`Command`。查看 Command 应使用 `lspci` 或 `setpci`：

```sh
# 以可读形式查看 PCI Command；重点观察 I/O+、Mem+、BusMaster+。
lspci -vv -s 00:04.0

# 读取配置空间 0x04 处的 16 位 Command 原始值。
setpci -s 00:04.0 04.w

# 读取配置空间 0x06 处的 16 位 Status 原始值。
setpci -s 00:04.0 06.w

# 查看完整配置空间；输出第 04 行开头的两个字节就是 Command 的小端表示。
lspci -xxxx -s 00:04.0
```

例如，若 `setpci -s 00:04.0 04.w` 输出 `0007`，低三位为 1，表示：

```text
bit 0 = 1：I/O Space 开启
bit 1 = 1：Memory Space 开启
bit 2 = 1：Bus Master 开启
```

只建议使用 `setpci` 读取配置空间。直接写 Command 可能让设备失去 MMIO 解码或
DMA 能力，除非是在专门的 PCI 调试实验中，否则不要随意执行 `setpci ... ...` 的
写操作。

## 2. PCI BAR 总览

| PCI BAR | 大小 | 类型 | 用途 |
|---|---:|---|---|
| BAR0 | 1 MiB | 64 位 MMIO | 控制、状态、legacy、queue、SIMT 寄存器 |
| BAR2 | 64 MiB 默认 | 64 位 prefetchable MMIO | 模拟 VRAM 窗口 |
| BAR4 | 64 KiB | 32 位 MMIO | command queue doorbell |

查看 guest 实际地址：

```sh
# 查看设备的 PCI BAR 基地址、大小、MSI-X 和驱动绑定情况。
lspci -vv -s 00:04.0

# 只查看三组 BAR 的起止地址和属性。
cat /sys/bus/pci/devices/0000:00:04.0/resource
```

当前典型输出中：

```text
BAR0 -> 控制寄存器，例如 fea00000
BAR2 -> VRAM，例如 f8000000
BAR4 -> doorbell，例如 feb90000
```

## 3. BAR0 设备信息寄存器

这些寄存器用于识别设备、协商能力和了解 ABI。它们是只读寄存器。

| 偏移 | 名称 | 访问 | 当前值/含义 |
|---:|---|---|---|
| `0x0000` | `DEV_ID` | RO | `0x47505055`，ASCII 为 `GPPU` |
| `0x0004` | `DEV_VERSION` | RO | `0x00010000`，设备版本 1.0 |
| `0x0008` | `DEV_CAPS` | RO | 设备能力位图 |
| `0x000c` | `VRAM_SIZE_LO` | RO | VRAM 容量低 32 位 |
| `0x0010` | `VRAM_SIZE_HI` | RO | VRAM 容量高 32 位 |
| `0x0014` | `ABI_VERSION` | RO | 默认 `0x00010000`；研究线 `0x00010001` |
| `0x0018` | `QUEUE_COUNT` | RO | `1`，当前只有 queue 0 |
| `0x001c` | `DESC_SIZE` | RO | `64`，每条 descriptor 64 字节 |

### VRAM_SIZE_LO/HI 怎么读

| 字节偏移 | PCI Type 0 配置空间 | BAR0 控制窗口 |
| --- | --- | --- |
| `0x0c` | 4 字节这一行从 Cache Line Size 开始，后面是 Latency Timer、Header Type 和 BIST | `VRAM_SIZE_LO`，显存容量的 bit[31:0] |
| `0x10` | BAR0 的低 32 位槽位，包含控制窗口基地址的低地址位和 BAR 属性 | `VRAM_SIZE_HI`，显存容量的 bit[63:32] |

比如 `lspci` 显示本次启动的 Region 0 基址为 `0xfea00000`，那么两个容量寄存器
的 Guest 物理地址就是 `0xfea0000c` 和 `0xfea00010`。驱动通过映射后的
`gdev->bar0` 分别读两个 32 位值，再用 `((u64)hi << 32) | lo` 拼成字节数。
64 MiB 时，`lo = 0x04000000`，`hi = 0x00000000`。8 GiB 时，`lo = 0x00000000`，
`hi = 0x00000002`。

BAR2 是用来访问显存内容的窗口。当前 QEMU 设备用同一个 `vram_size` 注册 BAR2 的
窗口大小，并通过 BAR0 的这对寄存器报告显存容量。

### 3.1 `DEV_CAPS` 能力位

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `GPGPU_CAP_LEGACY_DISPATCH` | 支持阶段 0 的 legacy DISPATCH |
| 1 | `GPGPU_CAP_COMMAND_RING` | 支持 command ring |
| 2 | `GPGPU_CAP_PCI_DMA` | 支持 guest RAM 与 VRAM 间 DMA |
| 3 | `GPGPU_CAP_MSIX` | 支持 MSI-X 完成/错误通知 |
| 4 | `GPGPU_CAP_RV32M` | 支持 RV32M，当前至少支持 `mul` |
| 5 | `GPGPU_CAP_RV32F_V1` | 支持阶段 1B 的 RV32F |
| 6 | `GPGPU_CAP_GPUVM` | 研究线为1，默认设备为0 |
| 7 | `GPGPU_CAP_FAULT_REPLAY` | fault replay，当前为 0，尚未实现 |
| 8 | `GPGPU_V2_CAP_ENGINE_RESET` | 研究线为1，支持保留显存的 engine reset |
| 9 | `GPGPU_V2_CAP_BATCH_IRQ` | 研究线为1，数据 descriptor 可用 QUIET，终态 FENCE 发 IRQ |

默认 caps=0x3f，`experimental-gpuvm=on` 时 caps=0x37f。后者不代表 DRM 正式 GPUVA ioctl 已完成，详见 [设备 ABI v2](../02-接口协议/04-gpgpu-device-abi-v2.md)。

## 4. BAR0 全局控制和状态寄存器

| 偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x0100` | `GLOBAL_CTRL` | RW | 设备 enable 和软复位 |
| `0x0104` | `GLOBAL_STATUS` | RO | ready、busy、error 状态 |
| `0x0108` | `ERROR_STATUS` | R/W1C | 设备错误状态，写 1 清除 |

### `GLOBAL_CTRL` 位定义

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `GPGPU_CTRL_ENABLE` | 设备使能。legacy DISPATCH 未使能时会报错 |
| 1 | `GPGPU_CTRL_RESET` | 写 1 触发软复位，复位动作后自动回到 0 |

### `GLOBAL_STATUS` 位定义

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `GPGPU_STATUS_READY` | 设备可以接受工作 |
| 1 | `GPGPU_STATUS_BUSY` | legacy kernel 正在执行 |
| 2 | `GPGPU_STATUS_ERROR` | 存在未清除的设备错误 |

### `ERROR_STATUS` 位定义

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `GPGPU_ERR_INVALID_CMD` | 无效控制或命令 |
| 1 | `GPGPU_ERR_VRAM_FAULT` | VRAM 越界访问 |
| 2 | `GPGPU_ERR_KERNEL_FAULT` | kernel 执行失败 |
| 3 | `GPGPU_ERR_DMA_FAULT` | DMA 失败 |
| 4 | `GPGPU_ERR_TIMEOUT` | kernel 超出执行预算 |

`ERROR_STATUS` 使用 W1C 语义。例如要清除 bit 1，写入 `0x2`，不是写入 `0`。

## 5. BAR0 中断寄存器

| 偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x0200` | `IRQ_ENABLE` | RW | 设备侧中断屏蔽/使能 |
| `0x0204` | `IRQ_STATUS` | RO | sticky pending 中断状态 |
| `0x0208` | `IRQ_ACK` | WO/W1C | 写 1 清除对应 pending 位 |

### 中断位定义

| 位 | 宏 | MSI-X vector | 含义 |
|---:|---|---:|---|
| 0 | `GPGPU_IRQ_KERNEL_DONE` | 0 | COMPUTE/legacy kernel 完成 |
| 1 | `GPGPU_IRQ_DMA_DONE` | 1 | DMA 完成 |
| 2 | `GPGPU_IRQ_ERROR` | 2 | 设备或 queue 出错 |

设备先锁存 `IRQ_STATUS`，再根据 `IRQ_ENABLE` 调用 `msix_notify()`。因此屏蔽中断
不会丢失 pending 状态，驱动可以轮询 `IRQ_STATUS` 或 `COMPLETED_SEQNO` 恢复。
QEMU 配置了 4 个 MSI-X vector，vector 3 目前保留给未来功能。

## 6. BAR0 legacy 内核分发寄存器

这组寄存器是阶段 0 兼容路径。阶段 1A 之后推荐使用 command ring，但它们仍然
保留，用于教学测试和直接观察 SIMT 状态。

| 偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x0300` | `KERNEL_ADDR_LO` | RW | kernel VRAM 地址低 32 位 |
| `0x0304` | `KERNEL_ADDR_HI` | RW | kernel VRAM 地址高 32 位 |
| `0x0308` | `KERNEL_ARGS_LO` | RW | args VRAM 地址低 32 位 |
| `0x030c` | `KERNEL_ARGS_HI` | RW | args VRAM 地址高 32 位 |
| `0x0310` | `GRID_DIM_X` | RW | grid X 维度 |
| `0x0314` | `GRID_DIM_Y` | RW | grid Y 维度 |
| `0x0318` | `GRID_DIM_Z` | RW | grid Z 维度 |
| `0x031c` | `BLOCK_DIM_X` | RW | block X 维度 |
| `0x0320` | `BLOCK_DIM_Y` | RW | block Y 维度 |
| `0x0324` | `BLOCK_DIM_Z` | RW | block Z 维度 |
| `0x0328` | `SHARED_MEM_SIZE` | RW | 共享内存大小；当前 COMPUTE 要求为 0 |
| `0x0330` | `DISPATCH` | WO | 写任意值启动一次 legacy kernel |

`KERNEL_ADDR_*` 和 `KERNEL_ARGS_*` 是 64 位值，需要先写低 32 位、再写高 32 位。
写 `DISPATCH` 前必须设置 `GLOBAL_CTRL.ENABLE`。当前 legacy 路径同步执行，写回调
返回时 kernel 已完成，并置 `KERNEL_DONE` 或 `ERROR` 中断。

## 7. BAR0 legacy DMA 寄存器

这组寄存器用于早期 BAR0 读写回显。当前 QEMU 把写入值保存在 `s->dma`，
读取时原样返回。写 `DMA_CTRL.START` 只保存控制值，不会启动传输。
阶段 0 的 `dma-regs` 测试写入源地址、目的地址和长度，再读回检查。

| 偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x0400` | `DMA_SRC_LO` | RW | 源地址低 32 位 |
| `0x0404` | `DMA_SRC_HI` | RW | 源地址高 32 位 |
| `0x0408` | `DMA_DST_LO` | RW | 目标地址低 32 位 |
| `0x040c` | `DMA_DST_HI` | RW | 目标地址高 32 位 |
| `0x0410` | `DMA_SIZE` | RW | 传输字节数 |
| `0x0414` | `DMA_CTRL` | RW | 保存 legacy 控制值 |
| `0x0418` | `DMA_STATUS` | RW | 保存 legacy 状态值 |

### `DMA_CTRL` 的历史位编码

| 位 | 宏 | 原设计含义 |
|---:|---|---|
| 0 | `GPGPU_DMA_START` | 启动 DMA |
| 1 | `GPGPU_DMA_DIR_TO_VRAM` / `FROM_VRAM` | 0 为主机到 VRAM，1 为 VRAM 到主机 |
| 2 | `GPGPU_DMA_IRQ_ENABLE` | DMA 完成时允许产生中断 |

### `DMA_STATUS` 的历史位编码

| 位 | 宏 | 原设计含义 |
|---:|---|---|
| 0 | `GPGPU_DMA_BUSY` | DMA 正在执行 |
| 1 | `GPGPU_DMA_COMPLETE` | DMA 完成 |
| 2 | `GPGPU_DMA_ERROR` | DMA 出错 |

阶段 2 KMD 把 DMA 的源地址、目的地址和长度填入 Guest RAM 里的 `GPGPU_CMD_DMA`
描述符，然后写 BAR4 门铃。QEMU 从 ring 取出该描述符并执行，其中
`GPGPU_DMA_PAYLOAD_SRC = 0x00` 是描述符 `payload` 内的字节偏移。
`GPGPU_REG_DMA_SRC_LO = 0x0400` 是 BAR0 内的字节偏移。驱动通过中断和
`COMPLETED_SEQ_LO/HI` 确认任务完成。 [DMA payload 格式](../02-接口协议/01-gpgpu-abi-v1.md#dma-payload)

## 8. BAR0 command queue 寄存器

这是阶段 1A 的正式异步提交接口，当前只实现 queue 0。

| 偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x0500` | `QUEUE_CONTEXT_ID` | RW | 当前必须为 0 |
| `0x0504` | `QUEUE_BASE_LO` | RW | ring guest DMA 地址低 32 位 |
| `0x0508` | `QUEUE_BASE_HI` | RW | ring guest DMA 地址高 32 位 |
| `0x050c` | `QUEUE_SIZE` | RW | descriptor 数量，2 到 1024 的 2 次幂 |
| `0x0510` | `QUEUE_HEAD` | RO | 设备已经消费的计数器 |
| `0x0514` | `QUEUE_TAIL` | RO | 驱动最近发布的计数器 |
| `0x0518` | `QUEUE_CTRL` | RW | enable、stop、reset |
| `0x051c` | `QUEUE_STATUS` | RO | idle、running、stopped、error |
| `0x0520` | `COMPLETED_SEQ_LO` | RO | 已完成 seqno 低 32 位 |
| `0x0524` | `COMPLETED_SEQ_HI` | RO | 已完成 seqno 高 32 位 |
| `0x0528` | `QUEUE_ERROR` | R/W1C | queue 错误原因 |
| `0x052c` | `QUEUE_TIMEOUT` | RW | 默认执行预算；0 表示使用默认值 10000 |

### 8.1 `QUEUE_CTRL` 位定义

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `GPGPU_QUEUE_CTRL_ENABLE` | 按当前配置启用 queue |
| 1 | `GPGPU_QUEUE_CTRL_STOP` | 停止后续消费并取消 bottom half |
| 2 | `GPGPU_QUEUE_CTRL_RESET` | 清空 queue 状态，重新配置前使用 |

启用顺序是：写 context、base、size，确认配置合法，再写 `ENABLE`。启用后不能修改
context、base、size，否则设置 `BAD_CONFIG`。ring 的槽位计算为：

```text
slot = counter & (queue_size - 1)
used = tail - head
```

### 8.2 `QUEUE_STATUS` 位定义

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `QUEUE_STATUS_IDLE` | 当前没有正在消费的 descriptor |
| 1 | `QUEUE_STATUS_RUNNING` | bottom half 正在消费 descriptor |
| 2 | `QUEUE_STATUS_STOPPED` | queue 被 STOP 或错误路径停止 |
| 3 | `QUEUE_STATUS_ERROR` | queue 存在错误 |

### 8.3 `QUEUE_ERROR` 位定义

| 位 | 宏 | 含义 |
|---:|---|---|
| 0 | `BAD_CONFIG` | queue 配置、对齐或 context 非法 |
| 1 | `RING_OVERFLOW` | tail 覆盖了尚未消费的槽位 |
| 2 | `BAD_DESC` | descriptor 版本、大小、reserved 或 payload 非法 |
| 3 | `BAD_SEQNO` | seqno 为 0、重复或倒退 |
| 4 | `DMA` | guest RAM DMA 失败 |
| 5 | `VRAM` | VRAM 范围非法 |
| 6 | `KERNEL` | kernel 执行失败 |
| 7 | `UNSUPPORTED` | opcode 或地址空间组合不支持 |
| 8 | `TIMEOUT` | kernel 超出执行预算 |

错误位是 sticky 的，使用 W1C 清除；但 queue 进入 error/stopped 后，仍然必须
`QUEUE_CTRL.RESET`，不能只清 `QUEUE_ERROR` 就继续提交。

### 8.4 command descriptor 类型

ring 中每个 descriptor 固定 64 字节：

| opcode | 名称 | 功能 |
|---:|---|---|
| 0 | `NOP` | 不做数据操作，直接完成 |
| 1 | `COMPUTE` | 执行 VRAM 中的 RV32 kernel |
| 2 | `DMA` | SYSTEM/VRAM 之间搬运 |
| 3 | `FENCE` | 标记一组命令的完成边界 |
| 4 | `VM_BIND` | 当前未实现，返回 unsupported |

以下偏移从整条 64 字节 descriptor 的第一个字节算起。

| 字节偏移 | 字段 | 说明 |
|---:|---|---|
| `0x00` | `version` | 当前必须为 1 |
| `0x02` | `opcode` | 上表中的命令类型 |
| `0x03` | `flags` | 当前必须为 0 |
| `0x04` | `size` | 当前必须为 64 |
| `0x06` | `reserved0` | 必须为 0 |
| `0x08` | `context_id` | 当前必须为 0 |
| `0x0c` | `reserved1` | 必须为 0 |
| `0x10` | `seqno` | 严格递增的完成序号 |
| `0x18` | `payload` | 40 字节命令专用数据 |

#### 怎么从头文件对照 payload 表

阶段 2 的 `gpgpu_hw.h` 和下表都用十六进制标记 payload 字段起点。
换算到整条描述符时，在 payload 偏移上加 `0x18`（24 字节的通用头部）。
[阶段 2 硬件头文件](../../gpgpu-kmd/gpgpu_hw.h)

| 头文件中的宏 | 从 `payload[0]` 算 | 从描述符开头算 | 放在这里的值 |
| --- | --- | --- | --- |
| `GPGPU_COMPUTE_KERNEL_ADDR` | `0x00` | `0x18` 到 `0x1f` | kernel 代码的 64 位 VRAM 偏移 |
| `GPGPU_COMPUTE_GRID_X` | `0x10` | `0x28` 到 `0x29` | `grid.x`，16 位 |
| `GPGPU_COMPUTE_BLOCK_Z` | `0x1a` | `0x32` 到 `0x33` | `block.z`，16 位 |
| `GPGPU_DMA_PAYLOAD_SRC_SPACE` | `0x14` | `0x2c` | 源地址所属的空间编号，8 位 |

比如 `GPGPU_COMPUTE_KERNEL_ADDR = 0x00` 是写入位置。驱动从 `payload[0]`
开始写入 8 字节，里面可以存 kernel 在显存中的偏移 `0x2000`。GPU 先看
`opcode`，再按 COMPUTE 或 DMA 的格式解释这 40 字节。 [COMPUTE 字段表](../02-接口协议/01-gpgpu-abi-v1.md#compute-payload) · [DMA 字段表](../02-接口协议/01-gpgpu-abi-v1.md#dma-payload)

`shared_mem_size` 从 `payload[28]`（`0x1c`）开始，占 4 字节。QEMU ABI
为它留了位置并要求该值为 0。阶段 2 驱动构造命令时先清零整条描述符，
随后保留这 4 字节的零值，所以驱动头文件里没有这个字段的偏移宏。

## 9. BAR0 SIMT 上下文寄存器

这些寄存器用于观察或设置当前模拟线程的 CUDA 风格上下文，地址属于 BAR0。
它们主要服务于阶段 0 的 SIMT 测试和内核解释器。

| 偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x1000` | `THREAD_ID_X` | RW | 当前线程在线程块中的 X 索引 |
| `0x1004` | `THREAD_ID_Y` | RW | 当前线程在线程块中的 Y 索引 |
| `0x1008` | `THREAD_ID_Z` | RW | 当前线程在线程块中的 Z 索引 |
| `0x1010` | `BLOCK_ID_X` | RW | 当前线程块在 grid 中的 X 索引 |
| `0x1014` | `BLOCK_ID_Y` | RW | 当前线程块在 grid 中的 Y 索引 |
| `0x1018` | `BLOCK_ID_Z` | RW | 当前线程块在 grid 中的 Z 索引 |
| `0x1020` | `WARP_ID` | RW | 当前 warp 编号 |
| `0x1024` | `LANE_ID` | RW | 当前线程在 warp 中的 lane 编号 |
| `0x2000` | `BARRIER` | WO | 写任意值，记录一次线程到达屏障 |
| `0x2004` | `THREAD_MASK` | RW | 32 位活跃线程掩码 |

`THREAD_MASK` 每一位代表一个 lane 是否活跃。当前 `BARRIER` 只记录到达次数，
还不是完整的硬件 barrier 实现。

## 10. BAR2 VRAM 地址空间

BAR2 不是寄存器组，而是 QEMU 分配的 VRAM 字节数组窗口：

```text
BAR2 + 0x00000000  -> VRAM offset 0
BAR2 + 0x00000004  -> VRAM offset 4
BAR2 + 0x03ffffff  -> 默认 64 MiB VRAM 的最后一个字节
```

支持 1、2、4、8 字节读写，使用 little-endian。越界访问不会修改 VRAM，会设置
`ERROR_STATUS.VRAM_FAULT` 并产生错误中断。

BAR2 是 IO-backed 的模拟窗口，不应把它当成普通 cacheable RAM。少量寄存器式
验证可以用 `devmem`，大块数据搬运应使用 DMA descriptor。

## 11. BAR4 doorbell

| BAR 内偏移 | 名称 | 访问 | 功能 |
|---:|---|---|---|
| `0x0000` | `DOORBELL_QUEUE0` | 32 位写 | 发布 queue 0 的新 tail |

当前只有 queue 0，因此合法访问是 `BAR4 + 0x0000` 的 32 位写。写入 doorbell 后：

1. QEMU 检查 queue 是否 enable；
2. 检查 `tail - head` 是否超过 ring 容量；
3. 保存新的 tail；
4. 调度 bottom half；
5. bottom half 从 guest RAM 读取并消费 descriptor。

doorbell 不应该在 descriptor 尚未写完时提前写入。KMD 的提交顺序是：写 descriptor，
执行内存写屏障，最后写 doorbell。

## 12. 复位和错误行为

### 12.1 全局软复位

向 `BAR0 + 0x0100` 写入 `GPGPU_CTRL_RESET` 会触发设备复位。当前实现会清理：

- `GLOBAL_CTRL`、错误状态和中断状态；
- legacy kernel、DMA、SIMT 上下文；
- command queue 的配置、head、tail、seqno、timeout 和错误；
- QEMU 模拟 VRAM 内容；
- builtin backend 的执行状态。

### 12.2 queue reset

向 `BAR0 + 0x0518` 写入 `GPGPU_QUEUE_CTRL_RESET` 只重置 queue。适合 queue 配置
错误、ring overflow 或 kernel timeout 后的恢复流程：停止提交，reset，重新写 base/size，
重新 enable。

### 12.3 未知寄存器

读取未知 BAR0 偏移时，QEMU 返回 0 并记录 `LOG_GUEST_ERROR`；写入未知偏移时不修改
已定义状态，同样记录 guest error。不要把未定义偏移当作可扩展寄存器使用。

## 13. 使用 devmem 手工验证

首先在 guest 中确认 BAR 基地址：

```sh
# 查看 BAR0、BAR2、BAR4 的 guest 物理地址。
lspci -vv -s 00:04.0

# 假设本次输出为 BAR0=0xfea00000、BAR2=0xf8000000、BAR4=0xfeb90000。
```

下面命令假设基地址正好是上述值；如果你的 `lspci` 输出不同，要替换地址。

```sh
# 读取设备魔数，预期是 0x47505055，也就是 ASCII 的 GPPU。
devmem 0xfea00000 32

# 读取设备版本，预期是 0x00010000。
devmem 0xfea00004 32

# 读取 VRAM 容量低 32 位，默认 64 MiB 时预期是 0x04000000。
devmem 0xfea0000c 32

# 读取 ABI version，预期是 0x00010000。
devmem 0xfea00014 32

# 读取 queue 数量，预期是 1。
devmem 0xfea00018 32

# 读取 descriptor 大小，预期是 64。
devmem 0xfea0001c 32

# 读取全局状态，刚启动且未报错时通常包含 READY=bit0。
devmem 0xfea00104 32

# 读取 queue head、tail 和 completed seqno。
devmem 0xfea00510 32
devmem 0xfea00514 32
devmem 0xfea00520 32

# 向 BAR2 offset 0 写入 32 位测试值。
devmem 0xf8000000 32 0x12345678

# 读回 BAR2 offset 0；按当前 little-endian 访问应读到 0x12345678。
devmem 0xf8000000 32
```

不要用 `devmem` 手工写 `QUEUE_BASE_LO/HI` 后就随意敲 doorbell。queue base 必须是
guest RAM 中真实可 DMA 的地址，并且 descriptor 必须符合 ABI；否则设备会设置
`BAD_CONFIG`、`BAD_DESC` 或 `DMA` 错误。queue 的完整验证应优先使用 KMD 自检和测试程序。

## 相关源码

- [QEMU GPGPU 设备头文件](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.h)
- [QEMU GPGPU 设备实现](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c)
- [QEMU 共享 ABI 头文件](../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_abi.h)
- [GPGPU ABI v1 文档](../02-接口协议/01-gpgpu-abi-v1.md)
- [Linux 与 PCIe 调试指令入门](../05-项目总结文档/02-Linux与PCIe调试指令入门.md)


4B-5/6未新增硬件寄存器：复用VRAM GPU PTE、fault queue、INSTALL_ROOT/RESUME与维护DMA。新增的是Linux驱动capability bit10与SUBMIT flag bit3，不能与设备CAPS bit10（维护通道）混淆。看[4B-5/6记录](../03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)理解CPU VA、PRIVATE元数据PFN和VRAM offset；lspci本身不能证明PRIVATE算子执行。

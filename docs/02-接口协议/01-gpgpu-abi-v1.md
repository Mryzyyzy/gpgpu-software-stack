# GPGPU 设备 ABI v1

[返回分类索引](README.md) · [返回文档总目录](../README.md)

最后更新：2026-09-21

本文件描述已经实现的阶段 1A 提交 ABI。硬件可见常量定义在：

```text
qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_abi.h
```

阶段 0 的 legacy `DISPATCH` 寄存器仍然存在，只为 camp 的 17 项测试兼容。新的软件栈应使用本文件规定的 command ring。

## 1. 版本、能力和字节序

驱动先读取 BAR0：

| 偏移 | 名称 | 当前值 / 语义 |
|---:|---|---|
| `0x0000` | `DEV_ID` | `0x47505055`，即 `GPPU` |
| `0x0004` | `DEV_VERSION` | `0x00010000` |
| `0x0008` | `DEV_CAPS` | `LEGACY_DISPATCH`、`COMMAND_RING`、`PCI_DMA`、`MSIX`、`RV32M`、`RV32F_V1` |
| `0x0014` | `ABI_VERSION` | `0x00010000`，major 1、minor 0 |
| `0x0018` | `QUEUE_COUNT` | `1`，仅 queue 0 |
| `0x001c` | `DESC_SIZE` | `64` 字节 |

当前 capability bit 0、1、2、3、4、5 为 1。`MSIX` 表示设备已具备 4 个 MSI-X
vector，且完成/错误路径会调用 QEMU 的 `msix_notify()`。`RV32M` 当前只承诺
`mul`；`RV32F_V1` 当前承诺 `flw/fsw`、`fadd.s`、`fmul.s`、`fmadd.s`、
`feq.s/flt.s/fle.s`、`fcvt.s.w/fcvt.w.s` 和 `fmv.w.x`。这些关键浮点运算均通过
QEMU SoftFloat 执行，结果和异常标志不依赖宿主机的 C `float` 行为。`GPUVM` 和
`FAULT_REPLAY` 仍保持为 0，表示尚未实现。

- 所有 MMIO 寄存器是 little-endian 32 位访问。
- descriptor 的 `le16`、`le32`、`le64` 字段按 little-endian 存在 guest RAM。
- 设备端用 `leXX_to_cpu()` 或 `ld*_le_p()` 解码；guest DMA address 绝不是 host 指针。
- 所有 `reserved` 字段和保留 payload 字节必须为 0，否则设备停止 queue 并设置 `QUEUE_ERR_BAD_DESC`。
- major 版本不同的驱动不得提交 descriptor；minor 版本增加时，只能使用自己已知且 capability 报告支持的功能。

## 2. queue 0 配置

| 偏移 | 名称 | 属性 | 作用 |
|---:|---|---|---|
| `0x0500` | `QUEUE_CONTEXT_ID` | RW | v1 只能写 0 |
| `0x0504/0x0508` | `QUEUE_BASE_LO/HI` | RW | ring 的 guest DMA 地址 |
| `0x050c` | `QUEUE_SIZE` | RW | descriptor 数量 |
| `0x0510` | `QUEUE_HEAD` | RO | 设备已消费的单调计数 |
| `0x0514` | `QUEUE_TAIL` | RO | 最近接受的 producer tail |
| `0x0518` | `QUEUE_CTRL` | RW | enable、stop、reset |
| `0x051c` | `QUEUE_STATUS` | RO | idle、running、stopped、error |
| `0x0520/0x0524` | `COMPLETED_SEQ_LO/HI` | RO | 最近成功完成的 seqno |
| `0x0528` | `QUEUE_ERROR` | R/W1C | sticky 错误位 |
| `0x052c` | `QUEUE_TIMEOUT` | RW | 每个线程束的默认最大解释器执行轮数；0 表示默认 10000 |

配置顺序：

```text
1. 写 QUEUE_CONTEXT_ID = 0。
2. 写 QUEUE_BASE_LO/HI；base 必须 64 字节对齐。
3. 写 QUEUE_SIZE；它必须是 2 的幂，范围为 2 到 1024。
4. 写 QUEUE_CTRL.ENABLE。
5. 在 guest RAM 填好 descriptor 后，向 BAR4 写新的 tail。
```

queue enable 后不能修改 context、base、size。重新配置前写 `QUEUE_CTRL.RESET`，它会清空 queue 的配置、head、tail、seqno 和错误状态。

`head`、`tail` 是 32 位单调计数，槽位计算为：

```text
slot = counter & (queue_size - 1)
```

当 `tail - head > queue_size` 时，设备认为 producer 覆盖了未消费的槽位，设置 `QUEUE_ERR_RING_OVERFLOW` 并停止 queue。

## 3. BAR4 doorbell

queue `N` 的 doorbell 位于 `BAR4 + N * 4`，驱动执行 32 位写，写入新的 producer tail。阶段 1A 只有 queue 0，唯一合法 doorbell 是 `BAR4 + 0x0000`。

doorbell 回调不会直接运行 kernel 或 DMA；它只校验并保存 tail，然后调度 QEMU bottom half。descriptor 在异步 worker 中经 `pci_dma_read()` 从 guest RAM 读取。

## 4. 64 字节 descriptor

| 字节偏移 | 字段 | 类型 | 约束 |
|---:|---|---|---|
| `0x00` | `version` | `le16` | v1 必须为 `1` |
| `0x02` | `opcode` | `u8` | 见下表 |
| `0x03` | `flags` | `u8` | 1A 必须为 0 |
| `0x04` | `size` | `le16` | 必须为 `64` |
| `0x06` | `reserved0` | `le16` | 必须为 0 |
| `0x08` | `context_id` | `le32` | v1 必须为 0 |
| `0x0c` | `reserved1` | `le32` | 必须为 0 |
| `0x10` | `seqno` | `le64` | 从 1 开始严格递增 |
| `0x18` | `payload` | 40 字节 | 按 opcode 解释 |

| 值 | opcode | 阶段 1A 行为 |
|---:|---|---|
| 0 | `NOP` | 无数据操作，直接完成 |
| 1 | `COMPUTE` | 调用当前内置 RV32 解释器 |
| 2 | `DMA` | 在 SYSTEM、VRAM 地址空间间搬运 |
| 3 | `FENCE` | 单 queue 已顺序执行，直接完成 |
| 4 | `VM_BIND` | 未实现，返回 unsupported |

`NOP` 和 `FENCE` 的整个 payload 必须为 0。

### COMPUTE payload

| payload 偏移 | 字段 | 类型 | 1A 语义 |
|---:|---|---|---|
| `0x00` | `kernel_addr` | `le64` | VRAM offset |
| `0x08` | `kernel_args` | `le64` | VRAM offset |
| `0x10-0x1a` | `grid[3]`、`block[3]` | 六个 `le16` | 每一维非 0 |
| `0x1c` | `shared_mem_size` | `le32` | 必须为 0 |
| `0x20` | `args_size` | `le32` | 非 0 时参数区必须在 VRAM 内 |
| `0x24` | `max_cycles` | `le32` | 非 0 时覆盖 `QUEUE_TIMEOUT`；两者均为 0 时使用默认 10000 |

### DMA payload

| payload 偏移 | 字段 | 类型 | 语义 |
|---:|---|---|---|
| `0x00` | `src_addr` | `le64` | SYSTEM DMA address 或 VRAM offset |
| `0x08` | `dst_addr` | `le64` | SYSTEM DMA address 或 VRAM offset |
| `0x10` | `length` | `le32` | 必须大于 0 |
| `0x14` | `src_space` | `u8` | `SYSTEM=0` 或 `VRAM=1` |
| `0x15` | `dst_space` | `u8` | `SYSTEM=0` 或 `VRAM=1` |
| `0x16-0x27` | `reserved` | 18 字节 | 必须为 0 |

已实现的 DMA 组合：

| 源 | 目标 | 设备端实现 |
|---|---|---|
| SYSTEM | VRAM | `pci_dma_read()` 后复制进 VRAM |
| VRAM | SYSTEM | 复制到临时缓冲区后 `pci_dma_write()` |
| VRAM | VRAM | `memmove()`，允许重叠 |

SYSTEM 到 SYSTEM 返回 unsupported。DMA 按最多 4096 字节分块，不为单个 descriptor 分配不受控的大缓冲区。

## 5. 完成、错误和边界

成功完成一个 descriptor 的顺序是：执行命令，`head` 加 1，再把 `completed_seqno` 更新为该 descriptor 的 seqno。驱动在 1A 以 `completed_seqno >= wanted_seqno` 判断完成；FENCE 不需要额外等待，因为 queue 只有一个且严格顺序执行。

3C 补充：FENCE 更新 completed_seqno 后触发 DMA_DONE 终态通知。研究线 ABI1.1 若上报 CAP_BATCH_IRQ(bit9)，数据命令可设置 QUIET(bit0) 抑制成功 IRQ，由最后一条 FENCE 通知；未协商能力的默认 ABI1.0 仍只接受 flags=0，保持每条 DMA 通知。错误 IRQ 不被 QUIET 抑制，详见 [设备 ABI v2](04-gpgpu-device-abi-v2.md)。

`QUEUE_ERROR` 的主要位：

| 错误 | 原因 |
|---|---|
| `BAD_CONFIG` | 未配置、对齐错误、非法 context、enable 后改配置 |
| `RING_OVERFLOW` | tail 越过未消费槽位 |
| `BAD_DESC` | version、size、reserved、flag、payload、维度非法 |
| `BAD_SEQNO` | seqno 为 0、重复或倒退 |
| `DMA` / `VRAM` / `KERNEL` | 对应数据搬运、显存访问、解释器执行失败 |
| `TIMEOUT` | 单个线程束超过 `max_cycles` 或 `QUEUE_TIMEOUT` 规定的执行预算 |
| `UNSUPPORTED` | VM_BIND、SYSTEM->SYSTEM 或未知 opcode |

`QUEUE_ERROR` 虽然可 W1C 清位，但 queue 进入 error/stopped 后必须 `QUEUE_CTRL.RESET`，不能只清错误位继续提交。

### IRQ 与 MSI-X

设备有两层中断状态，不能混为一谈：

- `IRQ_STATUS` 是设备自身的 sticky pending 位。COMPUTE、DMA、错误分别置
  `KERNEL_DONE`、`DMA_DONE`、`ERROR`；向 `IRQ_ACK` 写 1 只清对应设备位。
- `IRQ_ENABLE` 是设备侧 mask。被屏蔽的事件仍更新 `IRQ_STATUS` 和
  `completed_seqno`，但不调用 `msix_notify()`；稍后解除屏蔽时，设备会对已
  pending 的新开启位补发一次 MSI-X。
- MSI-X vector 0、1、2 分别对应 COMPUTE、DMA、错误，vector 3 为未来 page
  fault 预留。若 PCIe MSI-X 表项本身被 mask，QEMU MSI-X 子系统将相应 PBA
  pending 位设为 1；`IRQ_ACK` 不会清 PBA，因为它属于 PCIe 中断投递状态。
- 驱动不可只依赖中断：任何时候都可轮询 `completed_seqno >= wanted_seqno`
  判断成功完成，或轮询 `QUEUE_STATUS.ERROR` 判断失败。

`QUEUE_CTRL.STOP` 会停止后续消费，`QUEUE_CTRL.RESET` 会取消已调度的底半部，
并清空 queue 配置、head/tail、seqno、timeout 与错误状态。错误队列即便将
`QUEUE_ERROR` 写 1 清除，也必须 reset 后重新配置才能继续提交。

## 6. kernel args ABI v1

阶段 1B 的 COMPUTE 命令支持一个固定的参数块，而不是让每个 kernel 临时发明
寄存器传参规则：

| 字段 | 规则 |
|---|---|
| `COMPUTE.kernel_args` | 参数块在 VRAM 中的 byte offset，必须 8 字节对齐 |
| `COMPUTE.args_size` | `0` 或 `64`；为 `0` 时 `kernel_args` 也必须为 0 |
| 参数块格式 | 固定 8 个 little-endian `u64` 槽位，总长 64 字节 |
| lane 寄存器 | 启动时把 `kernel_args` 的 VRAM offset 写入每个 lane 的 `x10/a0` |
| 地址语义 | 当前参数中的数据地址都是 VRAM offset，不是 CPU VA、DMA address 或 host pointer |

参数块在公开头文件中由 `GPGPU_KERNEL_ARGS_V1_SLOTS`、
`GPGPU_KERNEL_ARGS_V1_SIZE` 和 `GPGPU_KERNEL_ARGS_V1_OFFSET(n)` 定义。当前 VRAM
小于 4 GiB，阶段 1B kernel 用 `lw` 读取地址或标量的低 32 位；驱动应把地址和
标量的高 32 位写为 0，为未来 64 位 GPUVA ABI 保留位置。

算子使用的槽位约定如下。它们是 builtin RV32 教学 kernel 的稳定示例，不妨碍
后续 UMD 为新 kernel 定义自己的槽位解释，但不会改变参数块总大小和 `a0` 入口。

| kernel | `arg[0]` | `arg[1]` | `arg[2]` | 后续槽位 |
|---|---|---|---|---|
| vector add | A 的 VRAM offset | B 的 VRAM offset | C 的 VRAM offset | `arg[3]=n`，`arg[4]=block_threads` |
| ReLU | input 的 VRAM offset | output 的 VRAM offset | `n` | `arg[3]=block_threads` |
| 8x8 GEMM | A 的 VRAM offset | B 的 VRAM offset | C 的 VRAM offset | `arg[3]=M`，`arg[4]=N`，`arg[5]=K` |

例如 vector add 的 guest 侧参数块填充顺序是：先在 BAR2/VRAM 写入 A、B、C
数据和这个 64 字节参数块，再提交带 `args_size=64` 的 COMPUTE descriptor。设备
在执行前验证参数块范围；格式或对齐错误会使 queue 进入 `BAD_DESC` 错误状态。

## 7. 驱动提交顺序

```c
/* ring 指针是 DMA address，不是 CPU 虚拟地址。 */
ring[tail & (queue_size - 1)] = descriptor;

/* 先让 descriptor 对设备可见。 */
dma_wmb();

/* 再以 32 位 MMIO 写通知新的 tail。 */
writel(++tail, doorbell_bar + queue_id * 4);

/* 阶段 1A 用 completed_seqno 轮询完成状态。 */
while (read_completed_seqno() < wanted_seqno) {
    cpu_relax();
}
```

验证命令：

```sh
# 进入 QEMU camp 工程并构建。
cd /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy
make -f Makefile.camp build

# 运行项目自有的阶段 1A/1B 测试。
make -f Makefile.camp test-gpgpu-stage1

# 回归 camp 官方 17 项测试。
make -f Makefile.camp test-gpgpu
```

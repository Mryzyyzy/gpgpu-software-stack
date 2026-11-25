# GPGPU 设备 ABI v1

[返回分类索引](README.md) · [返回文档总目录](../README.md)

最后更新于 2026-11-23

本文覆盖阶段 1 的设备 ABI v1 和阶段 2 KMD 的提交路径。驱动通过 BAR0 配置
Guest RAM 中的 ring，通过 BAR4 发布新命令。设备端定义在 QEMU 的
`hw/gpgpu/gpgpu_abi.h`。 [驱动头文件](../../gpgpu-kmd/gpgpu_hw.h) · [寄存器手册](../01-学习指南/04-GPGPU寄存器手册.md)

- [Queue 0 寄存器布局图](#queue-0-寄存器布局图)
- [Ring 布局图](#ring-布局图)
- [64 字节描述符布局图](#64-字节描述符布局图)
- [COMPUTE 字段](#compute-payload) · [DMA 字段](#dma-payload)

## 1. 版本、能力和字节序

驱动从 BAR0 读取设备标识、版本和能力。下表为默认 ABI 1.0 配置。

| 偏移 | 名称 | 当前值 / 语义 |
|---:|---|---|
| `0x0000` | `DEV_ID` | `0x47505055`，即 `GPPU` |
| `0x0004` | `DEV_VERSION` | `0x00010000` |
| `0x0008` | `DEV_CAPS` | `LEGACY_DISPATCH`、`COMMAND_RING`、`PCI_DMA`、`MSIX`、`RV32M`、`RV32F_V1` |
| `0x0014` | `ABI_VERSION` | `0x00010000`，major 1、minor 0 |
| `0x0018` | `QUEUE_COUNT` | `1`，仅 queue 0 |
| `0x001c` | `DESC_SIZE` | `64` 字节 |

默认能力位为 `0x3f`。`RV32M` 支持 `mul`。`RV32F_V1` 支持
`flw/fsw`、`fadd.s`、`fmul.s`、`fmadd.s`、`feq.s/flt.s/fle.s`、
`fcvt.s.w/fcvt.w.s` 和 `fmv.w.x`，关键浮点运算使用 SoftFloat。
GPUVM 和缺页重放由后续 ABI 能力位标识。 [GPUVM ABI](04-gpgpu-device-abi-v2.md) · [缺页重放 ABI](05-gpgpu-abi-v1.2.md)

- BAR0 寄存器和 BAR4 门铃使用小端序 32 位访问。Guest RAM 中描述符的多字节字段也用小端序。
- 保留字段和保留字节写 0，设备据此校验描述符。
- 驱动校验主版本，并按能力位选择支持的功能。

## 2. queue 0 配置

**ABI v1 只提供一个命令队列 queue 0，由 Guest RAM 中的一条 ring 承载。**
ring 的槽位存放描述符。BAR0 中的 `QUEUE_BASE_LO/HI` 记录这条 ring 在设备视角下
的 DMA 基址，`QUEUE_SIZE` 记录它的总槽位数，`HEAD` 和 `TAIL` 记录消费位置与发布边界。

### Queue 0 寄存器布局图

每行是一个 32 位寄存器，占 4 字节。最右列的偏移从 **BAR0 基址**算起。

<table>
<thead>
<tr><th>31:24</th><th>23:16</th><th>15:8</th><th>7:0</th><th>访问</th><th>用途</th><th>BAR0 偏移</th></tr>
</thead>
<tbody>
<tr><td colspan="4"><code>QUEUE_CONTEXT_ID</code></td><td>RW</td><td>v1 写 0</td><td><code>0x0500</code></td></tr>
<tr><td colspan="4"><code>QUEUE_BASE_LO</code></td><td>RW</td><td>ring DMA 基址低 32 位</td><td><code>0x0504</code></td></tr>
<tr><td colspan="4"><code>QUEUE_BASE_HI</code></td><td>RW</td><td>ring DMA 基址高 32 位</td><td><code>0x0508</code></td></tr>
<tr><td colspan="4"><code>QUEUE_SIZE</code></td><td>RW</td><td>ring 总槽位数</td><td><code>0x050c</code></td></tr>
<tr><td colspan="4"><code>QUEUE_HEAD</code></td><td>RO</td><td>下一条待消费的逻辑位置</td><td><code>0x0510</code></td></tr>
<tr><td colspan="4"><code>QUEUE_TAIL</code></td><td>RO</td><td>BAR4 门铃最近发布的边界</td><td><code>0x0514</code></td></tr>
<tr><td colspan="4"><code>QUEUE_CTRL</code></td><td>RW</td><td>启用、停止、复位</td><td><code>0x0518</code></td></tr>
<tr><td colspan="4"><code>QUEUE_STATUS</code></td><td>RO</td><td>空闲、运行、停止、错误</td><td><code>0x051c</code></td></tr>
<tr><td colspan="4"><code>COMPLETED_SEQ_LO</code></td><td>RO</td><td>最近成功完成的序号低 32 位</td><td><code>0x0520</code></td></tr>
<tr><td colspan="4"><code>COMPLETED_SEQ_HI</code></td><td>RO</td><td>最近成功完成的序号高 32 位</td><td><code>0x0524</code></td></tr>
<tr><td colspan="4"><code>QUEUE_ERROR</code></td><td>R/W1C</td><td>读错误位，写 1 清除对应位</td><td><code>0x0528</code></td></tr>
<tr><td colspan="4"><code>QUEUE_TIMEOUT</code></td><td>RW</td><td>每个线程束的默认执行预算。0 表示使用 10000</td><td><code>0x052c</code></td></tr>
</tbody>
</table>

建队时先写 context、base、size，再写 `QUEUE_CTRL.ENABLE`。base 须 64 字节对齐，
size 须为 2 到 1024 范围内的 2 的幂。重新配置之前先 reset。 [驱动建队代码](../../gpgpu-kmd/gpgpu_queue.c#L57)

### Ring 布局图

下面用 **4 个槽位**演示回绕，阶段 2 KMD 实际配置 **256 个槽位（16 KiB）**。
每格是一条 64 字节描述符。偏移从 `QUEUE_BASE` 算起。

<table>
<thead>
<tr><th>Guest RAM 中的 ring</th><th>槽 0</th><th>槽 1</th><th>槽 2</th><th>槽 3</th></tr>
</thead>
<tbody>
<tr><th>字节范围</th><td><code>0x00–0x3f</code></td><td><code>0x40–0x7f</code></td><td><code>0x80–0xbf</code></td><td><code>0xc0–0xff</code></td></tr>
<tr><th>当前内容</th><td>FENCE<br>逻辑位置 4</td><td colspan="2">可复用的槽位</td><td>DMA<br>逻辑位置 3</td></tr>
<tr><th>计数器落点</th><td></td><td><code>TAIL=5</code><br>发布边界</td><td></td><td><code>HEAD=3</code><br>下一条待取</td></tr>
</tbody>
</table>

这里 `TAIL - HEAD = 2`，GPU 先读槽 3，再绕回槽 0。HEAD 和 TAIL 是会自然回绕的
32 位计数器，按 `u32` 做差得到已发布、尚未消费完的条数。用
`counter & (QUEUE_SIZE - 1)` 求槽号，乘以 `0x40` 得到 ring 内字节偏移。
差值超过总槽位数时，设备报 `RING_OVERFLOW` 并停止队列。

## 3. BAR4 doorbell

驱动用 CPU 指针 `ring->cpu` 填好所有描述符，再执行 `dma_wmb()`，最后向
`BAR4 + 0x0000` 发一次 32 位写，值是新 tail。QEMU 校验并记录 tail，
再调度 bottom half，用设备视角的 DMA 地址从 Guest RAM 取命令。 [驱动发布代码](../../gpgpu-kmd/gpgpu_queue.c#L448)

## 4. 64 字节 descriptor

### 64 字节描述符布局图

每行 4 字节，右侧偏移从该描述符的起点算。高位字节在左，低位字节在右。

<table>
<thead>
<tr><th>31:24</th><th>23:16</th><th>15:8</th><th>7:0</th><th>偏移</th></tr>
</thead>
<tbody>
<tr><td><code>flags</code></td><td><code>opcode</code></td><td colspan="2"><code>version</code></td><td><code>0x00</code></td></tr>
<tr><td colspan="2"><code>reserved0</code></td><td colspan="2"><code>size</code></td><td><code>0x04</code></td></tr>
<tr><td colspan="4"><code>context_id</code></td><td><code>0x08</code></td></tr>
<tr><td colspan="4"><code>reserved1</code></td><td><code>0x0c</code></td></tr>
<tr><td colspan="4"><code>seqno</code> 低 32 位</td><td><code>0x10</code></td></tr>
<tr><td colspan="4"><code>seqno</code> 高 32 位</td><td><code>0x14</code></td></tr>
<tr><td colspan="4" rowspan="10"><code>payload[40]</code><br>按 <code>opcode</code> 解释</td><td><code>0x18</code></td></tr>
<tr><td><code>0x1c</code></td></tr>
<tr><td><code>0x20</code></td></tr>
<tr><td><code>0x24</code></td></tr>
<tr><td><code>0x28</code></td></tr>
<tr><td><code>0x2c</code></td></tr>
<tr><td><code>0x30</code></td></tr>
<tr><td><code>0x34</code></td></tr>
<tr><td><code>0x38</code></td></tr>
<tr><td><code>0x3c</code></td></tr>
</tbody>
</table>

默认 v1 填 `version=1`、`size=64`、`context_id=0`、`flags=0`，保留字段填 0。
阶段 2 驱动把 `seqno` 从 1 开始逐条递增，用它追踪完成进度。

| 值 | opcode | v1 行为 |
|---:|---|---|
| 0 | `NOP` | 无数据操作，直接完成 |
| 1 | `COMPUTE` | 执行 RV32 kernel |
| 2 | `DMA` | 在 SYSTEM 与 VRAM 之间，或在 VRAM 内搬运 |
| 3 | `FENCE` | 按队列顺序建立完成点 |
| 4 | `VM_BIND` | v1 返回 `UNSUPPORTED` |

`NOP` 和 `FENCE` 的整个 payload 必须为 0。

下表的 **payload 起点**对应头文件里的偏移宏。加上 `0x18` 就是它在整条
描述符内的起点。字节范围包含首尾两个字节。

### COMPUTE payload

| payload 起点 | 描述符内字节范围 | 字段 | 类型 | ABI v1 语义 |
| --- | --- | --- | --- | --- |
| `0x00`（0） | `0x18–0x1f` | `kernel_addr` | `le64` | kernel 代码在 VRAM 内的字节偏移 |
| `0x08`（8） | `0x20–0x27` | `kernel_args` | `le64` | 参数块在 VRAM 内的字节偏移 |
| `0x10`（16） | `0x28–0x29` | `grid.x` | `le16` | X 方向的线程块数，非 0 |
| `0x12`（18） | `0x2a–0x2b` | `grid.y` | `le16` | Y 方向的线程块数，非 0 |
| `0x14`（20） | `0x2c–0x2d` | `grid.z` | `le16` | Z 方向的线程块数，非 0 |
| `0x16`（22） | `0x2e–0x2f` | `block.x` | `le16` | 块内 X 方向的线程数，非 0 |
| `0x18`（24） | `0x30–0x31` | `block.y` | `le16` | 块内 Y 方向的线程数，非 0 |
| `0x1a`（26） | `0x32–0x33` | `block.z` | `le16` | 块内 Z 方向的线程数，非 0 |
| `0x1c`（28） | `0x34–0x37` | `shared_mem_size` | `le32` | 必须为 0，阶段 2 构造描述符时保留清零值 |
| `0x20`（32） | `0x38–0x3b` | `args_size` | `le32` | `0` 表示无参数，此时 `kernel_args` 也为 0。若为 `64`，参数块须 8 字节对齐且完整落在 VRAM 内 |
| `0x24`（36） | `0x3c–0x3f` | `max_cycles` | `le32` | 非 0 时覆盖 `QUEUE_TIMEOUT`。两者均为 0 时使用默认值 10000 |

### DMA payload

| payload 起点 | 描述符内字节范围 | 字段 | 类型 | 语义 |
| --- | --- | --- | --- | --- |
| `0x00`（0） | `0x18–0x1f` | `src_addr` | `le64` | SYSTEM 的 DMA 地址或 VRAM 内字节偏移 |
| `0x08`（8） | `0x20–0x27` | `dst_addr` | `le64` | SYSTEM 的 DMA 地址或 VRAM 内字节偏移 |
| `0x10`（16） | `0x28–0x2b` | `length` | `le32` | 搬运的字节数，须大于 0 |
| `0x14`（20） | `0x2c` | `src_space` | `u8` | `SYSTEM=0` 或 `VRAM=1` |
| `0x15`（21） | `0x2d` | `dst_space` | `u8` | `SYSTEM=0` 或 `VRAM=1` |
| `0x16`（22） | `0x2e–0x3f` | `reserved` | 18 字节 | 全部为 0 |

SYSTEM 与 VRAM 之间通过 `pci_dma_read/write()` 搬运，每块最多 4096 字节。
VRAM 内搬运用 `memmove()`，允许重叠。SYSTEM 到 SYSTEM 返回 `UNSUPPORTED`。

## 5. 完成、错误和边界

设备顺序执行命令，成功后推进 `HEAD`，把 `completed_seqno` 更新为该命令的序号。
驱动用 `completed_seqno >= wanted_seqno` 判断目标命令完成。阶段 2 的 DMA job 用
末尾 `FENCE` 的序号做完成点，FENCE 在更新完成序号后发出 `DMA_DONE`。

| `QUEUE_ERROR` 位 | 原因 |
| --- | --- |
| 0 `BAD_CONFIG` | 配置或对齐错误，或启用后改 context、base、size |
| 1 `RING_OVERFLOW` | `TAIL - HEAD` 超过槽位数 |
| 2 `BAD_DESC` | 描述符字段非法，包括 `seqno=0` |
| 3 `BAD_SEQNO` | 序号重复或倒退 |
| 4–6 `DMA` / `VRAM` / `KERNEL` | 分别对应搬运、显存访问、kernel 执行失败 |
| 7 `UNSUPPORTED` | 不支持的命令或地址空间组合 |
| 8 `TIMEOUT` | 线程束耗尽执行预算 |

`QUEUE_ERROR` 按 W1C 清位。错误恢复时，驱动用 `QUEUE_CTRL.RESET` 清空队列
配置、计数和错误，再重配。普通 `STOP` 停止后续消费并保留配置。

### IRQ 与 MSI-X

- `IRQ_STATUS` 锁存 COMPUTE、DMA/FENCE 和错误事件。驱动用 `IRQ_ACK` 清对应位。
- `IRQ_ENABLE` 控制设备侧投递。解除屏蔽时，设备对仍 pending 的新开启事件补发 MSI-X。驱动也可以轮询完成序号或 `QUEUE_STATUS.ERROR`。
- 设备有 4 个 MSI-X 向量。向量 0、1、2 分别对应 COMPUTE、DMA/FENCE、错误。ABI 1.0 预留向量 3。PCI MSI-X 表项屏蔽后的 pending 由 PCI 层 PBA 记录，设备 `IRQ_ACK` 只清 `IRQ_STATUS`。
- 后续 ABI 可通过 `CAP_BATCH_IRQ` 协商 `QUIET`，将数据命令的成功通知合并到终态 FENCE。错误仍通知。 [批量中断协议](04-gpgpu-device-abi-v2.md)

## 6. kernel args ABI v1

有参数时，参数块在 VRAM 内按 8 字节对齐，共 **8 个小端序 `u64` 槽位**。
启动时把其 VRAM 偏移放入每个 lane 的 `x10/a0`。参数块里的数据地址也用
VRAM 偏移。阶段 1B 教学 kernel 用 `lw` 取低 32 位，构造参数时将高 32 位写 0。
槽位由 `GPGPU_KERNEL_ARGS_V1_OFFSET(n)` 定位。

各 kernel 约定槽位含义。下面是阶段 1B 的示例。

| kernel | `arg[0]` | `arg[1]` | `arg[2]` | 后续槽位 |
|---|---|---|---|---|
| vector add | A 的 VRAM offset | B 的 VRAM offset | C 的 VRAM offset | `arg[3]=n`，`arg[4]=block_threads` |
| ReLU | input 的 VRAM offset | output 的 VRAM offset | `n` | `arg[3]=block_threads` |
| 8x8 GEMM | A 的 VRAM offset | B 的 VRAM offset | C 的 VRAM offset | `arg[3]=M`，`arg[4]=N`，`arg[5]=K` |

## 7. 验证

```sh
# 进入 QEMU camp 工程。以下两个测试目标会先构建。
cd /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy

# 运行项目自有的阶段 1A/1B 测试。
make -f Makefile.camp test-gpgpu-stage1

# 回归 camp 官方 17 项测试。
make -f Makefile.camp test-gpgpu
```

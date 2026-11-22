# 设备 ABI 1.2：精确暂停、fault queue 与维护 mailbox

[返回分类索引](README.md) · [返回文档总目录](../README.md)

更新日期：2026-11-13。数值正本：[公共设备头](../../include/hw/gpgpu_abi_v3.h)，与 QEMU `hw/gpgpu/gpgpu_abi_v3.h` 逐字节相同。

2026-11-14补充：4B-0增加可选单页维护DMA，数值正本为[gpgpu_abi_v4.h](../../include/hw/gpgpu_abi_v4.h)，设备版本仍为1.2。显式开启`experimental-maintenance=on`且已有gpuvm/replay时，新增MAINT bit10（合计caps0x7ff）及BAR0的0x0800–0x0828；未开启时仍保持本文原caps0x3ff。它独立于下文用于暂停任务控制的维护mailbox，执行同步H2D/D2H或诊断XOR32，不修改任务PC/token。寄存器、复制提交语义和驱动单页门禁见[4B-0报告](../03-实现与复审/阶段4-统一内存/06-阶段4B0真实迁移可行性报告.md)。

4B-3/4另增`experimental-access=on`，要求maintenance，新增设备cap bit11（全部显式扩展时0xfff），仍ABI1.2。数值正本[gpgpu_abi_v5.h](../../include/hw/gpgpu_abi_v5.h)，BAR0 0x0840–0x084c为实际VRAM访问位图的索引/原子取走/字数/单槽W1C；真实GPUVM访问包含TLB命中，H2D/D2H不置位。全局/engine reset均清采样状态；详见[4B-3/4记录](../03-实现与复审/阶段4-统一内存/08-阶段4B3-4B4实现记录.md)。

## 目录

- [1. 协商与本轮边界](#1-协商与本轮边界)
- [2. 新寄存器总表](#2-新寄存器总表)
- [3. fault 记录与消费](#3-fault-记录与消费)
- [4. 维护控制事务](#4-维护控制事务)
- [5. 精确执行与终态](#5-精确执行与终态)
- [6. 超时、复位与软件配合](#6-超时复位与软件配合)

## 1. 协商与本轮边界

显式指定 `-device gpgpu,experimental-gpuvm=on,experimental-replay=on` 才开放 ABI `0x00010002`、设备 caps `0x3ff`。单独开启 replay 会在 realize 阶段拒绝；默认 ABI1.0/caps0x3f 和仅 GPUVM 的 ABI1.1/caps0x37f 保留。

descriptor仍是v2、64字节，旧字段和opcode不变。设备bit7表示保存执行状态、报告缺页并接受恢复；Linux是否提供自动补页，要额外协商accel能力bit5，不能仅凭设备bit7推断驱动或迁移能力。

4A-2的QTest仍独立验证设备机制；4A-3主动userptr在ABI1.1/1.2均可使用。2026-11-13的4A-4已接通Linux FQ/vector3/HMM worker/换根/RESUME，当前正式入口为同步USERPTR_COPY的DEMAND flag。实现与边界见[4A-4记录](../03-实现与复审/阶段4-统一内存/03-阶段4A4缺页闭环实现记录.md)，不包含通用异步userptr kernel或device-private迁移。

## 2. 新寄存器总表

以下均为 **BAR0 内的字节偏移**，不是 CPU 物理地址，也不是 PCI 配置空间偏移。每次必须自然对齐读写 32 位，多字节数据小端。64 位寄存器的 LO/HI 是暂存字段，写提交寄存器才生效。

| 偏移 | 名称 | 权限 | 功能 |
| --- | --- | --- | --- |
| 0x0700 / 0x0704 | FQ_BASE_LO / HI | RW | coherent guest RAM 中 fault queue 的 DMA 地址 |
| 0x0708 | FQ_SIZE | RW | 记录数，2–64 的 2 次幂 |
| 0x070c | FQ_PRODUCER | RO | 设备已写完整的记录总数，u32 自然回绕 |
| 0x0710 | FQ_CONSUMER | RW | 驱动已消费记录数，不能越过 producer 或倒退 |
| 0x0714 | FQ_CTRL | RW | bit0 ENABLE；空闲时写 0 关闭并清计数/错误 |
| 0x0718 | FQ_STATUS | RO | bit0 ERROR：配置/消费错误、队列满或写记录 DMA 失败 |
| 0x071c | STEP_BUDGET | RO | 每个执行片段最多尝试 256 条 lane 指令 |
| 0x0720 | REPAIR_TIMEOUT | RO | 一次暂停的最长虚拟时钟等待，1000 ms |
| 0x0724 | TASK_TIMEOUT | RO | descriptor 从接受到结束的总墙钟上限，5000 ms |
| 0x0740 | CONTROL_CMD | WO | 一次写入锁存全部控制参数，执行维护事务 |
| 0x0744 | CONTROL_CONTEXT | RW | 本任务开始时的硬件 context ID |
| 0x0748 / 0x074c | CONTROL_EPOCH_LO / HI | RW | 本任务开始时的 context 代次 |
| 0x0750 / 0x0754 | CONTROL_SEQ_LO / HI | RW | 本任务 descriptor seqno |
| 0x0758 / 0x075c | CONTROL_TOKEN_LO / HI | RW | 本次暂停 token；运行中首次 QUIESCE 用 0 |
| 0x0760 / 0x0764 | CONTROL_ROOT_LO / HI | RW | INSTALL_ROOT 的新根 DMA 地址，8 KiB 对齐 |
| 0x0768 / 0x076c | CONTROL_GEN_LO / HI | RW | 新 PTE 代次，必须严格大于当前设备页表代次 |
| 0x0770 | CONTROL_STATUS | RO | 最近一次命令的成功或错误状态 |
| 0x0774 / 0x0778 | TOKEN_LO / HI | RO | 当前暂停 token；无暂停时为 0 |
| 0x0780 | EXEC_STATUS | RO | bit0 ACTIVE、bit1 PAUSED、bit2 FAULT |

启用 FQ 后不能换 base/size；在途任务期间不能关闭 FQ。修改被拒绝并置 FQ_ERROR。读写空洞、写只读字段不改变执行状态；未知控制命令返回错误。使用者应只访问头文件中公开的寄存器。

新的 IRQ_STATUS/IRQ_ENABLE bit3 表示 page fault，使用现有 MSI-X vector3。屏蔽时仍锁存状态，解除设备掩码补通知；MSI-X table mask/PBA 由 QEMU 公共实现处理。FQ 消费、IRQ ACK、任务 RESUME 是三个不同动作。

## 3. fault 记录与消费

FQ 基址按 64 字节对齐，完整 `size * 64` 地址范围不得溢出。设备数组下标是 `producer & (size - 1)`。第一版单 engine 在第一个 fault 暂停，一次只有一个在途执行点；未消费的旧记录可以积累，达到容量即错误停止，不能覆盖旧记录。

每项固定 64 字节，字段如下：

| 记录内偏移 | 位宽 | 字段 |
| --- | --- | --- |
| 0 / 2 | u16 / u16 | record version=1 / size=64 |
| 4 | u32 | context ID |
| 8 | u64 | 本任务开始的 context epoch |
| 16 | u64 | 设备 reset epoch |
| 24 | u64 | descriptor seqno |
| 32 | u64 | 唯一暂停 token |
| 40 | u64 | 故障 GPUVA |
| 48 | u32 | v2 access/reason/engine 编码 |
| 52 | u32 | 故障 PC，COPY 为 0 |
| 56 | u32 | 线性 block ID |
| 60 / 62 / 63 | u16 / u8 / u8 | warp ID / lane ID / reserved=0 |

设备先通过 PCI DMA 写完整记录，成功后更新 producer，再锁存 IRQ 并发 MSI-X。驱动读取 producer 后执行 `dma_rmb()`，处理记录后再更新 consumer。记录原文和参数必须留在驱动自己的生命周期内；不能因为 ACK 中断就释放 fault work 使用的数据。

UNMAPPED 或 PERMISSION 可以暂停报告；最终是否能修复由已注册范围、当前 CPU VMA 和 HMM 结果共同决定。FORMAT、DMA 和 VRAM 越界直接错误结束，尤其真实 DMA 写失败可能已经有前缀副作用，不能恢复重做。

## 4. 维护控制事务

mailbox 与普通数据 ring 分离；控制写在 QEMU BQL 下运行于两次执行片段之间。没有并行计算 engine，也没有由用户传入物理地址的 ioctl。

控制命令编号：QUIESCE=1、INSTALL_ROOT=2、RESUME=3、ABORT=4。编号5保留给后续迁移复制，当前返回 BAD_ARGUMENT。

| 命令 | 输入检查 | 成功后的保证 |
| --- | --- | --- |
| QUIESCE | context/epoch/seq 等于当前任务；运行时 token=0；已暂停时 token=当前值 | 不再访问任务 backing，返回唯一暂停 token；重复请求不刷新截止时间 |
| INSTALL_ROOT | 已暂停，身份和 token 匹配；根地址合法；新 GEN 严格递增 | 新根已安装，旧 TLB 已失效；仍暂停，旧页表在 ACK 后可按驱动引用规则回收 |
| RESUME | 已暂停且完整身份/token 匹配 | 清 fault 锁存，从原 lane/PC/COPY 游标继续；token 立即失效 |
| ABORT | 已暂停且完整身份/token 匹配 | 终止原执行、停止数据队列、设置错误；完成序号不伪造成功 |

CONTROL_STATUS：DONE=bit0、BAD_IDENTITY=bit1、BAD_STATE=bit2、BAD_ARGUMENT=bit3。错误控制请求不偷偷执行另一条动作，也不改变合法暂停任务。控制参数仍可读回，便于定位传错高低半、代次或 seqno 的问题。

上下文的“任务开始身份”与可换根的 PTE GEN 分开：INSTALL_ROOT 可以递增后者，后续 RESUME 仍填 fault 记录中的原 context epoch。只用 GPUVA 或新的 root generation 作为恢复身份会把新旧任务混淆。

token 由设备递增，在一次暂停期间有效。engine/full reset 保留分配器，不复用旧 token；context ID 和用户 seqno 即使复用，旧 RESUME 也被拒绝。

## 5. 精确执行与终态

begin 复制 descriptor 和 kernel 参数，之后不重读 guest ring 的原槽。compute 使用持久 warp 状态与外层 block/warp 游标；一次 step 最多尝试 256 条 lane 指令，然后把主循环让给 MMIO/IRQ。已提交 lane 不再运行，故障 lane 的寄存器/PC 保持原值。

标量 load/取指先成功读取再提交架构状态；跨页 store 先检查整条访存涉及的页面，再写数据。COPY 每片段取源页剩余、目的页剩余与剩余长度的最小值，检查双端后才搬运；只有片段提交成功才增加完成游标。

FAULT/YIELD 不推进 head 或 completed seqno。descriptor 真正完成后才推进；终态 FENCE 仍使用既有完成/IRQ 协议。失败、ABORT、STOP、reset 都不能将执行状态保留到 backing 释放后；只有 QUIESCE/RESUME 维护协议允许精确续跑。

QUEUE_STOP、关闭 queue 或关闭 GLOBAL_ENABLE 对在途 replay 任务作错误停止，legacy DISPATCH 不能抢走在途 engine。reset 清执行对象，错误路径汇入原有 queue/global/error/IRQ 收敛点。

## 6. 超时、复位与软件配合

每 warp 的 max_cycles 沿用旧语义，跨 YIELD/FAULT 累计，换 warp 才清零。反复补同一页不重置执行预算；设备另限制每任务最多1024次 fault。

暂停有1000 ms修复上限，任务有5000 ms总上限，均使用 QEMU 虚拟时钟。RESUME/重复 QUIESCE 不重置总期限。到期统一错误停止并释放执行状态。这里没有把 host 的墙钟假充物理 GPU 周期。

未来 4A-4 接 Linux fault worker 时，还必须协调 `drm_sched` 的旧执行 watchdog、MM 补页预算与取消裁决，避免正常 HMM fault 被1秒旧 watchdog 当成 fatal。本轮没有开启该驱动自动恢复能力；运行设备协议测试与 Linux 主动镜像测试时应选择各自对应的 ABI。

本协议还未实现 QEMU 在途执行/VRAM 的 live migration 保存与恢复。阶段4的“页面迁移”是 guest RAM↔VRAM 页面所有权变化，两者不能混为一谈。

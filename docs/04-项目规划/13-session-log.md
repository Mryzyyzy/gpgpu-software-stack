# 会话记录

## 2026-11-22

项目文档集中到软件栈的 [docs](../README.md)。总计划书在 [docs/项目计划书.md](../00-项目计划书.md)，阶段计划、决策、路线图和工作记录在 [docs/项目规划](README.md)，阶段复盘和面试资料在 [docs/项目总结文档](../05-项目总结文档/README.md)。下文按日期保留当时的目录描述。

## 2026-09-19

在 `/home/yzy/work/gpgpu/GPU-guide` 创建轻量长期工作区结构。

新增：

- `AGENTS.md`：后续 Codex 会话入口说明。
- `02-project-memory.md`：长期项目背景、当前主线、约束和待确认问题。
- `01-roadmap.md`：里程碑路线图和阶段 0 checklist。
- `03-decisions.md`：已定下来的项目级决策。
- `13-session-log.md`：交接记录。

当前默认下一步：

到 `../qemu-camp-2026-exper-Mryzyyzy` 运行并记录当前 camp baseline 状态。

同日修正：

- 将新增长期工作区文档从英文改为中文，保持与现有实验材料一致。

同日新增：

- 新增 `04-阶段0实现计划.md`，把 camp 基础实验 17/17 拆成测题映射、实现包、详细步骤、验收命令和常见坑。

同日实现：

- 在 `../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c` 实现 BAR0 设备信息寄存器读取：`DEV_ID`、`DEV_VERSION`、`DEV_CAPS`、`VRAM_SIZE_LO/HI`。
- 已验证 `device-id` 和 `vram-size` 两个子测试通过。
- 重新运行 `make -f Makefile.camp test-gpgpu`，当前结果为 `3/17`。

## 2026-09-20

文档更新：

- 在 `../05-项目总结文档/01-环境搭建问题排查记录.md` 中补充已验证的 QEMU 启动命令、参数解释、guest 内 `lspci` 验证流程和 `devmem` 读取 BAR0 寄存器示例。
- 按用户要求，命令示例加入中文注释，降低后续复现门槛。
- 清理 `../05-项目总结文档/01-环境搭建问题排查记录.md`，删除过于基础的 1-8 项问题排查记录及目录入口，保留最终环境、关键概念、设备规格和常用命令。
- 在 `../05-项目总结文档/01-环境搭建问题排查记录.md` 中新增“环境安排步骤”：按编译 Linux 内核、Buildroot 构建 rootfs、编译 QEMU、启动 guest 验证的顺序记录，并补充每一步容易错的点。
- 新增 `../05-项目总结文档/02-Linux与PCIe调试指令入门.md`，面向 Linux 基础薄弱阶段，整理 PCIe 调试、`/proc`/`/sys`/`/dev`、资源查看、内核模块、`devmem`、`dmesg`、`strace`、`gdb` 等常用命令。
- 新建 `../gpgpu-software-stack/项目总结文档/`，统一存放环境记录、学习笔记、调试速查等总结性文档，并移动上述两份文档到该目录。

阶段 0 实现进展：

- 在 `../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c` 补全 BAR0 控制寄存器读写，覆盖 `GLOBAL_CTRL/STATUS`、IRQ、kernel dispatch 参数、DMA 参数、SIMT thread/block/warp/lane/thread_mask 等状态寄存器。
- 实现 BAR2 VRAM 小端读写路径，支持 1/2/4/8 字节访问，并对越界访问设置 VRAM fault/error 状态。
- 已验证 `global-ctrl`、`dispatch-regs`、`vram-access`、`dma-regs`、`irq-regs`、`simt-thread-id`、`simt-block-id`、`simt-warp-lane`、`simt-thread-mask` 通过。
- 重新运行 `make -f Makefile.camp test-gpgpu`，当前结果为 `12/17`；剩余主要是 `kernel-exec`、`fp-kernel-exec` 和 3 个低精度转换测试。

## 2026-09-21

阶段 0 收尾：

- 在 `../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c` 中把 `GPGPU_REG_DISPATCH` 接入同步 kernel 执行流程：写入后设置 BUSY，调用 `gpgpu_core_exec_kernel()`，完成后恢复 READY，并更新 kernel done/error IRQ 状态。
- 在 `../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_core.c` 中实现阶段 0 所需的 SIMT 执行后端：
  - warp 初始化、lane active mask、`mhartid` 编码。
  - RV32I 子集：`csrrs mhartid`、`addi`、`andi`、`slli`、`lui`、`add`、`sw`、`ebreak`。
  - RV32F 子集：`fcvt.s.w`、`fcvt.w.s`、`fadd.s`、`fmul.s`、`fmv.w.x`。
  - 教学用低精度转换：BF16、E4M3、E5M2、E2M1，并按测试要求对溢出/Inf 饱和到最大有限值。
- 更新 `04-阶段0实现计划.md` 的当前状态。
- 验证：
  - `make -f Makefile.camp build` 通过。
  - `make -f Makefile.camp test-gpgpu` 通过，结果 `17/17`，score `100/100`。
  - 注意：在当前 Codex 沙箱里直接跑 qtest 会因为本地 socket 限制触发 `qtest_socket_server` 断言；已在提升权限下完成验证。

阶段总结与加固：

- 新增 `../05-项目总结文档/03-阶段0任务总结报告.md`，沉淀阶段 0 的任务映射、PCIe/BAR/MMIO/SIMT 设计、调试路径、实现边界和阶段 1 起点。
- 复盘低精度转换时发现：直接解码 E4M3/E5M2 的保留 Inf/NaN 编码会走入无限递归。已在 `gpgpu_core.c` 中新增最大有限编码辅助函数，按阶段 0 的饱和语义返回最大有限值。
- 加固后重新验证：`make -f Makefile.camp build` 通过；`make -f Makefile.camp test-gpgpu` 仍为 `17/17`，score `100/100`。

项目计划 v2：

- 根据阶段 0 复盘和可实现性审核，重写 `../00-项目计划书.md`。
- 将原阶段 1 拆为 1A 异步设备 ABI/ring/DMA/MSI-X 和 1B 计算 ISA/基础算子，避免同时展开 GPUVM/HMM。
- 规定 cdev、DRM 和 UMD 都走 ring；legacy DISPATCH 仅保留 camp 兼容。
- GPUVM 改用 4 KiB 基础页，并明确 CPU VA、GPUVA、DMA address/IOVA、VRAM offset 四种地址。
- 将统一内存拆成 HMM mirror 与可选 device-private migration 两阶段。
- 在 Qwen 前新增 Vortex simx 多后端差分验证；Vortex 不承担大模型性能，fast-kernel 保持性能路径。
- 将 Qwen FP32 guest 内存修正为 4–8 GiB，并改为 logits/top-k、可复现 token、fault/replay 等可量化门禁。

阶段 1 规划：

- 新增 `05-阶段1实现计划.md`，将阶段 1 拆为 1A 异步设备 ABI/ring/DMA/MSI-X 和 1B 计算 ISA/基础算子。
- 固定了 queue 寄存器、64 字节 descriptor、BAR4 doorbell、completion seqno、错误恢复和内存顺序的建议语义。
- 给出了 NOP 最短闭环、真实 PCI DMA、MSI-X、backend ops、RV32 指令扩充以及 vector add/ReLU/GEMM 的逐步实现与测试门禁。
- 阶段 1 尚未开始编码；下一步从 ABI 文档和 NOP ring 闭环开始。

阶段 1A 第一批实现：

- 新增 `../02-接口协议/01-gpgpu-abi-v1.md`，固定 ABI v1 的版本、queue 寄存器、64 字节 descriptor、字节序、reserved 字段、doorbell、DMA 地址空间和错误语义。
- 新增 `../qemu-camp-2026-exper-Mryzyyzy/include/hw/gpgpu/gpgpu_abi.h`，作为 QEMU 设备与 QTest 共用的阶段 1 协议常量和 descriptor 定义。
- 在 `hw/gpgpu/gpgpu.c` 中实现单 queue 的 guest RAM command ring：BAR0 queue 配置寄存器、BAR4 32 位 doorbell、QEMU bottom half 异步消费、completion seqno、NOP/COMPUTE/DMA/FENCE。
- DMA 使用 `pci_dma_read/write()`，已实现 SYSTEM->VRAM、VRAM->SYSTEM、VRAM->VRAM 三种路径；SYSTEM->SYSTEM 明确返回 unsupported。
- 新增项目自有 `tests/qtest/gpgpu-stage1-test.c` 和 `make -f Makefile.camp test-gpgpu-stage1`，覆盖 ABI/queue、NOP+FENCE、三种 DMA 路径与 COMPUTE descriptor。
- 验证：`make -f Makefile.camp build` 通过；`make -f Makefile.camp test-gpgpu-stage1` 为 `4/4`；官方 `make -f Makefile.camp test-gpgpu` 保持 `17/17`、score `100/100`。
- 尚未实现：真实 MSI-X 通知、IRQ mask/ack、timeout、queue stop/reset 的完整错误恢复和 fence error；这些是阶段 1A 的下一批。

阶段 1A 第二批实现：

- 在 `gpgpu.c` 新增统一 IRQ 辅助函数：先锁存 `IRQ_STATUS`，再按 `IRQ_ENABLE` 与 MSI-X 状态向 compute/DMA/error 对应的 vector 0/1/2 调用 `msix_notify()`；realize 时将这三个 vector 标记为设备正在使用。
- `QUEUE_TIMEOUT` 已接入内置解释器。COMPUTE descriptor 的 `max_cycles` 非 0 时优先使用，否则使用 queue timeout；两者为 0 时回退默认 10000。超时报告 `QUEUE_ERR_TIMEOUT` 与 `GPGPU_ERR_TIMEOUT`。
- 阶段 1 自有 QTest 增至 8 项，新增 MSI-X PBA pending、IRQ mask/ACK/轮询恢复、ring 空/满/回绕/overflow，以及 stop、错误注入、W1C、timeout、reset 后重新配置测试。
- 新增 `12-BAR2-RAM-backed评估.md` 并记录 D011：阶段 1A 保持 IO-backed BAR2；原因是当前 fault 语义与生命周期清晰，RAM-backed 尚无迁移与吞吐基准支撑。

阶段 1A 总结：

- 新增 `../05-项目总结文档/04-阶段1A任务总结报告.md`，记录 ABI/ring/doorbell/DMA/MSI-X/timeout 的设计、8 项 QTest 验收结果、调试中 MSI-X BAR 重映射问题的定位过程，以及阶段 1B 的边界。
- 文档补充 guest 内的可操作验证：用 `lspci` 查看 PCIe 枚举和 MSI-X capability，用 `/sys/bus/pci/devices/0000:00:04.0` 查看资源，用 `devmem` 读取 ABI/queue 状态和验证 BAR2 读写；同时明确完整 ring、DMA 和中断事件仍以 QTest 为主，待阶段 2 KMD 再做 guest 驱动端到端验证。

阶段 1B 第一批 ISA 实现：

- 新增 `hw/gpgpu/gpgpu_backend.h`，定义最小 `gpgpu_backend_ops`；`gpgpu.c` 的 legacy DISPATCH 与 command ring COMPUTE 都改为只经 backend ops 提交，首个后端为 `builtin-rv32`。
- 在 `gpgpu_core.c` 中扩展 VRAM 小端访存 helper，支持未对齐的 `lb/lbu/lh/lhu/lw/sb/sh/sw`；实现 `beq/bne/blt/bge/bltu/bgeu/jal/jalr` 与 RV32M `mul`。
- 增加 `flw/fsw`、`feq.s/flt.s/fle.s`、`fmadd.s`，并将 `fadd.s`、`fmul.s`、`fcvt.s.w/fcvt.w.s` 迁移到 QEMU SoftFloat；每个 lane 初始化 RISC-V 默认 quiet NaN 编码，并把 SoftFloat 的 sticky 异常位同步到 `fcsr/fflags`。
- 阶段 1 自有 QTest 增至 10 项：`isa-integer-control` 覆盖不同宽度访存、全部条件分支、`jal/jalr` 与 `mul`；`softfloat-rv32f` 覆盖 NaN/invalid、溢出、负零比较、舍入转换、`fflags` 和融合 FMA。
- 验证：`make -f Makefile.camp build` 通过；`make -f Makefile.camp test-gpgpu-stage1` 为 `10/10`；`make -f Makefile.camp test-gpgpu` 仍为 `17/17`、score `100/100`。

阶段 1B 收尾：

- 在公开 ABI 头文件中固定 `GPGPU_KERNEL_ARGS_V1_*`：COMPUTE 的参数块位于 VRAM，必须 8 字节对齐，大小固定为 64 字节（8 个 little-endian `u64` 槽位）；执行器启动每个 lane 时将其 offset 写入 `x10/a0`。
- 补充 `srli`，使 kernel 能从 `mhartid` 解出 block/warp/lane，并实现 vector add、ReLU、8x8 GEMM 三个端到端 RV32 kernel。vector add 的 97 元素测试使用 `grid_x=2`、`block_x=64`，覆盖两个 block、每 block 两个 warp 和尾部 31 个 inactive lane。
- 新增 `vector-add-multidim`、`relu`、`gemm-8x8`、`compute-faults` 四项 QTest。前三项逐元素比对 CPU reference；最后一项覆盖 VRAM 越界访存、非法指令和有限 max_cycles 的无限循环超时。
- 验证：`make -f Makefile.camp build` 通过；`make -f Makefile.camp test-gpgpu-stage1` 为 `14/14`；`make -f Makefile.camp test-gpgpu` 仍为 `17/17`、score `100/100`。

阶段 1B 总结：

- 新增 `../05-项目总结文档/05-阶段1B任务总结报告.md`，记录 builtin-rv32 后端抽象、kernel 参数 ABI、RV32I/M/F 指令扩展和三类基础算子的端到端实现。
- 文档说明 SoftFloat 默认 NaN 状态、手写 RV32 指令编码和多 block/warp 线程编号等实际问题的定位方法。
- 补充 guest 内 `lspci`、sysfs、`devmem` 的分层验证方法，并明确完整 command ring、DMA、MSI-X 投递和算子正确性仍应由 QTest 验收，待阶段 2 KMD 再转为 guest 驱动端到端验证。

阶段 2 规划：

- 新增 `06-阶段2实现计划.md`，在不改变项目计划书目标的前提下，将 KMD v0/UMD v0 拆成 PCI probe 与 ring、BO 与 DMA、计算与同步、并发与恢复四个可独立验收的实现包。
- 阶段 2 架构固定为：KMD 独占单硬件 ring，每个 file 使用私有 BO handle/job ID；用户不能提交原始 descriptor、DMA address、VRAM offset，也不能映射 ring 或 doorbell。
- 性能设计包括 shadow head/tail、批量 descriptor + 单 doorbell、DMA-mapped SG 的 O(n) 连续段合并、terminal FENCE/IRQ、睡眠式 ring backpressure，以及带计数器的 4 KiB best-fit VRAM allocator。
- 计划保留 D011 的约束：阶段 2 开始时先对 IO-backed/RAM-backed BAR2 做独立基准和语义验证，默认仍在 IO-backed 主线完成 KMD，批量数据优先走 DMA。
- 在 `03-decisions.md` 记录 D014-D016，并把 `01-roadmap.md` 的近期下一步切换到阶段 2。

## 2026-09-22

阶段 2A-1 至 2A-3 实现与验收：

- 在 `../gpgpu-software-stack/gpgpu-kmd/` 新增阶段 2A KMD：`gpgpu_drv.c` 负责 PCI
  probe/remove 与 `/dev/gpgpu0` 生命周期，`gpgpu_queue.c` 负责 coherent ring 与
  NOP/FENCE/DMA 自检，`gpgpu_irq.c` 负责三路 MSI-X 顶半部/线程化下半部。
- KMD 是树外模块，`Makefile` 使用 `obj-m`；模块构建命令
  `make -C ../linux-7.2 M=$PWD modules` 通过，不修改 Linux Kconfig 或 `.config`。
- probe 使用 `pcim_enable_device()`、`pcim_iomap_regions()`、64/32 位 DMA mask
  协商和 `pci_set_master()`；读取 DEV_ID、ABI、capability、VRAM size 后才注册用户节点。
- ring 使用 `dma_alloc_coherent()` 分配 16 KiB；提交顺序为 `dma_wmb()` 后写 BAR4。
  等待完成同时依赖 IRQ 唤醒与 20ms 主动轮询，避免单次丢中断造成永久等待。
- error MSI-X 会将 queue status/error 记录下来，并调度可睡眠的 reset work；remove
  先拒绝新 open、注销节点并同步取消该工作，再关闭 IRQ 和释放 coherent ring。
- 真实 Buildroot guest 验收通过：加载模块后 ABI 1.0、64 MiB VRAM、caps `0x3f` 被
  正确识别；`NOP -> FENCE -> VRAM DMA` 完成 seqno 为 3；`lspci -k` 显示 `gpgpu`，
  `/dev/gpgpu0` 存在，三个 MSI-X vector 在 `/proc/interrupts` 可见，DMA vector 计数为 1。
- 首次 guest 验收发现 ABI version 字段被错误按低 16 位读取为 major，设备值
  `0x00010000` 被误判为 0.1。根据公开 ABI 修正为“高 16 位 major、低 16 位 minor”后，
  `rmmod -> insmod` 重载自检再次通过。

同日调整：

- 为便于由软件栈仓库独立跟踪，将 KMD 从 Linux 源码树迁至
  `../gpgpu-software-stack/gpgpu-kmd/`；删除 Linux `drivers/misc` 中的临时 Kconfig/Makefile 挂钩，并从
  `.config` 清除 `CONFIG_GPGPU`。
- 新目录提供 `.gitignore`，忽略 `*.o`、`*.ko`、`*.cmd` 等 Kbuild 产物；部署脚本
  改为以绝对 `M=../gpgpu-software-stack/gpgpu-kmd` 路径构建树外模块。

阶段 2B-1/2 实现与验收：

- 新增树外公开头 `gpgpu-kmd/include/uapi/linux/gpgpu.h`，实现 `BO_CREATE`、
  `BO_DESTROY` 和异步 `MEMCPY` 三个 ioctl；所有结构以 `size` 开头，拒绝未知 flags
  与非零 reserved，用户指针始终以 `__u64` 传入再转为 `u64_to_user_ptr()`。
- 新增 `gpgpu_bo.c`：以 4 KiB `gen_pool_best_fit` 分配 VRAM，保留低 64 KiB；每个
  `open()` 私有 xarray 保存 handle 与 mmap token，`mmap` 只允许 token 对应 BO，使用
  write-combine 和 `VM_IO | VM_DONTEXPAND | VM_DONTDUMP`。
- 新增 `gpgpu_dma.c`：H2D/D2H 按方向短期 pin 用户页，建立 SG 后只遍历 DMA-mapped
  nents；job 在 terminal FENCE 后由 IRQ 释放 map/pin，reset/remove 会中止并清理全部 job。
- 新增并交叉编译 `gpgpu-2b-test`。真实 guest 已加载新模块并运行该测试，覆盖非页对齐、
  跨页 H2D/D2H、mmap token、数据比对和重复 BO destroy 的 `ENOENT`，结果通过。

阶段 2C-1/2 实现与验收：

- 新增 `SUBMIT`、`WAIT`、`REAP` ioctl 和 per-file `job_id -> job` xarray、completed FIFO。
  用户只能传 BO handle 与相对 offset；KMD 拒绝原始地址、非法 handle、越界 offset、零维度、
  错误对齐和非 64B args size，随后才生成内部 VRAM 地址与全局 seqno。
- DMA 与 COMPUTE 使用同一 pending list 和 terminal seqno 完成路径。IRQ 线程确认完成后释放
  DMA map/pin 与 BO 引用，但保留 job 到用户显式 REAP；资源释放函数设计为幂等，避免完成路径
  与 REAP 路径重复 unmap。
- `WAIT` 只观察 job，有限等待使用可中断 waitqueue；`poll` 在存在未 REAP job 时返回
  `POLLIN`，空 completed FIFO 时不再可读，`REAP` 在队列为空时返回 `EAGAIN`。
- guest 回归扩展为 H2D、D2H、最小 RV32 `ebreak` COMPUTE、WAIT、poll、REAP 和非法
  `SUBMIT` 输入。最终输出通过；`/proc/interrupts` 显示 compute vector 计数为 1、DMA
  vector 计数为 3（其中 1 次来自 probe 自检）。

阶段 2D-1/2 实现与验收：

- KMD 新增 `RESETTING` 生命周期状态、submit mutex、reset completion 与 generation。
  close 先标记 closing 并等待自己的 pending job；超时才执行设备级 reset。reset 屏蔽 IRQ、
  统一中止 pending job、释放 pin/map/BO 引用、重配 queue，成功后回 ONLINE，失败进 DEAD。
- 新增 `GPGPU_IOCTL_RESET`；error IRQ 根据 queue error 把 timeout 转为 `-ETIMEDOUT`，其他
  错误转为 `-EIO`，随后调度 reset work。guest 已验证 timeout 错误 vector、自动 reset、显式
  reset 和无活跃 fd 的 `rmmod -> insmod`。
- 新增 `address_arg_mask + bindings[]` 参数绑定表，KMD 将每个当前 file 的 `handle + offset`
  转换为内部 VRAM offset，并对绑定 BO 持引用。它解决了“kernel ABI 需要地址”与“UMD 不得
  看见原始 VRAM 地址”之间的矛盾。
- 新增 `gpgpu-runtime/` 和 `/gpgpu-smoke`。UMD 包装 BO、异步 DMA、launch、WAIT、同步与
  reset；smoke 上传阶段 1B 的 RV32 指令流，逐元素比对 vector add、ReLU、8x8 GEMM 的 CPU
  reference，并验证无限循环 timeout 后能成功再次提交 vector add。

阶段 2 收尾、可观察性与最终验收：

- UAPI 新增 `GET_INFO`，并完成 `../02-接口协议/02-gpgpu-uapi-v0.md`：明确 cdev v0 的 capability、
  字节序、保留字段、异步 job、`-E2BIG` 分块语义、reset 和并发边界。
- KMD 新增只读 debugfs：`ring/jobs/bos/stats/last_error`；新增 submit、complete、DMA-map、
  reset 四类 tracepoint。统计含 job、DMA、descriptor、doorbell、IRQ、ring 等待和错误计数。
- DMA 提交改为先统计合并后的 SG descriptor 数，再为完整 job 等待 ring 空间，避免发布半个 job；
  空 ring 也无法容纳的极碎传输返回 `-E2BIG`，由用户态分块（D018）。
- 新增 guest 测试：单 job 的 doorbell/terminal IRQ 计数、双进程 BO capability 隔离、并发 DMA
  数据隔离、`SIGKILL` 回收、close 收尾和 `rmmod/insmod`；完整自动验收通过。
- BAR2 基线用 512 KiB DMA 块传输约 64 MiB：IO-backed mmap 约 21-22 MiB/s，DMA 约
  1.0-1.1 GiB/s。主线保持 IO-backed BAR2，大块数据默认 DMA（D019）。
- 最终 guest 统计为 submitted 67、completed 66、failed 1，且 active BO、已分配 VRAM、
  pending job 均回到 0；66 个成功与 1 个故障 job 对应，证明 timeout/reset 的回收路径生效。
- UMD 增加完成状态缓存，修复按 FIFO REAP 时等待后提交 job 会提前回收前面 job 的问题；新增
  乱序 wait smoke 已在最终 guest 自动验收中通过。
- 新增 `../05-项目总结文档/06-阶段2任务总结报告.md`，并同步路线图、项目记忆、环境部署说明和
  阶段 2 实现计划。下一步切换到阶段 3 的 DRM/accel、GEM 与 4 KiB GPUVM 设计。
- 按“问题本身比结论更值得沉淀”的原则扩写阶段 2 总结报告：补齐 2A-2D 的实施过程、ABI
  位域误读、树外模块迁移、tracepoint 构建、完整 job ring 预留、E2BIG 分块、debugfs 挂载、
  IRQ 合并、UMD 乱序 wait、probe 自检计数与 QEMU 退出崩溃等问题的现象、证据、根因、修复和
  经验；新增 lspci/sysfs、dmesg/proc、中断、debugfs、tracepoint、devmem 的分层调试手册。
- 新增 `../05-项目总结文档/15-阶段2面试复盘手册.md`：不机械照抄通用题，而是以阶段 2 的 coherent
  ring、SG DMA、PCIe 队列、MSI-X、KMD/UMD 边界和恢复机制为主线；明确 dma-buf、notifier
  chain、真实 SoC firmware 与 Linux 6.6 内部实现不属于当前已完成范围，给出诚实且可继续深入
  的回答方式。
- 为降低阅读门槛，补充 `../gpgpu-software-stack/` 中 KMD 的 BO/DMA/job/ring/IRQ/debugfs/UAPI
  中文注释，补充全部 guest 测试、UMD runtime 和 RV32 smoke 的函数职责与测试意图说明；Kbuild
  自动生成的 `gpgpu.mod.c` 保持不手改。注释完成后 KMD、guest 测试、UMD 均重新编译通过，三个
  部署/验收脚本通过 shell 语法检查。

## 2026-10-29：阶段 3B 并行 3D-1

- 完成独立 accel 驱动的 SYSTEM shmem GEM、VRAM GEM/drm_mm、受限子范围 mmap、
  清零、配额和 CPU_PREP/FINI；SYSTEM PRIME 支持共享 resv、各 attachment DMA map/cache
  同步与错误 unwind，VRAM export 明确不支持。新增代码和测试含中文注释。
- 新增三设备 guest 验收：一个 exporter、两个真实 importer，覆盖 SCM_RIGHTS、原 handle
  关闭、VMA/fork、越界/授权/执行权限、128MiB/file、分配和 attach/map 后失败、unbind 后
  FINI=ENODEV、VRAM VMA SIGBUS、重新 bind。rmmod/modprobe 后整套再跑，最终 QEMU exit=0。
- QEMU 增加 `gpgpu_vm.[ch]`；取指/整数/浮点/args 共用逐页 read/write，支持两空间
  PTE、R/W/X 和 fault context/address/reason/seqno。显式 experimental 属性仅开放受信
  context1 v2 COMPUTE；默认设备能力不变，3D-2/3E 尚未实现。
- 正式 Makefile 门禁：官方17/17、100/100；阶段1为14/14；新增GPUVM为40/40。
  KMD 树内/树外及完整内核构建通过，树外 W=1 无警告，compile_commands 已更新。
  布局、ABI头副本一致性、四项串口解析单测和脚本语法检查通过。
- 实际问题包括 staging 复用旧ko、缺 modules.order、UTF-8 分块造成假失败、args 预检遮盖
  取指 fault；另修正子范围 mmap/helper 语义、CPU同步与vmap别名维护、exporter拔除后的
  FINI假成功。具体证据和复现见软件栈 `../03-实现与复审/阶段3-DRM与GPUVM/01-阶段3B与3D-1实现记录.md`。
- 下一步：3C 调度/同步和3D-2 context/TLB/reset，再接3E正式GPUVA用户提交。没有自动提交
  或推送本轮代码；KASAN/lockdep专用压力和非一致性硬件cache验证未冒充已完成。

### 2026-10-29：补充3A/3B/3D-1总结学习报告

- 按用户要求新增软件栈 `../05-项目总结文档/08-阶段3A-3B-3D1任务总结报告.md`，有目录、术语与地址
  对照、任务实施顺序、GEM/PRIME引用与锁、设备页表算法、设计取舍和源码阅读路线。
- 重点展开18个问题：3A配置/版本API/模块依赖/负向测试/HPET环境边界，3B子范围mmap/
  生命周期/SG所有权/有界等待/cache同步/真跨设备/拔除FINI/错误unwind，以及部署清单/
  旧ko/UTF-8误判/args遮盖取指fault/弱store断言。区分实际失败、源码review和受控注入，
  没有把缺少原始日志的内容编造成现场报错。
- 附host构建部署与三设备手动启动、guest的lspci/sysfs/dev/proc/可选debugfs、QUERY、
  完整BO测试、单项QTest步骤；命令有中文注释，标明故障/解绑测试只适用于独立guest。
- 本次只更新文档与索引，不改变代码行为；完整历史验收沿用前轮证据，明确未完成3C、3D-2、
  3E/3F和未运行的非一致性硬件、KASAN/lockdep等验证，不自动commit。

### 2026-10-29：完成3C与3D-2

- DRM/accel增加 `gpgpu_sched.c`：单scheduler/credit=1、每file entity、独立hardware
  fence、MSI-X/poll统一完成、整job预留、drm_exec/resv、binary/timeline/sync_file。
  TEST_JOB默认关闭且要求CAP_SYS_ADMIN，不接裸DMA地址，不改正式GPUVA COPY语义。
  普通用户caps保持0x9，正式VM_BIND/SUBMIT/COPY与GPUVM context fault仍归3E。
- 错误先停止旧消费者再signal，推进epoch；取消旧批次、不自动重放，允许新提交恢复。
  job持BO/ctx/device/module引用，最终DRM put交独立release队列，避免scheduler等自己。
- QEMU实现64context、v1/v2隔离、256项TLB、范围失效、换根、ID复用、v2 COPY/VM_BIND、
  保留VRAM的同步engine reset及终态IRQ协商。默认ABI1.0/caps0x3f；显式研究属性为
  ABI1.1/caps0x37f，fault replay保持0。新增只读CTX_COUNT与RESET_EPOCH寄存器。
- 本轮最终门禁：官方17/17、阶段1为14/14、GPUVM累计48/48。完整内核/树内及树外W=1
  构建通过；布局/双副本一致性/6个日志解析单测通过，compile_commands包含新文件。
- 两种设备模式的三设备guest均通过：受控NOP/H2D/D2H/VRAM复制、SG尾部、丢IRQ、
  RAW/WAR/WAW/多reader、外部fence、错误/超时/epoch取消/恢复、E2BIG不发布半事务、
  RR双file公平与回绕；回归3B解绑/共享/VMA，rmmod/modprobe后再跑3C，QEMU exit=0。
  原始日志：软件栈 `gpgpu-accel/build/stage3c-gpuvm-guest.log`、`stage3c-v1-guest.log`。
- 真实问题：fence成功状态1误作ERR_PTR引发内核Oops；sync_file容器状态未汇总叶错误；
  timeline旧点GC后错误历史丢失。均记录根因、源码入口、修复和失败日志，详见软件栈
  `../03-实现与复审/阶段3-DRM与GPUVM/02-阶段3C与3D-2实现记录.md`，并同步UAPI/设备ABI/寄存器/README/路线/决策。
- 下一步3E：drm_gpuvm、页表发布事务、延迟回收、正式GPUVA提交与runtime迁移。
  未宣称3F的KASAN/lockdep、完整SIGKILL/remove并发压力或性能A/B完成；未自动commit。

### 2026-10-29：按用户要求提交3C与3D-2

- QEMU提交 `97b55b3`：完成阶段3D-2多上下文、TLB、失效与引擎复位，并更新48项设备门禁。
- 软件栈提交 `38917f1`：完成阶段3C调度同步、特权受控任务验收与部署，包含此前尚未提交的
  3A/3B/3D-1学习报告、本轮真实问题记录及协议文档。
- 本次提交前复查diff格式、UAPI/设备布局、ABI副本一致性和6项日志解析单测，均通过；
  完整QTest与两种ABI三设备guest的运行证据沿用上一条实现验收，不冒称本次重新跑过。
- GPU-guide同步提交阶段3计划、路线、长期上下文和决策记录。只本地commit，未推送远端。

### 2026-10-29：完成3E-1与3E-2

- 新增gpgpu_vm.[ch]：drm_gpuvm映射树/拆分回调、coherent两级稀疏页表、SG线性填表、
  不可变planned/active快照、完整bind batch预检与失败回滚、换根ACK后释放旧表/BO。
  单驻留context在串行engine的job边界切换，同快照NOP保留TLB，改映射全根REPLACE。
- 正式VM_BIND/GPUVA SUBMIT/COPY已注册；输入只接GPUVA，compute保守同步所有映射，
  COPY按双端范围收集resv；显式依赖与前序VM fence取并集。保存fault地址/原因再reset，
  旧file为FAULT/LOST需重开，不自动重放。研究ABI1.1的caps0xf，默认ABI1.0仍0x9。
- runtime默认accel，legacy显式构建保留。用户态首适配GPUVA、独立args、SYSTEM staging、
  每job sync_file错误保留、逆序Wait与全部D2H CPU收尾完成。参数快照COPY目前同步，不宣称
  参数池或无阻塞launch。阶段2部署已明确TRANSPORT=legacy，避免默认变化破坏旧脚本。
- 实际问题：drm_gpuva_find误作包含查询导致合法COPY EACCES；新增RV32小kernel误用ECALL
  导致异步后续D2H报DEVICE_LOST。另review修正ReLU零初始化掩盖漏执行尾部，加入非零
  哨兵/guard与动态grid；修正等待超时与已结束错误fence的资源收尾区别，记录证据边界。
- 完整内核/树内、树外W=1及compile_commands通过；host/Buildroot accel和legacy构建通过；
  布局/双副本一致性/6个日志解析单测通过。官方17/17、阶段1为14/14、设备GPUVM48/48。
- 3E独立三设备guest覆盖batch失败/输出校验回滚、部分UNMAP、计算/COPY/换根/解绑交错、
  提前关闭代码handle、权限降级、恶意kernel隔离、三算子、多warp/block/尾部、共享args
  线程并发/双进程、全部D2H CPU收尾与重载。旧3C/3B两种设备ABI回归通过，QEMU均exit=0。
  另通过跨设备PRIME导入后GPUVA COPY及原handle/共享fd先关闭，原始日志在软件栈
  gpgpu-accel/build/stage3e-*.log，失败日志保留未覆盖。runtime完成边界增加无设备mock单测，
  同一次等待报告completed，避免二次poll把刚成功的job误记为超时错误；单测通过。
- 补充新旧路径切换实测抓到close销毁GPUVA槽后全局ring仍STOP：纯3E下一次创建槽会ENABLE，
  因而掩盖了旧v1 COPY失败。ctx销毁ACK后恢复共享ring ENABLE；同guest中3E→3C→3E不重载
  回归，并保留stage3e-fail-queue-stop.log。runtime无设备完成单测另经宿主ASan/UBSan通过。
- 设计/真实排查/锁与引用/带注释host和guest命令见软件栈docs/03-实现与复审/阶段3-DRM与GPUVM/阶段3E实现记录.md；已更新
  UAPI、设备ABI、README、计划、路线及决策。下一步3F：GPUVM热拔/SIGKILL/预算压力、
  KASAN/lockdep、统计trace和性能A/B。未自动commit或push；旧阶段2guest本轮未重跑。

## 2026-10-29：完成3F与最终修复

- 3F-1：新增debugfs当前量/累计量/峰值、context映射、root控制；trace覆盖提交/run/硬件完成/回收/reset；一次性任务/页表/probe失败注入。root engine reset保留VRAM，full reset清VRAM并推进content_epoch，旧file CONTENT_LOST；无用户RESET或自动重放。
- 真实门禁：64context/256mapping/128job背压、64MiB真实页表预算耗尽回滚、丢IRQ/坏descriptor/真实无限循环、SIGKILL且外传sync_file、pending driver-unbind/保留VMA与dma-buf、三处probe unwind、重新绑定与2轮8进程算子压力。remove通过driver unbind覆盖驱动remove/DRM unplug，不声称测了QEMU device_del surprise removal。
- 源码复查为GPUVM image加独立DRM引用，覆盖gpuvm fini先put再vm_free中的coherent释放；属于加固，不虚构复现UAF。补中文说明锁序、引用、地址和测试预期。
- 真实问题：accel注册不调用旧debugfs_init而目录缺失，改成注册成功后显式初始化；unplug后DRM拒绝GEM_CLOSE，测试改为munmap/close由file清理；3B/3E先加载默认FIFO使3C公平性偶发失败，部署modprobe配置确保首次RR。
- 部署根目录文件父路径为空已修复；性能旧runtime误链接accel源和旧misc三设备冲突已修复；16MiB/非对齐1MiB碎片SG可能超过256项ring，最终两种runtime统一256KiB分块（最坏65段+FENCE），不放松容量约束。原始失败日志单独归档。
- 3F-2完整脚本实际通过：官方17/17、阶段1为14/14，设备新增真实TLB计数/只读/失效QTest后49/49；树内完整双内核/树外W=1、布局与7+3个host解析单测、runtime完成mock；普通和独立KASAN/lockdep三设备guest全绿、旧阶段2单设备guest全绿、QEMU均exit=0。
- 普通内核三轮性能：2772传输+189算子样本，逐字节/CPU reference、CPU时间/额外copy、IRQ/doorbell/TLB/PTE计数与矩阵完整性通过。复用减少小数据PTE读取但未普遍提速；16MiB staging runtime明显慢于旧DMA，定位映射重建/分配与提交成本，不包装成生产性能。
- 一键入口软件栈 `gpgpu-accel/scripts/运行阶段3F完整验收.sh`。完整串口/CSV/config/hash/revision在 `docs/实验记录/阶段3F/`；实现/真实问题/手工lspci/sysfs/proc/trace命令在 `../03-实现与复审/阶段3-DRM与GPUVM/04-阶段3F实现记录.md`；全阶段学习/阅读路线/面试问答在 `../05-项目总结文档/07-阶段3任务总结报告.md`。
- 已更新计划勾选、路线、长期记忆、D026、ABI/UAPI/寄存器与索引。未自动commit/push。下一阶段4A需另行设计；范围COW、参数池、HMM、fault replay仍未实现。

## 2026-10-29：按用户要求提交阶段3F

- 软件栈提交 `97ed341`：`feat(accel): 完成阶段3F恢复观测与全链路验收`，包含源码、测试、脚本、总结与原始验收证据，不包含编译产物。
- QEMU提交 `3b88d17`：`feat(gpgpu): 增加TLB诊断计数并补齐阶段3F回归`。
- 提交前重跑UAPI/设备ABI布局、ABI头一致性、7个guest日志解析和3个性能解析单测，全部通过；代码差异空白检查通过。完整guest和性能证据沿用上一轮已归档结果，本次没有重新运行耗时完整链路。
- GPU-guide同步提交阶段3F计划勾选、路线、记忆、决策与交接日志。只做本地commit，没有push。

## 2026-10-29：第三阶段复审与3C–3F学习总结

- 用户先要求补全/整体review第三阶段代码及中文注释，随后要求3C–3F详细学习报告，强调真实问题和调试证据。主交付在软件栈`../05-项目总结文档/09-阶段3C-3F任务总结报告.md`，含小目录、对象/地址、完整调用链、算法/代价、真实失败、手工lspci/sysfs/proc/debugfs/trace命令、源码阅读路线和验收附记。
- 扩展“只剩sync_file”边界，真实复现scheduler finished名称回调UAF；对外改独立completion，free_job镜像错误并先signal再放BO。中间每job独立fence context导致依赖积累，改每file context、提交锁内编号；跨模块卸载调试测试又抓到静态lockdep key失效，改Linux7.2核心内嵌锁。两种中间失败也真实记录，不当成原实现故障。
- runtime接受bind后导出fd失败标记LOST，真实RLIMIT_NOFILE/EMFILE用例通过；本驱动PRIME CPU接管先等待resv再cache转换，新增cpu_syncs顺序断言，未声称真实ARM非一致性硬件已测。补probe注册后失败unplug、只读force_dma32真实DMA mask和算子验证、脚本半集成/错链接/vermagic检查。
- 正式descriptor数组由256×64B收紧为3×64B（仅数组约98.8%减少），旧特权分段路径保留容量；runtime单叶一次ioctl免calloc，多叶仍完整fallback；u64超长等待分段继续扣同一预算。中文注释解释锁、地址、引用、发布、异常与测试意图。
- 调试开销使原128job构造越过首job1秒deadline，配额测试混入时序假设；改root空闲sched_pause→128接受/129 EAGAIN→reset/resume→全部ECANCELED，真实超时独立保留且生产deadline不变。新增暂停后解绑回收测试通过。
- 最终查原文发现Makefile.camp可16/17仍exit0；grep -q提前关管道机制以独立footer构造复现exit141。只修汇总而不改官方测题：完整消费、逐题留原文、非满分失败。两种缺失子测试target负向均拒绝；恢复真实清单后严格17/17、14/14、49/49。
- 普通/调试完整内核与模块、树外W=1、两份布局/头副本、host7+3+2、runtime普通及ASan/UBSan/LSan通过；普通与真实KASAN/lockdep三设备guest、旧阶段2guest、三轮2772传输/189算子通过，guest与QEMU均0。完整脚本执行后修正计分并单独重跑QTest，组合证据如实记录。
- 证据另存`docs/实验记录/阶段3复审/`，含历史3C/3E仍存留失败、本轮KASAN/lockdep/配额/计分失败、最终逐题/串口/config/hash/CSV；不覆盖历史3F。新性能仍无普遍提速，不因小分配优化虚报吞吐收益。
- 更新UAPI完成fence/CPU等待边界、README索引、计划状态矛盾与已实现/候选矩阵、长期记忆/路线/D027。未自动commit/push，不启动阶段4。真实非一致性硬件、IOMMU/高RAM、完整32位用户compat、范围COW/池化、HMM/replay仍未验证或未实现。

## 2026-10-29：全面补充第三阶段中文代码注释

- 用户认为注释过少，要求详细、全面。中途用户主动打断一次，已完成的改动保留；收到“继续”后完成其余部分，未回退已有复审修复。
- 本轮29个C/头文件新增四百余行中文注释：accel驱动六个实现/四个头、UAPI、runtime实现/接口、GEM/调度/GPUVA/生命周期/性能/布局/QUERY/完成/EMFILE/算子测试，及QEMU GPUVM实现/头、descriptor入口和自有GPUVM QTest。官方camp测题未改。
- 注释解释函数调用阶段与契约、CPU VA/GPUVA/DMA/VRAM offset、设备/file/job成员、锁顺序、planned/active/job引用转移、发布前后失败路径、三层fence与最后引用。修正旧hardware fence注释中“直接给sync_file持有”的过时说法；device_ref明确仅保DRM设备引用。
- 生命周期测试逐函数解释reset内容语义、cache接管顺序、额度构造、页表真实耗尽、SCM_RIGHTS/SIGKILL、pending/暂停解绑、旧VMA SIGBUS、probe unwind和完成fd跨模块卸载。其他测试补充断言目的、正负向对照、期望errno/数据以及不能证明的能力。
- 修改前源码保存在/tmp/gpgpu-stage3-comment-baseline.json，用含字符串/字符常量识别的C词法比较验证：全部修改文件非注释token完全相同；记录在软件栈gpgpu-accel/build/stage3-comments-token-check.json。仅注释/空白变化，没有改ABI、逻辑、测试断言或错误码。
- 驱动树外W=1、host两份布局/头副本和12项Python单测、runtime构建与完成单测、性能/EMFILE测试编译通过；QEMU重编及严格官方17/17、阶段1的14/14、GPUVM49/49通过。日志为gpgpu-accel/build/stage3-comments-*.log。
- 本轮没有重跑完整guest压力、KASAN或性能矩阵，不把上一轮结果冒充新运行；阶段3复审证据/manifest保持原样，仅README说明注释轮次后文本hash不再相同的原因。源码和文档未自动commit/push。

## 2026-10-29：按用户要求提交第三阶段复审与中文注释

- 软件栈提交 `f2381a4`：`fix(accel): 修复阶段3完成通知生命周期并补齐回归与中文注释`。包含此前未提交的生命周期修复、回归补全、29文件注释完善中的软件栈部分、3C–3F报告及独立复审证据；不包含编译产物。
- QEMU提交 `77d2f8f`：`fix(gpgpu): 严格校验QTest计分并完善GPUVM中文注释`。仅项目计分门禁、设备GPUVM与自有测试说明，未改官方camp测题。
- GPU-guide另提交计划状态、D027、长期记忆、路线与本交接记录，三仓库保持相互配套。
- 提交前重新通过布局/ABI头一致性、7+3+2项host单测、runtime完成单测及源码差异空白检查。驱动W=1和17/14/49项QTest沿用上一注释轮次刚通过的记录，本次没有重跑耗时完整guest/性能。
- 复审原始日志保持原有换行与失败现场，不格式化为“全绿”；manifest保留实际验收时源码/提交基线，不拿新commit倒填历史证据。仅本地commit，没有push。

## 2026-10-29：制定阶段4A–4B实现计划

- 用户要求在不改变项目计划书目标的前提下，规划简单架构、算法性能亮点和真实驱动策略。新增`08-阶段4A-4B实现计划.md`，含小目录、术语、目标映射、接口/对象/状态机、锁与引用、4A-1至4A-7和4B-0至4B-6实现包、测试/调试/证据、参考源码和最终清单。
- 核对现有QEMU/RV32/页表/驱动完成路径及本地Linux7.2 HMM、notifier、migrate、pgmap/test_hmm：当前32位VA和栈上warp需要低地址同址与持久执行状态；恢复不能重复已发生的副作用；维护控制不能排在暂停任务之后；notifier必须在返回前真正撤销旧访问。
- 设计逻辑VM版本/backing代次、任务期可撤销短pin与DMA映射、非阻塞notifier重试、mm退出、三层fence保留及完整错误终态。候选优化为稀疏驻留、有限补页聚合、8KiB表COW、采样LRU、防抖迁移，均需基线A/B，不声称已提速。
- 4B保留两周真实DEVICE_PRIVATE/migrate_vma/CPU回迁/解绑spike；指出本地释放回调为folio_free、PRIVATE PFN不是BAR/DMA地址。受限private配额与应急回迁页池明确额外RAM成本；若失败才用总计划允许的显式协议fallback，不能伪装成真迁移。
- 总计划仅增加导航链接，未改目标。更新README、路线、长期记忆、D028；检查相对链接/目录锚点/Markdown代码块及差异空白。本轮只写文档，未修改实现、未编译或运行阶段4验收、未commit/push。

## 2026-10-30：完成4A-1/2与4A-3最小路径

- 用户要求实施并配全面中文注释；中途主动中断后保留改动，收到“继续”恢复，未回退历史代码。新设备协议、执行器/VM、Linux主动镜像、测试和脚本均补调用上下文、地址、锁、引用、提交点和失败收尾说明。
- QEMU新增公共v3设备头及replay状态/实现，显式ABI1.2，v2 descriptor不变；持久warp/有限step、lane提交、副作用不重复、跨页访存预检查、COPY游标、有界fault queue/vector3、维护mailbox、token/epoch和执行/修复/总时限。默认1.0及仅GPUVM1.1保留。
- Linux最小路径仍用ABI1.1：低地址匿名私有登记/notifier、HMM/read-retry、局部短pin和DMA、同址临时SYSTEM根、同步USERPTR_COPY及QUERY；coherent x86_64/4KiB门禁。临时根不进planned，未完成依赖EBUSY；有界等待/撤销标志/ACK后unmap防排队旧根复活。
- 新测试真实抓到SoftFloat异常位被直接当RISC-V FCSR；修映射后又抓到旧自有NV测试同错期望1，改为ISA值16（官方测试未改）。预算测试误用尚未支持XOR，改现有ADD/JAL双页循环，保留TIMEOUT断言。静态复查补自身MMIO DMA reentrancy guard、queue reset/STOP BUSY与ENABLE收尾、真实args DMA读取，并新增4项回归；不声称已实际复现修复前宿主UAF。
- 最终设备17/17、14/14、49/49、35/35，合计115项；实际HMM guest11项+reset/unbind两组、三次三算子，guest/QEMU均0；旧cdev配套镜像回归均0。一次误选历史baseline镜像提前关机无RESULT，严格runner拒绝，换配套镜像后通过，失败保留。HMM开/关W=1、布局/双副本、14项host单测通过。
- HMM内核在linux-7.2/build-gpgpu-4a3，镜像独立且snapshot运行，不修改普通内核配置或基础rootfs。原始驱动证据在软件栈docs/实验记录/阶段4A3，设备/最终组合证据在阶段4A12；真实问题及复现入口见docs/03-实现与复审/阶段4-统一内存/阶段4A1-4A3实现记录.md和阶段4A3最小镜像实现记录.md。
- 已同步计划部分完成、README/ABI/UAPI/寄存器手册、路线、记忆与D029。4A整体未完成：4A-4自动fault worker、4A-5诊断压力、4A-6 managed/COW、4B仍待后续。当前普通HMM内核没有本轮KASAN/lockdep验收；不冒用历史证据。未commit/push。

## 2026-11-13：按用户要求提交4A-1/2与4A-3最小路径

- 软件栈提交 `cdcd653`：`feat(accel): 完成4A-3最小HMM镜像与用户内存接口`。包含主动userptr接口/短期租期、设备ABI头副本、测试脚本、中文注释、技术文档与原始验收证据；没有编译产物或镜像。
- QEMU提交 `6372678`：`feat(gpgpu): 完成4A-1/2协议与精确缺页恢复`。包含ABI1.2、持久执行/精确访存、fault队列/mailbox、35项自有测试、FCSR修复及中文注释；官方camp测题未改。
- GPU-guide同步提交4A–4B计划、部分完成状态、D028/D029、路线、记忆与本交接记录。4A-4自动补页及4B迁移仍未完成，不在本次提交能力中。
- 提交前核对39项源码和50项已归档证据hash一致，重跑布局/ABI头一致性与14项host单测通过，源码及暂存差异空白检查通过。17/14/49/35项设备与真实guest结果沿用已归档验收，本次没有重跑耗时guest或QTest。
- 历史manifest保留实际验收时的基线commit与dirty源码hash，不倒填本次提交号，不改原始日志换行。仅本地commit，没有push。

## 2026-11-13：完成4A-4同步DEMAND COPY自动缺页闭环

- 用户要求按计划实施4A-4并配详细全面中文注释。Linux接受显式设备ABI1.2，新增gpgpu_fault.[ch]、coherent FQ、第四路MSI-X/IRQ与轮询唤醒、HMM worker/remote GUP、DMA SYSTEM PTE、独立mailbox INSTALL_ROOT/RESUME。复用原scheduler/三层fence与唯一完成仲裁，没有重写QEMU执行器或官方测题。
- 正式入口复用48B USERPTR_COPY的DEMAND bit0，QUERY增bit5；只登记低地址匿名私有范围。预分配L2保持无效叶，每次只修复必需页，临时根不进planned，任务结束前停止/撤销ACK后归还pin/map。当前限同步COPY；通用异步userptr kernel、撤销后的透明继续与压力诊断仍待4A-5及后续。
- worker不用current->mm，mmget_not_zero临时保活并用remote GUP；HMM不持lease_lock，notifier对驻留撤销直接取消/停止，不等自身fence。记录必须匹配context/开始epoch/设备reset epoch/descriptor seqno/token；物理generation单独递增。IRQ只唤醒，FQ producer才是事实，ACK不恢复任务。FQ异常在观察时同锁捕获expected fence，防止误取消新任务。
- 实际编译遇release_pages与内核API冲突，改驱动前缀。源码复查修主动COPY超时被误改6秒、UFFD/GUP不可控等待、dirty-unpin与folio迁移锁反序；匿名写页额外PageAnon门禁、停止后无folio锁标脏/unpin，GUP NOWAIT并拒UFFD。未声称这些死锁在当前guest已复现，当前内核也未启用UFFD。
- 部署中实际发现命令行相对BUILD_DIR未被普通:=覆盖，MO落到内核build/build，find误选嵌套模块导致部署退出1。改override绝对化，基础部署固定树内模块位置，新部署再替换显式外部模块/导出cmp/depmod；清理本轮误生成的两个目录，补相对/绝对路径回归。失败后误跑旧镜像未计入最终验收；最终重新部署再验。
- 最终HMM开/关W=1编译，布局/双副本和26项host自测通过；设备官方17/自有14/GPUVM49/replay35共115项通过，QEMU工作树保持干净。最终ABI1.2真实21项处理修复569条，poll-only缺页IRQ557→557而数据正确，pin/map归零；旧主动11项/reset/unbind/四次三算子/卸载重载通过。另用同一最终镜像重跑ABI1.1三设备GPUVM/调度/算子及ABI1.0三设备BO/PRIME，三份guest/QEMU均退出0。
- 详细中文注释覆盖新传输层、对象/锁/引用、补页提交与失败清理、测试/脚本。ABI/UAPI、寄存器手册、README/计划/路线/记忆/D030同步。设计、真实问题和带注释手工命令在软件栈docs/03-实现与复审/阶段4-统一内存/阶段4A4缺页闭环实现记录.md；少量合并原始证据在docs/实验记录/阶段4A4。普通HMM内核无本轮KASAN/lockdep压力，不标4A整体完成。未commit/push。

## 2026-11-13：按用户要求提交4A-4

- 提交范围为软件栈4A-4代码、测试/部署脚本、中文注释、技术文档与验收证据，以及GPU-guide对应计划/状态/D030/交接记录。QEMU工作树没有新增改动，不创建空提交。
- 提交前逐项复核现有manifest的源码、产物与证据hash一致，重跑UAPI布局、ABI双副本一致性与31项主机自测（24个runner、3个性能parser、4个setup/MO路径测试）通过。新增提交前主机日志单独保存为`host-check-before-commit.log`；原归档日志的26项结果和manifest保持原样，不倒填历史数据。
- 真实guest三种ABI及115项QTest沿用已归档验收，本次提交未重复运行。只提交本地Git，不push；4A整体与4A-5诊断压力仍未标完成。
- 软件栈提交为`61c9ace`：`feat(accel): 完成4A-4自动缺页补页与原任务恢复`；GPU-guide以独立文档提交同步本轮状态。未包含模块、镜像或编译中间产物。

## 2026-11-14：完成4A-5并发撤销与错误终态

- 用户要求按计划实施4A-5，注释详细全面。当前同步DEMAND COPY已支持真实MM变化时QUIESCE/空叶PTE/INSTALL_ROOT全TLB失效ACK、先unmap/unpin再返回MM、后台等待失效结束并验证新VMA/实际R/W后RESUME原游标；非法VMA/权限、dying/mm退出、timeout/reset/unbind仍走统一错误终态。
- 新增范围generation/dying/kref；queued DEMAND根无物理页，启动时重基，planned不缓存userptr PFN。注销先在submit锁内临时get，再放锁取消，最后等userptr锁移除；不在持submit时等remove。worker不借current->mm，HMM/诊断门闩/fence等待不持SRCU，lease→短enter→ring保护硬件；remove先停止/ACK发布dma_stopped，再排空worker与租期、释放资源。
- 新增20项真实guest测试、root有界门闩和一次性注入，覆盖queued generation、pin/PTE/RESUME窗口、madvise/mprotect/munmap/fork COW、前缀不重复、注销、过期token、DMA/ACK失败、复位/超时、SCM_RIGHTS保留file的mm退出、SIGKILL、四进程各8轮storm、在途解绑及重绑实际数据。非阻塞探针直接调用真实callback验证false/不睡眠，不伪称完整MM core/OOM重试。
- 实际诊断失败：旧flags=0路径持lease做GFP_KERNEL页表/job分配，出现lease→fs_reclaim→MMU notifier→lease的lockdep循环。改为锁外准备/发布，内部start gate在锁下复查HMM再放行，caller/job双引用覆盖先free_job竞争；未关闭lockdep或滥用紧急内存。实际解绑挂起：初版收尾嵌套enter失败后等dma_stopped，而remove正等原外层SRCU。主动路径改为沿用已有保护；DEMAND才重新enter或等停止事实。两份首次原始失败串口保留，最终不计入通过证据。
- 独立新内核linux-7.2/build-gpgpu-4a5-debug启用HMM/KASAN/PROVE_LOCKING/DEBUG_ATOMIC_SLEEP，普通与诊断各20项，随后完整21/11项、reset/unbind、四次算子和模块重载均通过，无本轮内核告警，guest/QEMU均0。最终普通镜像另跑ABI1.1主动路径及ABI1.0三设备BO/PRIME兼容，均0。设备官方17/自有14/GPUVM49/replay35共115项重跑通过，官方测题和QEMU源码未改。
- 普通HMM/诊断/无HMM三份外部模块W=1通过；布局/ABI副本、34项host自测通过。最终UAPI注释修正后重编，三份ko与已验收版本hash逐字节相同。代码、头、测试和脚本补中文上下文/锁序/引用/提交点/失败回滚注释。报告在软件栈docs/03-实现与复审/阶段4-统一内存/阶段4A5并发撤销实现记录.md，独立少量证据在docs/实验记录/阶段4A5，manifest保留实际HEAD/dirty/hash，不改历史记录。
- 已同步计划/项目书当前状态、README/UAPI、路线/记忆/D031。当前只交付同步路径，通用异步userptr kernel、4A-6 managed runtime/页表优化、4A-7收尾及4B仍待后续；4A整体不标完成。本轮未commit/push。

## 2026-11-14：按用户要求提交4A-5

- 提交软件栈并发撤销/恢复、generation/kref/start gate与SRCU收尾修复、中文注释、测试/脚本、技术文档和原始验收证据；GPU-guide另提交计划/项目书状态、D031、路线/记忆与交接记录。QEMU没有新增改动，不创建空提交。
- 提交前复核manifest中89项源码、15项产物、17项证据hash全部一致，重跑布局/ABI副本一致性及34项主机自测通过。普通/诊断20项、完整21/11项及旧ABI兼容、115项QTest沿用已归档验收，本次没有重复运行guest或设备测试。
- 历史manifest保留验收时真实HEAD/dirty和hash，首次lockdep/SRCU失败日志保持原样；不提交ko、镜像或编译中间产物。只做本地Git提交，没有push；4A-6/7与4B仍待后续。
- 软件栈提交为`b9eb85a`：`feat(accel): 完成4A-5并发撤销与错误终态`；GPU-guide以独立文档提交同步本轮完成状态。

## 2026-11-14：完成4A-6/7 managed runtime、异步kernel与全门禁

- 按用户要求完成4A-6/7，新增/修改的KMD、runtime、测试、脚本均补中文所有权/锁序/提交点/失败回滚说明。原96B SUBMIT以MANAGED和注册ID扩展，QUERY72B、设备ABI1.2不变，驱动新增bit6；一个提交一个范围，最大1MiB、低于2GiB，全设备一个managed租期，EBUSY背压。
- heap lease由job所有并额外kref保活范围；单名额semaphore允许提交者取得/job worker归还；fault_lifetime_lock保护detach/free/remove检查。原syncobj/sync_file/硬件终态仲裁不复制，done之前归还全部pin/map。remove先停止DMA、排空worker并剥离异步硬件租期，不等待可能阻塞于外部依赖的job最终free。注销/close/MM退出取消后移除notifier，queued无物理PTE。
- runtime提供ManagedAlloc/Free/Register/Unregister/LaunchManaged；自有低地址arena容纳多个数组，普通BO在高半GPUVA。真实COMPUTE fault复用HMM/remote GUP/序号校验；1/4/16页必需优先、VMA边界停止，可选准备失败降级，但INSTALL_ROOT ACK失败即使邻页也EIO/reset。L2 COW共享未变表，修改前独占复制，分配失败回滚；默认off保留全根基线。
- 真实首轮失败为THP关闭时MADV_NOHUGEPAGE返回EINVAL导致ManagedAlloc误拒绝，保留原始串口并修复；源码审计另防住异步mutex跨线程解锁、主动COPY/managed等待环、queued任务拖住unbind、可选预取吞ACK错误、部署旧ko和只数性能行的假完整性。分别注明实测失败/诊断注入/源码审计，不编造堆栈。
- 普通及独立HMM+KASAN/lockdep各通过vector1057、ReLU67、GEMM8×8、外部Register和17项异步生命周期；随后完整20/21/11项和旧算子/生命周期回归，无内核告警，guest/QEMU均0。性能216样本逐页非幂等两遍RMW、guard和pin/map归零；顺序1MiB window1/16 fault256/16，最终三轮median约39.80/14.85ms；随机访问有额外HMM成本，COW少8KiB但耗时收益不稳定，不默认启用。
- 最终全门禁4A7_ALL=PASS：官方17题100分、阶段1 14、GPUVM49、replay35；旧accel ABI1.0及ABI1.1完整3F（PRIME/调度/GPUVM/fd耗尽/独立fence/32位DMA mask/多进程），旧cdev完整阶段2。普通/诊断/无HMM模块W=1、布局/ABI副本与host自测通过；完整原始证据/hash见软件栈docs/实验记录/阶段4A6，报告docs/03-实现与复审/阶段4-统一内存/阶段4A6-4A7实现记录.md。
- 更新计划、项目书状态、双仓README、UAPI、路线/记忆/D032。4A限定低地址路径完成，不声称多独立范围同时提交或64位SVA；4B未开始。本轮未commit/push。

## 2026-11-14：按用户要求提交4A-6/7

- 软件栈本地提交为`0143740`：`feat(accel): 完成4A-6/7受管内存计算与全阶段验收`，包含managed异步计算/短租期、有限补页/L2 COW、runtime、中文注释、测试脚本、技术记录及独立验收证据；未提交ko、镜像或编译中间产物。
- 提交前核验原manifest的130项源码、17项产物、26项证据hash一致；重跑UAPI布局/ABI副本和40项主机自测（30 runner、3旧性能、3新性能、4 setup）通过。双内核17项、216性能样本、115项QTest和旧accel/cdev沿用本轮最终归档结果，本次提交未重复运行guest。
- 保留验收时HEAD/dirty及原始日志字节，不把提交后的HEAD倒填manifest；串口原始CRLF/空白保留，源码与文档单独通过差异空白检查。修正文档当前主线的生命周期数量为17，本文追加提交交接，不改历史证据。
- GPU-guide独立提交计划/状态、D032、路线/记忆及交接记录。QEMU无新增改动，不创建空提交。仅本地commit，没有push；4B尚未启动。

## 2026-11-14：完成4B-0单页真实迁移可行性门禁

- 用户要求完成4B-0并详细全面写中文注释。本轮新增QEMU可选单页维护通道（MAINT bit10，仍ABI1.2）、KMD gpgpu_private.c/h、64B root实验ioctl/驱动bit7、独立配置/构建/部署/严格解析脚本及中文技术报告；实验默认关闭，不改官方测题，不自动commit/push。
- PRIVATE PFN只作CPU MM身份；数据真正存于共用drm_mm分配的4KiB VRAM槽。原系统页DMA-map/H2D完成后才migrate_vma提交，CPU普通load/store经migrate_to_ram与预留目标D2H回迁，不保留有效shadow。一个数据槽、一页回迁保底，消费后下一次迁入前补足。申请2MiB身份区间实际扩128MiB，struct page按实际跨度估算约2MiB。
- 维护命令独立于暂停ring/PC/token，最多4KiB同步结束；6项QTest含Bus Master、参数边界、自身MMIO DMA错误传播/恢复、暂停COMPUTE仍进展且非幂等前缀一次。设备维护XOR32只证明最新VRAM内容，不冒称SIMT PRIVATE GPU PTE已接通。
- 页引用/module/mmgrab/DRM及allocator寿命明确分开；MM回调锁序mmap→txn、不分配目标、不等待原job；迁移失败始终finalize。正常unbind先按PFN回迁已关闭fd仍存的VMA，再unplug/拆pgmap。full reset驻留时EBUSY。极端永久故障隔离回收只作源码审计；cleanup_once防pending/running竞争双排回收，未伪称已实测物理热拔。
- 真正失败与复盘：新C文件混用局部REG_CAPS别名导致首次内核构建失败；初版struct page估算按申请值低估实际资源；QTest父过滤器1..0被n!=6门禁拦住；自身MMIO被QEMU框架阻止返回DMA_ERROR而测试误要求DONE；首次新debug后缀被4A6当普通模式跑性能，host虽见guest/QEMU0仍严格拒绝。已修复、重跑，保留首次日志而不改成全绿。
- 独立普通及HMM+DEVICE_PRIVATE+KASAN/lockdep两内核均通过14项（整页/guard往返、设备新内容、显式回迁、close/munmap/exit、3种注入、32次复用、full reset保护、无fd解绑/重绑、预算/参数、CPU D2H失败SIGBUS、unbind瞬时失败重试、未触达零页设备写入往返），以及原版HMM PRIVATE的migrate/migrate_fault/migrate_release三项无skip。之后完整旧4A算子/17生命周期/20并发/21缺页/11主动与重载门禁通过。诊断模式正确跳过性能，无本轮BUG/WARNING/KASAN/lockdep告警；guest/QEMU均0。
- 官方17题100分、阶段1 14、GPUVM49、replay35、维护6共121项通过；布局/ABI v4双副本、43项host自测、普通/诊断和无DEVICE_PRIVATE旧内核模块W=1通过。本轮未额外重复legacy cdev完整guest，保留前轮已冻结证据；新QEMU默认关闭扩展的设备基线已实际重跑。统一入口4B0_ALL=PASS，独立新镜像/内核不覆盖4A历史。
- 结论继续受限真迁移，4B-0完成；4B-1至4B-6、正式SIMT PRIVATE映射/批量/超售/LRU/fork-COW/OOM完整压力未完成。报告在软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B0真实迁移可行性报告.md，原始证据在docs/实验记录/阶段4B0；已同步README/UAPI/寄存器手册/计划/路线/记忆/D033。

- 最终源码审计增加PRIVATE folio保守dirty标记，避免依赖原CPU页写脏；第14项覆盖未触达匿名零页。按最终代码重跑双内核完整门禁，4B0_ALL=PASS；这不等同swap压力已验证。

## 2026-11-14：按用户要求提交4B-0

- 软件栈本地提交`a9bb21a`：`feat(accel): 完成4B-0单页真实显存迁移可行性验证`，包含PRIVATE单页路径、中文注释、测试/构建脚本、问题报告和独立验收证据。
- QEMU本地提交`ce69ddb`：`feat(gpgpu): 完成4B-0独立维护DMA与单页设备验证`，包含维护扩展协议、设备实现和6项自有QTest，官方测题未修改。
- 提交前复核冻结manifest的164项记录、17项产物、18项证据hash，重跑布局/ABI副本与43项host自测通过；双内核14项、3项HMM与121项QTest沿用本轮最终全门禁结果，本次未重复启动guest。
- 原始日志与manifest保留验收时HEAD/dirty，不倒填提交后的HEAD；manifest中的本机Python缓存记录保留为当时快照，但缓存本身不入Git，模块/镜像/编译中间文件亦未提交。本文追加提交交接，不改旧验收身份。
- GPU-guide另以文档提交同步计划、项目书、路线、记忆和D033。只做本地commit，没有push；4B-1至4B-6仍待后续。

## 2026-11-14：完成4B-1/2有界多页所有权与真实双向迁移

- 按用户要求新增gpgpu_migrate.c/h、112B特权迁移ioctl/16B逐页结果/驱动bit8、中文注释覆盖代码/测试/脚本。private_migrate默认关闭，与原private_spike互斥；不改官方测题、原QUERY/SUBMIT布局或设备ABI，不自动commit/push。
- 默认8MiB VRAM/同量应急RAM保留池，普通BO共用drm_mm，bitmap分槽/PFN索引/(mm,VA)哈希、状态与接纳代次。64页/VMA分段三阶段与逐页部分成功；CPU回迁不访问源VA、不GFP分配、不等原job。MM最终归还、module/mm/DRM引用与正常解绑收尾明确。
- 测试零页、dirty、只读/PROT_NONE、真实FOLL_PIN、五类逐页失败含设备真实不可达DMA、COW/fork前后、同VA不同mm、CPU并发32轮、2048页满配额与普通BO、跨页CPU写、close/正常unbind。owner自通知照常触发旧userptr撤销，真实HMM DEMAND COPY先回迁再走SYSTEM；不称为SIMT PRIVATE PTE。
- 真实首次失败：辅助函数copy_page与x86同名函数冲突；本地已用folio_mapcount而非page_mapcount。均保留构建日志并按本地API修正。
- 初版25题两内核通过后，源码复查新增mremap旧VA复用测试，真实抓到旧缓存身份未拒绝诊断写，guest失败但QEMU退出0，host正确拒绝。修复XOR/INSPECT/幂等迁入根据实际PTE/PFN核验，未能隔离时UNRESOLVED；第26题另覆盖旧VA新RAM真实pin不能误报已驻留。源码审计的COW风险与实际mremap重现分开写，不编造失败。
- 最终RUN_DIR为gpgpu-accel/build/4b12-final-pfn，4B12_ALL=PASS。普通/实际HMM+DEVICE_PRIVATE+KASAN/lockdep各26题，随后旧spike14/HMM3/完整4A门禁通过；普通216样本仅为旧回归，不声称PRIVATE性能收益。121题QTest、布局/ABI副本及46项host自测、三种模块W=1通过。
- 复用4B0已完整构建的两实际内核；新4b12模块/镜像/日志独立，不改旧manifest或历史日志。本轮未额外重复legacy cdev完整guest。实现/问题/运行命令见软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B1-4B2实现记录.md，证据目录docs/实验记录/阶段4B1-4B2。
- 已同步计划、项目书、路线/记忆、双仓README、UAPI及D034。4B-1/2完成有界MM/存储迁移事务；4B-3至4B-6、PRIVATE GPU PTE/按需迁入、LRU/超售/runtime及完整OOM/物理故障压力保持待后续。

## 2026-11-14：按用户要求提交4B-1/2

- 软件栈本地提交`ab014cf`：`feat(accel): 完成4B-1/2多页所有权与批量真实迁移`，包含8MiB页池、逐页批量事务、实际PTE身份修复、中文注释、测试/脚本、技术复盘及独立原始验收证据。
- 提交前核对冻结manifest的172项源码、18项产物、15项证据hash全部一致；重跑UAPI布局、ABI副本和46项主机自测通过。双内核各26项及旧回归/121项QTest沿用本轮最终全门禁结果，本次未重复启动guest。
- 历史manifest保留验收时HEAD/dirty与原始日志，不倒填提交后的HEAD；不提交模块、镜像或编译缓存。本文只追加提交交接，不改旧验收身份。
- GPU-guide另行提交计划/项目书/路线/记忆/D034及交接。QEMU本轮无改动，保持`ce69ddb`，不创建空提交。只做本地commit，没有push；后续能力边界保持原样。

## 2026-11-14：完成4B-3/4采样LRU与迁移生命周期门禁

- 按用户要求实现4B-3/4，并为设备/KMD/测试/脚本补详细中文注释。QEMU可选访问位图/bit11，ABI仍1.2；KMD migration_lru默认关闭，新增136B策略ioctl/驱动bit9，旧112B以ALLOW_SYSTEM选择软策略，严格ENOSPC保持不变。
- 位图在真实VRAM访问含TLB命中和维护XOR置位，迁移/probe不标热；原子取走清零、复用单槽W1C。KMD采样MRU/LRU、90%/75%默认水位/128扫描、1/4/16窗口、防抖、CPU域fallback；实际GPU DEMAND COPY验证混合/回退范围可用，不冒称PRIVATE GPU PTE。
- CPU回迁使用预留目标、不GFP/不等原job。受控补充分配失败不破坏已接纳页回迁保障；CPU门闩确定reset/unbind竞争；实际不可达DMA一次/持续失败验证SIGBUS、三轮错误后隔离、模块保活、最后VMA及旧pgmap资源回收。SIGKILL、跨file、多进程反复超配额和三次重载通过。
- 三次真实失败：8项新QTest抓全局RESET漏清访问位0x18；永久失败隔离后旧DRM保活导致新minor1，测试硬编码accel0而ENOENT；1页预取窗口可选提交拒绝后槽被复用，ioctl末尾旧record指针串成新GPU状态。分别补全局reset清理、动态单设备节点发现、逐窗口finalize后结果值快照，保留原始失败，不编造UAF/数据损坏。
- 最终RUN_DIR=gpgpu-accel/build/4b34-accepted，4B34_ALL=PASS。普通与实际HMM+DEVICE_PRIVATE+KASAN/lockdep各18项/三次重载；随后旧26/14/HMM3/完整4A通过。129题QTest官方100分，布局/ABI副本与49项host自测、普通/诊断/无DEVICE_PRIVATE模块W=1通过。
- 原始计数：256页/64页配额，90%/50%压力设置，窗口末驻留48、实际淘汰208，H2D1048576/D2H851968字节（最后CPU校验之前）；4页交替访问防抖开/关额外H2D0/16384。非物理GPU性能声明，旧216性能样本仅完整性回归；新完整性能矩阵在4B-5。
- 内核复用4B0真实构建，所有新模块/镜像/日志独立；历史manifest不改，不额外重复legacy cdev完整guest。报告软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B3-4B4实现记录.md，证据docs/实验记录/阶段4B3-4B4；同步两仓README/UAPI/寄存器手册/项目书/计划/路线/记忆/D035。
- 本轮不自动commit/push。4B-5/6、PRIVATE GPU PTE/按需GPU迁入、正式runtime/完整性能矩阵仍未交付；受控分配/模型DMA故障不能冒称全局OOM/物理热拔无损。

## 2026-11-14：按用户要求提交4B-3/4

- 软件栈本地提交`a147ab6`：`feat(accel): 完成4B-3/4采样LRU与迁移生命周期压力验证`，包含策略/生命周期代码、中文注释、测试/脚本、三次真实问题复盘及独立原始证据。
- QEMU本地提交`366fcdb`：`feat(gpgpu): 完成4B-3访问位图与真实访存采样`，包含可选访问位图、TLB命中数据访问置位、全局复位清理和8项自有QTest；官方测题未改。
- 提交前核对冻结manifest的181项源码、19项产物、14项证据hash一致，重跑布局/ABI副本与49项host自测通过。双内核各18项/三次重载、旧回归与129项QTest沿用本轮最终全门禁结果，本次未重复启动guest。
- 验收manifest保留当时HEAD/dirty和原始日志，不倒填提交后的HEAD；未提交模块、镜像或编译缓存。本文只追加提交交接，不修改历史验收身份。
- GPU-guide独立文档提交同步计划/项目书/路线/记忆/D035及交接。仅本地commit，没有push；4B-5/6与PRIVATE GPU页表等后续边界保持原样。


## 2026-11-14：完成4B-5/6 PRIVATE应用与交付

- 按用户要求完成PRIVATE GPU PTE、GPU fault按需迁入、runtime预算查询/PRIVATE预取/SYSTEM同步回迁及两种PRIVATE三算子；新增和修改的生产代码/测试均补中文说明，重点是MM身份、地址域、锁序、两类页引用与ACK后释放。
- 真实7项PRIVATE叶已发布的生命周期、普通及实际KASAN/lockdep、旧18/26/14/HMM3/完整4A通过；129题QTest（17/14/49/35/6/8）和官方100/100不回退，QEMU源码/官方测题均未改。
- 972+270普通内核三轮性能完整，整页1MiB分16页dispatch守既有门限，16MiB拒绝。记录CPU/wall/初始化/预取/校验、真实H2D/D2H、fault/HMM/PTE/TLB、引用归零和median/p95；防抖省流量未缩短wall、超售预取更慢，负结果保留。
- 57项Python日志/布局副本自测，runtime原完成契约及新增范围/方向/部分成功契约通过；普通/诊断/无DEVICE_PRIVATE模块W=1，旧accel ABI1.0/1.1与legacy cdev本轮重新启动通过。
- 实际失败记录：冷却策略导致SYSTEM而功能题错误要求PRIVATE；旧题输出重复令严格host拒绝；解绑后才导出sync_file得ENODEV；1MiB单任务整页扫描失败，改分片计全部提交成本。报告含原始失败、因果区分、手工lspci/sysfs/debugfs命令及源码路线。
- 最终cmp发现Linux安装源UAPI仍是旧镜像，补4B56增量部署同步并实跑headers_install；归一guard后核对全部字段一致，header-sync.log独立记录，冻结入口校验副本。
- 新报告/性能/配置/hash/日志在软件栈docs/03-实现与复审/阶段4-统一内存/阶段4B5-4B6实现记录.md与docs/实验记录/阶段4B5-4B6；历史manifest保留原HEAD/dirty。更新本仓计划/项目书/README/路线/记忆/D036。未自动commit/push，不启动下一阶段。


## 2026-11-14：按用户要求提交4B-5/6

- 软件栈本地提交`caf3949`：`feat(accel): 完成4B-5/6真实显存算子与运行时预取`，包含PRIVATE页表/按需迁入、runtime、中文注释、测试脚本、实际问题复盘及文本验收证据。
- 提交前核对193份源码、24项产物、24项冻结证据hash全部一致，重跑57项Python自测/布局与ABI副本检查，以及runtime完成和managed契约测试通过。普通/诊断guest、129项QTest和旧accel/cdev采用本轮已通过的完整验收结果，本次未重复启动guest。
- 原始串口日志保留CRLF/空白和全部原始字节，不为格式检查改写冻结证据；源码和文档空白检查通过。模块、镜像、编译缓存未纳入提交。
- GPU-guide同步提交阶段计划/项目书/路线/记忆/D036和本条交接；QEMU仓库无新增改动。manifest保留验收时HEAD/dirty，不倒填提交身份；本文仅追加提交记录。
- 本次仅本地commit，没有push，不启动下一阶段。


## 2026-11-15：4A–4B整阶段复审与补齐

用户要求逐项审查阶段计划、补全遗留、review设备/驱动/runtime/脚本并增加中文注释。当前入口是GPU-guide，旧GPU实验路径不再使用。发现并修复runtime LOST后已有arena仍可分配、空任务表假同步及权限错误分类；源码审计收紧PRIVATE_COMPUTE条件。HMM先判断backing，热PRIVATE省去重复迁移准备，冷页一次尝试后重取快照。新增4项真实竞争/权限/回迁测试与6条A/B，补memory trace与无丢失/顺序检查。

完整门禁曾实际抓到旧Python负例依赖set顺序导致替换失败，已修复并跑六种hash seed；新测试同名头文件搜索顺序错误也保留原文。探索过程未冻结成正式证据；最终目录4ab-review-final-v2，最终结果见软件栈docs/03-实现与复审/阶段4-统一内存/阶段4A-4B复审记录.md及新实验记录。同步计划首页/草案/构建入口，历史阶段记录和manifest不改。本轮不自动提交或启动下一阶段。

本轮最终全门禁4B56_ALL=PASS：71项Python/布局副本、runtime两组、129QTest、普通/诊断、无PRIVATE/无HMM及旧accel ABI1.0/1.1/cdev真实回归通过；迁移972+270、新热页6、旧4A216性能样本。热页16次准备降至0，但不声称稳定时延收益。普通/诊断各33条内存trace无丢失且顺序检查通过。源码/产物/日志独立冻结到软件栈docs/实验记录/阶段4A-4B复审，未自动commit/push。


## 2026-11-15：编写4A–4B完整总结学习报告

- 按用户要求汇总各实现包与最终复审，新增软件栈`../05-项目总结文档/10-阶段4A-4B任务总结报告.md`，含目录、术语/地址域、任务演进、架构、三条执行链、引用/锁序、亮点与代价。
- 重点展开FCSR共同错误、lockdep回收循环、SRCU解绑等待环、queued租期、mremap身份、窗口结果复用、PRIVATE快照/槽复用、COW权限、ACK失败、回迁保底、隔离minor与RESET等问题；runtime/测试/交付另有复盘与原文链接。区分真实失败、源码审查、错误注入、工具集成，不编造事故。
- 附host/guest明确区分且逐项注释的lspci/sysfs/proc/devmem/debugfs/trace、算子/轮询/生命周期和完整门禁命令；新增可复制的单页加一示例，实际使用Buildroot工具链-Werror编译通过，未将示例写入guest运行。
- 功能/性能引用11月15日最终冻结门禁：129QTest、71Python、普通/诊断及旧链路、1464条含旧4A性能样本；不把本次文档检查冒充重复功能验收。同期更新双方README/技术及总结索引/计划与记忆。
- 本次仅编辑文档；核对本地文件/章节链接、13个shell块语法与示例编译，历史证据原文及manifest保持不变，未commit/push。

## 2026-11-15：按用户要求提交4A–4B复审与学习总结

- 软件栈提交`513d503`：`fix(accel): 完成4A-4B复审修复与学习总结`，包括LOST/能力/热页修复、内存trace、新回归、中文注释、完整学习报告及文本证据。
- QEMU提交`4f0e788`：`docs(gpgpu): 补充精确重放与访存保护中文注释`；仅注释，无设备行为或官方测题修改。
- 提交前重跑71项Python、布局/ABI副本与runtime两组契约通过；136份代码/脚本、26项产物及28份定稿证据hash一致。完整guest/QTest/性能采用本轮已冻结的通过结果，本次未重复运行。
- 原始串口字节原样入库；编译产物未提交，历史manifest保留验收时HEAD/dirty，不倒填提交身份。GPU-guide同步提交计划、决策、路线、记忆和索引。
- 本轮仅本地commit，未push，不启动下一阶段。

## 2026-11-15：制订阶段5A–5B实现计划，跳过4.5

- 用户要求保持项目计划书目标、跳过4.5，设计简单架构及算法/性能亮点。新增[阶段5A–5B实现计划](10-阶段5A-5B实现计划.md)，620行，含目录、术语、实际代码缺口、执行/所有权、数值契约、模型容量、16个实现包和验收清单。
- 核对backend/core/runtime/scheduler/GPUVM与4A–4B证据，明确RV32数学ISA缺口、64B参数、64MiB显存、GEM配额、1MiB managed和跨job租期。设计版本化可执行kernel包、统一访存、有界step/恢复游标；量化/在线attention/静态内存计划/权重流式有独立A/B与停止条件，不承诺未经测量的倍率。
- 查阅官方Qwen配置/实现、SDPA约定、attention论文和量化/权重格式资料，加入直接来源链接；固定模型版本/hash、GQA/KV/tied weights、2GiB量化预算、逐层/teacher-forcing与至少8 token门禁。未下载模型，未锁定尚未选择的模型revision。
- 计划单列提交前PTE准备：PRIVATE驻留预取不能冒充fault下降；既有短租期不改成永久pin。该项、fast和全部5A/5B均为待实现；Vortex明确跳过，非已完成。
- 同步README、项目计划书执行说明、路线图、项目记忆及D038。检查25个本地链接/目录锚点、1个shell块语法、16项未完成清单、容量公式和git diff空白通过。仅修改指南文档，软件栈/QEMU工作区干净，未运行功能回归或自动commit/push。

## 2026-11-15：先规划5P动态显存配置，不修改代码

- 用户质疑64/512MiB容量方案，明确选择启动时可配置几GiB显存、宿主按实际访问分配，随后要求先写独立前置计划。此前仅检查源码，没有设备/驱动/runtime修改。
- 新增[阶段5前置-GPGPU动态显存配置实现计划](09-阶段5前置-GPGPU动态显存配置实现计划.md)，规划5P-1至5P-7：契约、稀疏backing/reset、动态位图/高位访存、安全BO零化与配额、runtime storage/view、真实guest/RSS/压力、文档交付。首版容量暂定64MiB–16GiB，非运行中热扩容；所有项未完成。
- 记录实际缺口：全局memset会触碰所有页、BO的memset_io不能直接删除、访问位图只覆盖64MiB、per-file128MiB、SYSTEM256MiB与runtime普通GPUVA仅2GiB。分离物理容量和寻址窗口，保留PRIVATE池/应急RAM限额，详细规划失败清理与数据隔离。
- 同步5A–5B为容量感知的常驻/窗口/流式策略，64MiB保留压力基线；更新README、项目书、路线图、记忆、D039。两个计划共52个本地链接/锚点、4个shell块语法、7个前置实现包/未完成项、位图公式检查通过；git diff空白检查通过。
- 软件栈与QEMU工作区仍干净；未构建、未运行功能测试、未commit/push。本轮只交付计划，等待用户另行指定实施包。

## 2026-11-15：完成阶段5P可配置显存与稀疏存储

- 用户授权按前置计划完成实现，继续保持跳过4.5。设备实现64MiB–16GiB size属性、Linux匿名按需backing/全局discard、动态访问位图、显式ABI1.3/bit12同步零化邮箱；reset清零失败关闭数据入口。默认64MiB和旧ABI行为保留，官方测题未改。
- KMD新增容量相关VRAM配额、56B MEMORY_INFO/驱动bit11，SYSTEM/PRIVATE应急配额独立；大BO先预留区间、分段清零确认再发布handle，错误退账。runtime新增storage/view，64位物理offset通过既有32位GPUVA窗口使用，旧Malloc和managed1MiB范围不扩。
- 新测试/部署/门禁/冻结脚本均有中文注释。真实guest覆盖64MiB/1/8/16GiB、8GiB实际KASAN/lockdep、高位COMPUTE得到42、窗口重绑、跨file复用读零、清零中段错误和解绑；旧ABI1.2 PRIVATE与高端池offset=0x1fffc0000的CPU回迁/算子通过。另用旧内核/镜像验证cdev ABI1.0 BO/DMA/COMPUTE与timeout/reset smoke通过。
- 最终全门禁目录软件栈gpgpu-accel/build/5p-final-v3，5P_ALL=PASS。三轮64MiB/1/8/16GiB命名显存VMA初值Rss+Swap=0，实写64MiB约64MiB驻留，reset后0；256/512MiB和2/4GiB补充测试通过。129QTest、原71Python/布局/副本与新56B布局、runtime两组、普通/诊断/无HMM W=1模块、legacy runtime通过。
- 实际问题包括缺madvise头、内核旧安装UAPI抢先命中、insmod缺依赖、debugfs未挂载、清零EIO误期待IO以及QTest socket沙箱限制；前四类修复、LOST合同沿用、获权限运行QTest。失败原文/最终日志见软件栈docs/实验记录/阶段5P；164代码、8产物、19正式日志hash与补充清单独立冻结，早期未保留的构建失败如实说明。
- 更新指南计划/5A依赖/路线/记忆/D040和软件栈ABI、寄存器、README、实现记录。未进入5A/Qwen、未commit/push；不宣称在线热扩容、GPUVA64位、任意SVA或宿主OOM无损。


## 2026-11-15：编写阶段5前置完整总结学习报告

- 按用户要求新增软件栈`../05-项目总结文档/11-阶段5前置任务总结报告.md`，含小目录、容量/五种地址、5P七包、设备backing/reset/位图、KMD零化/锁/配额、runtime storage/view与源码阅读路线。
- 重点展开madvise声明、UAPI头搜索顺序、Unknown symbol依赖、debugfs路径缺失、清零EIO到DEVICE_LOST、QTest socket权限，以及审查发现的全量memset风险、大BAR/GPUVA区别、RSS与Swap/高位测试。保存失败直接链接；未保留的早期日志不冒称原文存在。
- 附10组带中文注释的shell操作：部署、完整交互启动、lspci/sysfs、动态64位BAR0只读devmem、真实高位kernel、proc/debugfs、host smaps、故障/诊断与全门禁；分别说明能证明和不能证明什么。细化实际4GiB偏移、PRIVATE高端池和三轮内存结果，不编造吞吐收益。
- 同步软件栈README/技术索引/总结索引、简要实现记录，以及指南README/前置计划/记忆。核对45个本地链接/锚点、10个shell块语法；164份源码、8产物、19正式日志及6补充证据hash一致，历史manifest/串口原文不改。
- 仅文档改动；不改功能、不重复guest回归、未commit/push、未进入5A。所有功能结论引用既有冻结5P验收。

## 2026-11-15：按用户要求提交阶段5P及学习报告

- QEMU提交`a626f56`：`feat(gpgpu): 支持可配置大显存与稀疏存储`，包含容量、backing/reset、动态位图、ABI1.3零化与错误注入，官方测题未改。
- 软件栈提交`b436bb9`：`feat(accel): 完成5P大显存驱动运行时与学习总结`，包含KMD/runtime、中文注释、测试/脚本、协议、完整学习报告和原始文本证据。
- 提交前重跑host自测/布局/ABI副本与runtime两组契约通过；164份代码、8项产物、19正式日志与6补充日志hash一致。完整guest、诊断内核、旧链路和129QTest使用已冻结最终5P门禁结果，本次不重复运行。
- 暂存的28份证据目录文件与工作区原始字节一致；未纳入模块/镜像/编译缓存。历史manifest不改、不倒填提交身份。
- GPU-guide本次同步提交5P与5A–5B计划、执行状态、索引、D038–D040和交接。本轮仅本地commit，未push，未启动5A。


## 2026-11-15：完成5A-1契约、数据格式与容量探针

- 用户要求完成5A-1并写详细全面中文注释。新增计算包ABI1.0公共头/设备副本、64B头与args、84B DEMO_ADD1完整字节登记、12个ID（仅1可执行）、native tensor布局/溢出/别名校验、数据/误差/预算/benchmark JSON与独立编码检查。
- QEMU显式experimental-kernel-abi、compute-backend=builtin（默认），fast/unknown明确拒绝；设备ABI仍1.3，设备bit13/只读0x08c0–0x08dc。replay首个step经GPUVM识别/完整校验包与args，错误与真实fault分类分开；默认旧路径与官方测题不改。中文注释说明字节序、单位、借用寿命、预留和未来fast边界。
- KMD新增驱动bit12和56B COMPUTE_INFO，不改旧72B QUERY；探针实际列出容量/配额，明确软件普通GPUVA窗口2GiB/managed1MiB。ops产物全部进build，独立5A1镜像不覆写5P输入。
- host契约/格式/字节/副本/只读能力/后端负例、普通与实际KASAN/lockdep各9项真实guest、缺cap拒绝、16GiB探针通过；新包跳64B头由builtin执行41→42，7项坏包/args失败，普通无头程序仍42。129项原QTest、旧71host/布局、runtime两组、普通/诊断/无HMM W=1及legacy构建通过。
- 首次DEFINE_PROP_STRING错误使用第四个默认值参数，查当前树宏后改三参数，NULL有效选择builtin；失败原文已保存。额外审查避免用历史sticky error猜当前包失败，是审查修正而非真实数据损坏事故。
- 证据软件栈docs/实验记录/阶段5A1冻结26代码/配置、10产物、15原始日志；旧5P正式日志hash不变。协议/实现记录/README与计划/路线/记忆/D041同步；46本地链接/锚点、3组shell块、代码/产物/日志hash及diff空白检查通过。
- 5A-1完成；5A-2数学/ISA、5A-3fast和后续算子未启动。GEMM等ID及浮点阈值只是保留/规范，不虚报执行支持或性能；候选JAL前缀可读性、builtin代码不可并发改写和fast持久快照边界已写明。未commit/push。

## 2026-11-15：按用户要求提交5A-1

- QEMU提交`dff3dd1`：`feat(gpgpu): 接入5A-1计算包契约与能力查询`，包含显式能力、包/args校验及builtin/未实现后端选择规则；官方测题未改。
- 软件栈提交`a3bd9cf`：`feat(ops): 完成5A-1计算契约与容量探针`，包含公共头、tensor/schema、数据预算、KMD查询、中文注释、真实测试、脚本与文本证据。
- 提交前重跑ops契约/字节/格式/副本、原host自测/布局与runtime两组契约通过；26份代码配置、10项产物、15份日志hash一致。完整guest、诊断内核和129QTest采用本轮已冻结结果，本次未重复运行。
- 17份证据目录文件暂存字节与原文一致，构建产物未入库；历史manifest不改、不倒填提交身份。GPU-guide同步提交计划/进度/入口/D041与本条交接。
- 本轮仅本地commit，未push；5A-2及后续未启动。


## 2026-11-15：完成5A-2数学/ISA与5A-3 fast最小闭环

- 按用户要求给实现、公共头、汇编、测试和脚本补详细中文注释；跳过4.5、只完成本次5A-2/3，不自动进入5A-4或提交。
- 补SoftFloat fsub/fdiv/fsqrt、符号/位搬运与最小RV32I位操作/AUIPC；固定GCC13.3/binutils2.42、RV32IMF/无RVC/松弛/融合、最终反汇编/重定位/零栈报告、机器码和数学hash。exp/SiLU/归约与独立double，IEEE常量/舍入/fflags边界通过。
- 新fast使用完整包登记/持久快照、单输出tile/K/读写阶段、页内统一访存、固定对象/双预算，复用原queue/replay/IRQ/fence。mask builtin0x1007/fast0x1006，新增ID13 vector，2/3矩阵启用；公开计数/进度，普通RV32有计数fallback。
- 实际qNaN触发宿主SoftFloat断言，定位默认NaN模式未启用并修复两后端；生成器过早检查.o重定位、W-only非法PTE和-S暂停时钟是实际测试问题，均记录定位与修正。复审补X-only普通程序、正文/参数双缺页、输出前缀不重写、K累加不重复、降权/slot复用/旧token/真实坏DMA/绝对期限/quiesce停止后不再写。
- 普通builtin/fast及实际KASAN/lockdep fast 8GiB guest经原runtime/fence通过三项算子+数学，fast命中3/fallback1；独立镜像跑原9项契约负例。原129项、原71host/布局与runtime两组、普通/诊断W=1模块和新增契约/设备/构建门禁通过。官方测题未改，首次沙箱socket失败与最终结果分开保留。
- 软件栈新增5A-2/3详细实现记录/协议/寄存器与注释命令、冻结日志/hash，指南计划/路线/记忆/D042同步。现仅连续FP32/一输出tile；无正式吞吐结论，不冒称5A全阶段或Qwen完成，未commit/push。

- 收尾检查：冻结32份代码/配置、16项构建产物、20份日志/反汇编，当前SHA全部一致；34份历史5A1/5P日志SHA未变。新增设备57组、整数组15个输入，共71个叶用例；与原129项分别计数。246个本地链接/目录锚点、Python AST/脚本与3组文档shell语法、三仓库diff空白检查通过。最终二进制在生命周期注释重建后再次通过完整新增设备门禁和fast guest，manifest如实记录先后，不倒填父提交。


## 2026-11-15：按用户要求提交5A-2/3

- QEMU提交`73a2d08`：`feat(gpgpu): 完成5A-2数学指令与5A-3可恢复fast后端`，包含SoftFloat/NaN修复、持久快照、数值后端、预算和只读诊断；官方测题未改。
- 软件栈提交`92c5ff7`：`feat(ops): 完成5A-2/3计算包、数学验证与学习记录`，包含受控RV32、契约/数值/恢复测试、详细中文注释、真实guest脚本、调试文档与原始证据。
- 提交前重跑ops契约/固定工具链/反汇编/字节副本和runtime两组契约通过；32份代码配置、16项产物、20份证据hash一致。129QTest、实际普通/诊断guest采用本轮冻结结果，本次未重复跑完整门禁。
- QEMU10个和软件栈50个暂存文件逐一比对原始字节；未纳入镜像/模块/编译缓存，冻结CRLF日志与历史manifest不改、不倒填父提交。GPU-guide同步提交计划/进度/D042与本条交接。
- 本轮仅本地commit，未push；没有启动5A-4及后续任务。


## 2026-11-16：完成5A-4 FP32算子库（11月15日开始）

- 用户授权完成5A-4并要求详细全面中文注释。实现九个正式算子包、受控C/RV32入口/静态栈、固定schema/布局/footprint/alias、mask builtin0x1fff/fast0x1ffe；补编译器需要的DIVU/REMU及独立除零测试，无新Linux ioctl。
- fast新增固定数值状态，行统计/输出和MLP gate/up/activation/down进度分离，逐tick页内访存，SoftFloat关键运算、统一GPUVM/原FQ/期限/fence；native同步库及静态archive，runtime新增同fd能力查询、逻辑BO范围与storage view别名检查，保持LOST终态。实现/头/测试/脚本均有中文注释。
- 数值65次（14小fixture×两后端×两backing，9较大fast）、18坏输入、7非幂等恢复、DIVU/REMU四输入通过；含零/极小/大数RMS、NaN/Inf/allmask、非零RoPE位置/prefill-decode、GQA绝对causal、尾尺寸/offset、完整MLP中间面。
- 普通builtin/fast、实际KASAN/lockdep fast 8GiB guest全部通过：14fixture、真实重叠/不重叠storage view、共享权重embedding/head/argmax、QK/Softmax/PV；fast命中21/fallback0。额外退出debugfs的contexts/jobs/images/mappings/BO/VRAM/attachments/DMA映射/页表字节均0。
- 旧9项契约和3基础算子/数学在独立新镜像回归，原129QTest、71host/布局、runtime两组+新范围测试、普通/诊断W=1模块与legacy构建通过。首次默认沙箱0/17为Unix socket限制，获运行权限后通过；官方测试源码未改。
- 实际失败为测试页末backing漏建KeyError、runtime测试漏include路径与stdio；保存原文并修复。复审修正库错误传播避免把LOST压成INVALID；稳定RMS是事前风险设计，不编造成已发生的输出事故。
- 新增FP32契约/实现记录/注释调试命令及证据，更新当前计算协议/寄存器/README、计划/路线/记忆/D043。旧manifest/日志不改。仅完成5A-4，量化/online attention/tiny/真实Qwen未开始，未commit/push。

- 收尾冻结：34份代码/配置、29项产物、36份原始日志/反汇编hash一致，54份历史5P/5A1/5A23证据hash未变。268个本地链接/锚点、Python AST/脚本与14组文档shell语法、三仓库diff空白通过；官方17题源码未改。新设备为91组场景/94个叶输入，与旧129题分别计数；未把构建镜像/模块/缓存加入版本控制。


## 2026-11-16：按用户要求提交5A-4

- QEMU提交`b74c558`：`feat(gpgpu): 完成5A-4 FP32算子与可恢复数值执行`，包含九个算子、正式包/栈/范围规则、SoftFloat状态机、DIVU/REMU和中文注释；官方测试未改。
- 软件栈提交`cc6b7a2`：`feat(ops): 完成5A-4算子库、三路验收与调试记录`，包含native算子库、runtime能力/范围/别名helper、独立参考和真实guest、完整中文注释及冻结证据。
- 提交前重跑ops契约/受控RV32/静态栈/机器码与公共副本、新范围单测和runtime两组契约通过；34份代码配置、29项产物、36份原始证据hash一致。旧129题、普通/实际诊断guest与资源归零采用本次冻结结果，未重复运行整套门禁。
- QEMU8个、软件栈71个暂存文件逐一比对原始字节；未纳入镜像/模块/编译缓存，保留CRLF日志和历史manifest，不倒填快照父提交。GPU-guide同步提交计划、路线、D043及本条交接。
- 本轮仅本地commit，未push；5A-5及后续未启动。

## 2026-11-16：5A-5/6低精度与有界执行完成

按用户要求实现5A-5/6并补详细中文注释，未自动进入5A-7或提交。新增量化/在线/GATE等包、真实RV32正文、SoftFloat持久状态、native session/tile/arena链和完整测试。编译ABS与GLib宏冲突、独立oracle大数距离精度错误、沙箱QTest启动失败均保留原文；别名防护、非幂等恢复和性能负结果记录在[实现文档](../03-实现与复审/阶段5-算子与模型/05-阶段5A5-5A6实现记录.md)。

验证：新120次数值+14拒绝+4恢复+16生命周期=154，codec 67,212；普通builtin/fast及实际KASAN/lockdep fast guest各30fixture+2尾块+72bench，fast各467命中/fallback0。64MiB显存W=67,141,636B、645dispatch、VRAM155,648B/SYSTEM131,072B。旧129题、host布局/脚本、runtime、legacy构建与旧guest全部通过，存活资源归零。217条benchmark按普通/诊断分组，原始证据和父HEAD/dirty/hash冻结在软件栈docs/实验记录/阶段5A56；旧证据不改。

下一步仅在用户要求后进入5A-7 tiny或提交本次三个仓库。4.5继续按用户要求跳过；真实Qwen/Vortex仍未验证。

## 2026-11-16：按用户要求提交5A-5/6

- QEMU `1dd2938`：`feat(gpgpu): 完成5A-5/6低精度矩阵与可恢复在线计算`，包括新增计算包、解码、SoftFloat状态与中文注释，共8个文件。
- 软件栈 `1ecf9f2`：`feat(ops): 完成5A-5/6量化、有界分块与内存优化验收`，包括session/tile/arena、codec、runtime统计、真实测试、契约/调试记录及冻结证据，共67个文件。
- 提交前重跑ops检查和runtime两组契约，通过；52份源码、29项产物、28份证据hash复核一致，旧5P/5A1/5A23/5A4证据未改。已有129 QTest、新154设备执行、普通/诊断guest和大权重门禁采用本次冻结结果，不重复整套运行。
- 暂存内容逐文件比对原始字节，未纳入镜像/模块/编译缓存。原始串口CRLF、反汇编和失败日志保留，因此快照文本的空白提示不作清洗；源码/说明文档另行检查。冻结manifest保持当时父HEAD，不倒填提交后的hash。
- GPU-guide同步提交计划、路线、D044与本条交接。本轮仅本地commit，未push，未进入5A-7。

## 2026-11-16：5A-7/8完成与5A总门禁

按用户要求新增gpgpu-llm层执行器、配置/受控资产、独立double CPU reference、真实guest逐张量/生成/失败测试。支持QKV bias/GQA/绝对RoPE/双残差/gated SiLU/tied head，GPU直接追加KV；成功提交点晚于全模型和有限logits检查。详细中文注释覆盖接口、所有权、生命期、状态、测试和脚本，设备/KMD ABI与官方测题未改。

17步完整门禁全部退出0：host/parser129+CLI/验收器9组、ops/runtime/布局、原129 QTest及完整算子设备集、普通fast/builtin与真实KASAN/lockdep tiny、新旧算子guest、默认设备旧cdev/UMD、普通/诊断生命周期故障注入。每tiny guest 27个case/1152个tensor、9轮8-token greedy、3组显存耗尽回收、poison/reset和数值溢出拒绝；fast5499/fallback0，资源归零。性能27条模型样本和72条算子A/B分组，未测字段null。

真实问题记录：stream.c整文件链接遗漏quantize依赖、runner字符串拼接漏加号；审查补上最终norm输入生命期、CLI完整解析与有限logits提交检查。错误注入与审查发现不伪装成实际崩溃。最终二进制与当前源码重编逐字节一致；证据冻结在软件栈docs/实验记录/阶段5A78，旧证据保持原样。

本轮未commit/push；仅完成5A，5B真实模型/资产/tokenizer未启动，4.5仍按用户要求跳过。下一步等待用户要求提交或进入5B-1。

## 2026-11-16：按用户要求提交5A-7/8

- 软件栈提交`d2c69aa`：`feat(llm): 完成5A-7/8层执行器、tiny验证与完整验收`，包含58个代码/测试/脚本/说明和冻结证据文件，详细中文注释保留。
- 提交前重跑llm、ops及runtime检查，通过；31份源码、39项产物、32份证据hash一致。17步完整门禁、原129 QTest、三类tiny及新旧协议/生命周期guest采用本次冻结结果，未重复全套耗时验收。
- 暂存逐文件比对原始字节，未纳入镜像/模块/随机权重二进制或编译缓存；原始串口CRLF与历史manifest保留，不倒填提交后的HEAD。源码与说明文档空白检查通过，原始证据不作格式清洗。
- GPU-guide同步提交计划、路线、D045及本条交接；QEMU与KMD无代码改动，无需空提交。本轮仅本地commit，未push，未启动5B。


## 2026-11-16：按计划完成5B-1/2真实资产与少层验证

- 固定base revision060db6499f32faf8b98477b0a26969ef7d8b9987；全部24层BF16源/FP32导出、tied head、GQA14:2、QKV bias、RoPE参数与完整词表保持。Git仅清单/工具/小样本，权重/golden/模型盘进build。
- 通用层顺序不改KMD/ABI，新增只读archive、完整校验与2MiB权重tile策略；真实Evaluate只计算末位置完整词表，不生成token。QEMU仅F32+CACHE_A有界条带优化，逐项SoftFloat/统一GPUVM/真实MAC计费，关闭保留旧基线。
- 真问题：meta装载未物化non-persistent RoPE inv_freq，原/导出CPU首次stage5失败，官方CPU构造器重建后完整24层精确一致。首次临时失败log覆盖情况如实说明；后续原始串口CRLF和历史证据不改。最终ELF因源码basename变化hash不同，原basename重建逐字节一致，FILE符号证据已核对。
- 普通/诊断各12case/15次调用/640tensor，fast8846/fallback0，top5全5/5，logits最大6.95735216e-5、cosine最低0.999999999989。VRAM峰值3,866,624B、SYSTEM2MiB，退出所有资源归零，无告警。收尾补FP64 87项和带max_rel/非有限统计的真实4层中文71tensor；预算未改，补做顺序与两版测试产物分别记录，不倒填。
- 原129QTest、算子device/host、runtime、tiny/脚本host、旧tiny真实guest通过；专项条带3轮位级A/B、SYSTEM/VRAM缺页后改已消费W及MAC预算通过。
- 入口：[契约](../02-接口协议/12-gpgpu-qwen-assets-v1.md)、[实现与真实问题/复现](../03-实现与复审/阶段5-算子与模型/07-阶段5B1-5B2实现记录.md)、[冻结证据](../实验记录/阶段5B12/README.md)。父HEAD不倒填，新增日志-text防Git换行过滤。未开始5B-3，未自动commit/push。


## 2026-11-16：按用户要求提交5B-1/2

- 软件栈`edd913c`：`feat(llm): 完成5B-1/2真实Qwen资产与少层验证`，包含67个代码/测试/脚本/清单/文档和证据文件。
- QEMU`d4bcb1d`：`feat(gpgpu): 为真实模型加入有界FP32条带执行`，配套测试在软件栈；指南同步阶段状态、D046与本条交接。
- 提交前llm、ops及runtime检查通过；40份源码、9项产物及冻结证据hash一致，模型/镜像/编译缓存未纳入。暂存逐文件比对原始字节，日志CRLF保留，历史manifest不回填新HEAD。
- 普通/诊断12case各640tensor、补充FP64/误差观测与原129QTest等采用本次已冻结结果，未重复长时间guest回归。仅本地提交，未push，未启动5B-3。


## 2026-11-16：5B-3/4完整模型实施中（验收尚未收尾）

- 实现v2 typed资产、完整24层GenerateStep/KV、storage/window与stream provider、混合INT4/BF16、GPU全词表ID19 argmax，以及显式native RNE优化；详细中文注释与契约/实际问题文档在软件栈。
- CPU混合质量：独立校准选40个MLP矩阵INT4；前三个简单方案未过，最终cosine0.9928636/top5 4.2083，阈值未改。
- 复审修复跨query激活覆盖、UNMAP错误UAF、AUTO漏SYSTEM配额、低精度周期与试算回退工作量预算；原129QTest、142资产负例、88fixture检查、ASan/UBSan/LSan及新旧算子/tiny/prefix回归通过。
- 完整FP32 case0已三轮greedy+teacher，32步/49216 dispatch通过；其他完整模型运行仍在进行，不能据此把5B-3/4打勾。
- 最新正常根盘/程序ELF：gpgpu-accel/build/5b34，完整程序SHA3b41b290b4e962d245b54899445fdf752df80da01e52f250420ff90a1c9f8ab4。完整重复性采用4GiB显存常驻；TCG切acpi_pm后流式重复性过慢，中断日志保留，64MiB只作独立正确性回归。没延长7200秒预算，没有关闭任何看门狗。
- 活动日志均/tmp/gpgpu-5b34-*；剩余受内存门禁调度脚本/tmp/gpgpu-5b34-remaining.py（先等case1常驻MODEL且可用6500MiB再开case2；case1完成且case2加载、可用7000MiB后开两条诊断）。全部完成后用软件栈scripts/收集阶段5B34证据.py严格核对8轮运行/160步/362408 dispatch，再更新状态和冻结证据。未commit/push。


## 2026-11-17：5B-3/4收尾交接（最后诊断仍在执行）

- 普通主验收已完成：原24层/完整词表，FP32三prompt各三轮greedy+teacher共96步；2GiB/64MiB stream混合三prompt共48步。原129QTest、新旧算子、旧tiny/prefix、142资产负例、88fixture及生命周期回归通过。
- FP32/64MiB stream诊断8步通过；混合并发stream诊断7200秒仅6步，FAILED。64MiB view/4GiB VRAM常驻实验0步后停止；原stream串行组通过1步后停止，均INTERRUPTED_NOT_PASS。原日志/计数/采样保留。
- 新发现每dispatch参数临时BO引发整根PTE重建；仅将mixed resident view改为max(512KiB,最大typed tile span)，最多2MiB，FP32仍64MiB、stream不变，不改KMD/数学/tile/预算。完整ASan/UBSan/LSan：17plan/30storage/4真实runtimeUNMAP通过。
- 最终程序normal/debug相同SHA f36150e93e968afd042f8673718da8bb853b53b11c3df192b0970b80d82d7a11；根盘normal 577ee4ff7e9745a4ddbcab73acc8eabb7e5cb0f3705742c7acd4055dce62b3e4、debug 9a8659e9fa076d5f3829fc34bcff6704684a43c1a79326e81e51eb3400d4d641。旧程序/rootfs已保存在build/5b34/pre-window-artifacts，SHA单列，不回填旧manifest。
- 最终正常补测已通过：mixed-resident-small-window为8步/26008 dispatch、fallback0、716.38秒；fp32-host-memory-window-final为8步/12304 dispatch、fallback0、830.38秒，host wait4峰4350892KiB。它们不重复计入primary计划的160步/362408 dispatch。
- 当前唯一VM：mixed-debug-window-final，2GiB guest/4GiB VRAM、same中文case2、resident小窗口、8步、7200秒；11:33左右启动。日志/tmp/gpgpu-5b34-mixed-debug-window-final.log，完成后runner生成同名JSON。调度脚本/tmp/gpgpu-5b34-window-remaining.py/session11853，状态/tmp/gpgpu-5b34-window-remaining.log；只读文件监控functions cell1399，禁止拿部分logits计PASS。
- 导出器新增precision_selection:null曾破坏FP32 manifest复现；修复生产工具，冻结资产不变，真实两次新导出及逐字节manifest/模型SHA核对通过。CPU reference重建与原JSON/bin精确一致，host峰3214208KiB。旁路QMP makefile持有连接造成客户端超时，runner现显式关闭文件包装；不当GPU故障。
- 完成后先更新源README/计划状态，再运行软件栈gpgpu-llm/scripts/收集阶段5B34证据.py（目标docs/实验记录/阶段5B34尚不存在）；collector严格要求最后diagnostic成功、辅助host/repro证据及所有失败分类，不预填。之后复核SHA和链接、补最终交接。未commit/push，5B-5/6未启动，4.5继续跳过。


## 2026-11-17：5B-3/4限定任务收尾完成

- 主集合8轮guest、160步完整logits、362408次fast dispatch、fallback0，全部正常关机/资源归零。最终mixed小窗口KASAN/lockdep组8步/26008 dispatch，宿主计时6924.46秒小于原7200秒，最大绝对误差6.32107258e-5、top5全5/5；guest峰RSS734928KiB、step采样MemAvailable最低822660KiB、宿主QEMU wait4峰2963968KiB。
- 最终正常FP32补测8步/12304及mixed resident补测8步/26008通过，旧FP32宿主补测保留，三者都不重复计primary。普通64MiB mixed三prompt及teacher已过；旧并发诊断6/8超时、旧64MiB view常驻0步和串行stream1步中断仍单列，不能宣称全部配置通过。
- FP32和mixed CPU reference均独立完整重建，峰值分别3214208/3214816KiB，reference JSON/bin逐字节精确复现；真实生产导出器两profile的model.gpq与manifest字节一致。未改冻结配置、prompt、容限、7200秒预算或watchdog。
- 详细中文注释覆盖新实现与测试；源码复审修复attention多query存活期、UNMAP错误UAF、SYSTEM配额遗漏、低精度周期/最坏试算预算、CACHE_SCALE关闭语义、fixture溢出和QMP文件包装连接所有权。最终17plan/30storage/4真实runtimeUNMAP及ASan/UBSan/LSan通过；129QTest/142资产负例/88fixture/新旧算子/tiny/prefix保持通过。
- 最终源README/计划状态已更新，5B-3/4勾选；collector严格复核全部主集合、辅助结果和失败分类，已冻结软件栈docs/实验记录/阶段5B34。继续复核SHA与链接，不改原始CRLF、历史父HEAD或旧artifact字段。实现/手工调试见软件栈docs/03-实现与复审/阶段5-算子与模型/阶段5B3-5B4实现记录.md。归档器stdout自复制时为空的副本已如实标注，不作为算例证据。
- 未commit/push；5B-5至5B-8尚未实施，4.5继续按用户要求跳过。上条活动交接为此前历史，不再有待续VM。

最终归档复核：172份源码、176份证据SHA全部匹配，主集合160/362408/0一致；manifest SHA256为`fa68c9ecc5f196f170e0daf838475d98799867ae2b76b3bc2178f16c6b518b81`。官方camp测题无改动，三个仓库空白检查通过；本轮未提交。


## 2026-11-17：按用户要求提交5B-3/4

- 软件栈`65e4343`：`feat(llm): 完成5B-3/4完整Qwen推理与混合精度验收`，231个代码、测试、资产清单、说明和证据文件。
- QEMU`250f855`：`feat(gpgpu): 支持全词表归约与有界原生RNE计算`，8个设备/协议文件；指南同步提交阶段计划、状态与本条交接。
- 提交前172份源码、176份冻结证据SHA一致，暂存内容逐字节与工作区一致；保留原始CRLF、失败/中断、历史父HEAD及每轮artifact字段，不纳入模型、镜像、模块或构建缓存。官方camp测题无改动，源码/说明空白检查通过。
- 原129QTest、完整模型主集合160步/362408次fast dispatch/fallback0、正常/诊断和ASan/UBSan/LSan沿用已冻结结果，未为提交重复数小时验收。只进行本地commit，未push；5B-5及以后未启动，4.5继续跳过。


## 2026-11-17：5B-5/6实施中，真实模型性能门禁尚待结束

- 已新增CPU值参数快照、模型/逐层/逐算子剖析、完整同步集合计数、有界PREFETCH_ON_START与真实Qwen层片段。要求详细中文注释，未改官方题或QEMU数学，未commit/push。
- 普通/实际KASAN-lockdep片段：cold=46真实fault、SYSTEM/PRIVATE准备46页且计算fault=0、输出一致；PRIVATE驻留预取仍46fault，跨job重建46fault。修复首版缺正式栈，v1失败与v2锁均保留。
- 准备首页后的mprotect/munmap/reset/SIGKILL正常/诊断8题通过；强化门禁又发现旧500ms gate自动放行使一次诊断fallback=1，保留失败并修复新gate6耗尽原2秒预算则失败，补单页SYSTEM/PRIVATE超时2题，最终两类10题fast/fallback均0。未扩大watchdog。
- 当前runtime边界/EMFILE、host新旧契约、ASan/UBSan/LSan及旧缺页/失效/PRIVATE回归通过；129QTest重跑通过。沙箱LSan/Unix socket/var-tmp失败分开记录。实际KVM存在但不可访问，正式A/B显式TCG。
- 完整24层8步诊断运行中：原始日志`/tmp/gpgpu-5b56-perf-debug-first.log`，独立root快照/ELF/module身份由runner记录；目前前两步全词表对照通过。尚未运行正式六轮普通A/B，不能勾5B-5完成。下一步完成最终片段三轮/诊断与数值门禁，再独立跑普通性能，生成CSV/JSON/median/p95/实际GPU文本解码/新证据冻结。
- 运行期与观测修订都在新5b56产物；旧5B34 manifest、资产、日志CRLF和历史父HEAD未改。父HEAD：软件栈65e4343、QEMU250f855、指南aebd246；4.5继续跳过，5B-7/8未实施。


## 2026-11-17：5B-5/6限定任务最终完成

- CPU值参数快照、共享SUBMIT/fence/LOST、native profile与完整同步集合观测完成；正式accel实现，legacy提供新符号的明确INVALID拒绝，不复制GPUVA/HMM实现。详细中文注释、API合同、源码路线及带注释调试命令已补齐。
- 完整24层mixed普通六轮48步fast124944/fallback0，诊断8步fast20824/fallback0；生成token与完整151936 logits全部一致，资源清零。普通2307.10秒、诊断4462.07秒，保留7200秒冻结预算。当前direct tiny正常/实际KASAN-lockdep各5499fast，129QTest、旧HMM/MM/PRIVATE、host ASan/UBSan/LSan及新旧runtime回归通过。
- 本机TCG/i5-12600KF、2vCPU/2GiB guest、4GiB VRAM，参数A/B中位总时延393.88→306.15秒，约1.2865×，耗时减22.27%；p95 425.00→315.93秒，COPY41680→32、分配41680→20856、绑定109728→68080。Create/首次上传/CPU导出和host文本解码单列，不将这些数据外推真实GPU。三轮原始样本未丢首轮。
- 独占真实Qwen Q片段三轮cold均46fault；SYSTEM/PRIVATE准备46页后均0fault，PRIVATE驻留预取仍46fault。M1/M2/跨job共559104 MAC/guest；CPU回迁、lease引用及最终munmap后的resident=0通过。准备取消/单页超时正常/诊断10题均未发布COMPUTE（fast/fallback0）。
- 真实问题：缺独立栈导致contract前拒绝；旧500ms门闩自动放行使一次SIGKILL窗口失真、host严格拒绝；补单页最后deadline；串口回显else字面量造成误判后用独立echo-off握手与输出行协议修复；legacy缺三项新符号经旧HEAD链接复现后补拒绝stub。环境失败、旧日志和初版完整诊断观察器/源码hash缺项均如实单列，不回填。
- 入口：[实现、实际问题与调试](../03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)、[冻结证据/CSV/JSON/median/p95](../实验记录/阶段5B56/README.md)。旧5B34 manifest及资产/CRLF/历史父HEAD未改。QEMU无源码修改；本轮未commit/push，5B-7/8未实施，4.5继续跳过。

## 2026-11-17：按用户要求提交5B-5/6

- 软件栈提交`408e31e`：`feat(llm): 完成5B-5/6性能优化与提交前页表准备`，包含219个代码、测试、文档及证据文件。
- 提交前重新核对262项源码和168份冻结证据SHA，暂存文件与工作区逐字节一致。原始串口及CSV的CRLF保持原样；源码、脚本和说明的空白检查通过，不纳入模型、根盘、模块和构建缓存。
- 沿用本阶段已完成的普通/诊断、六轮模型对照、生命周期和129项QTest验收，提交阶段未重复数小时测试。指南同步提交完成状态、设计决策和本条记录；QEMU工作区无改动。
- 仅本地commit，未push；5B-7/8尚未实施，阶段4.5继续跳过。冻结manifest中的历史父HEAD保持不变。


## 2026-11-17：5B-7/8实施中，最终诊断完整模型尚待结束

- 新模型错误测试11例、16轮共128token、真实EMFILE、pending reset/unbind、SIGKILL及跨file同VA隔离；补BO/页表/pin/PRIVATE与fd回收。普通通过，初版诊断C全部通过但host因提示符前缀拒绝，原失败保留，修正解析后需最终重跑。
- 真实产品修复：已接受VM_BIND的TIMEOUT应使runtime LOST，准入前ENOMEM不误伤；8项host MAP/UNMAP契约通过。复审把QEMU g_new0改g_try_new0，NULL走原队列错误/IRQ，两个后端同进程reset恢复通过。
- 当前普通组core-life/start-life/managed/旧MM/PRIVATE/tiny及完整24层mixed8步通过，完整普通472.55秒、20824fast/fallback0。诊断组由临时调度器/tmp/gpgpu-5b78-remaining.py串行继续，状态/tmp/gpgpu-5b78-remaining.log，真实full预算7200秒不改；不要重复启动VM。
- host runtime/llm/ops/kmd、142资产负例、17plan/30storage/4真实UNMAP及ASan/UBSan/LSan、129QTest通过。新统一入口gpgpu-llm/scripts/运行阶段5B验收.sh和collector已建立，历史9阶段527份证据只读审计。
- 下一步完成诊断链、最终带fd检查的recovery普通/诊断重跑，冻结14组当前证据；从实际run根盘dump ELF/module核SHA；完善总结/入口/计划状态/最终复核。不能把历史产物或部分logits当当前全PASS。当前未commit/push，4.5继续跳过。


## 2026-11-17：5B-7/8最终完成，待本地提交

- 普通与实际KASAN/lockdep各7组共14组均通过。恢复最终C代码各11例、16轮×8token，BO/页表/pin/PRIVATE/fd稳定并回收；core-life、start-life各10题、真实Qwen managed片段、旧MM/PRIVATE链、tiny各5499fast、完整mixed各8步/20824fast/fallback0通过。普通full472.55秒、诊断full4178.23秒，原7200秒预算不变。实际生成IDs均11,358,1079,4460,311,1855,264,729，151936 logits/步通过。
- 产品仅修复runtime已接受VM_BIND错误终态的LOST分类、QEMU执行对象g_try_new0错误收敛（宿主x-property默认关闭）。8项MAP/UNMAP host边界、两个后端0/1注入计数及同进程reset恢复通过；未改数学、ABI布局或官方题。详细中文注释与新测试/脚本齐全。
- host142资产负例、88fixture、17plan/30storage/4真实UNMAP及ASan/UBSan/LSan、runtime/KMD/ops、129QTest通过。31题正文位于build逐题日志，已单独保存并与其余98题分组核对；历史9阶段527份证据保持原SHA/CRLF/父HEAD。
- 当前root内ELF/module逐轮dump核SHA；早期普通组缺少设备源码启动快照如实保留，由14组相同QEMU ELF与后续诊断/恢复源码快照互证。产品C/H在运行期间不变；独立测试/构建/验收工具更新单列source delta，不假装同一源码版本。
- 整阶段总结包含数值/架构/算法/内存/10个真实问题、源码路线与带注释手工命令。新入口gpgpu-llm/scripts/运行阶段5B验收.sh，collector严格验证全部14组与真实产物；原始失败分类独立保留，非生产问题也明确标注。冻结前最终检查/文档入口补齐；不重复已经通过的数小时guest。
- 本轮未commit/push。父HEAD：软件栈408e31e、QEMU250f855、指南a3660f9；4.5继续跳过，5A/5B限定清单勾选完成，不自动启动阶段6或声称生产SLA/真实GPU性能。

最终冻结复核：`5B78_FREEZE=PASS`，14组当前guest、305份源码、122份证据SHA全部一致；342个本轮文档链接有效，三个仓库源码/说明空白检查通过。manifest SHA256 `8e3dadb4726fd5d4ec366c8f3cfcaf5a5b115a5fd8322e924285b235c1b1f93e`。没有待续VM或未完成门禁；未commit/push。


## 2026-11-18：按用户要求提交5B-7/8

- 软件栈`227e9b0`：`feat(llm): 完成5B-7/8错误恢复、压力回归与阶段总验收`，150个代码、测试、脚本、学习报告及冻结证据文件。
- QEMU`415d14e`：`fix(gpgpu): 执行对象分配失败时通过设备错误终态收敛`，3个设备源码文件；指南同步提交计划、决策、完成状态与本条交接。
- 提交前305项源码、122份证据与历史9个manifest SHA一致，暂存文件逐字节与工作区一致；原始CRLF和历史父HEAD不改，不纳入模型、根盘、模块或构建缓存。源码/说明空白检查通过，官方camp题无改动。
- 沿用已冻结的普通/诊断14组、完整模型各8步、恢复/压力和129项QTest结果，提交阶段没有重复数小时测试。仅本地commit，未push；Vortex/4.5继续按用户要求跳过。

## 2026-11-18：阶段5A–5B整体复审与限定回归完成

- 按实际GPU-guide计划逐项映射16个实现包；修正规划阶段“未开始”和拟议文件名的历史标识，目标不变。父HEAD为指南cf50bc4、软件栈227e9b0、QEMU415d14e。
- 产品修复：profile活跃区间在tiny/prefix成功和poison时成对结束；norm/RoPE沿T最多16行，保持原100万tick/位置/字节偏移/失败poison；pack只清对齐空洞，避免重复写有效数据。没有改QEMU/KMD或ABI。
- 新host控制测试10例含256行第二片失败；初版把故障编号2当布尔poison比较的测试错误已修正，失败原文保留。runtime/ops/llm/KMD、142资产负例、88fixture、四组ASan/UBSan/LSan、129QTest通过。旧9阶段527份和5B78的122份证据SHA不变。
- 普通/真实KASAN-lockdep各primitives、tiny、recovery六组已通过：primitives每组40fast、17/31/256行逐元素/position255；tiny各5499fast/12模型且观察器配对；recovery各11例及16×8token/资源回收。
- 正常完整mixed context=256/原24层8步通过，542.14秒、20824fast/fallback0，全词表logits/参考token一致、资源归零；tiny普通/诊断各配对474次。串行调度正常结束，无遗留VM，原7200秒预算不改。完整256-token长prompt未新增模型级压力参考，不把容量试验冒充该证据。
- 新收集器从每轮不可变root dump ELF/module核SHA，产品C/H在所有7组后均未改变，测试/工具补充逐轮列差异。`5REVIEW_FREEZE=PASS guests=7 qtest=129 source=311 evidence=81`，manifest SHA256为`30503a139c8222812f5f3fff0f0326e524943d1853890301baa9a71401c57e92`。新证据位于软件栈docs/实验记录/阶段5复审，旧manifest/CRLF/历史父HEAD全部保留。
- [整阶段复审记录](../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)已写；本轮未commit/push，4.5/Vortex继续跳过。

最终只读复核：311份源码、81份新证据SHA一致；本轮13份文档的312个本地链接全部有效；指南/软件栈diff空白检查通过，QEMU仓库干净、官方测题未修改。

## 2026-11-18：按用户要求提交阶段5整阶段复审

- 软件栈`a5bb999`：`fix(llm): 修复长输入算子预算与性能统计收尾`，提交103个代码、中文注释、测试、复审记录和独立证据文件；指南同步提交计划、决策和本条交接。
- 提交前311份源码、81份新证据及649份历史证据SHA一致；103份暂存文件逐字节与工作区一致，原始CRLF/历史父HEAD不变；不纳入模型、根盘、模块或构建产物。
- 沿用已冻结的7组guest、129QTest、host与sanitizer结果，提交阶段未重复数小时测试。完整256-token长prompt端到端压力验证仍未新增，不改写这一边界。
- 仅本地commit，未push；QEMU没有本轮改动，无需新提交。上文及冻结文档中的“未commit”保留为复审完成当时的历史状态。

## 2026-11-18：规划阶段6通用大语言模型交互演示

- 用户要求把“终端提问、模型回答”列为第六阶段；新增docs/阶段6实现计划.md，含目录、架构、12个分步实现包、数值/文字/会话/故障/性能矩阵和完整未勾选清单。原可选阶段6 RDMA顺延阶段7，项目书/README/路线/记忆/决策同步，4.5继续跳过。
- 核对基线软件栈a5bb999、指南79f894c、QEMU415d14e；现有两内核VIRTIO_CONSOLE=y。核对官方Instruct config/generation/tokenizer文件，尺寸与现有执行器接近，EOS与聊天模板须独立适配；此为只读设计依据，不是已冻结revision或运行证据。
- 设计为host文字CLI+guest常驻C worker+virtio-serial，复用原GPU模型链。重点明确最后next未入KV、模板重新分词前缀、UTF-8流式解码、停止等待fence、DEVICE_LOST重建、上下文裁剪和CPU参考/产品推理边界。
- 下一步先6A-1冻结源锁/协议/stop/预算，再6A-2资产与reference；6B文字与6C worker可并行开发。性能不承诺秒回，完整256-token prefill列新独立门禁，不改旧阶段预算。
- 本轮仅文档规划，未下载模型、未改运行代码或启动长测试；旧冻结证据保持不变，未commit/push。

规划收尾复核：7份本轮文档的129个本地链接、阶段6的12个目录锚点有效；12项实现包均未勾选完成，diff空白检查通过。软件栈工作区干净，阶段5的311份源码及81份复审证据SHA一致。

## 2026-11-18：阶段6实施中（本轮持续更新）

- 新建gpgpu-chat：host模板/增量UTF-8、guest常驻worker、有界virtio-serial协议、严格KV账本、取消与安全收尾；产品复用原GPU模型链，CPU参考与fake/tiny诊断分别链接。
- Instruct独立锁定revision与文件SHA；重新校准量化，40个INT4矩阵的质量门禁失败，保留失败记录，改24个后平均cosine=0.990701、top5=4.36585通过；未降低阈值。
- CPU完整参考与host/fake协议测试已运行，GPU1层前缀通过81.46秒；完整256-token预填充正按预冻结14400秒预算运行，尚无成功结论。完整聊天、多轮、真实故障、性能A/B与总兼容回归仍待验收，不能宣称阶段6完成。
- 原Base锁、官方测题、阶段5证据不改；本轮未commit/push。

阶段6验收续记：完整256-token组14400.30秒TIMEOUT，正常退出码0来自runner终止QEMU，不能当数值PASS；另存result明确FAIL。真实tiny KASAN/lockdep两次启动、重置、停止及关闭资源归零通过；129QTest、原Base142类坏格式和4项生命周期回归通过。host/协议负例补为22项，普通及ASan/UBSan/LSan均PASS。62份已结束组文本证据归档到软件栈docs/实验记录/阶段6/初轮已结束组，含超时与40-INT4质量失败。完整Instruct聊天组装载213秒并Create=1，正在实际28-token预填充；未宣称整体完成。

阶段6再次交接：同25项普通与ASan/UBSan/LSan均PASS，产品host以USE_TORCH/TF/FLAX=0只加载tokenizer，4条冻结prompt IDs通过且torch未导入；Transformers/tokenizers版本与源锁核对。真实中文single-0全部14步全词表PASS并EOS，TTFT934.033秒、总1645.537秒，Create1/权重上传844103680不变，回答概念不准的质量负例原文保留；英文等仍在同一worker继续。新增独立profile-prefill定位ELF、tiny-disconnect诊断runner（尚未实际执行），不更改原14400秒长组失败结论。

真实在途断连组已PASS：KASAN/lockdep、实际72个fast COMPUTE（warm+目标两步）、fallback0、13类资源归零，源码tar逐文件SHA一致。资源检查16逻辑CPU/内存余量后，独立定位/断连与聊天数值组并行，正式性能组通过measurement.lock与它们互斥；并发身份单列，原7200/14400秒预算不改。profile-prefill已启动，仍未有定位结论。

长输入优化续记：基线28-token profile全词表PASS，49908 COMPUTE，submit171.752s/wait762.532s；QK(7)40.952s、PV(8)79.346s，Softmax(6)4.085s，先前口头编号误读已纠正。新增可关闭的gpgpuLlmCausalBounds，仅完整模型按pos+q+1裁掉未来key，默认0保留旧Base，tap走旧形状；12 host契约/ASan场景和旧LLM check通过。正常根盘已部署causal独立ELF，真实profile-causal前置运行中，通过后自动启动long-causal（原14400s）及三轮chat-causal。基线聊天cohort保持原二进制继续；旧C/头可从已存tar匹配119/114份，sidecar保留捕获时间事实。尚未宣称优化或整阶段通过。


## 阶段6继续：问答/长输入已过，性能与终态发布复查未关闭

- 已归档`docs/实验记录/阶段6/真实问答与优化门禁/manifest.json`，27份文本：完整基线四问/三轮/两种取消恢复65个全词表GPU step；优化三轮+/new 16步；1/2/4层各**1个8-token输入/1 step**；完整24层/256输入优化14090.757786秒PASS，原14400秒预算不改、旧FAIL保留。
- 最新29项ASan/UBSan/LSan及12个attention编排场景PASS。质量0.9907011/top5 4.36585是四个原单轮问题、原生成历史上41步teacher forcing的均值，不能误称每步最小值或问答正确率。
- 正式三策略性能控制器仍是session26046，目录`/tmp/gchat-6-performance-v1`。direct三轮TTFT 938.98/943.91/960.59秒完成；snapshot前两轮1347.37/1330.72秒，第三轮中；causal随后自动跑。正式独占measurement.lock，采样期间未改源码/未启动其他GPU组，不重复已过长组。
- 复查发现终态先清busy再snapshot的短窗口，旧epoch/账本可能被抢先请求准入。`/tmp/gpgpu-6-publication-test.c`已准备条件变量定向重现：取消后终态snapshot的第4次stats处暂停，抢发旧epoch；待性能全部完成后**先编译旧代码确认失败，再修成busy清除与新state打包同锁发布**，再跑定向/host sanitizer/真实tiny诊断。当前尚未修改worker。
- 采样结束后还需决定/核验演示默认策略，修复`--group all`仍包含已知失败旧long基线的问题，保留显式long旧基线入口；补demo路由定向测试，归档性能/最终复查，更新完成清单。正式性能与修复版本分开记录，不把旧ELF归给新源码。
- 已结束组源tar按SHA保存在软件栈`gpgpu-chat/build/6-chat/source-cache/`，8条/7份；索引`docs/实验记录/阶段6/源码快照保留.json`。旧chat/long的源码闭包另有事后补定位sidecar；保存时间不冒充启动时间。模型/盘/ELF不入Git。
- 继续维护详细学习报告，明确旧量化失败、知识回答错误/长度截断、取消回调/发布日志异常及预算边界。CLI普通7200秒，256输入压力14400秒独立；容量不是普通请求全长时延保证。
- 用户只授权继续阶段6，未授权commit/push；QEMU/KMD和官方camp题未修改。


### 续记：原性能会话中断，已按完整策略接续

- 用户继续后发现原26046会话不可用，旧performance事件停在snapshot第三轮1292秒、measurement.lock已释放。`/tmp/gchat-6-performance-v1/interruption.json`记录中断，具体外部原因不能确定。direct3完整可重建；snapshot2+未完第三轮不能计3轮PASS。
- 已改`gpgpu-chat/scripts/run_acceptance.py`：performance_records从实际日志重建完整三轮；comparable_performance核C/H、host文字/RPC、设备/模型/内核/CPU与共有产物；--performance-baseline仅恢复完整direct；每策略完成后落原子performance-progress.json。实际校验direct恢复PASS、未完snapshot/源码漂移拒绝。
- 接续v2由独立进程组监督器启动：`/tmp/gpgpu-6-performance-v2-job.json`状态、`/tmp/gpgpu-6-performance-v2.log`日志、`/tmp/gchat-6-performance-v2`run。控制取消文件`/tmp/gpgpu-6-performance-v2.cancel`，只在用户明确停止时创建；无需靠旧工具session轮询。用户级systemd offline，未改变服务配置。短后台probe已证实跨工具返回存活。
- 已用轻量host定向测试确定性抓到旧worker发布窗口，断言失败(-6)；修复在`gpgpu-chat/build/6-chat/review/publication-fixed/gpgpu-chat/worker.c`，将snapshot(w,int idle)中的busy/active清理与state打包置同一锁。隔离副本同测PASS，patch在/tmp/gpgpu-6-publication-fix.patch；**live worker尚未修改**，等所有正式策略采样结束后再应用并做sanitizer/真实tiny。
- 测试初稿`/tmp/gpgpu-6-publication-test.c`含绝对worker include，合入tests时改为../worker.c并补Make check目标。旧/新C与harness在build/6-chat/review保留，文本16份（collector实际计数），已归档`软件栈/docs/实验记录/阶段6/性能中断与并发复查/manifest.json`。
- 当前仅checkpoint编排Python改变；正式C/H、产品host和ELF仍冻结，后续causal可与旧direct比较。不要先应用live C修复再启动剩余正式策略，否则源码/ELF来源会不一致。


### 隔离复查补充（未改正式采样C/Host）

- publication修复的普通/ASan/UBSan/LSan均PASS：/tmp/gpgpu-6-publication-fixed-sanitizer.log。
- /tmp/gpgpu-6-demo-route-test.py在build/6-chat/review/demo-causal.py隔离副本验证三项PASS：同一socket传CLI/只关自己的VM、原异常记录后清理、非法max-new在asset/VM前拒绝。首次mock缺port属于测试夹具问题，修后-v2.log PASS；后续合入tests/test_demo.py时把导入改为from host import demo，删隔离加载器，默认causal待正式策略完成再提升。
- 新发现验收器边界bug：live tests/engine_verify.c用cos<.999拒绝会放行NaN；全零合成向量旧代码确实打印cosine=-nan PASS。/tmp/gpgpu-6-verify-metric-test.c为定向测试（假计算边界调用真实包装器），新副本在`build/6-chat/review/publication-fixed/gpgpu-chat/tests/engine_verify.c`显式范数/finite检查，五场景普通与sanitizer均PASS。实际GPU87条统计复查全部有限，不是实际模型出现NaN。
- 待正式性能结束后：copy隔离worker.c、engine_verify.c到live（先核before SHA未变）；将publication-test改include../worker.c、verify-metric-test改include engine_verify.c后放tests/，接Make check目标（只链接hash+pthread/lm，不链接COMMON）；补demo三个单测，实际总Python32项；C另12个attention+1发布并发+5个指标场景。
- 新档案`软件栈/docs/实验记录/阶段6/隔离修复与验收器边界/manifest.json`7份。报告5.11–5.13补会话中断/发布窗口/验收器NaN，源当前仍冻结（只checkpoint runner Python已更新）。


## 2026-11-19：阶段6完成并完成整合复审

- 三策略正式组v2全部PASS：direct三轮938.977/943.909/960.591秒，snapshot1324.634/1303.567/1248.090秒，causal889.564/887.234/909.104秒；每模型一次Create、上传844103680字节恒定、13类资源零。direct旧完整组三轮按原始证据和相同源/产物恢复，旧snapshot中断不参与新三轮。
- 正式数据冻结后合入Worker终态busy/active与新epoch/state同锁发布、verified余弦finite/零范数拒绝；新test_demo三个入口所有权用例、worker-publication-test和verify-metric-test接Make check，补详细中文注释。演示默认worker-causal，Base/API默认完整Tk不变。all改用long-causal并补优化多轮，显式long保留旧基线。
- 最终普通32项、同32项ASan/UBSan/LSan及三组C边界（attention12/发布并发/指标5场景）全部PASS。普通/诊断根盘重新部署并dump/cmp核实际产物，真实tiny两次KASAN/lockdep生命周期及在途断连再次PASS，断连72fast/fallback0、13类资源零。新日志在`/tmp/gpgpu-6-final-*`，原始正式性能`/tmp/gchat-6-performance-v2`。
- 新冻结文本：`正式三策略性能/manifest.json`14文件、`最终整合回归/manifest.json`18文件；完整问答/优化门禁27、旧中断/发布16、隔离修复/指标7等均保留。三份source-retention索引将源tar按SHA保存在被忽略build/source-cache；不改旧失败或来源时间。
- 已结束完整GPU87条统计复核cosine均有限，验收器NaN负例不推翻旧实际结果。监控曾因墙钟/mtime年龄跳变误报，持锁和monotonic事件证明测试未停，未重启；监控改内容变化+单调时钟。预算/TTFT原已用MONOTONIC。
- 阶段计划12包全部勾选，README/文档索引/项目书/roadmap/memory/决策同步；学习报告包含13个真实问题/复查问题、源码路线、lspci/sysfs/debugfs命令和真实性能。默认TTFT约890秒，单token约51秒，context256不保证普通7200秒请求可跑满；GPU完整主配置mixed普通，FP32独立CPU参考、tiny真实诊断单列，本轮未新增旧Base完整guest。
- QEMU/KMD和原官方题本轮未改，原129题/旧host与资产门禁有效保留。4.5继续跳过；后续阶段需用户另定范围。用户未授权本轮commit/push，未提交。


## 2026-11-19：按用户要求提交阶段6

- 软件栈`7a1bd2e`：`feat(chat): 完成阶段6常驻模型终端问答与验收`，250个代码、配置、文档与文本证据文件。
- 提交前327项当前源码与最终guest快照完全一致，170份冻结证据SHA复核通过；250份暂存内容与工作区逐字节一致，保留原始CRLF与失败/中断日志，不纳入权重、根盘、ELF或编译缓存。
- 沿用已通过的32项host/sanitizer、C边界、真实KASAN/lockdep tiny、完整问答/长输入与九次性能结果，提交阶段没有重复数小时回归。
- 指南同步提交阶段6计划、完成状态、设计决策及本条记录；QEMU无改动。仅本地commit，未push，4.5继续跳过。

## 2026-11-19：阶段6性能优化完成，未提交

- 用户反馈15分钟级等待。先测旧28-token profile和真实参数微基准，发现原编译末尾-O0、64B参数每次4KiB BO/VM_BIND/UNMAP，以及idle BH续跑等待。仅O2+缓存的探索仍>330秒，主动结束并保留FAIL/停止说明；缺文字环境的首版与TAP枚举0也保留，不凑PASS。
- 软件栈新增gpgpuSetLaunchCache(0–8)，仅成功终态的LaunchValues参数页入池；默认API关闭，pooled聊天显式1槽。所有在途/错误/EMFILE/CPU ownership路径保持隔离，新增中文注释和控制/真实guest测试。QEMU三文件增加默认关闭x-queue-eager及统一续跑helper，单step/descriptor预算、fault/reset/watchdog不改；独立build-inference/O2保留原build。
- 演示默认optimized/eager/pooled，debug自动idle。两组三轮同一29-token问题、每问54239 COMPUTE、权重805MiB只上传一次：pooled TTFT130.703/128.988/129.624秒，中位129.624，decode中位10.466；causal无缓存292.765/284.504/285.458，中位285.458/18.624。原889.564/50.721历史不覆盖；暖轮分配54247→8，SYSTEM空闲缓存4096B、关闭13类资源全0。
- 组合新策略与原记录约6.86倍首token、4.85倍后续间隔；同构建/调度的缓存贡献约2.20倍。仍非秒回，未把EOS间隔外推成长回答吞吐，也未宣称重跑256或完整FP32。
- 独立verified两步每步151936 logits，max_abs 8.845e-5/1.235e-4、cosine>0.99999999998、top5=5，next17/151645。两组各162717 fast/fallback0，verified54239；idle/eager各129QTest、真实KASAN/lockdep两组微基准/资源零、runtime控制/新缓存ASan及最终33host通过。48产品C/头、8实际host执行文件、29设备文件与run/hash交叉核验。
- 原始run在/tmp/gpgpu-cache-*与/tmp/gpgpu-inference-qtest-*，冻结文本归档软件栈docs/实验记录/阶段6性能优化；源码tar按SHA留被忽略build/6-chat/source-cache，旧O2探索二进制留qemu-cache。只结束明确属于本轮失败/探索目录的VM，未操作用户自己的QEMU。
- 学习/机制/命令见软件栈docs/03-实现与复审/阶段6-问答与性能/阶段6性能优化记录.md，README、文档索引、记忆/路线/决策同步。48/8/29源核验之外，未使用的demo默认值/测试文件变化分开说明。本轮未commit/push；4.5继续跳过。后续若继续性能，应测新profile并处理QMAT stride/单任务预算，不能只改M或拉大watchdog。

## 2026-11-19：聊天正文与等待时间排版

- 用户给出`1+GPU生成中，已等待150秒…1等于2`的实际混排，希望时间右对齐。新增host/terminal.py，状态写右侧、正文游标保存/恢复，接新文字前擦除状态；中文按显示列宽对齐，长句占满时状态另起一行。没有后台UI线程，不额外发送协议请求。
- cli.py保持回答stdout原字节、JSONL事件；TTY有角色和中文分组/stats、结束摘要，非TTY保持JSON命令结果/普通文本。demo.py共用同一Terminal，保留连接/VM所有权。README补终端示意。无C/guest改动，无需部署镜像，重启聊天生效。
- 现有33host测试通过；/tmp/gpgpu-terminal-preview.py使用真实PTY和模拟状态检查第79列对齐、150/181秒提示、`1+1等于2。`连续正文、40个满行中文/自然换行、统计与原始管道。布局示意/模拟耗时不算真实推理测试；未重复跑分钟级模型或改写原性能证据。检查日志/tmp/gpgpu-chat-terminal-check-final.log，预览/tmp/gpgpu-terminal-middle.txt与/tmp/gpgpu-terminal-final.txt。
- 本轮未commit/push；前一轮性能改动和证据仍在工作区，后续提交时应一并检查范围。

## 2026-11-19：按用户要求保留右侧日志历史

- 用户明确右侧时间按顺序一行一行保留、允许左侧空白。terminal.py改成空格补齐＋追加换行；移除原地更新、游标控制、擦行及每token状态重放。部分正文放左边，日志放右边；长句占满时日志另起一行，后续正文从左侧继续。
- cli.py移除清状态调用，原始stdout回答和JSONL不改，README更新示意。只改host，不重新部署/运行GPU模型；旧原地刷新说明保留为历史，当前以本条为准。
- /tmp/gpgpu-terminal-history-preview.py真实PTY检查30/60/90/120/150/181/210秒日志各保留一次且有序、右边界第79列、部分正文/长中文、无ANSI及原始管道输出；预览/tmp/gpgpu-terminal-history-preview.txt。现有33项host回归全部通过，日志/tmp/gpgpu-chat-terminal-history-check.log。本轮未提交。

## 2026-11-19：按用户要求提交性能优化与日志排版

- QEMU `604d0d9`：`perf(gpgpu): 支持有界队列立即续跑`，三个设备文件，默认关闭的宿主调度开关与原预算/恢复路径。
- 软件栈 `c748eaf`：`perf(chat): 加速模型推理并保留右侧逐行日志`，345个源码、脚本、说明与原始文本证据文件。独立O2构建、参数页缓存、默认优化路由和最终逐行保留日志共同提交。
- 提交前复核317份冻结证据摘要，345份暂存内容与工作区逐字节一致，无二进制、模型、镜像或构建缓存。原始日志的CRLF/空格保留，只对可编辑代码/文档做空白检查。
- 沿用已通过的两组各三轮完整模型性能、全词表比较、两种调度各129QTest、真实诊断/资源归零、缓存sanitizer及最终33host/PTY检查；提交阶段无新实现变更，不重复分钟级模型测试。
- 指南同批同步决策、记忆、路线和本条交接记录；只做本地commit，未push。

## 2026-11-19：按用户反馈重写阶段6性能优化记录

- 用户反馈旧记录逻辑散、重点不清、术语难懂。重写软件栈docs/03-实现与复审/阶段6-问答与性能/阶段6性能优化记录.md，开头先给三种配置/实测结果，前3节集中解释问答耗时与三项优化，按“旧流程→原因→新流程”展开；BO、BH、fence等术语随用随说明。
- 把排查过程、正确性验证、日常启动/对照、源码路线分开；三轮原始样本、小矩阵与冷启动数据放附录。区分装载/首token/后续token，以及组合6.86倍与缓存单独2.20倍，保留未完成探索和实际工具错误。
- 本轮只重写说明，不改实现或冻结证据。核对26个链接、9项主目录锚点与全部标题、4段shell示例语法；三轮统计与原JSON一致，317份冻结证据摘要不变。未重复运行模型或设备测试，未提交。

## 2026-11-19：建立从入门到全项目维护的学习手册

- 按用户要求新增软件栈docs/01-学习指南/GPGPU项目学习与掌握手册.md。先给当天起点与项目/术语/地址地图，再安排八站当前源码路线；按阶段0到6及性能优化串起历史动机、38个已核对的仓库提交锚点与阶段报告。
- 明确阶段2旧cdev与当前DRM/accel、host与guest、x86 guest与RV32 GPU、CPU/DMA/GPUVA/VRAM地址的区别；补构建产物/clangd、Git只读历史与独立worktree、产物配套与证据边界。4.5仍跳过，RDMA未实现，不改变原目标。
- 学习重点包括所有权/同步/错误接受边界、八个真实问题复盘、lspci/sysfs/debugfs与聊天日志观察、六个动手实验、一周全貌路线和十二道自测题。命令均附中文用途与执行位置，模型实验沿用已有入口和预算。
- 在两个仓库README、软件栈技术/总结索引加入入口，并给原代码阅读入门加阶段2范围说明，避免把旧节点和WAIT/REAP当作当前主线。保留上一轮性能记录重写，不改运行代码或冻结日志。
- 检查147处本地链接/目录锚点、9段shell示例语法、38个历史提交存在性及文档空白，均通过。本轮只验证文档，没有重跑模型、QTest或guest；未commit/push。

## 2026-11-19：分类整理软件栈docs并建立有序导航

- 按用户要求将docs根部48篇文档归入01-学习指南（7篇）、02-接口协议（14篇）、03-实现与复审（27篇）。实现记录分阶段3/4/5/6；索引按实际学习顺序排列，5P在5A之前、整阶段复审在阶段末尾。原文件名保留。
- 重写docs/README.md为总导航，新增分类/阶段/实验导航8页，移动文档补返回入口。根目录仅保留README与分类文件夹，不继续堆积多轮进度；阶段总结与计划保持原职责。
- 更新软件栈和GPU-guide中的可维护文档链接、显式路径，以及7个证据收集脚本的文档白名单或生成README链接。补手册目录图并修复5B-5/6一处原有小目录锚点；保留上一轮手册与性能记录的未提交修改。
- 实验记录原1618份文件保持原路径与SHA不变，只新增根导航；历史冻结README/manifest/日志中的路径不改写，当前说明入口由新导航提供。
- 检查103篇可维护Markdown的1945处本地引用，迁移新增断链为0；软件栈原有锚点问题已修，另17处旧失效引用位于未改动的GPU-guide/gpgpu参考项目.md，属于其他参考项目路径。7个Python脚本语法、9个生成说明目标、手册/性能记录13段shell语法和diff空白检查通过；没有执行采证脚本、改写历史摘要或重跑模型。未commit/push。

## 2026-11-19：提交学习手册、性能复盘与文档分类

- 按用户要求提交本轮累计文档工作。软件栈提交872d241（docs: 整理项目文档并补全学习与性能复盘手册），包括全项目学习手册、性能记录重写、分类导航、引用修正及7个采证脚本的路径更新；指南同批提交跨仓库链接与交接记录。
- 提交前复核103篇可维护Markdown的1945处引用，无新增断链；1618份原实验文件SHA不变，7个Python脚本语法与暂存空白检查通过。阶段整理时已检查的生成链接与13段shell示例沿用，无运行实现变化，不重复模型验收。
- 只做本地commit，未push；QEMU仓库本轮无改动。上方“未提交”为各步骤完成当时的历史状态。

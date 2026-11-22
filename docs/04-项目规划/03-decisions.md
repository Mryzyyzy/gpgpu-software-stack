# 决策记录

最后更新：2026-10-30

## D026：3F可观察恢复与分离诊断/性能

决策：engine reset保留VRAM、旧epoch取消；root full reset清VRAM并推进content_epoch，旧file报告CONTENT_LOST。普通应用不获得新的RESET ioctl，不重放任务。debugfs只提供诊断与root注入，不是稳定UAPI；trace与资源当前量/峰值区分硬件完成和最终回收。

调试使用独立 `linux-7.2/build-gpgpu-debug`，真实启用KASAN/lockdep并跑guest；性能使用普通内核。部署前首次加载gpu_sched即显式RR，不能依赖credit=1自动公平；该模块参数是全局策略，不在驱动中改内核全局变量。

性能比较只逐项切变量：同快照强制REPLACE/复用；相同256 KiB分块的legacy/accel runtime。分块依据非页对齐/物理碎片化的最坏65个页段加FENCE，而非假设1 MiB永远能装入256项ring。保留完整样本、CPU copy字节、真实TLB/PTE计数、配置和hash；TCG结论不能外推真实GPU。范围COW、staging/参数池和fault replay仍未实现。

## D001：使用当前目录作为长期工作区

决策：`/home/yzy/work/gpgpu/GPU-guide` 作为轻量长期工作区，用来保存上下文、计划、决策和交接记录。

原因：该目录已经包含项目计划书、camp index、硬件手册、实验手册和参考项目材料。

影响：后续 Codex 会话在做项目级工作前，应先读 `AGENTS.md` 和 `02-project-memory.md`。

## D002：保护 camp baseline 路径

决策：阶段 0 先保证 camp baseline 兼容性，再做更大的软件栈扩展。

原因：17 个 QTest 是计分和正确性的锚点。

影响：扩展工作不能让 baseline 变得难以解释或难以验证。

## D003：把 Linux DRM/accel 作为核心差异化

决策：长期 KMD 目标是 Linux `drivers/accel/` / DRM 风格接入，而不只是自定义 cdev 或 RVOS 风格驱动。

原因：项目计划书把 DRM/accel、GEM、drm_sched、dma_fence、GPUVM 和 managed memory 作为区别于参考项目的工程深度。

影响：cdev KMD 是过渡阶段，不是最终架构。

## D004：读参考设计，但避免盲目复制代码

决策：RVOS GPGPU 参考项目主要用于设计对照；除非明确接受其许可证义务，否则不直接搬代码。

原因：项目材料中标注参考项目为 AGPL v3。

影响：核心代码尽量独立实现，这对面试叙事和许可证边界都更清晰。

## D005：ring 是阶段 1 之后的唯一主提交路径

决策：阶段 0 的 `DISPATCH` 寄存器仅作为 camp 兼容接口保留；cdev KMD、DRM KMD 和 UMD 都通过 command ring 提交。

原因：避免 cdev、DRM 和异步设备阶段各自维护一套提交协议。

影响：阶段 1A 必须先定义 ABI v1、guest RAM ring、BAR4 doorbell、completion seqno 和 reset 语义。

## D006：GPUVM 使用 4 KiB 基础页

决策：GPUVM v1 使用 4 KiB PTE，64 KiB 仅作为后续可选 large-page capability。

原因：4 KiB 能直接映射 x86 guest 普通页、shmem BO 和 HMM 页面；固定 64 KiB 会要求物理连续或额外 IOVA 拼接。

影响：PTE 与 TLB 从一开始保留 page-size 编码，但阶段 3 只承诺 4 KiB。

## D007：明确四种地址空间

决策：代码和 ABI 中严格区分 CPU VA、GPUVA、DMA address/IOVA 和 VRAM offset。

原因：`pin_user_pages()` 得到页面并不等于设备已获得 DMA 地址；SYSTEM PTE 与 VRAM PTE 的目标空间也不同。

影响：SYSTEM 访问必须经过 Linux DMA API 和 QEMU PCI DMA API，PTE 需要 target-space 标记。

## D008：统一内存分成 HMM mirror 与页面迁移

决策：阶段 4A 先完成 `mmu_interval_notifier + hmm_range_fault` 的系统内存镜像和缺页重放；阶段 4B 再验证 `DEVICE_PRIVATE/migrate_vma` 页面迁移。

原因：地址镜像和物理迁移是两个不同难度层级，永久 GUP pin 与可迁移页面也不能混为一谈。

影响：若 device-private 不适合虚拟 PCI VRAM，显式迁移只能作为有清晰边界说明的 fallback。

## D009：执行后端可替换，Vortex 不承担大模型性能

决策：抽象 `gpgpu_backend_ops`，支持 builtin、Vortex simx 和 fast-kernel；Vortex 放在 Qwen 前做差分验证。

原因：内置解释器适合正确性，Vortex 适合 ISA/SIMT 对照，fast-kernel 才是大模型性能路径。

影响：三种后端共享 queue、GPUVA、VRAM、fault 和完成 ABI，guest UAPI 不因后端变化。

## D010：阶段 1 ABI v1 使用单一 guest-RAM command ring

决策：ABI v1 固定一个 queue 0，ring 位于 guest RAM；descriptor 固定 64 字节、little-endian，BAR4 的 32 位 doorbell 写入新的单调递增 tail。队列先支持 NOP、COMPUTE、DMA、FENCE。

原因：这条路径能从第一天验证真实 PCI DMA address，并让阶段 2 的 Linux KMD 使用 `dma_alloc_coherent()` 无缝接入；同时保留 legacy DISPATCH 给 camp 测题。

影响：SYSTEM 地址必须经过 `pci_dma_read/write()`，VRAM 地址是 BAR2 内部 offset，不能混用。阶段 1A 使用 `IRQ_STATUS` 锁存完成/错误，并在 `IRQ_ENABLE` 允许且 MSI-X 已启用时，分别向 vector 0/1/2 调用 `msix_notify()`；`completed_seqno` 始终是可靠的轮询完成依据。

## D011：阶段 1A 保留 IO-backed BAR2

决策：阶段 1A 的 BAR2 继续使用 `memory_region_init_io()` 与 `s->vram_ptr`
后端，不切换为 `memory_region_init_ram()`。

原因：现有实现把 BAR2 的小端序、1/2/4/8 字节访问和越界错误统一在
`gpgpu_vram_read/write()` 中。RAM-backed BAR2 虽能减少每次客户机访问的回调
开销，但会绕过这层显式 fault 语义，并要求重新梳理 RAM 的所有权、reset 清零、
migration dirty tracking 与更大 VRAM 的性能测量；在尚未有驱动 mmap/tensor
吞吐基准前，切换收益不可量化。

影响：阶段 1B 继续以功能正确性为优先。进入阶段 2 前，以独立实验分支比较
64 MiB/512 MiB 顺序读写和 migration 行为；只有官方 17 项与阶段 1 测试均不
回退、越界语义有替代方案且测量显示收益时，才考虑切换。

## D012：阶段 1B 以最小 backend ops 隔离计算后端

决策：设备前端通过 `gpgpu_backend_ops` 提交 COMPUTE；阶段 1B 先注册
`builtin-rv32`，并让 legacy `DISPATCH` 与 command ring 共用该入口。DMA、IRQ、
queue 和 VRAM 不放入 backend。

原因：后续接入 Vortex simx 或 fast-kernel 时，不应修改 descriptor、doorbell、
DMA、完成序号和 Linux 驱动 ABI。当前只抽象一次 kernel 提交，避免在没有多后端
需求前把设备状态拆散成过度复杂的框架。

影响：后端必须接收明确的 `GPGPUKernelParams` 并返回执行结果；前端负责把结果
转换为 queue 错误、`completed_seqno` 和 MSI-X 通知。新的后端可替换 builtin，
但不得把 host pointer 暴露给 guest ABI。

## D013：阶段 1B 固定 64 字节 kernel args ABI

决策：COMPUTE 的 `kernel_args` 指向 VRAM 内一个 8 字节对齐的固定 64 字节参数块，
由 8 个 little-endian `u64` 槽位构成；`args_size` 只允许为 0 或 64。参数存在时，
设备在每个 lane 启动时把该 VRAM offset 写入 `x10/a0`。

原因：让 vector add、ReLU、GEMM 等 kernel 共享稳定的入口约定，同时保留空参数
kernel 与阶段 0 legacy 路径的兼容性。把所有地址明确为 VRAM offset，可避免在
GPUVM 尚未完成时混入 CPU VA 或 DMA address。

影响：阶段 1B builtin kernel 以 `lw` 消费每个槽位的低 32 位，驱动暂时把高 32 位
置 0；阶段 3 切到 GPUVA 时保留 64 位槽位和 `a0` 入口，只升级其中的地址解释。

## D014：阶段 2 使用单内核 ring 和每文件 capability handle

决策：阶段 2 只建立一个由 KMD 独占的硬件 queue 0，所有打开文件经内核
`submit_lock` 共享提交。每个 file 拥有独立 BO handle 和 job ID；用户不能 mmap
ring/doorbell，也不能提交原始 descriptor、DMA address 或 VRAM offset。

原因：阶段 1 设备只有一个 queue/context。由 KMD 把用户意图转换为设备地址，既能
保持实现简单，也能阻止一个进程构造越权 DMA 或破坏其他进程的 ring。阶段 2 的
双进程门禁验证软件对象隔离，GPUVM 硬件隔离留到阶段 3。

影响：阶段 2 cdev UAPI 是可替换外层，ring、seqno、pending job、IRQ 和 reset 核心
按框架无关方式实现。阶段 3 用 DRM/GEM/drm_sched 替换 handle 和调度外层。

## D015：阶段 2 的 DMA 使用短期 pin、SG 批量提交和 terminal IRQ

决策：H2D/D2H 每次操作用 `pin_user_pages*()` 短期固定页面，建立并 DMA-map SG；
mapped SG 被转换为多个 DMA descriptor，最后用 FENCE 收束。一个用户操作批量写入
ring、只敲一次 doorbell，且只在 terminal descriptor 上请求 IRQ。

原因：普通用户页不保证物理连续，设备 ABI 的单个 DMA descriptor 只能表达一段
连续 DMA 地址。按 mapped SG 拆分符合真实 Linux DMA 语义；短期 pin 不会提前引入
阶段 4 的长期注册、notifier 或迁移问题。terminal IRQ 可避免每个 SG 段产生一次
中断。

影响：job 必须持有 page、SG 和 DMA mapping 直到 terminal seqno 完成；reset、错误
和异常退出都必须走同一反向清理路径。D2H 使用 `FOLL_WRITE` 并在完成后 dirty unpin。

## D016：阶段 2 的 VRAM BO 使用 4 KiB gen_pool，cdev 采用 miscdevice

决策：阶段 2 用 `miscdevice` 暴露 `/dev/gpgpu0`，避免手写 cdev/class 样板；BAR2
使用 4 KiB 粒度 `gen_pool` 和 best-fit 分配，低 64 KiB 保留为 guard。mmap 只能映射
当前 file 拥有的 BO 子范围。

原因：4 KiB 与阶段 3 GPUVM 基础页一致，`gen_pool` 足以满足阶段 2 的简单 VRAM
区间管理；保留低地址可避免 offset 0 与分配失败值混淆。miscdevice 只是较薄的过渡
UAPI，符合阶段 3 将其整体替换为 DRM/accel 的计划。

影响：BO 由 handle、VMA、job 三类引用共同管理，销毁 handle 不代表立即释放 VRAM。
 正式 GEM handle、drm_mm 和 dma_fence 仍在阶段 3 接入。

## D017：kernel 参数中的设备地址由 KMD capability 绑定生成

决策：阶段 2D 的 `SUBMIT` 使用 `address_arg_mask + bindings[8]` 表达参数块中的
指针槽位。每个 binding 只包含当前 file 的 BO handle 和相对 offset；KMD 在发布 COMPUTE
descriptor 前验证范围、写入内部 VRAM offset，并持有绑定 BO 引用到 job 终态。

原因：RV32 kernel 的 64B 参数 ABI 需要 VRAM offset，但阶段 2 的安全边界明确禁止 UMD
知道或伪造全局 VRAM 地址。用 capability binding 保留既有 kernel ABI，又不让用户越权访问
其他 file 的 BO。

影响：参数中标量槽位仍由 UMD 写入 args BO；地址槽位必须由 binding mask 声明。阶段 3
迁移到 GPUVA/GEM 时，可将这层转换替换为 VM_BIND，而应用层无需重新暴露物理地址。

## D018：ring 空间按完整用户 job 预留

决策：KMD 在向硬件 ring 写入任何 descriptor 前，先计算整个用户 job 需要的 descriptor
数量，并等待足够的连续逻辑空槽；若 job 即使在空 ring 中也放不下，返回 `-E2BIG`，由用户态
拆成更小的逻辑传输。

原因：若先写入一部分 DMA descriptor、随后发现 ring 已满，用户 job 会处于“已经产生副作用但
没有 terminal FENCE”的半发布状态，超时、reset 和资源回收都会变得难以解释。先预留完整空间
让一次 ioctl 对应一次可追踪、可完成或可失败的 job。

影响：极碎的大用户缓冲区可能需要分块提交；`gpgpu-bar2-bench` 以 512 KiB 分块传输 64 MiB，
作为可复现范例。阶段 3 的 scheduler 可在 fence 层把多个小 job 组合成更高层操作，但不能破坏
阶段 2 的原子发布边界。

## D019：BAR2 保持 IO-backed，大块传输优先 DMA

决策：阶段 2 主线继续保持 IO-backed BAR2，不为追求 mmap 吞吐改成 RAM-backed；小型检查和
调试可 mmap BO，大块 H2D/D2H 数据走 DMA。

原因：guest 基线中，约 64 MiB 顺序读写的 IO-backed BAR2 mmap 约为 21-22 MiB/s，而分块 DMA
约为 1.0-1.1 GiB/s。QEMU/宿主负载会影响绝对数值，但数量级差异已经足以指导 API 使用方式。
RAM-backed 仍会改变 fault、migration 和内存所有权语义，不能只为了基准数字贸然切换。

影响：性能文档记录该基线，UMD 和示例程序默认使用 DMA。RAM-backed BAR2 作为独立实验议题，
未来必须同时通过迁移、越界语义和基准回归，才可改变本决策。

## D020：GEM backing 和 DMA mapping 各自保留唯一所有者

决策：SYSTEM 使用 shmem GEM，VRAM 使用独立 GEM+drm_mm，不混合强转。shmem helper
持有本地 DMA-mapped SG；PRIME helper 持有 importer attachment mapping，共用 exporter
resv。CPU cache 同步必须使用各 mapping 自己的 device；额外跟踪仅用于弥补通用 exporter
缺少 CPU access 回调的边界。handle、VMA、dma-buf 的引用独立，最后引用消失才释放 backing。

验证：三块 QEMU GPU 中一块导出、两块导入，避免同设备自导入快路径绕过 attachment；
SCM_RIGHTS、原 handle 关闭、故障 unwind、解绑/重新绑定和模块重载均通过。

## D021：3D-1 页表实验不提前宣布完整 GPUVM 能力

决策：两级 page walk 和执行器访存先通过默认关闭的 `experimental-gpuvm` 受信测试入口验证；
仅固定 context1 的 v2 COMPUTE，不开放普通用户 ioctl。默认 ABI1.0/caps0x3f 不变，accel
QUERY 仅宣布 BO/PRIME。多 context、TLB、VM_BIND/COPY、engine reset 通过后再正式开启能力。

原因：机制可独立测试，不代表完整协议已可用；不能让 KMD 根据能力位调用尚未实现的状态机。
验证：40/40 页表 QTest，官方17/17、阶段1自有14/14，三设备 guest 在最终QEMU上通过。

## D022：3C 受控验收不改写正式 GPUVA UAPI

决策：新增默认关闭、CAP_SYS_ADMIN限制的TEST_JOB，只接BO handle/offset NOP/COPY。
正式VM_BIND/SUBMIT/COPY仍待3E，QUERY不提前置SCHED/GPUVM用户能力。单引擎单scheduler、
credit=1、每file entity；整批descriptor预分配/校验，在resv/syncobj发布之后不再失败分配。
IRQ/poll只完成独立hardware fence，睡眠资源释放在worker；旧epoch工作取消，不重放。
RR通过标准gpu-sched模块参数选择，不修改内核全局调度变量。

## D023：研究线 GPUVM 与完成错误的观察边界

3D-2完成后，显式experimental-gpuvm启用ABI1.1/caps0x37f，默认ABI1.0不变。
context1–64、TLB按context/page/generation标记，局部失效不清无关context；engine reset
同步停止旧消费者并保留VRAM，full reset仍清VRAM。fault replay不开放。
标准timeline仅保进度，旧点可被GC折叠为stub；错误诊断要提前保留sync_file快照并查叶
fence，不能只看wait成功或chain容器。原始错误与修复记录在软件栈3C/3D-2实现记录中。

## D024：3E以不可变页表快照建立事务边界

决策：drm_gpuvm管理每个映射版本，bind完整预检/分配后才发布planned；实际根在前序job
结束后安装。planned、active、job分别持引用，旧页表/BO等换根ACK或engine停止后回收。
单串行engine仅驻留一个硬件context；同快照任务NOP复用TLB，改映射用全根REPLACE失效。
计算保守同步全部映射，COPY按双端范围收集，少报用户access不能绕过resv依赖。

原因：首版用O(全部映射页)的重建成本换取清晰的失败回滚、在途引用及权限降级语义，
不在活跃PTE上原地修改，也不伪称已经做到范围COW/生产性能。页表64MiB/设备、映射256/快照、
job128/file有界；KMD页表和DMA地址永不暴露为用户BO。

## D025：3E runtime显式迁移与精确完成

决策：默认accel，legacy仅显式TRANSPORT构建；失败不自动降级。每launch独立SYSTEM args，
参数COPY快照同步，计算异步；H2D/D2H独立staging保留到完成。每job独立binary syncobj立即
导出sync_file保存叶错误，内核仍支持timeline。Synchronize必须收尾全部D2H CPU copy。

fault先保存诊断再停引擎/推进epoch，出错file为FAULT，同设备其他旧file为LOST，需Close/Open；
不重放，也不虚构尚未冻结的用户RESET。完整故障压力/观测/性能A/B留给3F。实际问题与证据
见软件栈docs/03-实现与复审/阶段3-DRM与GPUVM/阶段3E实现记录.md。

## D027：外部完成凭据不能借用scheduler或模块生命周期

复审真实KASAN UAF证明：sync_file保留finished fence不保证scheduler存活。对外resv/
syncobj发布独立completion，在free_job镜像finished.error、先更新context终态并signal，
再放BO/页表，避免最后对象释放等待自身reservation。hardware/scheduler fence留内部。

每file独立fence context，发布锁内递增seqno，保留同entity依赖压缩与发布全序；不用每job
新context造成backlog依赖膨胀。按本地Linux7.2契约使用核心内嵌锁、无release/wait ops，
使终态fd不依赖已卸载模块的锁类key或回调；跨内核移植必须重新核对。runtime接受bind
后导出fd失败则标记LOST，不能假装映射没发生并复用GPUVA。真实失败和中间修复失败均
在3C–3F学习报告记录，不以旧验收掩盖新增边界。

## D028：阶段4按低地址镜像、精确恢复、迁移可行性分层实施

状态：2026-10-29设计选择；2026-10-30已落地4A-1/2和4A-3最小路径，自动补页/迁移仍待后续。ABI编号、字段与能力在4A-1冻结。详见
[阶段4A–4B实现计划](08-阶段4A-4B实现计划.md)，不改变项目计划书的4A/4B目标。

当前RV32和GPUVA均32位，因此首版同址访问限定低地址匿名私有内存，不能截断普通
x86_64指针。设备保存指令/lane/COPY进度，按有界step执行；补页后继续原执行点，
不从kernel头重跑。普通ring保持现有单engine/credit=1；维护mailbox在任务暂停时
仍能停止确认、换根、恢复以及执行4B迁移复制，避免补页命令排在自身后面的死锁。

逻辑VM版本与HMM backing代次分离；notifier必须在返回前撤销旧访问，queued/planned
也不能复活旧PFN。SYSTEM页面只在可撤销的任务租期短期pin，DMA地址仍由DMA API提供。
先全根重建验证正确性，再测批量补页与L2 COW，不提前承诺吞吐收益。

4B先两周spike：独立PRIVATE PFN元数据关联真实VRAM槽，验证migrate_vma、CPU回迁和
pgmap/remove生命周期；BAR2暂不要求RAM-backed。首版受限配额加应急回迁页池，记录
额外RAM代价，不宣称系统内存容量收益。采样LRU/防抖/预取有界且有A/B对照。若失败，
记录具体证据后采用总计划允许的显式迁移协议fallback，不能上报device-private能力。

## D029：4A-3先用同步短租期验证HMM，与设备手工恢复分开验收

4A-1设备ABI1.2的精确恢复由QTest手工补PTE证明；当前Linux驱动仍拒绝1.2，不在没有
fault worker时误启用replay。ABI1.1新增0x0b–0x0e userptr接口，普通QUERY布局保持72B。
USERPTR_COPY仅coherent x86_64/4KiB/HMM可用，局部短pin、DMA映射和临时同址SYSTEM根
只覆盖一次同步COPY，临时根不进入planned。新能力单独上报USERPTR_COPY，不叫完整managed。

notifier等待有界租期撤销；发布前trylock/检查未完成依赖，发布后放submit锁并有限等待。
超时先隔离临时image、停止匹配硬件访问，queued job不得重装已释放backing；最后撤销根
ACK再unmap/unpin。异步worker必须在4A-4重新验证锁序，不能直接照搬同步等待关系。
首版每范围1MiB、64范围/file、同步等待2秒，QUERY可发现；普通MM fault/分配/CPU调度
不承诺硬实时。FCSR按RISC-V显式映射，不能直接截取SoftFloat标志或用旧错误测试锁死bug。

## D030：4A-4先交付同步DEMAND COPY，复用完成链与独立维护mailbox

2026-11-13：更新D029当时的“Linux拒绝1.2”边界。新驱动接受显式ABI1.2，coherent FQ/vector3与轮询共用worker；用户通过原48B COPY的bit0选择DEMAND，QUERY增加bit5。结构/版本不变，主动flags=0仍2秒；DEMAND等待6秒，设备仍有1秒修复/5秒任务预算，scheduler兜底8秒。

DEMAND临时根不进入planned，提交前预分配L2、保持userptr叶无效；一次暂停一个执行点，按需补一页。唯一允许受控原地补叶的根属于本次租期，持lease_lock/ring_lock确认同任务暂停后修改，再经INSTALL_ROOT推进物理代次/全TLB失效和RESUME。普通快照仍不可变；不为每fault克隆全部BO，也不伪称已实现共享COW。开始epoch与物理generation分开。

ioctl持范围锁与唯一fault_mutex保活租期，worker用mmget_not_zero/remote GUP，不借current->mm。HMM不持lease_lock；notifier对驻留页撤销直接取消/停止ACK/unmap/unpin，不等待可能依赖mmap锁的job。只接受匿名普通页，写页map前检查PageAnon；在停止DMA后set_page_dirty/unpin，避免dirty_lock helper与迁移folio锁反序。UFFD VMA拒绝，GUP NOWAIT且有界重试。

IRQ/worker/reset沿用唯一完成仲裁，FQ异常须在观察时锁内取得expected hw fence，不能解锁后误取消新任务。detach先摘指针再排空worker；当前同租期最多256页、不留跨任务PFN。4A-5并发诊断压力与通用managed提交仍待后续；普通HMM guest通过不等于新路径KASAN/lockdep已验收。

## D031：4A-5撤销后继续、两阶段放行与短SRCU临界区

2026-11-13：更新D030当时的“驻留页撤销直接取消”策略。合法MM变化时，notifier在lease锁下递增注册generation，QUIESCE并清本租期叶PTE，INSTALL_ROOT取得全TLB失效ACK，再unmap/unpin。后台在MM失效结束后重查VMA与实际R/W权限，按原开始epoch/seq/token恢复COPY游标。无合法VMA、权限不足、dying、mm退出或停止ACK不可信走统一错误终态/reset，不等待自身job fence。

queued DEMAND只含空叶，可在启动时重基到当前注册generation；planned不存userptr物理backing。每次安装前同时校验HMM seq、generation和硬件完整身份。注销预取消需在submit锁下get临时kref，再放锁停止，最后等userptr锁移除；不能持submit锁等remove停止通知。

DEMAND等待、HMM和诊断门闩不持drm_dev_enter。访问按lease→短enter→ring，unplug之后的清理等dma_stopped；remove先停DMA发布完成事实，再排空worker/租期。原主动路径已经有外层SRCU，收尾必须沿用它，不能嵌套enter失败后反过来等待remove。

真实lockdep证明旧主动路径lease锁内GFP_KERNEL页表/job分配可形成回收→notifier→lease循环。采用内部start gate：锁外完成分配/发布，锁下复查HMM再放行硬件；gate由caller/job各持一份引用，依赖失败/先free_job也安全。没有关闭lockdep、使用紧急内存储备或另造用户fence。普通与独立HMM+KASAN/lockdep各20项及完整旧门禁通过，保留初版锁告警与SRCU挂起原始日志。通用异步kernel、4A-6/7与4B不在本次交付内。

## D032：4A-6复用SUBMIT与job所有权，单范围/单租期背压，优化以A/B为准

2026-11-14：保持设备ABI1.2、SUBMIT96B、QUERY72B，通过驱动bit6声明managed COMPUTE；reserved2仅在MANAGED时别名注册ID。一次提交只授权一个低地址匿名范围，全设备一个managed租期，满时EBUSY；runtime在1MiB arena内按页放多个数组，普通BO使用GPUVA高半区，暂不支持多个独立userptr ID的同任务组合。

lease由异步job持有heap对象和范围kref，以semaphore表达跨线程归还的单名额；HMM/分配/外部依赖等待不持lease/ring/SRCU。外部done之前detach/排空worker、撤根ACK、unmap/unpin。remove在停止DMA后剥离异步硬件租期，不等可能被外部依赖阻塞的job最终free；同步栈上lease仍有界join。主动COPY不得持同一范围lease锁排在其managed前序之后等待，改为EBUSY。

真实fault必需页先补，1/4/16页预取不越VMA/范围；可选准备失败降级，可选PTE已改而INSTALL_ROOT ACK失败必须reset。共享普通BO L2使用物理表独立refcount，修改目录在发布前COW，notifier/fault不分配表。普通bind保留全根重建；216样本显示每任务少分配8KiB但耗时收益不稳定，COW默认关闭。短pin不跨任务缓存，不以warm-run或零迁移冒称没有HMM/DMA成本。

当前256页范围使用有界数组，单engine消费者合并IRQ/poll，不增加XArray/hash等待者框架。16MiB明确超配额；4B的真实迁移、LRU、防抖和超VRAM仍未实现。新失败/修复/证据独立保存，不重写历史manifest。

## D033：4B-0先验证单页真迁移，独立维护通道与显式实验门禁

2026-11-14：继续真迁移路线，保持默认关闭。QEMU仍ABI1.2，以MAINT bit10及独立0x800–0x828寄存器协商最多4KiB同步H2D/D2H；不排到暂停COMPUTE后，不改其PC/token/seq。设备维护XOR32验证最新真实VRAM数据，但不等同SIMT kernel支持PRIVATE GPU PTE。

Linux仅在DEVICE_PRIVATE内核、显式设备能力和private_spike=1下开放root的64B PRIVATE_SPIKE入口/驱动bit7，原QUERY/SUBMIT不变。一个private页和共用drm_mm中的4KiB槽，PRIVATE PFN只提供MM身份，不作DMA地址。申请2MiB身份资源本地实际返回128MiB，struct page估算约2MiB；回迁保底一页RAM，消费后下一次迁入前补足，不维护有效shadow。

锁序mmap读锁→txn，CPU fault只用预分配目标、栈上数组和维护DMA；不借原用户VA或等原job fence。migrate_vma和migrate_device_*始终finalize，失败引用按实际所有权取回。正常解绑先按PFN回迁（包括已close的file/VMA），再unplug、停ring、memunmap_pages和归还allocator资源。驻留module/DRM/mm引用分别有明确归还点；full reset的检查到清VRAM由txn覆盖，驻留时EBUSY。不可恢复设备失败采用隔离/SIGBUS/最后VMA消失后回收的安全策略，但永久故障分支未实测，不承诺物理热拔或强制reset无损。

普通和独立HMM+DEVICE_PRIVATE+KASAN/lockdep各14项及3项内核HMM selftest、完整旧4A与121题设备回归通过。4B-1至4B-6、private fork/COW、批量/额外pin/超售/LRU及完整OOM/故障压力仍待后续，不因单页spike成功一起勾选。真实宏别名错误、资源低估、QTest空跑/重入返回值、诊断模式识别等保留原始证据。

4B-0收尾：成功迁入时在目标仍锁定期间保守标dirty，回迁携带设备写脏事实；未触达匿名零页设备写入/CPU回迁列为第14项。源码审计发现的潜在问题不写成已复现的swap数据丢失。

## D034：4B-1/2先用有界保留池验证多页MM事务，以实际PTE识别身份

2026-11-14：新增默认关闭、与spike互斥的private_migrate模式。默认2048页/8MiB VRAM及同量回迁RAM；共享drm_mm一次保留配额，明确空池也占容量，不称为LRU/超售或净节省RAM。bitmap分槽、PFN直接索引、(mm,VA)哈希、接纳代次和状态，64页批次按VMA拆分，逐页报告部分成功。

112B特权MIGRATE/16B结果，QUERY/SUBMIT及设备ABI1.2不变，驱动bit8声明显式批量迁移，不声明SIMT PRIVATE PTE。mmap→gate，GFP在两锁之外，CPU fault用预留目标与独立维护DMA，不等原job。源复制成功后才提交PRIVATE，失败finalize；应急目标提交拒绝时get/finalize/归还。folio_free只原子账本与驻留module归还；正常拆除按PFN回迁再unplug/停scheduler/拆pgmap。mm只mmgrab，池额外DRM引用。

自迁移owner仅作识别/计数，不跳过原userptr失效，原SYSTEM租期仍暂停/撤根/归还pin；旧HMM DEMAND COPY访问迁移页会先真实回迁，再走SYSTEM路径。设备诊断写遵守VMA权限及物理独占/COW；共享时CPU先回迁/COW，不直接修改共享VRAM。

初版25题双内核通过后，新增mremap旧VA复用题实际失败：缓存身份不能证明当前CPU PTE。修复XOR、INSPECT和幂等迁入为MM隔离窗口中的真实PFN判断，不靠哈希猜驻留；无法隔离/判明时UNRESOLVED，不误报CPU/GPU。generation为当前池内槽接纳身份，跨重绑重新INSPECT，不能替代reset_epoch。真实pin/坏DMA与模拟失败分别记录。

最终两内核各26项、旧14/HMM3/完整4A、121项QTest及46项主机自测通过，普通/诊断和无DEVICE_PRIVATE模块W=1。4B-3至4B-6、PRIVATE GPU PTE/按需迁入、完整OOM/永久设备失效压力与runtime尚未完成；新报告/首次失败/原始证据独立保存，不重写4B0冻结manifest。

## D035：4B-3/4使用真实访问采样、有界软策略与显式错误隔离

2026-11-14：QEMU仍ABI1.2，显式experimental-access/bit11开放BAR0 0x840..84c。实际VRAM数据提交与TLB命中、维护RMW原子置位；迁移/probe/CPU BAR访问不标热。2KiB位图原子取走清零，KMD唯一消费者、gate保护采样/复用，单槽W1C去旧热度；只叫采样LRU，不冒称同批硬件访问全序。

KMD migration_lru默认关闭，bit9/136B策略接口独立于旧112B迁移布局。链表MRU/尾部冷页、90%/75%默认水位、128默认扫描限额、1/4/16窗口、近期CPU回迁防抖；只对ALLOW_SYSTEM软请求运行，旧严格请求仍ENOSPC。每窗口setup前淘汰，目标RAM来自预留页；找不到进展即SYSTEM，不无限扫描。旧HMM DEMAND COPY真实验证SYSTEM fallback可用，不代表PRIVATE GPU PTE完成。

CPU回调不分配目标、不等原job，GFP补充在mmap/gate外。受控分配失败下已接纳页仍可回迁，新接纳不透支保底。full reset驻留时EBUSY，engine保数据；门闩位于gate外、等待2秒上限。持续D2H错误三轮后隔离到最后VMA消失，CPU SIGBUS而非旧shadow；全局pool/隔离数在memunmap及资源归还后递减。模型故障注入不等同物理热拔/全局OOM证明。

三次真实失败均保留：全局RESET漏清位图、隔离保活导致新minor1而测试硬编码0、小窗口释放/复用槽后旧逐页结果指针串用。结果改为各窗口finalize后按值快照，不借可复用记录到ioctl末尾。可选map/copy/commit失败仅在CPU权威已确定后降级。

两内核各18项/三次重载、旧26/14/HMM3/4A及129项QTest、49项host与兼容W=1通过。4倍工作集256/64页淘汰208、H2D1048576/D2H851968字节；4页防抖开/关额外H2D0/16384，仅复制量对照。固定8MiB保留池费用不变；PRIVATE GPU PTE、4B-5/6 runtime/完整性能矩阵及物理故障仍待后续。证据独立冻结，不倒填旧HEAD或改历史日志。


## D036：4B-5/6复用HMM租期和迁移提交点，按backing区分所有权

2026-11-14：PRIVATE_COMPUTE bit10与SUBMIT_PRIVATE bit3，96B提交不变，root实验默认关闭。runtime预取分窗口、先同步本device，部分结果不伪装事务回滚；原LaunchManaged也依据真实backing映射PRIVATE，新入口额外允许GPU fault单页迁入。

HMM dev_private_owner仅在多页池有效；PRIVATE不GUP/DMA-map元数据PFN，lease/read_retry后查固定VRAM offset并get_page，叶安装ACK后RESUME；SYSTEM仍pin/map。CPU notifier对两类都撤根ACK再归还；offset查询不取gate，避免gate→MM notifier→lease的锁逆序。worker迁移记录取vma->vm_mm，不借current->mm；只填空闲配额，必要时SYSTEM，不在同一fault内反复淘汰。

普通/诊断三算子与7项真实PRIVATE生命周期、旧门禁、129QTest、57host、runtime契约和旧accel/cdev通过。连续整页1MiB分16页dispatch，不放宽任务超时；972+270样本三轮，明确稀疏word与整页吞吐分子。防抖减少H2D但本次延迟未改善，超售预取更慢，保留负结果。实际失败及新冻结清单独立记录，不更新历史HEAD/hash；默认8MiB池+等量应急RAM不是净主存节省。


## D037：4A–4B复审先验证MM事实，保持终态和证据一致

2026-11-15：PRIVATE热页先HMM判定再read_retry/取引用，SYSTEM迁移每repair最多一次且迁移后重取快照；保留root受控基线，不以少做MM检查换速度。bit10 PRIVATE_COMPUTE同时检查policy、replay、userptr支持；LOST runtime不继续发新managed工作，空本地队列不代表同步成功。

独立memory trace保留旧任务事件原型，以device/context/epoch/seq/token关联，默认关闭且无PFN/DMA输出；真实trace与数据/引用断言分开验证。首版256页数组和单engine/单租期不引入额外XArray/故障等待者索引。完整门禁独立RUN_DIR，先诊断后性能，再检查无PRIVATE/无HMM构建、旧链路和官方题；拒绝覆盖已运行目录与冻结manifest。热页准备次数减少与时延收益分开报告，实际负结果也保存。

## D038：跳过4.5，阶段5采用显式计算契约与有界模型执行

2026-11-15：用户要求跳过4.5，制订5A–5B计划；本条是设计决策，尚未实现/冻结具体ABI编号。CPU reference与builtin承担数值对照，Vortex保留可选而不阻塞。fast复用COMPUTE、64B args和begin/step/abort；以含明确ID/版本的可执行RV32包识别语义，完整包快照/注册表校验，不按PC猜算子；所有数据仍走GPUVM/DMA，有限tile/step与精确输出游标，不绕过fault/fence/reset。

完整Qwen采用64MiB显存预算下的文件权重流式tile、有限BO池与固定执行计划，不扩大现有1MiB managed限制或假定驱动能持有整份模型。FP32使用4–8GiB guest，2GiB优先INT4 weight-only，单列实现/近似/量化误差。GQA、KV、在线attention、局部融合与top-k流式作为可验证的优化，不预报倍率。

统一内存必须区分驻留预取、PTE准备、同任务复用和跨任务重新建租期。5B-6规划有能力协商的有界提交前PTE准备，复用MM失效/撤销规则；若未实现fault下降门禁，不把普通BO零fault或PRIVATE驻留冒充通过。各包/风险/参考见[阶段5A–5B实现计划](10-阶段5A-5B实现计划.md)。

## D039：阶段5先规划可配置显存，保持存储容量与GPUVA窗口分离

2026-11-15：用户选择启动时配置几GiB、宿主按需分配，随后明确要求先写计划、不改代码。新增5P前置，暂定64MiB–16GiB/2幂、Linux64位宿主；默认64MiB兼容。匿名backing/discard避免启动/reset整块实写，动态访问位图覆盖实际容量，KMD大BO零化先独占后确认再发布，不能删除初始化造成数据泄漏。新增协议、cap/ABI及具体配额在5P-1冻结，当前没有实现。

物理显存扩大不改变RV32/GPUVA32位；当前runtime普通区间2GiB需以storage/view和既有VM_BIND按段访问高物理offset。SYSTEM/PRIVATE应急RAM配额不随VRAM盲目放大；模型优先常驻容得下的权重、有限窗口执行，不足才流式加载。D038中固定64MiB模型预算调整为压力基线，5A目标不变；5P计划独立描述真实guest/BAR/RSS/高位计算与安全测试。


## D040：5P用连续匿名VA与同步零化实现大显存，保留32位映射窗口

2026-11-15实现：容量size属性64MiB–16GiB/2幂，Linux4KiB宿主匿名映射，reset用discard；失败关闭VRAM数据入口而不伪报READY。动态访问word按容量，64MiB仍512；范围清零为独立同步邮箱，cap bit12/ABI1.3，2MiB分段，seq+epoch确认，无后台写入。KMD保留SYSTEM与PRIVATE应急配额，64MiB兼容额度，大容量按设备预算，56B独立MEMORY_INFO不改变旧QUERY。

runtime storage不占VA，view用既有VM_BIND映射64位BO offset到普通高半2GiB，job/页表/fence生命周期不重造。清零EIO沿用DEVICE_LOST、Close/Open；新BO确认归零后才发布。实测8/16GiB初始/全局reset显存Rss+Swap=0，写64MiB约64MiB驻留；高位COMPUTE/PRIVATE和诊断/旧门禁通过。非在线热扩容、不升级RV64、不宣称净RAM节省/宿主OOM无损。完整证据见软件栈阶段5P记录。


## D041：5A-1独立计算包版本，支持集合只报告已实现项

2026-11-15：计算包major1/minor0独立于PCI ABI1.3/UAPI1；64B可执行头/64B参数，固定JAL+magic识别，DEMO_ADD1 ID1/84B完整字节登记，其余ID不进入mask。显式experimental-kernel-abi、设备bit13与驱动bit12/56B COMPUTE_INFO，compute-backend当前只builtin，fast/unknown明确失败；不使用地址或shape猜算子。所有包/args读取在replay当前context通过GPUVM，格式错误与真实访存fault分开；旧默认路径不启用检查。

Native tensor元数据不当wire结构使用；固定JSON样本/预算/误差/基准字段，host独立Python字节编码复核C产物，真正执行由guest证明41→42。浮点误差阈值和fast MAC/scratch只是后续规范，不报已测性能；GEMM等ID保留但不虚构支持。候选JAL入口的前缀需要可读，builtin应用仍须遵守代码/参数不并发改写的生命周期；fast持久快照留待5A-3。实现/边界详见软件栈5A1记录。


## D042：fast先复用协议、固定快照和单输出tile，再做吞吐优化

2026-11-15。5A-2/3采用同一COMPUTE/args/fence，完整字节登记而非PC猜算子；默认builtin，显式fast支持vector/GEMV/GEMM，其余普通程序有计数回退。包/参数逐页持久快照、读A/读B/写C及K/输出游标保证缺页不重复累加/提交；只缓存值，不缓存host/backing指针。真正DMA错误fatal，不换后端重试。

数值先固定RNE、K顺序、乘加分离，所有RV32关键运算用SoftFloat并启用RISC-V canonical默认NaN。受控工具链/反汇编/机器码/零栈与独立double/位常量共同验证，不共享实现helper计算期望。首版标量tile、无worker池/BLAS；有硬工作/scratch上界、原绝对期限、公开命中/回退/进度/耗时计数。QTest往返墙钟不能冒充模型加速比；大矩阵复用/融合留到5A-6。详见软件栈5A-2/3实现记录。


## D043：5A-4采用显式FP32布局、独立栈与固定大小恢复状态

2026-11-16。新ID4–12在原计算包ABI1.0上加受支持schema，旧2/3/13不改；slot7定义4KiB独立guest栈顶，C包由固定工具链/白名单/静态帧/完整字节登记。fast逐tick最多一次页内访存，不缓存host指针；行统计/输出和MLP四阶段分开保存，保留原绝对期限和fence。

数学先稳定RMS缩放、Softmax特殊值、半区RoPE、GQA绝对因果位置；MLP保留显式G/U/activation中间面再down，无bias模式。权重固定output-major，任意stride/transpose不静默接受。native库只拥有临时code/args/栈，runtime用handle+storage_offset识别view别名并保持LOST状态；同权重embedding/head与显式attention组合链真实验证。先得到可观察基线，融合/在线attention/量化留后续，不冒称完整Qwen或未经测量的加速比。

## D044：低精度存储独立schema，有界工作区与可关闭优化

2026-11-16：新增计算ID14..18，不重解释旧ID。权重固定output-major、group32正有限FP32 scale、低nibble先存、逐行填充；BF16/FP8/FP4/INT4在设备K循环内解码并FP32累加，activation与归约继续FP32。独立Python oracle、手写字节及实际RV32与SoftFloat三路验证，实现误差与量化损失分开。

Native tile按真实MEMORY_INFO和机制余量规划，有限小集合，无自动调优。session保留code/args/stack和原fence；双缓冲先Finish再复用，不宣称单engine物理并行。在线attention保存m/l/逐维acc提交游标，activation按闭区间first-fit用实际BO偏移复用。三轮端到端/物理页峰值/误差证据决定是否启用，保留小形状online更慢、双缓冲无稳定收益等负结果；缺测字段null。

64MiB设备实际运行大于总显存的权重，设备仅有tile，不把整份权重解压。native MLP/attention首版保守限幅，未声称完整模型/真实GPU吞吐。见[契约](../02-接口协议/10-gpgpu-stream-v1.md)。

## D045：用户态层顺序、GPU KV与单一模型提交点

2026-11-16：5A-7/8采用独立gpgpu-llm顺序执行器，固定配置与有序权重；QKV bias、causal GQA、绝对RoPE、双残差、gated SiLU和tied head共用既有算子，不在KMD/设备增加模型层号。KV由GPU producer直接写cache尾部，arena按闭区间复用，X0/X1活到最终norm；代码/session/权重常驻，CPU只准备布局/标量和做诊断检查。

全模型/fence/有限logits/argmax/下载完成后才发布有效长度和next。提交后失败poison，逻辑Reset不冒充硬件回滚或设备恢复。独立CPU decode预期从完整前缀重算，避免共享KV错误；输入/权重变化及真实显存耗尽回收为必测。大但有限权重使logits溢出时明确IO，不能仅凭argmax索引合法就继续生成。

受控tiny格式不是Qwen模型格式。1/2/4层随机FP32门禁与真实Qwen5B分开；17步总入口强制检查全部集合/轮次/退出码，无skip。性能使用resident weights/session，Create不计入，普通与诊断分组，缺测字段null；原始失败和冻结父HEAD保留。见[契约](../02-接口协议/11-gpgpu-tiny-v1.md)。


## D046：固定真实资产、完整CPU往返与有界截断层验证

2026-11-16：5B-1/2固定Qwen2.5-0.5B base完整revision，原始BF16与导出FP32全部24层资产保留；GPU选择前1/2/4层仅作明确标注的截断门禁，不缩hidden/GQA/词表。资产SHA、tokenizer Git blob/SHA、官方参考commit与包版本分开锁定；C解析先范围/名字/shape，再选用tensor摘要，host全文件核验后只读盘部署。大权重与golden只进build，Git保存清单和工具。

真实profile与tiny共用层执行顺序；大矩阵FP32 output-major按512×1024、2MiB tile传输，逐token M=1与K方向C+=复用ID14。norm/bias/RoPE常驻，activation/KV不回CPU算。真实Evaluate只返回末位置完整151936词表logits，不在本阶段添加宽argmax或完整生成；5B-3仍独立交付24层/8-token。

设备F32+CACHE_A采用至多32项且不跨页条带，SoftFloat顺序和统一GPUVM不变，每MAC计费，保留cache关闭基线；跨页fault后修改已消费W的非幂等测试验证恢复游标。参考构造meta参数时必须单独物化non-persistent RoPE buffer，不能仅检查state_dict key齐全。详见[真实资产契约](../02-接口协议/12-gpgpu-qwen-assets-v1.md)。


## D047：完整24层Qwen使用typed资产、独立权重策略和GPU全词表归约

2026-11-16：5B-3/4保留固定Qwen2.5-0.5B base原24层、hidden/GQA/词表；v2资产明确区分FP32、BF16和group32 INT4。独立校准选40个MLP矩阵INT4，其余敏感矩阵保留原BF16，norm/bias/RoPE及activation/KV/累加为FP32。原模型/同量化模型的CPU参考分开，GPU greedy与固定历史teacher-forcing分开；8步验收忽略EOS，普通CLI按EOS停止。

权重provider只负责typed tile和存储策略，层执行器只编排算子。FP32 512列、低精度256列、K最多1024，host权重pack工作区2MiB。大显存使用storage常驻与单64MiB view换窗；小显存使用相同布局流式H2D。AUTO同时检查VRAM与file中的VRAM/SYSTEM占用，显式常驻不足直接报错。错误UNMAP后不保留可能已消费的view指针；遗留对象由runtime Close隔离回收。逐query attention重新规划QR/ATT生命周期，不能照搬批量执行的alias表。

全词表greedy由原ID12局部归约和新增ID19合并，tie取小全局ID，CPU不替换token。可选native RNE默认关闭，只并行独立输出列、不改变K顺序，特殊/次正规试算结果回SoftFloat；INT4要求显式CACHE_SCALE。低精度按三周期/MAC保守计费，单step另外考虑试算加回退的最坏六次标量运算，原字节/工作预算和watchdog不扩大。不把共享宿主的功能验收时间冒充5B-5受控模型性能。见[完整契约](../02-接口协议/13-gpgpu-qwen-full-v1.md)、[实际问题与复现](../03-实现与复审/阶段5-算子与模型/08-阶段5B3-5B4实现记录.md)。


2026-11-17 D047验收补充：保留FP32的64MiB view；mixed采用max(512KiB,实际最大tile span)，上限2MiB，当前ranked40为512KiB。原因是现有参数BO引发整根PTE重建，较大view会放大填表；这属于权重provider策略，不改KMD、数学或预算。旧并发stream诊断超时及两个中断实验独立保留；最终同中文prompt、2GiB guest/4GiB VRAM的小窗口诊断8步在6924.46秒通过，主集合160步/362408 dispatch、fallback0。CPU选行/位打包、GPU算子与独立CPU验收边界明确；5B-5受控性能和5B-6 managed仍未实施，4.5跳过。详见软件栈实现记录及阶段5B34证据。


## D048：参数来源独立契约与有界提交前PTE准备

2026-11-17：5B-5/6实施选择。旧LaunchKernel仍从GPU args BO拍快照；新LaunchValues只接CPU的8个值，独占SYSTEM参数BO、原重定位/SUBMIT/sync_file/LOST路径不变。算子显式选择，A/B一次只改参数策略，不同时变数学/精度/分块。固定26层桶观测，保留完整dma_resv同步集合，先计sync_objects/ns再考虑更精确依赖。

PREFETCH_ON_START是新accel cap bit13/SUBMIT flag bit4，使用原userptr_handle指整个登记范围，最多64页、低2GiB，2秒准备预算。依赖之后、COMPUTE之前复用HMM/read_retry/GUP/DMA或PRIVATE页引用，不伪造fault和维护token；尚未发布的失效与started转换共用ring锁。终态仍撤根/归还引用，跨任务重新证明，PRIVATE驻留不等于页表warm。新gate6用于首页准备后的MM竞争；无人放行耗尽原预算并失败，最后一页同样复查期限。真实片段补正式包栈后46页，保留首版遗漏/参数拒绝及门闩窗口失真失败。见[契约](../02-接口协议/07-gpgpu-prefetch-start-v1.md)及[实现记录](../03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)。最终限定门禁已通过，普通三轮A/B中位总时延393.88→306.15秒；真实片段三轮cold46/准备0fault。初版观察器/失败与最终产物身份分组保留，见[冻结证据](../实验记录/阶段5B56/README.md)。不外推真实GPU吞吐，5B-7/8仍待后续。


## D049：已接受的映射错误必须终止runtime，失败证据与当前总门禁分别保存

2026-11-17：5B-7模型回归抓到VM_BIND先接受后ETIMEDOUT时d->lost未设置，导致模型逻辑Reset可能假恢复。以ioctl是否接受任务区分：准入前ENOMEM/ENOSPC保留可重试；接受后fence/导出/查询错误停止runtime，保留首错，后续DEVICE_LOST，映射由Close回收。有限Wait仍在途与错误终态分开。QEMU固定执行对象改g_try_new0，NULL经现有queue_fail/IRQ/撤销收敛；只提供默认关闭的宿主x-property一次性注入，不新增模型wire ABI。

总验收保持普通/真实诊断独立14组；完整原24层/8步、原容限和7200秒不减。故障用最小模型定位，但仍走真实GPU/队列/fence/内核fd和sysfs。历史9阶段527份证据只读核验，不回填旧HEAD/产物/缺失source快照；当前实际root中的ELF/module再dump核SHA，验收器拒绝缺项/重复/泄漏。31份camp/阶段1逐题TAP加98题公开TAP构成129题。产品C/H必须在当前运行期间不变；独立工具/测试更新逐轮列差异，历史性能与本轮功能回归分开。详见软件栈5B-7/8实现记录和阶段5A–5B总结。

## D050：长行算子预算、成对观测与限定复审证据

2026-11-18：整阶段复审把RMSNorm/RoPE沿T轴固定切成至多16行，保持原100万成功tick预算、逐行浮点顺序、统一访存及fence。输入/输出binding增加片首字节偏移，cos/sin表地址不移动，绝对position增加片首行号；任一片失败即停止并poison整个Append，不发布部分KV有效长度。内部profile_active与用户profiling开关分开，所有成功/poison出口共用幂等profile_end；区间exit不能当成计算成功通知。

权重pack只清零数据到scale的对齐空洞，数据和scale仍完整逐字节覆盖，STREAM/RESIDENT共用布局。用0xa5工作区和typed尾块/跨窗回归证明无旧字节泄漏，不据此宣称新模型级加速比。

复审新建独立root、runner和证据目录，7组定向guest与历史5B78的14组分别记录。context=256容量下完整8步、真实256行算子、完整256-token长prompt是三种不同证据；后者未新增端到端压力参考，不宣称全覆盖。原完整诊断/FP32/性能与managed集合只读审计，不伪造当前重跑；逐轮源SHA、真实root内ELF/module和旧失败均保留。详细范围见[复审记录](../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)。

## D051：阶段6用现有计算栈实现文字问答，原RDMA顺延

2026-11-18用户新增演示目标，原项目书阶段6 RDMA顺延阶段7，4.5继续跳过。首个拟验收Qwen2.5-0.5B-Instruct，固定完整revision/模板/EOS及独立量化reference，Base原锁与证据不改。当前只规划，具体模型锁与协议编号在6A-1冻结，不把官网main检查当成已落地资产。

采用host模板/tokenizer/终端、guest常驻C worker和QEMU现成virtio-serial；driver/runtime/算子/fast路径复用，不增加模型专用ioctl。单活跃会话greedy，真实GPU next选择；现接口的全词表有限性检查继续保留。GPU实际已计算token账本是KV事实源，完整模板重新分词后只有严格前缀才增量追加，其他情况Reset/re-prefill；裁剪完整旧轮次，不能直接平移带RoPE位置的KV。

停止在当前GenerateStep/fence安全完成后生效，I/O线程不重入model，DEVICE_LOST不能被逻辑Reset伪恢复。性能先做常驻/复用/direct参数/准确KV，再按profile评估小M；当前256容量不冒称完整长prefill已验证，后者列入6F独立门禁与预先预算。详见[阶段6实现计划](11-阶段6实现计划.md)。

## D052：Instruct独立资产、完整boot身份与分层证据

阶段6实施锁定Qwen2.5-0.5B-Instruct revision 7ae557604adf67be50417f59c2c2f167def9a775，Base源锁/预算不改。重新校准72个MLP矩阵，40-INT4组合质量失败保留，24-INT4通过原均值门槛；host与guest握手整个128B boot SHA，权重/metadata/tokenizer另核摘要，重建工具不能自动改写信任锚。

产品worker只链接原GPU执行器；fake仅用于host协议/sanitizer，真实tiny用于新worker KASAN/lockdep生命周期，verified独立ELF逐步比较完整词表但不替换GPU next，snapshot独立ELF用于可关闭参数基线。不同证据不能互相冒充。每run保留实际根盘与只读模型盘身份，EXDEV回退稀疏复制。

完整256-token组14400秒超时失败，禁止延长冻结预算或拿容量/短组代替；先加独立逐层profile定位，不能未经测量就给出瓶颈占比或加速比。真实聊天/性能组仍在验收，阶段6不标整体完成。


## D053：阶段6完成，保留失败并以可见KV范围减少无效工作

2026-11-19收尾。Qwen2.5-0.5B-Instruct资产独立，正式mixed为24个INT4 MLP矩阵，其余按冻结策略；原40个组合质量FAIL保留，不降阈值。用户文字经host官方tokenizer、virtio-serial与常驻C worker，模型执行复用原runtime/DRM/accel/QEMU，无CPU模型/远程API回退。

因果可见范围按query取pos+q+1，QK/Softmax/PV共同采用紧凑布局，绝对位置与错误poison提交点不变，tap保留原形状；原Base/API默认关闭，新演示显式开启。长输入原14400秒FAIL保留，优化14090.76秒PASS；独占三策略各3轮TTFT median snapshot1303.567/direct943.909/causal889.564秒，只作本机小样本。

正式数据冻结后修终态busy/active与新epoch/state同锁发布、验收器非有限余弦拒绝；旧失败/隔离通过/最终32项host和sanitizer及真实tiny诊断分开归档。所有权由计算线程承担，停止等待当前step/fence，不跨线程释放。恢复性能只复用原始证据完整且源/产物相同的direct，不凑跨VM半轮；超时和活性判断用单调时钟，文件mtime不用作业务成功证据。4.5仍跳过，未自动commit/push。

## D054：推理与调试构建分开，有工作立即续跑，仅复用成功完成的参数页

2026-11-19性能优化。原编译命令后置`-O0`覆盖Meson的`-O2`；独立`build-inference/`显式O2并检查实际末尾选项，不启用fast-math。原调试版不覆盖。QEMU的`x-queue-eager`默认false，只把可运行工作用普通BH安排到下轮；每step/16描述符、权限、fault/PAUSE、watchdog和结束状态保持原约束，不以扩大工作预算或空闲忙转提速。

runtime新增默认0的0–8页CPU值参数缓存。每在途job仍独占槽，成功fence后才归还；PREP/FINI、重定位、SUBMIT、独立sync_file、LOST隔离保持原路径。COPY staging、GPU参数快照及managed租期不缓存；有未消费job修改策略返回BUSY。聊天显式单槽，只保留4KiB SYSTEM，关闭真实回收；不是池化fence或把提交当完成。

默认演示optimized/eager/pooled；debug自动idle，原causal/direct/snapshot可选。完整模型三轮129.624/10.466秒，相同优化构建/调度关闭缓存285.458/18.624秒；原889.564/50.721历史分别保留，不声称随机化大样本或实体GPU性能。新路径129题两种调度、全词表比较、真实诊断和33host通过；剩余小任务与矩阵性能须重新剖析，M>1必须处理stride及单任务预算，不直接许诺少四倍提交。详见软件栈[优化记录](../03-实现与复审/阶段6-问答与性能/02-阶段6性能优化记录.md)。

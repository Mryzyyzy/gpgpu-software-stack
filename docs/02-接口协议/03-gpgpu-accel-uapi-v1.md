# GPGPU DRM/accel UAPI v1（阶段 3A 冻结）

[返回分类索引](README.md) · [返回文档总目录](../README.md)

5A-1新增56B COMPUTE_INFO（ioctl 0x13），驱动cap bit12；旧QUERY不变，缺设备能力明确EOPNOTSUPP。字段与布局见[计算包ABI](08-gpgpu-kernel-abi-v1.md)。

5P扩展：旧QUERY仍72B；新增MEMORY_INFO ioctl `0x12`（56B）与驱动cap bit11 VRAM_STORAGE，详见[显存协议](06-gpgpu-vram-v1.md)。新接口独立协商，不复用旧reserved。

> **状态**：已接通 3E 的 VM_BIND、GPUVA SUBMIT/COPY 和 runtime accel transport。研究线设备 ABI1.1 提供正式用户 GPUVA；默认设备 ABI1.0 仍只提供 BO/PRIME，正式 GPUVA ioctl 返回 EOPNOTSUPP。特权 TEST_JOB 仍默认关闭，不用于正式计算。实现与真实问题见 [3E 实现记录](../03-实现与复审/阶段3-DRM与GPUVM/03-阶段3E实现记录.md)。

4A-3主动userptr接口继续支持。2026-11-13的4A-4新增ABI1.2自动补页路径：USERPTR_COPY设置DEMAND flag后，真实缺页经FQ/vector3/HMM worker修复并恢复原COPY；QUERY以bit5单独声明。4A-6现已通过原SUBMIT开放单注册范围的异步managed kernel（bit6），通用DEVICE_PRIVATE managed迁移接口仍未提供；4B-0开放独立root单页实验接口，4B-1/2另提供下文有界批量迁移入口。详见[实现记录](../03-实现与复审/阶段4-统一内存/03-阶段4A4缺页闭环实现记录.md)及[设备协议](05-gpgpu-abi-v1.2.md)。

## 1. 边界与四种地址

| 地址 | 由谁持有 | 用途 | 能否作为用户 GPUVA |
| --- | --- | --- | --- |
| CPU 用户虚拟地址 | 进程 | `mmap`、应用指针 | 仅REGISTER授权的userptr范围可同址使用 |
| CPU 内核虚拟地址 | KMD | MMIO/页表的 CPU 访问 | 否 |
| PCI DMA 地址/IOVA | KMD + DMA API | ring、SYSTEM 页、设备页表 | 否 |
| GPUVA | 每个 DRM file 的 GPUVM | COMPUTE/COPY 参数 | 是，仅设备 ABI v2 启用后 |
| VRAM offset | 设备和 KMD | BAR2 内部位置 | 否 |

前四项是必须明确区分的四类地址；VRAM offset 是第五个设备内部坐标，不能混用。用户接口绝不接受物理 DMA 地址、页表根或原始 descriptor。初版每 file 一个逻辑 context；当前 3A 的逻辑 ID **不代表** v1 QEMU 已支持硬件 context。

## 2. 通用规则

公共头：[gpgpu_accel.h](../../include/uapi/drm/gpgpu_accel.h)。所有自定义请求前 16 字节都是 `size:u32, version:u32, flags:u32, reserved:u32`。v1 要求 `size == sizeof(对应结构)`、`version == 1`、未定义 flags 和所有 reserved 为零；不接受更长结构，不静默忽略未知尾部。用户 ioctl 沿当前 Linux native ABI；固定宽度 `__aligned_u64` 使 32/64 位布局一致。设备协议另用 little-endian，KMD 必须转换。

| ioctl 编号 | 请求 | 结构大小 | 当前状态 | 所属阶段 |
| ---: | --- | ---: | --- | --- |
| `0x00` | QUERY | 72 | 已实现 | 3A |
| `0x01` | BO_CREATE | 32 | 已实现 | 3B |
| `0x02` | BO_INFO | 32 | 已实现 | 3B |
| `0x03` | BO_MMAP_OFFSET | 32 | 已实现 | 3B |
| `0x04` | CPU_PREP | 32 | 已实现 | 3B |
| `0x05` | CPU_FINI | 32 | 已实现 | 3B |
| `0x06` | VM_BIND | 56 | 已实现，需设备 GPUVM | 3E |
| `0x07` | SUBMIT | 96 | 已实现，kernel/args 均为 GPUVA | 3E |
| `0x08` | COPY | 64 | 已实现，src/dst 均为 GPUVA | 3E |
| `0x09` | CONTEXT_STATUS | 40 | READY/FAULT/LOST/CONTENT_LOST、fault 信息及 reset epoch | 3C/3E/3F |
| `0x0a` | TEST_JOB | 96 | 仅模块参数开启且 CAP_SYS_ADMIN | 3C 特权验收 |
| `0x0b` | USERPTR_REGISTER | 40 | 低地址匿名私有范围登记，不pin | 4A-3最小路径 |
| `0x0c` | USERPTR_UNREGISTER | 24 | 注销私有handle与notifier | 4A-3最小路径 |
| `0x0d` | USERPTR_COPY | 48 | HMM/短pin/DMA/同址PTE，返回前撤销 | 4A-3最小路径 |
| `0x0e` | USERPTR_QUERY | 32 | 查询注册上限、范围数、同步COPY时限 | 4A-1/3 |
| `0x0f` | PRIVATE_SPIKE | 64 | 默认关闭的CAP_SYS_ADMIN单页真实迁移实验 | 4B-0 |

标准 `GEM_CLOSE`、PRIME、SYNCOBJ 继续用 DRM 自带 ioctl；声明 `DRIVER_GEM/SYNCOBJ` 只是接入框架，不代表 3A 已能创建 BO 或执行 GPU 作业。

## 3. QUERY 与能力位

输入除 `size=72,version=1` 外全部清零；输出包含设备ABI/caps、accel能力、VRAM容量、限额、file逻辑context_id及reset_epoch。历史3A的accel_caps=0只表示当时尚未开放对象/作业，不是当前实现值。不能把逻辑context_id直接写成设备context选择器；硬件槽和页表根只能由KMD管理。

当前 ABI1.0 输出 `accel_caps=0x9`、`gpuva_bits=0`、`max_bind_ops=0`、`max_pending_jobs=0`。研究线 ABI1.1 输出 `accel_caps=0xf`、`gpuva_bits=32`、`page_size=4096`、`max_contexts=64`、`max_bind_ops=64`、`max_pending_jobs=128`。头文件的1024是协议上限，不是当前实现保证值，用户必须以 QUERY 为准。QUERY 的 context_id 是逻辑标识，不允许用户选择硬件槽；reset_epoch 是设备级队列恢复代次。

HMM配置开启时，ABI1.1再增加 `GPGPU_ACCEL_CAP_USERPTR_COPY=bit4`，当前 `accel_caps=0x1f`。不支持时保持0xf，新接口返回EOPNOTSUPP。原QUERY仍72字节，新增限额通过32字节USERPTR_QUERY返回，不能把新增能力写成旧程序必须接受的固定caps等式。

ABI1.2同时具备设备REPLAY及驱动HMM门禁时增加 `GPGPU_ACCEL_CAP_USERPTR_REPLAY=bit5`，4A-6增加 `GPGPU_ACCEL_CAP_USERPTR_COMPUTE=bit6`，当前accel_caps=0x7f。HMM不满足时不声明bit4/5/6，但普通GPUVM/BO仍可用。

### 3.0 userptr主动镜像接口

REGISTER输入 `cpu_va/bytes/perms`，输出每file私有handle；READ必需、WRITE可选，拒绝EXEC。范围须4KiB对齐，位于 `[0x10000,0x80000000)`，单范围最多1MiB、每file最多64范围。仅匿名私有普通页；文件/shared/IO/hugetlb和实际compound页不支持。它与普通GPUVA共用冲突检查，注册不能覆盖BO映射，VM_BIND也不能覆盖登记区间。

UNREGISTER输入handle，输出没有异步完成对象。注销不复用ID，旧ID返回ENOENT；普通GEM_CLOSE不能关闭userptr handle。跨mm使用继承/传递来的fd返回EXDEV；共享mm线程允许。范围不导出PRIME、不提供mmap，原CPU VMA归应用管理。

USERPTR_COPY输入 `handle/direction/offset/gpuva/bytes`。direction=0把userptr复制到普通GPUVA，direction=1把普通GPUVA复制回userptr。只准备本操作触及的页面，CPU VA作为临时GPUVA，SYSTEM PTE内填DMA API返回的地址。另一端必须由当前file的普通BO映射授权，不接受物理地址或原始descriptor。

操作按 HMM快照→短pin→序号重试检查→DMA map→临时页表→已有调度/COPY→停止/撤销ACK→DMA unmap/dirty unpin 收尾。临时根不进入planned，因此返回之后不会被后续普通任务再次安装。mprotect/munmap通知需要与活跃租期互斥；本最小路径等待有界COPY结束并撤销，此处描述flags=0路径；DEMAND worker及其撤销策略见下一小节。

接口同步返回，用户不提供外部依赖或syncobj；发现未完成依赖/锁竞争返回EBUSY并回滚。发布后最多等待2000ms，超时先标记临时image不可再次安装，再停止匹配硬件任务、撤销可达性。成功只说明此次COPY完成，不保证范围长期驻留。错误也可能已有部分数据写入，写回页按契约dirty unpin，不承诺全范围事务回滚。

USERPTR_QUERY仅输入size/version，其余字段为0，返回 `max_range_bytes=1048576/max_ranges=64/copy_timeout_ms=2000`。所有size/version/flags/reserved规则沿用v1，结构大小为40/24/48/32字节，u64字段按8字节对齐。

#### 3.0.1 DEMAND自动补页COPY（4A-4）

原48B请求结构不变。`flags=GPGPU_USERPTR_COPY_DEMAND`（bit0）选择自动缺页；未知flags仍EINVAL，设备ABI1.1返回EOPNOTSUPP。普通端仍须当前file的BO GPUVA，范围/方向/权限/跨mm/上限校验与主动路径相同，拒绝UFFD注册的VMA。

驱动提交空叶PTE，设备首访缺页；worker只对授权范围内的真实COPY fault做HMM/remote GUP/DMA map，然后INSTALL_ROOT/RESUME。只pin操作触及的页，下一次调用重新fault。全设备最多一个DEMAND租期，冲突EBUSY；未完成外部依赖仍EBUSY，不提供异步完成对象或用户指定token/页表。

DEMAND的fence等待上限为 `GPGPU_USERPTR_DEMAND_TIMEOUT_MS=6000`；旧QUERY的2000ms继续只描述flags=0主动COPY。设备每次修复1秒/单任务5秒预算另行生效。同步返回前撤销根并归还pin/map；失败可有部分写入，不承诺数据事务回滚。

4A-5更新：已驻留页发生MM变化时，回调先QUIESCE、清空本租期叶PTE并取得失效ACK、归还旧页，后台重新检查VMA及本次实际R/W权限后RESUME原COPY。合法madvise/COW/reader变只读可以继续；writer失去写权限、munmap、注销dying或mm退出则错误完成。回调不等待需要mmap锁的job fence。queued DEMAND根只含空叶、启动时重基于注册generation；planned始终不缓存userptr PFN。详见[4A-5记录](../03-实现与复审/阶段4-统一内存/04-阶段4A5并发撤销实现记录.md)。

flags=0主动路径使用内部start gate：准备、页表/job/resv分配都在lease锁外，放行硬件前才在notifier共用锁下复查HMM序号。并发MM变化导致快照失效可返回EAGAIN，不使用旧PFN继续传输；已开始的同步访问仍按原有界窗口收尾。DEMAND等待不持SRCU，driver unbind可主动取消，停止ACK之后才归还页。稳定结构/版本、地址与方向约定不变。

### 3.1 3B 对象、限额和 CPU 访问细则

| 项目 | 当前行为 |
| --- | --- |
| SYSTEM | shmem helper 提供页和本地已映射 SG；不能再对该 SG 重复 DMA map |
| VRAM | 独立 GEM 类型，`drm_mm` best-fit，4 KiB 粒度，保留低 4 KiB；发布 handle 前清零 |
| 大小 | 单 BO 最多 64 MiB；每 file handle 计费最多 128 MiB/4096 handles；每设备本地 SYSTEM 驻留最多 256 MiB |
| mmap | 用 fake offset，不是物理地址；支持对象内部页对齐子范围，拒绝越界、无授权、私有/可执行映射 |
| 生命周期 | handle、VMA、dma-buf 各持引用；关闭 handle 不释放仍被 VMA/dma-buf 引用的 backing |
| 共享 | 仅 SYSTEM PRIME；VRAM export 返回 `EOPNOTSUPP`；导入对象沿用 exporter 的 `dma_resv` |
| PREP | access 必须 READ/WRITE 非空掩码，timeout 为 0–5 秒，0 表示非阻塞检查；同 file/object 重复 PREP 返回 `EBUSY` |
| FINI | timeout 必须 0，access 必须与 PREP 相同；无 PREP 返回 `EINVAL`；最后一个 handle 关闭时自动 FINI |

BO_CREATE 输入的 handle、BO_INFO 输入的 domain/bytes、MMAP_OFFSET 输入的 offset/reserved2 均必须零，输出不能当作下一次请求的输入直接复用。句柄关闭归还 file 配额，但 SYSTEM 驻留计数/VRAM 区间直到最后引用消失才释放，不能用“关闭名字”绕过全局驻留上限。

SYSTEM 的本地 mapping 与每个 importer attachment 各自使用对应 device 的 DMA 地址和 cache sync；import attachment mapping 归通用 PRIME helper，对应 unmap/detach/put；本地 SG 归 shmem helper。导出 dma-buf 用 `DMA_BUF_IOCTL_SYNC START/END` 包围 CPU 访问；本地/导入 GEM 可使用 PREP/FINI。PREP 的有界 reservation 等待与 cache 同步是两件事，不是跨进程互斥。外部 exporter 的 CPU 回调本身也必须符合其 backing 协议；当前未承诺任意移动 exporter/HMM。

测试与运行说明：[驱动 README](../../gpgpu-accel/README.md#3b-三设备完整验收)。三个设备中一个 exporter、两个独立 importer，避免同设备自导入快路径掩盖 attachment 测试。异步 RAW/WAR/WAW 和外部 GPU fence 冲突现由独立 3C 测试覆盖，不追认成历史 3B CPU 测试的结果。

### 3.2 3C 受控提交与同步

`TEST_JOB` 不改写已冻结 COPY 的 GPUVA 语义。它必须同时满足模块参数 `enable_test_submit=1` 和 `CAP_SYS_ADMIN`，否则 `EPERM`；不接受 DMA 地址、VRAM 物理地址、context ID 或原始 descriptor。

| 字节偏移 | 字段 | 约束 |
| ---: | --- | --- |
| 0–15 | size/version/flags/reserved | 96/1/0/0 |
| 16/20/24/28 | op/src_handle/dst_handle/access_count | NOP=0、COPY=1，访问表至多64项 |
| 32/40/48/56 | src_offset/dst_offset/bytes/accesses_ptr | u64；指针仅用于复制一次访问表，COPY 偏移由 BO 大小校验 |
| 64/68 | in_syncobj/out_syncobj | 本 file 的标准 DRM syncobj handle，0 表示未提供 |
| 72/80 | in_point/out_point | 0 为 binary，非零为 timeline；输出 point 严格递增 |
| 88/92 | test_flags/reserved2 | 测试标志掩码0xf；reserved2=0 |

NOP 的源/目标/偏移/bytes 必须零，可带 BO READ/WRITE 访问表验证隐式同步。COPY 自动添加源 READ、目标 WRITE，支持 SYSTEM→VRAM、VRAM→SYSTEM、VRAM→VRAM；SYSTEM→SYSTEM 当前返回 `EOPNOTSUPP`，不以 CPU memcpy 冒充 DMA。同 backing 的重叠范围拒绝。单 descriptor 最多64KiB，整批含终态 FENCE 必须装入256项 ring，过大 `E2BIG`，且不能留下已发布 syncobj/resv fence。每 file 最多128个未回收 job，满额 `EAGAIN`。

锁定 BO/resv 后先收集隐式依赖，再发布自己的完成 fence。对外的 resv/syncobj/sync_file 使用独立 `gpgpu_done_fence`，由 `free_job` 镜像 scheduler finished 的错误并 signal，不直接暴露可能引用已销毁 scheduler 的内部 fence。每 file 一个 fence context，序号按提交锁内的发布顺序递增；Linux 7.2 核心初始化内嵌锁，终态后断开无 release/wait 的驱动 ops，因此完成 fd 可跨设备解绑、驱动卸载查询。read 等已有 writer，write 等 readers/writers；额外显式 syncobj 输入取并集。输入必须已经提交，不使用 WAIT_FOR_SUBMIT 等待未来点；拒绝明显自依赖、重复输出、非零 reserved 和未知标志。job 持有 BO 引用，IRQ 不执行可能睡眠的 GEM 释放。

四个 test_flags 为 DROP_IRQ=bit0（用 poll 发现真实完成）、BAD_DESC=bit1（生成非法版本，验证真实设备错误）、HANG=bit2（不敲 doorbell，验证1秒软件超时）、DELAY=bit3（延迟100ms发布，用于依赖/公平性）。HANG 与 DELAY 互斥；它们不是生产 UAPI 的性能旋钮。

timeline wait 只表示进度。错误从**提前导出的 sync_file 快照**查询：先 `SYNC_IOC_FILE_INFO` 获取叶数量，再提供 `sync_fence_info[]` 查叶 fence 状态，不能只看 chain 容器。标准 timeline 允许 GC 已完成的旧点；推进到后一点后再导出早期点，可能得到成功 stub，不是可永久查询的错误日志。3E runtime 因此为每项操作创建独立 binary syncobj 并立即导出 sync_file，内核同时仍支持显式 timeline 输入/输出。

设备错误 `EIO`、poll 超时 `ETIMEDOUT`；先停止旧 ring/DMA，再 signal。reset_epoch 推进后，已经接受但未开始的旧批次 `ECANCELED`，不重放；新提交可以恢复。硬件 transport seqno 在驱动生命周期内单调增加，不使用用户 timeline point 判断硬件完成。IRQ/poll 共享完成函数，晚到 timeout 只允许处理自己的独立 hardware fence。

## 4. 正式 GPUVA 请求的约束

- BO_CREATE 的 `bytes` 必须非零、页对齐，`domain` 仅 SYSTEM/VRAM；权限、大小、每 file 配额和溢出在 KMD 校验。BO_INFO、MMAP_OFFSET 只对本 file 可见 handle 生效。
- CPU_PREP/FINI 的 `access` 是 READ/WRITE 掩码；PREP 有界等待 GPU 使用完成，FINI 完成 cache 可见性步骤。不能把 fence 顺序与 cache 同步混为一谈。

CPU_PREP 的 timeout 约束 reservation fence 等待；外部 dma-buf exporter 的 CPU access 回调可能自行等待，驱动不能为任意外部回调承诺整个 ioctl 的硬实时上限。本驱动 exporter 的 begin_cpu_access 先等待相关 resv fence 再进行 cache ownership 转换；CPU_PREP 已经等待后，本地对象只执行 cache 阶段，避免重复无界等待。
- VM_BIND 的 `ops_ptr` 指向至多 64 个 32B `drm_gpgpu_bind_op`；KMD 必须只复制一次后整体预检。GPUVA 范围为 `[0x10000, 0x100000000)`，使用 u64 做 `gpuva+bytes` 溢出检查，4KiB 对齐。MAP 重叠拒绝，REMAP 显式替换，UNMAP 允许合法子范围；UNMAP 不读 handle。R/W/X 权限独立，W 需要 R。一个 batch 失败不发布部分映射。
- SUBMIT 的 kernel/args 都是 GPUVA；grid/block 不能为零；依赖 syncobj point 必须在同 file 有效，`max_cycles` 须有界。`accesses_ptr` 指向至多 64 个 8B `(handle, READ/WRITE)`，`access_count` 与 `reserved2` 严格校验；KMD 只复制一次，给每个 BO 建立 `dma_resv` 依赖，访问声明不替代 GPUVM 权限与 owner 校验。COPY 的 src/dst 也都是 GPUVA，不是 BAR2 offset。
- 同步点输入/输出用标准 DRM timeline syncobj handle+point，不能由用户伪造设备 seqno。BO 的 `dma_resv` 负责共享对象的 RAW/WAR/WAW 顺序。
- CONTEXT_STATUS 区分 READY/FAULT/LOST，附故障地址、原因和 reset epoch；故障后旧用户 fence 必须带错误完成。

### 4.1 当前实现的精确规则

- VM_BIND 支持1至64项，GPUVA、bo_offset、bytes 均按4096对齐；UNMAP 的 handle/perms/bo_offset 必须零，空洞 UNMAP 幂等。MAP 重叠 EEXIST；REMAP 替换范围并保留左右残片。零长度、低64KiB、超过4GiB、W无R、未知权限/操作全部拒绝。
- 整个 batch 在未发布 drm_gpuvm 快照上执行，任何预检、页表分配、输出 syncobj 校验失败都丢弃快照，不改当前计划。发布后若设备执行/依赖失败，则 context 进入 FAULT/LOST，不能把已接受但未安装的计划继续当有效映射。
- 每快照最多256个映射节点，全设备 coherent 页表预算64MiB。单根8KiB，二级表按覆盖的4MiB区域稀疏分配。旧表及 BO 引用保留到前序任务和换根 ACK 之后。
- SUBMIT kernel 必须4字节对齐且有X；args_bytes 为0或64，0时 args_gpuva 必须0，非零时地址8字节对齐并有R。block总线程最多1024，grid总block最多65536，总线程最多1048576；每warp max_cycles 默认100000、最多1000000，`grid_total * ceil(block_threads/32) * effective_cycles <= 8000000`。超出总工作预算 E2BIG。
- 用户 accesses 只是附加依赖，不能缩小安全访问集合；计算保守遍历所有映射，W映射加 WRITE reservation，其余加 READ。COPY 精确收集双端相交映射的 READ/WRITE。显式输入、隐式 resv 和前序 VM fence 取并集。
- COPY 单请求 bytes 为1至64MiB，支持 SYSTEM/SYSTEM、SYSTEM/VRAM、VRAM/SYSTEM、VRAM/VRAM。源需R、目标需W；同一 backing/resv 的实际范围重叠 EINVAL，包括两个不同GPUVA别名。不提供 memmove 语义。
- 驱动每file一个 entity/逻辑VM；串行 engine 同时驻留一个硬件context，换file时仅在队列空闲边界停队列、销毁旧槽、创建新槽。相同快照连续任务使用NOP，保留TLB；bind换根使用REPLACE/full-context失效，当前不做KMD范围失效优化。
- CONTEXT_STATUS：不可恢复GPUVA fault先保存fault_info/fault_gpuva，再停止引擎并推进epoch；出错file为FAULT，同设备其他旧file为LOST。通用错误以 `GPGPU_ACCEL_FAULT_ERRNO | 正errno` 表示。ABI1.2上授权DEMAND缺页可保持任务未终态并恢复原执行点；其他错误不自动重放，关闭旧file重新open。
- 3F补充 `CONTENT_LOST=3`：root诊断full reset清VRAM并推进content_epoch；旧file优先报告此状态，不能误认为原VRAM数据仍在。engine reset只推进reset_epoch并保留VRAM。结构布局/版本不变，没有新增普通用户RESET ioctl；root的debugfs control不是稳定UAPI。

### 4.2 runtime 的完成约定

默认 `/dev/accel/accel0`，可用 `GPGPU_DEVICE` 选择其他accel节点，不自动回退cdev。Malloc/Free 使用同步 MAP/UNMAP ACK；H2D返回前已CPU复制到独立SYSTEM staging，D2H目标必须存活到Wait/Synchronize完成。Launch先把最新64B参数COPY到独立SYSTEM BO，再按绑定表写GPUVA，不修改原始args BO。该参数快照步骤同步，设备计算仍异步；未宣称低延迟无阻塞launch。

每个job保留独立sync_file，Wait可逆序并消费指定job；Synchronize收尾全部D2H CPU memcpy但保留状态，最多1024个未消费条目，用户应逐项Wait。临时BO实际峰值还受256个映射及内核配额限制。等待timeout不销毁仍在途资源；已signaled的错误fence正常收尾。accel没有冻结的用户RESET ioctl，gpgpuReset返回DEVICE_LOST而不伪造恢复。

## 5. 负向测试门禁

`gpgpu-query.c` 验证能力与坏请求；`gpgpu-bo-test.c` 验证对象/CPU/PRIME边界；`gpgpu-sched-test.c` 验证同步和恢复；`gpgpu-vm-test.c` 验证VM_BIND坏指针/count/溢出/对齐/重叠/权限、失败batch/输出syncobj回滚、拆分、重映射、关闭handle、跨context GPUVA隔离及权限降级。runtime smoke覆盖三个算子、尾部哨兵、并发launch与全部D2H收尾。32位compat真实guest调用、完整热拔并发、页表预算压力与KASAN/lockdep属于3F，不能把结构布局检查当作这些门禁已经完成。

## 4A-6：异步managed SUBMIT扩展

原SUBMIT编号0x07和96B布局不变；offset92的reserved2使用同位置union别名userptr_handle。

| flags/字段 | 契约 |
| --- | --- |
| flags=0 | 旧BO语义不变，reserved2必须0 |
| MANAGED bit0 | userptr_handle必须为同一mm/file内仍有效的注册ID |
| PREFETCH_4 bit1 | 仅MANAGED时允许；与bit2互斥 |
| PREFETCH_16 bit2 | 仅MANAGED时允许；不设bit1/2表示单页 |
| kernel/args | 仍为普通BO的X/R GPUVA，不能将userptr授权升级为执行权限 |
| in/out syncobj/point | 复用原依赖和完成发布；不另加WAIT ioctl |

未知flags、两种窗口同时设置、缺ID、旧模式reserved2非零都返回EINVAL；不存在ID为ENOENT，跨mm为EXDEV，缺capability为EOPNOTSUPP。全设备一个managed租期名额，含排队时间；名额满返回EBUSY，同范围的主动COPY也背压，避免持lease锁等后序job。多个数组放在同一已登记范围，暂不支持一次提交多个独立注册ID。

临时根仅固定普通BO元数据并预分配userptr私有L2，初始叶无效；每次真实fault校验R/W、注册边界、任务epoch/seq/token及HMM backing代次。设备COMPUTE访问范围由每次访存检查，用户访问列表不是授权依据。只保留任务期间的短pin，独立对外done fence signal之前detach worker、撤根ACK并归还页。MM变化沿用4A-5的暂停撤销继续，权限失效/注销/mm退出错误终止。

Unregister/close先取消并停止活跃访问，排空worker后才移除notifier；异步job额外kref保持范围元数据。unbind停止DMA后直接剥离异步硬件租期，不等待一个可能阻塞于外部依赖的job最终free。具体锁序、所有权、17项生命周期、COW与性能边界见[4A-6/7实现记录](../03-实现与复审/阶段4-统一内存/05-阶段4A6-4A7实现记录.md)。

## 4B-0：PRIVATE_SPIKE可行性实验接口

这是默认关闭的实验入口，不是通用managed迁移ABI。结构64B，原有QUERY72B/SUBMIT96B不变；驱动QUERY仅在实验就绪时声明 `GPGPU_ACCEL_CAP_PRIVATE_SPIKE=bit7`。需要DEVICE_PRIVATE实际内核、ABI1.2/replay/设备MAINT bit10与 `private_spike=1`。

| 偏移 | 字段 | 规则 |
| ---: | --- | --- |
| 0–15 | size/version/flags/reserved | size64、version1；flags/reserved为0 |
| 16 | op:u32 | QUERY0、MIGRATE1、XOR32 2、RETURN3、INJECT4 |
| 20 | word_offset:u32 | XOR32使用的页内字节偏移，4字节对齐且<4096；其他op为0 |
| 24 | cpu_va:u64 | MIGRATE/XOR32为当前mm低地址页；其他op为0 |
| 32 | value:u64 | XOR32 mask≤u32；INJECT 0–3；其他op为0 |
| 40 | resident:u64 | 输入0，输出设备当前private页数（0或1） |
| 48 | cpu_faults:u64 | 输入0，输出成功CPU缺页回迁累计，不包含显式RETURN |
| 56 | metadata_bytes:u64 | 输入0，输出实际元数据resource跨度，本地128MiB |

所有op要求CAP_SYS_ADMIN，否则EPERM。MIGRATE/XOR32要求当前mm与打开file的owner_mm一致，跨mm EXDEV；XOR还必须匹配仍驻留页的owner/VA。QUERY、RETURN、INJECT是root设备级诊断，故不伪装每file独立private池。

MIGRATE仅接受 `[0x10000,0x80000000)` 内4KiB对齐匿名私有RW普通页；忙的单槽EBUSY，非法字段/高VA EINVAL，缺能力EOPNOTSUPP，拒绝类型EOPNOTSUPP，权限不足EACCES。它不把CPU VA或PRIVATE PFN当作DMA地址。返回成功时CPU PTE已经迁成PRIVATE，数据在VRAM，后续CPU普通load/store自动回迁。

XOR32使用设备维护通道更新真实VRAM，是用于验证“回迁读取最新设备内容”的诊断，不是SIMT计算能力。RETURN按PRIVATE PFN回迁，成功不增加cpu_faults。INJECT 1模拟下一次DMA-map失败、2模拟下一次复制失败、3拒绝下一次迁入的应急容量保证；0清除。它们是一次性软件诊断，不能称为真实IOMMU故障。CPU fault D2H失败返回SIGBUS，不能给应用旧shadow或零页冒充原数据。

驱动控制的full reset在private驻留时EBUSY；正常unbind先按PFN回迁，再拆pgmap。未经驱动协调的强制reset、物理surprise removal、完整managed/SIMT PRIVATE映射不在本轮保证内。设计、14项双内核门禁、3项HMM selftest和真实问题见[4B-0报告](../03-实现与复审/阶段4-统一内存/06-阶段4B0真实迁移可行性报告.md)。
## 4B-1/2：显式批量迁移接口

`DRM_GPGPU_MIGRATE=0x10`、`DRM_IOCTL_GPGPU_MIGRATE`，固定112B；`accel_caps`新增PRIVATE_MIGRATE bit8。仅`private_migrate=1`、维护设备/DEVICE_PRIVATE内核就绪、CAP_SYS_ADMIN且调用mm为file原mm时开放；与单页spike互斥，旧接口布局不变。它是MM/数据迁移接口，不是SIMT直接访问PRIVATE GPU页表的承诺。

| 偏移 | 字段 | 规则 |
| ---: | --- | --- |
| 0–15 | size/version/flags/reserved | 112/1/0/0；未知输入拒绝 |
| 16/20 | op/count | 迁移/INSPECT最多64页；QUERY/INJECT/UNPIN为0页 |
| 24 | cpu_va | 页对齐，低于2GiB，匿名私有；不是DMA地址 |
| 32 | results_ptr | count个16B逐页输出，不能覆盖源区间 |
| 40 | generation | 仅XOR32填写，取自当次INSPECT；其他操作输入0 |
| 48/52 | word_offset/value | XOR字节偏移/32位mask；INJECT为目标页序号/故障种类 |
| 56/64 | migrated/resident | 输入0；迁移操作成功页数（含已在目标域）/池驻留总数 |
| 72/80 | quota_bytes/emergency_bytes | 输入0；预留VRAM配额/仍归池所有的RAM目标容量 |
| 88/96 | h2d_bytes/d2h_bytes | 输入0；实际成功复制字节，不撤销后续MM提交失败前已发生的DMA |
| 104 | owner_notifications | 输入0；本设备迁移到达原userptr notifier的计数，不代表跳过失效 |

op：QUERY=0、TO_VRAM=1、TO_RAM=2、INSPECT=3、XOR32=4、INJECT=5、PIN=6、UNPIN=7。XOR/PIN仅count=1；PIN是真实FOLL_PIN特权诊断，stop或UNPIN归还。INJECT value=1/2/3/4/5分别为map失败、软件copy失败、拒绝应急容量、真实设备不可达DMA、提交拒绝；word_offset为批次页序号0..63，一次性消费，value=0清除。

16B结果：status(s32)、state(u32)、generation(u64)。state CPU=0、TO_GPU=1、GPU=2、TO_CPU=3、FAULTED=4、UNRESOLVED=5；隔离/权限失败未判明页域时必须UNRESOLVED，不能靠缓存猜测。ioctl=0不表示所有页成功，调用者逐页检查status；非0页错误保留原权威数据。INSPECT不增加migrated，会经MM隔离核对实际PTE并还原，不是无副作用的纯计数读取。

默认配额2048页=8MiB，probe从普通BO共用drm_mm预留同量VRAM，空池也占预算；同量应急RAM用于回迁，目标交给MM后下次接纳前在锁外补充。没有LRU/超售/净释放RAM承诺。CPU普通访问可自动回迁，正常unbind先按PFN回迁；full reset驻留时EBUSY。XOR需当前VMA可写且物理页独占，fork/COW共享时EACCES；旧代次或mremap后旧VA指向别的PTE时ESTALE。generation仅为当前池内槽接纳身份，新file/重绑应重新INSPECT，不替代reset_epoch或file授权。mremap不自动迁移诊断哈希，新VA的诊断写需先CPU回迁再重新迁入；INSPECT代次不是独立授权凭证。

输出页在预检时不可写EFAULT；运行中输出VMA消失仍可能在迁移副作用发生后copyout失败，应重新INSPECT或CPU访问确认，不重放非幂等XOR。设计、真实mremap失败复现、完整测试和手工命令见[4B-1/2记录](../03-实现与复审/阶段4-统一内存/07-阶段4B1-4B2实现记录.md)。
## 4B-3/4：采样策略与生命周期诊断

`DRM_GPGPU_MIGRATE_POLICY=0x11`，136B；原MIGRATE仍112B。PRIVATE_POLICY为驱动bit9，只有`private_migrate=1 migration_lru=1`与设备ACCESS bit11就绪才声明；默认关闭。要求CAP_SYS_ADMIN、file原mm、size/version=136/1，flags/reserved及所有输出输入为0。

| 偏移 | 字段 | 用法 |
| ---: | --- | --- |
| 0–15 | size/version/flags/reserved | 固定136/1/0/0 |
| 16–31 | op/high_percent/low_percent/scan_limit | QUERY=0、CONFIG=1、INJECT=2；CONFIG为0<low<high<=100、scan=1..256 |
| 32–47 | prefetch_pages/cooldown_ms/inject/inject_arg | CONFIG窗口1/4/16，冷却0..10000ms；INJECT种类1..3、arg=0/1 |
| 48–95 | sampled/scanned/evicted/fallback/cpu_faults/bounce_skips | 各u64策略累计量；cpu_faults为自动回迁，不把显式RETURN算入 |
| 96–135 | copy_errors/quarantined/emergency_pages/resident/pools | 各u64；quarantined/pools是模块全局资源量，包含旧设备隔离pool |

QUERY除请求头外均填0；CONFIG只填配置、不带inject；INJECT只填inject/arg，不携配置。INJECT 1禁止后续回迁目标补充分配，2让下一次D2H走真实错误DMA，3让所有D2H失败以验证隔离；arg=0清除。它们是特权实验控制，不是物理故障承诺。

MIGRATE仅TO_VRAM新增可选flag `GPGPU_MIGRATE_ALLOW_SYSTEM`：软请求允许留SYSTEM，status=0/state=CPU不计入migrated。flags=0仍严格ENOSPC，不改变旧程序语义。1/4/16窗口不越请求/VMA片段；可选页map/copy/提交失败只有在MM finalize确认CPU权威后才降级。逐页state/generation在各窗口结束时按值保存，不是全请求末尾的原子驻留快照；之后可能被CPU回迁或后续窗口淘汰。

默认水位90%/75%、扫描128、窗口4、冷却100ms，可查询实际值。固定VRAM/应急RAM池的容量保留仍存在，LRU不代表向普通BO弹性归还整个池。后续分配失败不能透支已接纳页的回迁保底。full reset驻留时EBUSY，engine保数据；持续D2H失败最多三轮复制错误后隔离，旧CPU访问SIGBUS，到最后VMA消失才回收pgmap/模块关联。

root诊断sysfs门闩migration_fault_gate/reached/stop_reached用于确定性竞争，等待有界，不是应用同步ABI。完整源码、真实全局RESET/DRM minor/窗口槽复用问题和双内核证据见[4B-3/4记录](../03-实现与复审/阶段4-统一内存/08-阶段4B3-4B4实现记录.md)。PRIVATE GPU PTE、正式runtime与性能矩阵仍待后续。


## 4B-5/6：PRIVATE算子与runtime策略

新增accel capability `GPGPU_ACCEL_CAP_PRIVATE_COMPUTE=bit10`，仅多页迁移和LRU策略就绪时声明；单页spike不声明。`SUBMIT_PRIVATE=bit3`必须与MANAGED一起使用，要求CAP_SYS_ADMIN；缺策略能力EOPNOTSUPP，降权EPERM，跨mm仍EXDEV。SUBMIT仍96B/version1，未知位继续拒绝。

原`LaunchManaged`也按HMM返回的真实backing建立叶：SYSTEM使用短pin/DMA map；自有PRIVATE使用普通页引用和VRAM offset。新标志额外允许fault worker尝试SYSTEM→PRIVATE，容量/隔离冲突可保留SYSTEM；真实复制错误不伪装成功。复用原INSTALL_ROOT ACK、精确RESUME和done-fence收尾。

runtime新增ManagedQuery、ManagedPrefetch（整页/1、4、16窗口/PRIVATE尽力或SYSTEM同步回迁）、LaunchManagedPrivate。无新ioctl号，迁移和策略布局仍112/136B。预取结果描述分窗口状态及部分成功，不保证全部页最终驻留，不承诺失败回滚。旧legacy明确拒绝。边界、调用示例和实际失败见[4B-5/6实现记录](../03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。以上更新取代前节“PRIVATE GPU PTE/runtime尚待后续”的当时状态，前节保留作为阶段历史。


## 4A–4B复审：能力与调试合同（2026-11-15）

PRIVATE_POLICY bit9表示策略接口可用；PRIVATE_COMPUTE bit10还必须同时满足设备replay及驱动userptr的HMM/coherent/支持平台条件。不把设备cap编号和accel_caps编号混用；应用查询能力，不能硬编码整个caps等式。结构、号段及size/version/reserved规则均未改变。

新增memory trace和root `private_resident_fastpath`参数是实验调试接口，不是稳定UAPI或用户可提交物理地址的入口。LOST后runtime停止新managed操作，权限/范围/能力错误按INVALID处理，清理仍可进行。事件字段、可见性、真实证据与边界见[复审记录](../03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)。


## 5B-6：有界PREFETCH_ON_START

新增驱动能力`GPGPU_ACCEL_CAP_PREFETCH_ON_START=bit13`；仅设备replay和驱动HMM/coherent/支持平台同时就绪时声明。
SUBMIT仍96B/version1，新增`GPGPU_SUBMIT_PREFETCH_ON_START=bit4`，必须同时MANAGED，已有userptr_handle明确指定整个登记范围。
不增加ioctl号、不借用reserved；仅新准备模式限64个4KiB页（256KiB），大于上限E2BIG；原managed的1MiB授权上限不变。
缺能力EOPNOTSUPP，非法组合/reserved EINVAL，跨mm EXDEV；PRIVATE依然需要原能力/权限，不因新增准备而放宽。

准备在依赖成功后、发布COMPUTE前复用HMM/read_retry/GUP/DMA或PRIVATE引用。失败沿原job完成fence返回错误；未发布根的失效可取消租期，已发布仍按原QUIESCE/ACK/RESUME，终态归还全部页引用。
2秒是逐页/重试的准备预算，不是MM硬实时保证；单页最后也检查deadline，准备失败不假降级成成功。
不改PREFETCH_4/16的“真实fault后邻页”含义，不把PRIVATE驻留预取等同于下一job页表有效。
`fault_received`只统计设备fault；`start_prepare_jobs/pages/ns/errors`统计准备，`userptr_retries`保留真实MM重试。
root诊断gate6停在首张准备PTE之后，无人放行耗尽原准备预算则失败，不发布COMPUTE。
详见[完整契约](07-gpgpu-prefetch-start-v1.md)与[实现/实际问题/调试](../03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)。

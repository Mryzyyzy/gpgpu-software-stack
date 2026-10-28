# GPGPU DRM/accel UAPI v1（阶段 3A 冻结）

> **状态**：布局和命令号已冻结；当前 3B 驱动注册 `QUERY`、`BO_CREATE/INFO/MMAP_OFFSET`、`CPU_PREP/FINI` 和标准 PRIME。VM_BIND/SUBMIT/COPY/CONTEXT_STATUS 尚未注册，不得据此声称 GPUVM/调度已经开放。

## 1. 边界与四种地址

| 地址 | 由谁持有 | 用途 | 能否作为用户 GPUVA |
| --- | --- | --- | --- |
| CPU 用户虚拟地址 | 进程 | `mmap`、应用指针 | 否 |
| CPU 内核虚拟地址 | KMD | MMIO/页表的 CPU 访问 | 否 |
| PCI DMA 地址/IOVA | KMD + DMA API | ring、SYSTEM 页、设备页表 | 否 |
| GPUVA | 每个 DRM file 的 GPUVM | COMPUTE/COPY 参数 | 是，仅设备 ABI v2 启用后 |
| VRAM offset | 设备和 KMD | BAR2 内部位置 | 否 |

前四项是必须明确区分的四类地址；VRAM offset 是第五个设备内部坐标，不能混用。用户接口绝不接受物理 DMA 地址、页表根或原始 descriptor。初版每 file 一个逻辑 context；当前 3A 的逻辑 ID **不代表** v1 QEMU 已支持硬件 context。

## 2. 通用规则

公共头：[gpgpu_accel.h](../include/uapi/drm/gpgpu_accel.h)。所有自定义请求前 16 字节都是 `size:u32, version:u32, flags:u32, reserved:u32`。v1 要求 `size == sizeof(对应结构)`、`version == 1`、未定义 flags 和所有 reserved 为零；不接受更长结构，不静默忽略未知尾部。用户 ioctl 沿当前 Linux native ABI；固定宽度 `__aligned_u64` 使 32/64 位布局一致。设备协议另用 little-endian，KMD 必须转换。

| ioctl 编号 | 请求 | 结构大小 | 当前状态 | 所属阶段 |
| ---: | --- | ---: | --- | --- |
| `0x00` | QUERY | 72 | 已实现 | 3A |
| `0x01` | BO_CREATE | 32 | 已实现 | 3B |
| `0x02` | BO_INFO | 32 | 已实现 | 3B |
| `0x03` | BO_MMAP_OFFSET | 32 | 已实现 | 3B |
| `0x04` | CPU_PREP | 32 | 已实现 | 3B |
| `0x05` | CPU_FINI | 32 | 已实现 | 3B |
| `0x06` | VM_BIND | 56 | 未注册 | 3D/3E |
| `0x07` | SUBMIT | 96 | 未注册 | 3E |
| `0x08` | COPY | 64 | 未注册 | 3E |
| `0x09` | CONTEXT_STATUS | 40 | 未注册 | 3D/3E |

标准 `GEM_CLOSE`、PRIME、SYNCOBJ 继续用 DRM 自带 ioctl；声明 `DRIVER_GEM/SYNCOBJ` 只是接入框架，不代表 3A 已能创建 BO 或执行 GPU 作业。

## 3. QUERY 与能力位

输入除 `size=72,version=1` 外全部清零；输出包含 `device_abi`（QEMU 当前 `0x00010000`）、设备 caps、`vram_bytes` 和 file 的 `context_id`。3A 的 `accel_caps=0`、`gpuva_bits=0`、`page_size=0`、`max_bind_ops=0`、`max_pending_jobs=0`，含义是 GPUVM/调度尚不可调用。`max_contexts=1` 表示每 file 的逻辑 context 数，不表示可分配的硬件 context 总数。未来逐项完成并通过测试才设置 `BO/GPUVM/SCHED/PRIME` 位；支持 GPUVA 时返回 32 bits、4096 bytes/page、每批最多 64 bind ops、最多 1024 未完成作业、最多 64 硬件 context。

当前 3B 输出 `accel_caps=BO|PRIME=0x9`、`page_size=4096`、`gpuva_bits=0`、`max_bind_ops=0`、`max_pending_jobs=0`；不宣称具备 GPUVM 或调度能力。驱动接受设备 ABI 1.0/1.1，但设备是否提供 GPUVM 由 capability 与对应协议共同判断，不能只看次版本。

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

测试与运行说明：[驱动 README](../gpgpu-accel/README.md#3b-三设备完整验收)。三个设备中一个 exporter、两个独立 importer，避免同设备自导入快路径掩盖 attachment 测试。异步 RAW/WAR/WAW 和外部 GPU fence 冲突门禁保留到 3C-2，不算入本次 3B CPU 共享结果。

## 4. 后续请求的约束

- BO_CREATE 的 `bytes` 必须非零、页对齐，`domain` 仅 SYSTEM/VRAM；权限、大小、每 file 配额和溢出在 KMD 校验。BO_INFO、MMAP_OFFSET 只对本 file 可见 handle 生效。
- CPU_PREP/FINI 的 `access` 是 READ/WRITE 掩码；PREP 有界等待 GPU 使用完成，FINI 完成 cache 可见性步骤。不能把 fence 顺序与 cache 同步混为一谈。
- VM_BIND 的 `ops_ptr` 指向至多 64 个 32B `drm_gpgpu_bind_op`；KMD 必须只复制一次后整体预检。GPUVA 范围为 `[0x10000, 0x100000000)`，使用 u64 做 `gpuva+bytes` 溢出检查，4KiB 对齐。MAP 重叠拒绝，REMAP 显式替换，UNMAP 允许合法子范围；UNMAP 不读 handle。R/W/X 权限独立，W 需要 R。一个 batch 失败不发布部分映射。
- SUBMIT 的 kernel/args 都是 GPUVA；grid/block 不能为零；依赖 syncobj point 必须在同 file 有效，`max_cycles` 须有界。`accesses_ptr` 指向至多 64 个 8B `(handle, READ/WRITE)`，`access_count` 与 `reserved2` 严格校验；KMD 只复制一次，给每个 BO 建立 `dma_resv` 依赖，访问声明不替代 GPUVM 权限与 owner 校验。COPY 的 src/dst 也都是 GPUVA，不是 BAR2 offset。
- 同步点输入/输出用标准 DRM timeline syncobj handle+point，不能由用户伪造设备 seqno。BO 的 `dma_resv` 负责共享对象的 RAW/WAR/WAW 顺序。
- CONTEXT_STATUS 区分 READY/FAULT/LOST，附故障地址、原因和 reset epoch；故障后旧用户 fence 必须带错误完成。

## 5. 负向测试门禁

`gpgpu-accel/tests/gpgpu-query.c` 验证 QUERY 的未知版本、错误长度、非零 flags/reserved、未注册 SUBMIT；`gpgpu-bo-test.c` 验证五个 BO/CPU ioctl 头、错误大小/domain/handle、越界和跨 file mmap、CPU 配对、配额和故障回收。3C–3E 扩展时还须验证：32 位 compat 实际调用、`ops_ptr` 无效、`count=0/65`、乘法与加法溢出、低 64KiB/越过 4GiB、未对齐、重叠 MAP、越界 BO offset、W 无 R、乱序 syncobj、超限 pending job、设备热拔后 ioctl。失败必须可见且不改变旧映射，不可仅靠 QEMU 不崩溃判断通过。

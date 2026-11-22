# GPGPU可配置显存与安全清零协议

[返回分类索引](README.md) · [返回文档总目录](../README.md)

日期：2026-11-15。设备实验ABI **1.3**，公共头为`include/hw/gpgpu_abi_v6.h`；头文件序号不是ABI major。开启`experimental-vram=on`需要replay/gpuvm，旧默认仍ABI1.0。BAR2仍为IO-backed，容量在启动时固定，不支持在线热扩缩容。

## 容量和存储

`vram_size`使用QEMU size类型，支持字节数、64M、1G、8G等。范围64MiB–16GiB且为2的幂；严格稀疏实现支持64位Linux/WSL2、4KiB宿主页。没有预分配、预触页或默认noreserve。宿主使用私有匿名映射，标记为`gpgpu-vram`便于smaps测量；不是DMA地址或guest RAM。

全局reset用discard恢复零初值并清访问位图，engine reset保留VRAM。discard失败使设备ERROR，禁止VRAM数据访问/队列执行，后续成功全局reset才恢复。新BO即使很大，也必须完成安全零化才能发布handle。

## BAR0独立清零邮箱

硬件capability bit12为`GPGPU_V6_CAP_VRAM_ZERO`。以下寄存器32位小端访问：

| 偏移 | 名称 | 权限 | 含义 |
| --- | --- | --- | --- |
| 0x0880 | ZERO_LO | RW | VRAM内部offset低32位 |
| 0x0884 | ZERO_HI | RW | offset高32位，不是GPUVA |
| 0x0888 | ZERO_LENGTH | RW | 字节数，4KiB对齐，1页至2MiB |
| 0x088c | ZERO_SEQ | RW | 本次非零请求序号 |
| 0x0890 | ZERO_COMMAND | WO | 写1同步执行，返回即无后台写入 |
| 0x0894 | ZERO_STATUS | RO | 0 IDLE、1 DONE、2 BAD_ARG、3 IO_ERROR |
| 0x0898 | ZERO_DONE_SEQ | RO | 最近一次命令的请求序号，成功与错误都更新 |
| 0x089c | ZERO_EPOCH | RO | 全局reset推进的邮箱代次 |
| 0x08a0 | ZERO_LIMIT | RO | 单段最大字节数2097152 |

驱动串行化配置/命令/读状态，确认STATUS=DONE、DONE_SEQ匹配、EPOCH未变。单次命令不使用DMA、不让出BQL，不可能递归访问guest MMIO；整个大BO分段、段间允许调度。不同于4B维护邮箱，不占用CPU fault回迁的gate/完成状态。

范围必须完整落在显存内，offset和length均4KiB对齐，无效请求不修改数据。邮箱不知道BO所有权，由KMD先独占drm_mm节点再调用；应用没有该邮箱的直接ioctl或BAR mmap授权。清零失败不发布BO，当前命令已同步结束，可安全回滚节点及计数。原访问采样位不由清零命令顺便更改，复用PRIVATE槽仍按4B的W1C规则处理。

## 动态访问位图

原ACCESS_INDEX/DATA/WORDS/CLEAR地址和原子语义不变，WORDS按实际容量返回`vram_bytes/4096/32`。64MiB仍为512，8GiB为65536，16GiB为131072。关闭access时不分配位图、对应寄存器仍按旧未定义路径处理。越界INDEX的DATA为0、CLEAR无效果。

## 驱动容量与配额

原72B QUERY不变；驱动能力bit11为`GPGPU_ACCEL_CAP_VRAM_STORAGE`。新增ioctl编号0x12、结构56B的MEMORY_INFO：前16B size/version/flags/reserved，后续vram_bytes、max_vram_bo、file_bytes、system_bytes四个u64，以及zero_chunk_bytes、access_words两个u32。输入仅填size/version，其余全零。

新模式下，超过64MiB的VRAM单对象上限为容量减4KiB保留页；64MiB配置仍保留旧64MiB单对象校验。per-file计费限额`max(128MiB, vram_bytes+64MiB)`；SYSTEM单BO仍64MiB、全设备SYSTEM仍256MiB。显存实际可分配量还需扣除PRIVATE等保留池，QUERY的单对象上限不是空闲空间承诺。旧设备没有清零能力时，大容量probe明确拒绝；默认64MiB兼容旧初始化。

## runtime storage/view

- `gpgpuStorageAlloc(dev,bytes,&storage)`：4KiB对齐，创建VRAM BO而不VM_BIND。
- `gpgpuStorageMap(storage,offset,bytes,&view)`：映射页对齐子范围，保留64位对象offset；view可直接用于已有Memcpy/Launch绑定。
- `gpgpuStorageUnmap(view)`：同步本device任务和D2H CPU收尾，等待UNMAP ACK后回收窗口。
- `gpgpuStorageFree(storage)`：存在view返回BUSY；没有view关闭BO名字。Close统一收尾所有view/storage。

同一对象在Free/Unmap后不可再使用；Close不能与API并发。内部设备锁串行化操作，但不保证用户悬挂指针安全。普通runtimeGPUVA仍是高半2GiB，storage可以超过4GiB；不是一次映射全部存储。窗口变化通过现有VM_BIND快照/完成路径生效，旧job继续持有旧根引用。

EIO沿用runtime的DEVICE_LOST分类；清零失败后Close/Open重建会话，不能假装继续成功。legacy transport对新API返回INVALID，不截断为旧显存offset。

## 故障注入和限制

宿主属性`x-vram-zero-fail-after=N`在第N个成功清零命令后失败一次；`x-vram-discard-fail-after=N`在第N次discard之后失败一次，包含机器初始reset。默认-1关闭，0下一次失败。它们仅用于独占测试。

不支持QEMU运行时改变容量、64位GPUVA、任意大managed/SVA、宿主OOM无损恢复或设备live migration。配置8GiB不等于保证宿主可以同时写入8GiB；宿主commit、RAM和swap仍决定实际运行条件。

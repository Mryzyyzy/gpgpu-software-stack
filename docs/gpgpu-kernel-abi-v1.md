# GPGPU计算包契约 v1.0（5A-1）

日期：2026-11-15。公共正本：[gpgpu_kernel_abi.h](../include/compute/gpgpu_kernel_abi.h)，QEMU同目录副本由测试逐字节cmp。当前只有DEMO_ADD1可执行；其他算子、SoftFloat新增运算和fast实现分别属于5A-2以后。

## 目录

- [1. 版本与能力](#1-版本与能力)
- [2. 可执行包格式](#2-可执行包格式)
- [3. 登记项与参数](#3-登记项与参数)
- [4. tensor元数据](#4-tensor元数据)
- [5. 预算数据和误差格式](#5-预算数据和误差格式)
- [6. 校验错误与恢复](#6-校验错误与恢复)
- [7. 容量探针和示例](#7-容量探针和示例)

## 1. 版本与能力

**PCI设备ABI、计算包ABI、Linux UAPI是三个独立版本。** 本扩展保持设备ABI1.3、Linux UAPI version=1和旧72B QUERY；计算包major=1/minor=0。设备cap bit13声明计算契约，驱动cap bit12声明COMPUTE_INFO。不能把设备bit12（5P零化）和驱动bit12混用。

QEMU属性：`experimental-kernel-abi=on`要求`experimental-vram=on`及其replay/gpuvm依赖，默认关闭。`compute-backend=builtin`是当前唯一实现；未指定时也使用builtin；`fast`和未知字符串在realize明确失败，不静默回退。5A-3才会接入fast。

### 只读BAR0信息

| 偏移 | 名称 | 当前值 |
| --- | --- | --- |
| 0x08c0 | KERNEL_ABI | 0x00010000，计算包1.0 |
| 0x08c4 / 0x08c8 | BUILTIN_MASK低/高 | 1 / 0，仅ID1 |
| 0x08cc / 0x08d0 | FAST_MASK低/高 | 0 / 0，没有fast |
| 0x08d4 | PACKAGE_LIMIT | 4096字节，契约总预算，不意味着任意此长度的包都已登记 |
| 0x08d8 | SCRATCH_LIMIT | 262144字节，后续fast的固定上限，当前未分配fast scratch |
| 0x08dc | BACKEND | 1=builtin；2预留给fast |

这些寄存器写入无效。关闭能力时按旧未定义寄存器路径处理，驱动不得读一个0就猜版本。

新增`DRM_IOCTL_GPGPU_COMPUTE_INFO`编号0x13、56B。字段偏移：

| 偏移 | 字段 | 规则 |
| --- | --- | --- |
| 0 / 4 / 8 / 12 | size/version/flags/reserved | size=56、UAPI version=1，其他0 |
| 16 / 20 | kernel_abi/backend | u32输出 |
| 24 / 32 | builtin_mask/fast_mask | 对齐u64输出，bit=id-1 |
| 40 / 44 | package_limit/scratch_limit | u32字节输出 |
| 48 / 52 | step_bytes/step_macs | 分别是字节/乘加数，不是RV32 cycles |

输入除了size/version全部为0，非零输出输入被拒。cap缺失时查询返回EOPNOTSUPP，不能据此执行登记算子。查询与其他ioctl一致采用native固定宽度UAPI；下面的设备包/args则显式小端，不能混用编码规则。

## 2. 可执行包格式

所有多字节字段均little-endian；头64B、4B对齐。代码BO同时要求R和X，X不自动包含R。

| 字节偏移 | 宽度 | 字段 | v1.0规则 |
| --- | --- | --- | --- |
| 0 | 4 | entry | RV32 `jal x0,+64`，word=0x0400006f |
| 4 | 4 | magic | word=0x4b504747，字节47 47 50 4b（GGPK） |
| 8 / 10 | 各2 | major/minor | 1 / 0 |
| 12 | 4 | header_bytes | 64 |
| 16 | 4 | package_bytes | 必须等于登记项长度；当前84 |
| 20 | 4 | kernel_id | 当前仅1 |
| 24 | 4 | schema_id | 当前仅1 |
| 28 | 4 | flags | 0 |
| 32 | 32 | reserved | 全0 |
| 64 | 变长 | body | 当前20B，完整字节必须匹配登记项 |

当前DEMO头前32B的准确hex：

```text
6f 00 00 04 47 47 50 4b 01 00 00 00 40 00 00 00
54 00 00 00 01 00 00 00 01 00 00 00 00 00 00 00
```

后32B全0，body为：

```text
83 22 05 00 03 a3 02 00 13 03 13 00 23 a0 62 00 73 00 10 00
```

全包84B SHA-256：`40abb9b16b4cd31f85395806e26548ea4ef811e756d02d93964fca22b79e8d5c`。`make -C gpgpu-ops check`会由C生成二进制，再由独立Python struct编码逐字节比较；产物和生成manifest位于`gpgpu-ops/build/`。

SHA用于产物身份，不是设备的认证或唯一校验依据。设备先查固定头，然后按可信登记长度读取完整包、比较完整字节；不按guest声明的巨大长度malloc，不按PC/显存offset/shape猜算子。

## 3. 登记项与参数

[登记表JSON](../gpgpu-ops/config/kernel-registry-v1.json)当前执行集合只有：

| ID | 名称 | schema | 参数地址mask | 语义 |
| --- | --- | --- | --- | --- |
| 1 | DEMO_ADD1_U32 | 1 | 0x01 | 单线程`*(u32*)slot0 += 1`，按RV32模2^32运算 |

body为lw参数指针、lw数据、addi、sw、ebreak。grid和block六个维度必须全部1，避免给多线程非原子RMW伪造确定结果。

参数块固定8个le64/64B：slot0是GPUVA，非零、4B对齐、完整u32落在32位空间；slot1至7必须0。地址高32位非0明确拒绝，不截断。实际R/W权限与backing仍在执行时由GPUVM检查；通过schema检查不是获得访问任意内存的授权。

### 预留ID与后续schema

| ID | 名称 | 当前状态 |
| --- | --- | --- |
| 2 / 3 | GEMM / GEMV | 未实现，不在支持mask |
| 4 / 5 / 6 | RMSNorm / RoPE / Softmax | 未实现 |
| 7 / 8 / 9 | QK / PV / Gated MLP | 未实现 |
| 10 / 11 / 12 | embedding / LM head / argmax | 未实现 |

GEMM F32 schema号预留为0x101：slot0/1/2为A/B/C地址，slot3/4/5为M/N/K，slot6为leading dimensions打包，slot7为模式。它**不属于v1.0可调用schema**；位编码、transpose/alias细节在算子实现时以新增受支持表项冻结，当前请求它必须拒绝。其他预留算子没有凭空分配可执行schema。

旧的任意RV32 kernel不需要改成这个包。显式契约模式用固定entry及magic作为识别前缀；完整前缀命中后的未知版本/ID/错误正文必须失败，不能退回另一套算术。没有前缀的代码继续builtin。

候选entry等于固定JAL时，需要检查下一word的magic可读性；因此在契约模式下，这类入口至少要提供可读的识别前缀。没有承诺新增模式对任意只执行映射/页末JAL的程序完全不增加访存。默认关闭时旧程序路径不受此检查。

## 4. tensor元数据

[公共ops头](../gpgpu-ops/include/gpgpu_ops.h)定义native C描述：dtype/rank两个u32，shape[4]/stride[4]/offset/storage_bytes为u64，总88B。**它不是可直接memcpy到设备的wire结构，不包含host指针，不隐式拥有BO引用。** 上层仍需明确BO/managed子范围及其存活期。

- rank为1..4；有效shape非0，未使用shape/stride为0。
- dtype编号：F32=1、BF16=2、E4M3=3、E5M2=4、E2M1=5、I4=6。这些表示元数据种类，不等于相关算子已实现。
- 普通dtype首版只接受连续行主序或二维转置，stride/offset以字节计，对齐到元素字节数。
- packed I4/E2M1首版只接受一维、stride[0]=0表示规范packed流，存储字节=ceil(逻辑元素数/2)。低nibble在先，尾部填充不计为元素。I4与E2M1不是同一数值编码。
- 计算覆盖范围时逐步检查乘法、加法与`storage_bytes-offset`，拒绝整数溢出、负stride的u64编码、越界和broadcast。
- `gpgpuTensorDisjoint`只用于上层已确认属于同一存储对象的视图，按字节区间保守拒绝别名；不同BO是否物理共享仍需内核/对象身份判断，不能只比较offset。

v1.0把空tensor定义为不合法；如后续需要零长度操作，必须增加明确语义，不能用“空输入成功”掩盖坏shape。

## 5. 预算数据和误差格式

[contract-v1.json](../gpgpu-ops/config/contract-v1.json)固定seed、预算、比较规则和预设阈值；[add1-vector-v1.json](../gpgpu-ops/tests/add1-vector-v1.json)固定唯一case ID、dtype、shape、layout、小端输入/CPU reference字节和比较类别。独立u32 reference验证41→42，不调用QEMU执行器计算期望值。

| 预算 | 数值 | 当前含义 |
| --- | --- | --- |
| 包最大预算 | 4096B | 当前登记项仍只允许84B |
| fast scratch | 256KiB/job | 未来fast上限，当前没有fast分配/测量 |
| step字节 / MAC | 64KiB / 65536 | 后续fast实现的两个独立工作预算，当前不伪称已计MAC |
| 任务 / repair | 5000 / 1000ms | 复用现有replay绝对期限，不因重试刷新 |
| GPUVA / 普通窗口 | 32bit / 2GiB | 容量扩大不改变它们 |
| managed / rank | 1MiB / 4 | 当前授权与元数据范围 |

现有KMD解释器约束保留：block≤1024线程、grid≤65536块、总线程≤1048576、单warp默认100000/最大1000000 cycles、总warp预算8000000。DEMO还施加单线程约束；没有放宽超时换取表面完成。

误差JSON区分整数精确、FP32小GEMM、norm/attention、tiny/full logits及INT4质量门禁；浮点/量化条目目前只是规范，不代表5A-2/4/5通过。比较为`abs(got-ref)<=atol+rtol*abs(ref)`，相对误差分母下限1e-6；NaN/Inf需明确特殊用例，不能作为普通数值比较自动通过。

[benchmark-fields-v1.json](../gpgpu-ops/config/benchmark-fields-v1.json)冻结样本身份、真实后端、环境、阶段耗时、误差、scratch、fault与搬运字段。时间用ns，未测用null说明原因；不得以0冒充已测。此阶段没有性能加速报告。

## 6. 校验错误与恢复

host校验器有稳定状态枚举：SHORT、VERSION、UNKNOWN、SIZE、RESERVED、BODY、ADDRESS、SHAPE。设备端契约非法走既有kernel错误/fence终态，不把这些host枚举直接当Linux errno。guest测试检查真实提交/完成错误，当前不保证每一种格式错误都有独立硬件寄存器原因码。

设备验证放在replay持久执行对象的首个非零budget step，当前context已激活；读取失败遵循既有GPUVM fault分类。检查未完成时不设置`contract_checked`，补页后可重试；检查成功才置位。begin不取指；budget=0不额外读包。

当前builtin仍逐条取指，不是把包当宿主函数调用。应用必须保持代码/参数到完成之间不被并发改写，符合已有launch生命周期约束。初步包快照只用于有界身份校验；5A-3接入fast时必须保存自己的持久包/参数快照，不能把当前栈数组留到下次step。

legacy DISPATCH保留兼容，不作为新计算包契约入口。正式门禁通过ring/GPUVM/SUBMIT执行，没有增加“模型专用”ioctl。

## 7. 容量探针和示例

`/gpgpu-contract-test --probe-only`通过旧QUERY、新MEMORY_INFO、新COMPUTE_INFO列出真实协商容量、单BO/file/SYSTEM配额、计算版本和后端集合。runtime窗口2GiB/managed1MiB分别标为当前软件约束，不冒充硬件可用空闲容量。

本轮8GiB实际输出：

```text
5A1_MEMORY vram=8589934592 max_bo=8589930496 file=8657043456 system=268435456 gpuva_bits=32 runtime_window=2147483648 managed_max=1048576
5A1_COMPUTE abi=0x10000 builtin=1 fast=0 package=4096 scratch=262144
```

普通BO参数重定位后仍为64B；DEMO的address_arg_mask=1，slot0绑定data view，原始slot1..7清零。代码包上传84B，kernel_offset=0、grid/block全1；执行实际JAL跳头，再把41写成42。完整示例见[guest-contract.c](../gpgpu-ops/tests/guest-contract.c)，每个函数含中文生命周期与负例说明。

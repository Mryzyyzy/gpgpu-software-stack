# GPGPU 低精度与有界执行契约 v1

[返回分类索引](README.md) · [返回文档总目录](../README.md)

5B-3/4新增ID19 `ARGMAX_MERGE`（schema `0x113`），bit18表示支持；旧ID及包字节保持。[完整词表归约与数值/预算契约](13-gpgpu-qwen-full-v1.md)。

日期：2026-11-16。覆盖5A-5/6；PCI ABI仍为1.3、计算包仍为1.0。旧ID1..13的正文和参数不变，新功能使用新ID/schema。正本见[计算头](../../include/compute/gpgpu_kernel_abi.h)、[增量布局](../../include/compute/gpgpu_stream_abi.h)、[登记表](../../gpgpu-ops/config/kernel-registry-v1.json)，QEMU同目录镜像逐字节检查。

小目录：[格式](#1-存储和数值) · [参数](#2-计算包参数) · [分块](#3-native分块接口) · [恢复](#4-状态与恢复) · [测量](#5-测量边界)

## 1. 存储和数值

|format|存储|矩阵行字节|scale|特殊编码|
|---:|---|---:|---|---|
|1|FP32|4K|无|资产编码必须有限|
|2|BF16|2K|无|单值保留IEEE Inf/NaN；资产有限溢出饱和到最大有限数|
|3|FP8 E4M3FN|K|FP32 group32|bias=7，最大448，0x7f/0xff为NaN|
|4|FP8 E5M2|K|FP32 group32|bias=15，最大57344，指数31为Inf/NaN|
|5|FP4 E2M1|ceil(K/2)|FP32 group32|bias=1，最大6，保留正负零，无Inf/NaN|
|6|signed INT4|ceil(K/2)|FP32 group32|二补码[-7,7]，0x8保留并拒绝|

- 权重固定output-major `[N,K]`，A/C为连续FP32 `[M,K]`/`[M,N]`。BF16和多字节标量小端；低nibble先放偶数K元素。每行独立补零，奇数K最后高nibble必须0，不能把两行拼进同一个byte。
- 格式3..6按**每行**K方向32元素分组，尾组保留真实长度。scale `[N,ceil(K/32)]`，严格正有限FP32；0、负数、Inf、NaN会结束原job并报kernel fault。全零组由量化器写scale=1，极小非零scale至少FLT_MIN。
- 量化scale=`max(abs(group))/format_max`，INT4 format_max=7；编码nearest-even，INT4截到[-7,7]。BF16没有group scale。每个权重在设备K循环内解码、与scale相乘并按FP32舍入，然后FP32乘加，**不隐式FMA**。不构造整份FP32权重副本。
- 单值EncodeOne：BF16采用IEEE舍入；FP8有限溢出及Inf饱和到带符号最大有限值、NaN规范化；FP4 Inf饱和±6、NaN拒绝；INT4非有限值拒绝。矩阵QuantizeRows一律拒绝非有限源资产，scale/输出不得与源或彼此重叠，调用线程需FE_TONEAREST。
- 敏感张量策略明确：activation、scale、归约、归一化参数、RoPE表、attention状态和输出均保留FP32；本阶段只量化矩阵权重。不是把所有模型张量强行压到4bit，也未证明真实Qwen的量化质量。
- CPU reference独立用Python `ldexp`、候选枚举、double求和。实现误差比较**同一打包资产**；量化损失比较**原始FP32资产**，分别报告，不能用量化误差掩盖实现错误。

## 2. 计算包参数

所有表中slot均为小端u64。Native调用地址槽的scalar必须0，用BO+offset绑定，由原runtime重定位；offset需4字节对齐，packed数据长度允许奇数字节。slot7由库提供栈顶，下面4KiB为真实栈，绑定8KiB BO内部offset4096。

当前BUILTIN_MASK=0x7ffff、FAST_MASK=0x7fffe，bit=id-1；新包只在experimental-kernel-abi开启时生效。

|ID / schema|slot0|slot1|slot2|slot3|slot4|slot5|slot6|
|---|---|---|---|---|---|---|---|
|14 / 0x10e QMAT|A|W|scale或0|C|`N<<32 \| M`|`format<<32 \| K`|flags|
|15 / 0x10f ONLINE|Q|K|V|O|`Tk<<32 \| Tq`|`D<<32 \| Hkv<<16 \| Hq`|见下|
|16 / 0x110 GATE|A|B|C|N|0|0|0|
|17 / 0x111 SILU|A|0|C|N|0|0|0|
|18 / 0x112 MULTIPLY|A|B|C|N|0|0|0|

**QMAT**：flags bit0为C+=（每个输出仅读一次旧C），bit1缓存当前A行的数值，bit2缓存当前输出列/组的scale。其余位必须0。M/N/K均1..4096，M*N*K≤2²⁴；格式1/2的scale槽必须0。C与任何输入、栈不得别名，只读输入之间允许别名。完整范围先验证，不能仅验证首地址。

**ONLINE**：slot6=`scale_bits | causal<<32 | all_mask<<33 | position<<34`。Q/O布局 `[Tq,Hq,D]`，K/V `[Tk,Hkv,D]`；Hq必须被Hkv整除，不复制GQA头。Tq≤4096、Tk≤2048、Hq≤256、D≤128、`position+Tq≤4096`、总工作≤2²⁴。有效域是有限Q/K/V与有限缩放score；causal保留`key≤position+query`，all_mask输出精确0并跳过输入读取。非全mask的非有限有效输入/score明确报错。设备状态不保存完整score矩阵。

**逐元素**：GATE=`SiLU(A)*B`，SILU=`SiLU(A)`，MULTIPLY=`A*B`，N≤4096。保留独立SiLU+multiply基线；输出不允许原地覆盖输入。

精确包字节、SHA256、静态栈上界见登记表和`build/stream/manifest.json`。受控GNU RV32IMF工具链、无压缩指令/动态重定位，包≤4KiB、栈静态上界≤1KiB、提供4KiB实际栈。fast复用原维护、GPUVM、fault queue、绝对期限和fence，不新增完成协议。

## 3. Native分块接口

入口见[gpgpu_stream.h](../../gpgpu-ops/include/gpgpu_stream.h)。

- `gpgpuMatmulHost`读取host已有的**打包**权重，仅把当前tile送进VRAM。支持M≤4096、N≤262144、K≤65536；所有host容量先检查，输出不得覆盖仍要读取的输入。完整权重在host内存，本阶段没有文件流式模型加载器。
- `gpgpuPlanTiles`查询实际设备/当前file的VRAM、max BO、file与SYSTEM限额。候选GEMV M=1,N≤32；普通矩阵M≤4,N≤8；FP32 K≤1024、其他K≤128，K≥32时取32倍数，尾片保留真实长度。预算不足先缩N/M再缩K；包含页对齐、session及1MiB机制余量。规划不是容量预留，已有对象/并发分配仍可能使实际分配失败，原错误会向上传递。
- 单缓冲`buffers=1`为基线；双缓冲`buffers=2`有两套A/W/scale与session，共用按FIFO顺序C+=的当前输出tile。slot复用前Finish。CPU打包可以发生在前一job在途期间，但同步参数COPY/VM_BIND和单engine可能把传输串行化，不承诺物理DMA/compute并发。cache为显式opt-in，关闭时仍可运行。
- `gpgpuOperatorOpen/Enqueue/Finish/Close`复用code/args/stack，一个session至多一个在途job。同session须由调用方串行使用；输入/输出BO必须保活且不被应用修改到原job完成。Close先等待再释放，保存首个错误。旧`gpgpuOperatorRun`是同步包装，仍先检查参数与BO别名。
- `gpgpuPlanActivations`最多32项、64B对齐、按begin稳定排序，以闭区间`[begin,end]`first-fit。旧对象end严格小于新对象begin才可复用，同算子读/写不复用。失败不发布部分offset。复杂度O(n³)，小静态列表比通用allocator更易核对。
- `gpgpuMlpHost`提供实际arena上的融合/非融合和复用/线性基线；首版用于小形状T/H/F≤4096、T*H*F≤8192且逐元素长度≤4096。大矩阵使用独立MatmulHost分块，不声称本接口能加载整个大模型。
- `gpgpuAttentionHost`online=0调用原QK→Softmax→PV；online=1按query/head提交，K/V按KV头打包并复用上传。D≤128、Tk≤2048且Tk*D≤8192，保证builtin也在库固定1M周期预算内；全score基线另限Tq*Tk*Hq*D≤8192。输入域/布局同上。输出总体仍需host容量，设备无S²分配。当前逐query/head调度适合验证内存界限，吞吐优化尚需后续工作。

`gpgpuGetMemoryLimits`沿用同fd的MEMORY_INFO，legacy明确不支持。`gpgpuGetMemoryStats`统计runtime持有的页对齐物理BO，storage view不重复计费；reset只重置高水位/传输计数，存在在途job返回BUSY，LOST不降为INVALID。它不是宿主RSS，也不包含所有KMD页表/资源。

## 4. 状态与恢复

QMAT把准备旧C、读取A、解码W、读scale/提交MAC、写C分开；只有访存成功才推进游标。C+=与输出写故障都不能通过重跑整个kernel恢复。

ONLINE每行保留m/l/acc[D]：

```text
m' = max(m, score)
alpha = exp(m-m')，首个有效key时alpha=0
p = exp(score-m')
l' = l*alpha+p
acc'[z] = acc[z]*alpha+p*V[z]
output[z] = acc[z]/l
```

m/l每个key发布一次，V逐维有提交游标。V中途fault不能再次更新分母或缩放已完成分量。Q缓存是数值，不缓存host物理指针；权限撤销与新页表翻译仍走统一内存接口。缓存输入在正常运行中要求应用保持只读；测试故意修改已消费前缀只用来检测错误重算。

执行对象固定有界（当前fast统计30,576字节，低于256KiB）；每step预算和栈探测继续生效。每tick最坏包含两次固定多项式exp，按64标量步骤保守预算，实际调度器仍可能更小。reset/abort释放状态，旧token不可恢复；修复期限与原任务绝对期限不续期。

## 5. 测量边界

原始串口每种配置3轮，包含alloc/bind/upload/compute/wait/download/free全部端到端。`pack_ns/wait_ns`只在MatmulHost单独计时；链接口中0是“未细分”的内部占位，导出JSON必须为null。双缓冲会把等待转移进upload，不能仅根据wait_ns下降宣称加速。

benchmark JSON沿用5A-1 required字段。没有单独测的compute/upload/download、relative/RMS等为null并解释；scratch/fault只有设备整体计数，不能冒充每次测量。普通和KASAN/lockdep结果分组，保留全部轮次。TCG、宿主负载和单engine结果不能外推真实GPU带宽或模型tokens/s。

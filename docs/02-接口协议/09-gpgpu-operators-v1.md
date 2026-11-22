# FP32算子契约 v1（阶段5A-4）

[返回分类索引](README.md) · [返回文档总目录](../README.md)

日期：2026-11-16（11月15日开始实现）。沿用计算包ABI1.0、64B头/参数及PCI设备ABI1.3。公共正本是[计算包头](../../include/compute/gpgpu_kernel_abi.h)和[新算子布局头](../../include/compute/gpgpu_operator_abi.h)，完整正文登记见[registry](../../gpgpu-ops/config/kernel-registry-v1.json)。本页固定已实现的FP32语义，不表示量化、在线attention或完整Qwen已完成。

## 小目录

- [1. 支持集合和公共约束](#1-支持集合和公共约束)
- [2. 参数与布局表](#2-参数与布局表)
- [3. 数值边界](#3-数值边界)
- [4. 执行、恢复和资源](#4-执行恢复和资源)
- [5. 用户态算子接口](#5-用户态算子接口)
- [6. 构建和验证](#6-构建和验证)

## 1. 支持集合和公共约束

builtin mask为`0x1fff`，fast mask为`0x1ffe`，bit=`id-1`。ID1的整数DEMO仍由builtin执行；ID2/3/13是既有矩阵/vector包，ID4–12是本次新增。未知ID、改正文、非零reserved字段仍拒绝；不能只凭ID选择宿主函数。

| ID | 算子 | schema | 当前完整包字节 | 地址槽mask |
| --- | --- | --- | --- | --- |
| 4 | RMSNorm | 0x104 | 456 | 0x87 |
| 5 | RoPE | 0x105 | 392 | 0x8f |
| 6 | Softmax | 0x106 | 1188 | 0x83 |
| 7 | QK | 0x107 | 700 | 0x87 |
| 8 | PV | 0x108 | 456 | 0x87 |
| 9 | 完整Gated MLP | 0x109 | 1044 | 0xbf |
| 10 | embedding | 0x10a | 244 | 0x87 |
| 11 | LM head | 0x10b | 284 | 0x87 |
| 12 | argmax | 0x10c | 272 | 0x83 |

每次只提交一个线程，grid/block六维全部1。多输出循环在RV32正文或fast状态机内部，不假定lane共享内存/barrier。数据全部FP32，token和argmax输出为u32。多字节均little-endian。

各维非0且≤4096，矩阵/attention/MLP总工作量上界`2^24`，GQA heads≤256且`Hq % Hkv == 0`；RoPE/QK绝对位置加本次T不超过4096。字节乘加先在u64中检查，数据地址非0、4B对齐、整个范围落在32位GPUVA内。容量更大的物理VRAM不改变此寻址规则。

新包的slot7统一为**独立4KiB guest栈的栈顶**，16B对齐且不能等于4GiB；有效范围是`[slot7-4096,slot7)`。旧ID2/3/13的slot7仍必须0。新C正文使用栈，当前静态最深上界64B；为后续编译变化保留4KiB，不动态放大。

所有输入、输出、临时面均连续。没有任意stride、broadcast、负stride或通用transpose开关。LM head/MLP权重的output-major是各自schema的固定布局，相当于数学乘法中的W转置；旧GEMM仍是普通`B[K,N]`，二者不能混用。

## 2. 参数与布局表

下表中的地址都是GPUVA，装在le64槽中，高32位不能非0。未列出的保留槽必须0。

| 算子 | slot0 | slot1 | slot2 | slot3 | slot4 | slot5 | slot6 | slot7 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| RMSNorm | X | weight | Y | rows | N | eps的FP32位模式 | 0 | stack top |
| RoPE | X | cos表 | sin表 | Y | T | `(D<<32)\|heads` | position | stack top |
| Softmax | X | Y | rows | N | 0 | 0 | 0 | stack top |
| QK | Q | K | score | `(Tk<<32)\|Tq` | `(D<<32)\|(Hkv<<16)\|Hq` | `(causal<<32)\|scale_bits` | position | stack top |
| PV | P | V | output | 同QK | 同QK | 0 | 0 | stack top |
| MLP | X | Wgate | Wup | Wdown | tmp | Y | `(F<<32)\|(H<<16)\|T` | stack top |
| embedding | u32 tokens | W | Y | T | vocab | H | 0 | stack top |
| LM head | X | W | logits | T | vocab | H | 0 | stack top |
| argmax | X | u32 Y | rows | N | 0 | 0 | 0 | stack top |

| 算子 | 具体连续布局和公式 | 可写集合 |
| --- | --- | --- |
| RMSNorm | X/Y `[rows,N]`，weight `[N]`；`x/sqrt(mean(x²)+eps)*weight` | Y |
| RoPE | X/Y `[T,heads,D]`，cos/sin `[position+T,D/2]`；D必须偶数，半区旋转 | Y |
| Softmax | X/Y `[rows,N]` | Y |
| QK | Q `[Tq,Hq,D]`，K `[Tk,Hkv,D]`，score `[Hq,Tq,Tk]` | score |
| PV | P `[Hq,Tq,Tk]`，V `[Tk,Hkv,D]`，output `[Tq,Hq,D]` | output |
| MLP | X/Y `[T,H]`，Wgate/Wup `[F,H]`，Wdown `[H,F]`，tmp `[3,T,F]` | tmp与Y |
| embedding | tokens `[T]`，W `[vocab,H]`，Y `[T,H]` | Y |
| LM head | X `[T,H]`，W `[vocab,H]`，logits `[T,vocab]` | logits |
| argmax | X `[rows,N]`，Y `[rows]` | Y |

MLP的tmp第0/1/2面分别保存G、U、`SiLU(G)*U`，最后`Y=activated*Wdown^T`。这是完整无bias MLP，不是只实现gating。Qwen目标的MLP投影不带bias；其他模型的bias模式目前明确不支持。QK/PV接受已经投影的Q/K/V，Q/K/V投影与其bias不藏在这两个包中。

GQA选择`kv_head = query_head / (Hq/Hkv)`，不复制KV。QK的因果规则为`key <= position + query`，超出位置直接输出`-Inf`，适用于decode的非方阵score。scale必须是正有限FP32，causal只允许0/1。

只读输入可共享存储（例如embedding/LM head复用W）；任何可写范围都不得与其他输入/输出/tmp/stack相交。设备做GPUVA区间检查；native库另用runtime的`handle+storage_offset`识别同一storage的不同view，不能只比较C指针。外部物理别名或直接提交的调用者仍须遵守无别名约束。

## 3. 数值边界

- FP32运算RNE，点积按K递增，乘法与加法分离，不自动FMA。所有fast关键运算使用SoftFloat；builtin执行实际RV32IMF正文。
- RMSNorm先以`max(maxabs(x),sqrt(eps))`缩放，再归约平方，避免大有限数的`x*x`溢出；eps在根号内，必须正有限。输入行含NaN/Inf时整行canonical NaN。
- RoPE采用半区排列：`y_low=x_low*cos-x_high*sin`，`y_high=x_high*cos+x_low*sin`。表由独立CPU工具生成，三路读取同一FP32表；非零position、prefill/decode一致性均测试。
- Softmax先减行max，再exp、求和、归一化。`-Inf`是mask，整行全mask输出0；存在`+Inf`时在这些位置均分；含NaN整行canonical NaN。正常有限行和误差≤1e-5。
- exp/SiLU沿用数学v1：exp有限保证范围[-80,80]，范围外明确饱和。softmax减max后不会正向溢出；极负项饱和0。它不是全域正确舍入libm。
- embedding的token必须`<vocab`，越界通过原kernel错误/fence终态报告。argmax只在严格更大时更新，tie取最小ID；全`-Inf`取0，NaN logits明确报错，Inf可比较。

CPU参考用独立double公式/高精度求和和libm，不能调用同一个实现helper算期望。继续使用既有误差阈值：LM head小K为`1e-5+1e-4*abs(ref)`；norm/RoPE/Softmax/attention/MLP为`5e-5+5e-4*abs(ref)`。特殊NaN/Inf按分类或约定位模式检查，不自动通过普通误差公式。

## 4. 执行、恢复和资源

fast仍由原`begin/step/abort`、GPUVM、FQ、恢复邮箱和fence驱动。新状态保存phase/stage、行归约i、点积k、输入值、累加器、max/scale等；一个tick最多一个4B页内数据访问。读成功才换phase，写成功才推进输出。没有host/backing指针缓存，没有随shape增长的host数组。

RMSNorm/Softmax分开行统计与输出提交；MLP分开gate/up/activation/down阶段。B缺页保留已经读出的A和旧K；输出下一页缺失不得重写已提交前缀。真正DMA错误fatal，不能切换CPU后端重试。

新算子的max_cycles按成功tick计数，跨YIELD/FAULT累计；旧包保持原有定义。单step按调用者预算、64KiB字节上限和65536标量工作上限夹紧。旧5000ms task、1000ms repair绝对期限不变。

当前x86_64执行对象13624B，额外8KiB保守预留后仍小于256KiB编译期上限；RV32 guest栈另算，不冒充host scratch或显存净节省。BAR0 `0x091c`对行算子返回i、对点积返回k；`0x0920 = stage*8 + phase`，高位MLP stage为0 gate/1 up/2 activation/3 down。`0x0900`对新包记录完成的数值子步骤，不能把它与旧包MAC或RV32 cycles当成等价性能单位。

## 5. 用户态算子接口

[gpgpu_operator.h](../../gpgpu-ops/include/gpgpu_operator.h)提供同步`gpgpuOperatorRun()`：

1. scalar[7]按schema放标量；地址槽必须0，改用binding[7]的BO+offset。
2. 库检查shape、精确BO逻辑范围和实际storage别名；flags保留零，未知布局不默默接受。
3. 通过原device fd查询COMPUTE_INFO，不另开默认设备或猜后端。
4. 分配本次code/args/stack，上传包，调用原Launch/WAIT/fence；完成或错误后统一释放内部BO。

slot7由库管理：分配8KiB BO、以offset=4096作为栈顶，实际栈在下面4KiB；绑定点本身也在BO内部，不使用一过尾地址绕过重定位。应用保活输入/输出BO直到Run返回，不能并发Free/Close。

runtime新增GetComputeInfo、CheckBufferRange、CheckBufferDisjoint三个native helper，没有新增Linux ioctl。LOST继续传播为DEVICE_LOST，不在库里变成含糊INVALID或静默CPU运算。legacy明确拒绝这些新接口，原legacy应用仍可构建。

## 6. 构建和验证

```sh
# host：软件栈根目录。构建固定RV32、检查完整字节、静态栈和公共副本。
make -C gpgpu-ops check
# host：实际设备三路/SYSTEM/VRAM、坏输入、恢复和旧门禁。
make -C gpgpu-ops check-device
# host：独立5A4镜像，不覆写5P/5A23。
bash gpgpu-ops/scripts/部署阶段5A4镜像.sh
# host：真实Linux/runtime/fence；日志路径必须尚不存在。
python3 gpgpu-ops/scripts/运行阶段5A4验收.py --backend fast --log /tmp/5a4-fast-study.log
python3 gpgpu-ops/scripts/运行阶段5A4验收.py --backend builtin --log /tmp/5a4-builtin-study.log
# host：实际诊断内核需要独立模块/镜像。
DIAGNOSTIC=1 bash gpgpu-ops/scripts/部署阶段5A4镜像.sh
python3 gpgpu-ops/scripts/运行阶段5A4验收.py --diagnostic --backend fast --log /tmp/5a4-debug-study.log
```

当前仍是显式中间张量的FP32基线；online attention、融合、量化和模型规模词表分块留到5A-5/6以后。实现、实际问题和本次证据见[5A-4实现记录](../03-实现与复审/阶段5-算子与模型/04-阶段5A4实现记录.md)。

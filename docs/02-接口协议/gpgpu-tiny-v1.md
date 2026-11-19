# GPGPU tiny 层执行契约 v1

[返回分类索引](README.md) · [返回文档总目录](../README.md)

日期：2026-11-16。实现入口[公共头](../../gpgpu-llm/include/gpgpu_llm.h)、[层执行器](../../gpgpu-llm/llm.c)。本阶段不新增PCI寄存器、设备kernel ID或KMD ioctl，复用已登记计算包ABI1.0与原BO/GPUVM/fence。

小目录：[形状](#1-模型与张量) · [执行](#2-层顺序和kv) · [资产](#3-受控tiny资产) · [验证](#4-参考与数值门禁)

## 1. 模型与张量

首版batch1、FP32，tied embedding/LM head、QKV bias，其余投影无bias；不支持训练、动态batch、sliding window或tokenizer。公共配置不散写成模型常量，随机权重只是测试资产。

|字段|首版能力边界|冻结tiny|
|---|---|---|
|layers|1..4|1/2/4|
|hidden H|1..32且H=Hq*D|8|
|intermediate F|1..64|12|
|vocab V|1..64|17|
|Hq/Hkv|1..8，Hq能被Hkv整除|2/1|
|D|2..32，偶数|4|
|capacity|1..16|16|
|epsilon/theta|正有限FP32，flags/reserved为0|1e-5/10000|

权重先放4个公共tensor：embedding `[V,H]`、final_norm `[H]`、cos/sin `[capacity,D/2]`；每层再放norm1、Wq/Bq、Wk/Bk、Wv/Bv、Wo、norm2、Wgate、Wup、Wdown共12项。投影output-major `[out,in]`；KV维度`Hkv*D`，不等于hidden。全部权重有限且元素数严格匹配。Create复制配置、上传权重后不再借host数组；LM head直接复用同一个embedding BO，没有复制一份tied权重。

cos/sin由受控资产离线生成。Create只检查范围和有限性，不假装从表内容证明其符合某个theta公式；资产hash和独立reference负责固定表的语义。真实模型权重文件/配置/revision装载属于5B。

## 2. 层顺序和KV

```text
embedding(tokens)
每层：
  norm1 -> Wq/Wk/Wv -> 加各自bias
  Q/K按绝对position做RoPE，K/V直接追加设备cache
  causal QK -> Softmax -> PV -> Wo -> 第一次残差
  norm2 -> gate/up投影 -> SiLU(gate)*up -> down -> 第二次残差
final_norm -> tied LM head -> 末位置argmax
```

数学都提交正式GPU算子。投影复用ID11的output-major线性数学，不按地址/PC/层号猜算子；bias与残差用ID13，RoPE5、QK7、Softmax6、PV8、GATE16、argmax12。每层20次COMPUTE，加embedding/finalnorm/head/argmax共4次，所以一次Append成功应为`4+20*L`。

Append的Tq是本次token数，Tk是已提交长度+本次token数。Q/O `[Tq,Hq,D]`，KV cache每层独立 `[capacity,Hkv,D]`，score/prob `[Hq,Tq,Tk]`。causal以绝对`position+query`为界，GQA按query head映射到KV head，不物理重复KV。K的RoPE输出和V的bias输出直接写cache尾部，不通过CPU下载/拼接KV。

arena按最大context分配，用闭区间生命期first-fit；X0/X1跨层ping-pong，并一直活到最终norm读取结束。诊断tap在producer完成后、空间复用前下载，只读观察。所有指针仍是BO+offset，范围/别名由既有算子库和runtime复查。

### 成功提交点

全模型所有层、finalnorm/head、有限性检查、argmax及必要下载完成后，才发布新的`valid_tokens`和next token。提交前的非法token/长度/输出容量会拒绝且不改状态；提交后的错误会poison会话，因为某些层的cache尾部可能已写，不能伪称全局回滚。

logits请求存在时检查整次输出，省略logits时仍下载并检查末行：非有限结果返回IO并poison，不能把argmax给出的合法整数当作数值健康证明。输入权重有限也可能在FP32运算中溢出，真实guest专门验证这条路径。

poison后的Append不提交新任务。模型级DEVICE_LOST表示会话不可继续，runtime本身不一定已LOST；Reset先查询底层健康。Reset确认底层设备仍可用后，只把逻辑有效长度归零；旧尾部不会进入任何算子的有效范围。底层DEVICE_LOST不被Reset掩盖，需Close/Open。接口不支持同一model并发调用，caller负责device生命期。

session持有固定code/args/stack，一个job完成后才复用；模型持权重、每层KV、token/next和arena。Destroy先结束session再释放数据，Create部分失败也走同一回收路径。没有新增用户RESET ioctl或私有完成信号。

## 3. 受控tiny资产

`GPGTNY1\0`小端二进制只用于测试，最多1MiB：

|偏移|字节|字段|
|---:|---:|---|
|0|8|magic|
|8|4|version=1|
|12|4|文件总长，必须等于实长|
|16|4|payload CRC32|
|20|4|reserved=0|
|24|48|12个u32配置字段，顺序同公共配置|
|72|4|权重项数，必须为4+12L|
|76起|变长|每项u32元素数+小端FP32，顺序固定|

parser逐字段读，不memcpy native struct、不信任文件声称的长度或shape；拒绝截断、CRC错误、未知版本/flags、非有限权重、数量错误与尾随数据。CRC用于查损坏，不是鉴权；外部manifest用SHA256固定完整资产身份。不能把这个格式说成safetensors/GGUF/Qwen通用装载器。

## 4. 参考与数值门禁

独立Python double reference使用固定LCG `seed=0x5a780001`，权重先四舍五入存为FP32。层公式用独立`math.fsum/exp/sqrt`，decode预期故意从**完整前缀重计算**，不共享设备的KV追加逻辑。

每个模型9个case：prefill、输入变化、完整5-token序列、5次单token decode、真实Q权重变化。每case按唯一(layer,stage)顺序比较`3+17L`个tensor，共27个case/1152个tensor；score只允许causal位置的同符号-Inf，其余NaN/Inf明确失败。中间tensor沿用atol5e-5/rtol5e-4，logits沿用tiny门限1e-3/1e-3，未通过后调宽阈值。

生成prompt `[1,4,2]`，每个模型Reset后生成8个greedy token，重复3次，逐步logits与独立参考比较，同时要求token完全一致。1层参考为八个1；2层为六个3再两个1；4层为八个3。随机权重不是训练模型，重复token不代表语言质量；输入/权重变化的逐张量及最终logits检查用于排除常数输出假阳性。

真实容量错误通过填满VRAM只留四页，令Create在上传部分公共权重后失败，检查部分对象全部回收。tap错误注入测试模型事务边界，明确不是硬件缺页；硬件fault/reset/abort/权限等继续由完整旧QTest/设备执行器/生命周期guest验证。

每模型35次完整Append、一次第一层KV后的诊断中止，以及一次在argmax前拒绝的非有限logits，总fast命中`36*(4+20L)+9`；三个模型873+1593+3033=5499，fallback必须0。builtin是显式对照，fast/fallback累计均0。当前单次完整门禁不得省略任何模型/层级/轮次，再仅凭一句PASS判成功。

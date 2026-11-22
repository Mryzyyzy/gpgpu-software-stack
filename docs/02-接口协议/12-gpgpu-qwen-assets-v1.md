# 真实 Qwen 资产与截断执行契约 v1

[返回分类索引](README.md) · [返回文档总目录](../README.md)

本契约对应 5B-1/2。完整模型资产与 CPU 对照保留 24 层；GPU 只验证原始前 1、2、4 层。**不称为完整 Qwen 推理，不提供本阶段的文本生成能力。** 5B-3 仍负责完整层数、长上下文与 greedy 生成。

## 目录

- [模型与参考身份](#模型与参考身份)
- [容器布局](#容器布局)
- [校验与所有权](#校验与所有权)
- [设备执行与分块](#设备执行与分块)
- [数值与验证范围](#数值与验证范围)
- [源码阅读顺序](#源码阅读顺序)

## 模型与参考身份

| 项目 | 固定值 |
| --- | --- |
| 模型 | `Qwen/Qwen2.5-0.5B`，base，非 Instruct |
| 模型 revision | `060db6499f32faf8b98477b0a26969ef7d8b9987` |
| 许可证 | 官方 Apache-2.0，原文随导出资产保留 |
| 原始 tensor | 290 个 BF16 tensor，988,097,824 B safetensors |
| FP32 容器 | 292 个 tensor，1,976,191,424 B；多出的两项是派生 RoPE cos/sin |
| 原始权重 SHA-256 | `88c142557820ccad55bb59756bfcfcf891de9cc6202816bd346445188a0ed342` |
| Transformers | 4.46.3，commit `052e652d6d53c2b26ffde87e039b723949a53493` |
| PyTorch | 2.5.1+cpu，commit `a8d6afb511a69687bbb2b7e88a3cf67917e1697e` |
| Tokenizers / safetensors | 0.20.3 / 0.4.5 |
| 原始模型形状 | L24 / H896 / F4864 / V151936 / Hq14 / Hkv2 / D64 |
| 本阶段容量 | batch1，最多 16 个上下文 token；GPU 选择前 L1/L2/L4 |

完整文件 hash、逐 tensor 名/原始 dtype/输出 dtype/shape/offset/长度/hash 见 [资产清单](../../gpgpu-llm/config/qwen2.5-0.5b-assets-v1.json)。[源版本锁](../../gpgpu-llm/config/qwen2.5-0.5b-v1.json)与[参考及 tokenizer 小样本](../../gpgpu-llm/config/qwen2.5-0.5b-reference-v1.json)都进入 Git；大权重与逐元素 golden 仅存 `gpgpu-llm/build/`。

下载不使用 `main` 或登录凭据。LFS 权重核对官方 SHA-256；tokenizer/config 等普通 Git 文件核对 `SHA1("blob " + 长度 + NUL + 内容)`。导出清单再记录每个文件的 SHA-256。**只核对文件长度无法识别同长度的错误 tokenizer。** SHA 证明一致性，固定 HTTPS 上游与 revision 才提供来源约束；不把 hash 冒称数字签名。

来源：[固定模型配置](https://huggingface.co/Qwen/Qwen2.5-0.5B/blob/060db6499f32faf8b98477b0a26969ef7d8b9987/config.json)、[固定官方 Qwen2 实现](https://github.com/huggingface/transformers/blob/052e652d6d53c2b26ffde87e039b723949a53493/src/transformers/models/qwen2/modeling_qwen2.py)。参考环境拒绝版本/源码摘要不一致，不执行远程模型代码。

## 容器布局

该格式名为 `GPGQWN1`，是本项目受控格式，**不是 GGUF/safetensors**。所有整数与 FP32 数据小端；偏移以文件起点为基准，单位字节。原始 BF16 精确拓宽为 FP32，不是低精度量化。

固定头 160 B：

| 偏移 | 字节数 | 含义 |
| ---: | ---: | --- |
| 0 | 8 | `GPGQWN1\0` |
| 8 / 12 | 各 4 | version=1 / endian 标记 `0x01020304` |
| 16 / 20 | 各 4 | header=160 / directory entry=192 |
| 24 / 28 | 各 4 | tensor 数=292 / config 字节数=48 |
| 32 | 48 | L/H/F/V/Hq/Hkv/D/capacity/epsilon_bits/theta_bits/flags/reserved，共12个u32 |
| 80 / 88 / 96 | 各 8 | 目录偏移 / 数据起点 / 文件总字节数 |
| 104 | 32 | metadata SHA-256；计算时本字段视为全0 |
| 136 | 24 | reserved，全0 |

metadata 包含固定头、完整目录和数据起点之前的对齐 padding。目录条目 192 B：

| 条目内偏移 | 字节数 | 含义 |
| ---: | ---: | --- |
| 0 | 96 | ASCII 名字，NUL 及剩余字节全0 |
| 96 / 100 | 各 4 | dtype=1(F32) / rank=1或2 |
| 104 | 16 | 最多4个维度；未用项全0 |
| 120 / 124 | 各 4 | flags/reserved，全0 |
| 128 / 136 | 各 8 | 数据偏移 / 数据长度 |
| 144 | 32 | 当前 tensor SHA-256 |
| 176 | 16 | reserved，全0 |

tensor 起点 64 B 对齐，间隙不足64 B且全0。目录采用规范名字顺序；数据严格递增且互不重叠，尾部不允许附加未知内容。矩阵为 output-major `[N,K]`，不是 `[K,N]`。

共有项：embedding `[151936,896]`、final norm `[896]`、cos/sin `[capacity,32]`。随后每层依次放 input norm、Q weight/bias、K weight/bias、V weight/bias、O weight、post-attention norm、gate/up/down weight。Q `[896,896]`、K/V `[128,896]`、O `[896,896]`、gate/up `[4864,896]`、down `[896,4864]`。三个 QKV bias 必须存在，其他投影无 bias。head 与 embedding 绑定同一原始存储，不能导出第二份独立 head。

## 校验与所有权

1. host 核对固定源文件与全容器 SHA，再核对全部 golden/tokenizer/config；通过后才制作模型盘。
2. guest 以 `readonly=on` 接收独立模型盘，再 `mount -o ro`。根盘使用 snapshot，不改源根文件系统。
3. `gpgpuQwenOpen()` 先检查文件类型、长度与固定头，再验证 metadata hash、固定 shape、规范名字、dtype、reserved、padding、边界与重叠。64位小端进程才支持；不会按不可信 shape 分配巨型内存。
4. `gpgpuQwenVerify(L)` 在模型首次 GPU 分配前验证共有项和选定前 L 层的 tensor SHA 与有限性；同一 archive 缓存成功结果。**未执行的其余层由 host 全文件校验覆盖，不声称 guest 又逐个验证了未使用层。**
5. 模型借用只读 archive；调用者必须先 `gpgpuLlmDestroy()` 后 `gpgpuQwenClose()`，底层文件在期间保持稳定。archive 不拥有 device；device 也必须活到 model 销毁。

摘要不替代范围检查：攻击者重算 metadata SHA 后，越界/重叠/缺项仍必须拒绝。host 负例会重算 header hash，确保真正抵达字段验证路径。

## 设备执行与分块

`gpgpuLlmCreateArchive()` 与 tiny 共用 `llm.c` 的层顺序，独立的是存储策略。不会让 KMD/QEMU 识别 Qwen 层号，也不新增设备 ABI 或 kernel ID。

- 大矩阵留在只读 host/guest 文件映射，norm/bias/RoPE 小权重常驻 VRAM。
- 大投影使用正式 ID14 的 FP32 格式：N tile≤512，K tile≤1024，一个权重 BO 和 host pack 各固定 2 MiB。
- 同一权重块上传一次，逐个输入 token 用 M=1 提交，保持现有连续内存 schema，不新造 stride ABI。
- K 方向按顺序累加；第一个 tile 覆盖 C，其余 tile `C+=`。每次≤524288 MAC，不扩大既有 1M cycles/job watchdog。
- embedding 在 CPU 按原 token 选择磁盘原始权重行，上传至有限表，仍由 GPU ID10 查表输出。这里只复制权重，不在 CPU 计算激活。
- vector add/GATE 以≤4096连续元素分块；H896、GQA14:2、D64保持原尺寸。
- 最终 head 计算**末位置的全部151936词表 logits**；前序所有输入 token 都参与 attention。少算无用的历史位置 head 不等于删词表。
- `gpgpuLlmEvaluate()` 不做 argmax、不返回生成 token。tiny 的 `Append()`/GPU argmax 行为不变，拒绝混用两个 profile。

QEMU 对 ID14 的 `F32+CACHE_A` 加入≤32项、且不跨4KiB页的权重条带；仍逐项 SoftFloat mul/add，不用 FMA、不改变 K 累加顺序。每个 MAC 计入预算，数据访问经过原 GPUVM；每 step 的字节/数学工作仍有上界。关闭 CACHE_A 保留旧标量基线。专项测试故意改写已消费权重前缀后恢复，防止“从头重算却碰巧输出相同”的假阳性。

任何已提交后的失败继续 poison model；不发布半写 KV 的有效长度。Reset 只清逻辑长度，底层 LOST 仍需关闭重开。tap 仅观察已完成 producer，不允许 CPU 回调替代后续层计算。

## 数值与验证范围

参考使用固定官方 eager Qwen2，不调用设备数学函数。先从原始 BF16 与导出 FP32 **各自加载独立模型**，跑完整24层的三条 prompt，逐阶段和末位置全词表 logits 必须完全一致；再导出选定真实前1/2/4层的 golden。meta 构造的非持久 `inv_freq` 必须由官方 CPU 构造器重建，并断言所有 buffer 都已在 CPU。

诊断score根据官方已旋转Q/K用独立Torch矩阵乘重建，按已有算子契约用`-Inf`标记causal未来位置；这不是修改官方forward的掩码实现。prob、attention聚合及其后的层结果仍取自实际官方forward，避免只比较两个重建公式而漏掉实际attention结果。

| UTF-8 prompt | 固定 token IDs |
| --- | --- |
| `Hello` | 9707 |
| `The capital of France is` | 785, 6722, 315, 9625, 374 |
| `你好，GPU！` | 108386, 3837, 49891, 6313 |

三种层数×三条 prompt，共9个 prefill case；英文5-token样例每种层数再做一次4+1增量 case，共12个case、15次Evaluate、640个完整中间张量。观察 embedding、norm、含bias QKV、RoPE、score/prob、attention、O/两次残差、MLP、final norm/head。CPU增量golden以完整前缀重新运行得到，不借GPU KV代码。

真实 FP32预算在首次GPU运行之前冻结：逐元素 `abs(actual-ref) <= 0.01 + 0.001*abs(ref)`，完整 logits 另要求 cosine≥0.999、top5 overlap≥4。来自5A原有real FP32门禁，不是根据GPU失败调阈值。score 的 causal `-Inf` 必须对应；其他输出不允许非有限值。报告 max/rms/worst 索引、cosine/top5，第一处不一致立即停止。

补充[FP64校核工具](../../gpgpu-llm/tools/qwen_calibrate.py)：真实前4层/3条prompt的87个投影样本，采样输出行但保留整个K896/4864，与逐K FP32累加比较。部署前host门禁要求校核报告匹配固定revision与原预算。首次实施在收尾补做，时间如实记录为postcheck，详见实现记录。最终观测版额外报告max_rel（分母至少1e-6）和mask/异常非有限计数；接近零时相对误差较大不能单独判失败，应按冻结abs+rel组合判断。

普通与KASAN/lockdep guest独立记录。QTest/算子条带/host格式/runtime与旧tiny回归另列，不能用CPU通过冒充GPU通过。详细实测统计见[实现记录](../03-实现与复审/阶段5-算子与模型/07-阶段5B1-5B2实现记录.md)。

## 源码阅读顺序

1. [版本锁](../../gpgpu-llm/config/qwen2.5-0.5b-v1.json)：先理解原始模型尺寸和阶段边界。
2. [导出器](../../gpgpu-llm/tools/qwen_assets.py)：源身份、形状、目录、逐块BF16→FP32。
3. [独立参考](../../gpgpu-llm/tools/qwen_reference.py)：官方hook/资产往返/完整前缀golden。
4. [guest只读装载器](../../gpgpu-llm/qwen_asset.c)与[SHA](../../gpgpu-llm/hash.c)：先查界后使用。
5. [模型执行器](../../gpgpu-llm/llm.c)：CreateArchive→projection策略→共享层顺序→Evaluate提交点。
6. [真实guest测试](../../gpgpu-llm/tests/gpgpu-qwen-test.c)与[日志门禁](../../gpgpu-llm/tests/qwen_acceptance.py)：对照不是设备推理代码的一部分。

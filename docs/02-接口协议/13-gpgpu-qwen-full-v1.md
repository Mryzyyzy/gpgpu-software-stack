# 完整 Qwen 推理与混合精度资产契约

[返回分类索引](README.md) · [返回文档总目录](../README.md)

本文件对应阶段 5B-3/4。原 [v1 资产与少层验证](12-gpgpu-qwen-assets-v1.md) 保留，完整模型采用 v2 容器；两者共用层执行顺序及正式 runtime、DRM accel、GPUVM、设备算子路径。

## 小目录

- [1. 支持范围](#1-支持范围)
- [2. 数据和所有权](#2-数据和所有权)
- [3. 常驻与流式策略](#3-常驻与流式策略)
- [4. KV、激活与生成](#4-kv激活与生成)
- [5. 数值执行](#5-数值执行)
- [6. 验收与内存边界](#6-验收与内存边界)

## 1. 支持范围

固定 `Qwen/Qwen2.5-0.5B` base，revision `060db6499f32faf8b98477b0a26969ef7d8b9987`，Apache-2.0。完整 24 层、hidden 896、intermediate 4864、151936 词表、14 query head、2 KV head、head_dim 64；Q/K/V bias、RMS epsilon `1e-6`、RoPE theta `1e6`、tied embedding/head 均保留。

完整路径的本地 context 上限 256，默认 64；这是本实现的有界容量，不能宣称覆盖原模型的 32768 上下文。旧 tiny 及 prefix 验证接口的限制独立保留。

2026-11-18复审补充：层执行器的 RMSNorm/RoPE 沿 T 轴每次最多16行，保持每行归约顺序、原100万成功tick预算和同一套算子协议。数据binding增加本片字节偏移，RoPE表仍从表首传入，绝对position增加片首行号；任一片失败即停止，整个Append进入poison，不发布部分KV有效长度。完整CLI的`--tokens`模式可显式给`--context 1..256`，默认64；冻结fixture仍按原64容量运行。容量256的完整8-token回归、256行真实算子及完整256-token模型prefill是不同测试，具体已跑范围见[复审记录](../03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)。

## 2. 数据和所有权

v2 的 magic 为 `GPGQWN2\0`，header 160 B，292 个目录项各 224 B，小端。禁止直接把文件内容转换为 C struct：先检查文件范围和 metadata SHA，再逐字段解码。

| header 偏移 | 宽度 | 意义 |
| --- | ---: | --- |
| `0..7` | 8 B | magic |
| `8,12,16,20` | 各 4 B | version=2、endian=`0x01020304`、header=160、entry=224 |
| `24,28` | 各 4 B | tensor 数 292、配置长度 48 |
| `32..79` | 48 B | 原配置快照，12 个 u32 |
| `80,88,96` | 各 8 B | 目录起点、数据起点、文件总长度 |
| `104..135` | 32 B | metadata SHA256，计算时本字段视为零 |
| `136,140,144` | 各 4 B | profile、policy、INT4 group 大小 |
| `148..159` | 12 B | reserved，必须为零 |

| 目录项内偏移 | 宽度 | 意义 |
| --- | ---: | --- |
| `0..95` | 96 B | 规范名称及零填充，顺序固定 |
| `96,100` | 各 4 B | format、rank |
| `104..119` | 16 B | shape；未使用维度为零 |
| `120..127` | 8 B | flags/reserved，必须为零 |
| `128,136` | 各 8 B | 原始权重 offset、bytes |
| `144..175` | 32 B | 权重 SHA256 |
| `176,184` | 各 8 B | scale offset、bytes；无 scale 时为零 |
| `192..223` | 32 B | scale SHA256；无 scale 时全零 |

每段起点 64 B 对齐，间隔只能是少于 64 B 的零填充；拒绝重叠、缺项、额外尾部、维度错误、非有限值、坏 SHA 和保留编码。先做 `len <= bytes-off` 范围检查，避免 `off+len` 溢出。

typed view 的 `data` 可以是 FP32、BF16 或 INT4，只有 format=FP32 才能作为 `float*` 使用。INT4 每 32 个值一个正有限 FP32 scale，低 nibble 在前，符号范围 `[-7,7]`，编码 `8` 保留。BF16 使用原始 BF16 位模式。

`archive` 拥有只读文件映射，`model` 借用它；先 Destroy model，再 Close archive。调用者必须保持文件只读稳定。同一 model/archive 串行使用。所有资产、模型盘和 CPU reference 大文件只进忽略的 `build/`，Git 保存生成工具和冻结 SHA。

混合方案使用独立校准文本对 72 个 MLP 矩阵单独量化，按全词表 logits cosine 损失排序，固定 40 个低敏感度矩阵为 INT4，其余矩阵保留 BF16；norm、bias、RoPE 表为 FP32。校准文本与正式验收 prompt 分开，选取结果写入资产 manifest，生成时不更换 dtype，不按 CPU token 修改 GPU 输出。

embedding 的装载需要单独说明：CPU 按 token ID 选择磁盘中的原始权重行，构造最多 `T×hidden` 的临时表，并将输入索引重映射到 `[0,T)`；BF16 行仅做位拓宽，不进行浮点乘加。随后正式 ID10 在设备上把临时表写入 activation。当前不是让 GPU 随机寻址整张 embedding 表；这是显式流式装载的边界，不能把 `fallback=0` 解读成 CPU 连选行、位复制和文件解析都不做。LM head 的完整词表点积与最终 argmax 仍在 GPU 路径执行。

## 3. 常驻与流式策略

`qwen_storage.c` 只解决权重在哪里，`llm.c` 只描述算子和依赖。两种模式产生相同的 packed tile：FP32 的 N 最多 512，BF16/INT4 的 N 最多 256，K 最多 1024，工作区最多 2 MiB。低精度缩小 N，使三个状态步骤/MAC的基线也能在原 1M 周期内完成。INT4 只复制 nibble 和 scale，BF16 只复制原始位模式，不在 guest 解压出整个 FP32 模型。

常驻模式分配物理 VRAM storage，一次 H2D 预上传。GPUVA 仅保留一个最多 64 MiB 的 view，覆盖当前连续 tile，跨窗才 UNMAP/ACK/MAP。每个 tile 的 Finish 先于换窗；不能将几 GiB 权重一次塞进普通 BO，也不能为上千 tile 同时占用映射条目。

窗口属于 provider 策略：FP32 保持 64 MiB；mixed 使用 `max(512 KiB, 当前目录最大 tile 的页对齐跨度)`，上界为既有 2 MiB pack 工作区。本次 ranked40 的最大 tile 为 512 KiB；若合法混合资产保留了 FP32 敏感矩阵，其 2 MiB tile 仍可映射。较小窗口减少现有全量页表重建时的填表成本，不改变 storage 容量、GPUVA 权限、算子、累加顺序或同步规则。它不是 BAR2 大小，也不改变 guest RAM 配置。

流式模式只分配 2 MiB tile BO，按需 H2D。AUTO 在创建时同时检查设备 VRAM、file 配额和已有 VRAM/SYSTEM 使用量，预留 64 MiB。显式 RESIDENT 不足时返回错误；运行中失败不会暗中切换策略。若 UNMAP 返回错误，view 可能已被 runtime 释放，provider 必须立即丢弃本地指针；尚未消费的失败映射由 runtime Close 隔离回收。

## 4. KV、激活与生成

KV 每层独立，保持 FP32。新增 token 只写 cache 尾部，RoPE 使用绝对 position，GQA 按 14:2 分组。一次调用全部算子完成并检查输出后，才提交有效 KV 长度；失败的 model 进入 poisoned 状态，不能把部分结果当有效前缀继续使用。

完整模型的 attention 按 query 执行 QK→softmax→PV。score/prob 只需 `[Hq,1,capacity]`，且单个 job 有界。整个 query 循环期间，完整 QR 和已经生成的 ATT 必须同时存活；内存规划的生命周期必须反映这一点。旧批量 attention 的生命周期不能直接照搬。

全词表 greedy 在 GPU 上完成：原 ID12 分别归约最多 4096 个 logits，38 个局部索引交给新增 ID19 `ARGMAX_MERGE`，得到全局 token。相等值取较小全局 ID。CPU 下载 logits 用于有限性检查和验收，不从中替 GPU 选择 token。

ID19 参数依次为 logits、局部索引、输出 token 三个 buffer，以及 V、chunk、count、reserved=0、stack。要求 `V<=262144`、`chunk<=4096`、`count=ceil(V/chunk)<=64`；最后一块索引必须小于真实剩余长度。fault 前已经读取的候选/最大值保存在执行对象，恢复后从断点继续。

`gpgpuLlmGenerateStep()` 接受 prefill 或一个新 token，返回末位置完整 logits 和 GPU token。验收固定 8 步，显式忽略 EOS；普通 `--tokens` CLI 遇 EOS 停止，两者不能混为一谈。

## 5. 数值执行

所有矩阵使用正式 ID14 schema，FP32 activation/accumulation，INT4 tile 内反量化。K 轴顺序累加，不重排归约；C 首块覆盖，后续块使用 C+=。

设备可选 `compute-native-rne=on`，默认关闭；要求 CACHE_A，INT4 还必须选择 CACHE_SCALE，关闭 scale 缓存时保留逐 K 读取基线。它沿 4 个独立输出列使用宿主 SSE2 FP32 运算，K 顺序不变，显式中间乘积阻止 FMA 收缩。只有 RNE、无 FTZ/DAZ、正常值或零且中间结果适合时使用；特殊值、次正规结果及不支持的平台回到 SoftFloat。这个优化属于 QEMU fast 软件模拟器，不表示真实 GPU 硬件性能。

每次有界读取最多 512 B 权重与 16 B scale，最多 4×128 MAC；不跨页，不缓存宿主 backing 指针，读后的值与 C 提交游标参与 replay。低精度批量分支每 MAC 至少计三个工作周期，FP32 保持原条带每 MAC 计费；不能把整个 SIMD 批次算成一个周期。单 step 另按每 MAC 最坏六次标量运算限制，并为最大批次预留 3072，覆盖宿主试算后重做 SoftFloat 的情况。原 step 字节/MAC预算、job 周期及 scheduler watchdog 保持。QOM 只读 `native-rne-vectors` / `softfloat-rne-vectors` 用来证明分支命中，未新增 guest 私有寄存器。

## 6. 验收与内存边界

冻结入口为 `gpgpu-llm/config/qwen-full-v1.json`：资产 SHA、三条原 prompt/token、每步 CPU reference、8 步策略、误差和每次运行 7200 秒预算都在首次完整 GPU 运行前写入。每条 prompt 可独立启动验收，避免把全部重复轮次挤入一个进程时限。

CPU reference 使用固定 Transformers 的完整 24 层、完整前缀重算，不复用 GPU KV。FP32 每条 prompt 三轮 8 token，另有固定原后续 token 的 teacher-forcing。量化分两项：先与相同量化权重 CPU reference 验实现，再与原模型验质量，平均 logits cosine≥0.98、平均 top-5 重合≥3/5，并报告固定短语料 NLL 变化。

guest 记录 `getrusage().ru_maxrss`、Create 后与每步结束时采样的最小 `MemAvailable`、runtime VRAM/SYSTEM 峰值、H2D/D2H 和退出归零。可用内存是离散采样，不能冒称全时最低值；进程 RSS 则由内核记录历史峰值。量化进程 RSS 要小于 1536 MiB、采样可用内存至少 128 MiB。RSS 包含可回收的模型文件映射页；不能把它和 VRAM、guest MemAvailable 直接相加。VRAM 是 QEMU 宿主中的设备 backing，不是 guest System RAM。

runner 检查完整 case/round/step 集合、每步 151936 logits、greedy token、精确 dispatch 数、fallback=0、零资源和内核告警。保存原始串口，不修改历史阶段证据。量化 guest 只挂独立量化盘，CPU 解压 reference 仅在宿主运行。

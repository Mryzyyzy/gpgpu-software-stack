# 阶段6聊天契约 v1

[返回分类索引](README.md) · [返回文档总目录](../README.md)

冻结日期：2026-11-18，先于任何阶段6 GPU聊天执行。用户入口是host文字CLI；guest只处理受支持Instruct模型的token。原GPU ABI/UAPI、容器v2、Base资产和阶段5验收预算不改。

## 模型与数值

首个模型锁在`gpgpu-llm/config/qwen2.5-0.5b-instruct-v1.json`：`Qwen/Qwen2.5-0.5B-Instruct`，revision `7ae557604adf67be50417f59c2c2f167def9a775`，24层/896 hidden/151936词表，greedy，stop IDs为151645和151643。下载源条目及每文件摘要独立冻结，不能与Base混用。

正式输入、数值/质量阈值及超时在`chat-acceptance-v1.json`；host完整原模型/同量化模型reference与guest实际结果分开。普通请求7200秒、装载1800秒、完整256-token长prefill+1输出14400秒；旧5B组预算不变，任何失败保留。

## 帧与字节布局

整数全部小端，头24B：0 magic=`GCH1`，4 version:u16=1，6 type:u16，8 payload_bytes:u32≤65536，12 reserved:u32=0，16 request_id:u64>0。命令ID在连接中严格递增；CANCEL自己的ID也递增，payload另含目标ID。未知类型/保留位/长度不得提交GPU；不允许把不对齐C结构体直接传输。

guest接收端从半帧首字节开始的绝对接收期限为30秒，逐字节滴入不延长期限。完整帧已消费后的正常装载/模型计算不受此半帧期限影响。host接收响应则使用当前握手/请求的整体截止时间，半帧EOF直接报错，不另设30秒响应期限。

| 编号 | 类型 | payload |
| ---: | --- | --- |
| 1 | HELLO | 整个128B启动文件的SHA256，32B |
| 2 | GENERATE | epoch:u64/base_count:u64/ntokens:u32/max_new:u32/base_sha[32]，随后ntokens个u32 |
| 3 | CANCEL | 目标活跃request_id:u64 |
| 4 | RESET | 空，必须在无在途计算边界 |
| 5 | INFO | 空 |
| 6 | CLOSE | 空，忙时先停止并等待安全收尾 |
| 256 | LOADING | 阶段编号:u32 |
| 257 / 258 | READY / START | state |
| 259 | TOKEN | 序号:u32/token:u32/请求起点到本token的ns:u64 |
| 260 | DONE | reason:u32/generated:u32/reset:u32/reserved:u32/TTFT:u64/total:u64，随后state |
| 261 | ERROR | code:u32/needs_reset:u32，随后state |
| 262 | STOPPING | 目标request_id:u64 |
| 263 / 264 | INFORMATION / CLOSED | state |

state固定112B：epoch:u64、valid:u64、context/vocab/creates/flags四个u32、账本SHA[32]、整个启动文件SHA[32]、成功dispatch:u64、weight_storage_bytes:u64。flags：READY=1、BUSY=2、LOST=4。账本SHA为已成功计算的token按u32小端串联的SHA256，空账本也按标准SHA计算。握手覆盖整个启动文件，防止只修改boot内EOS而沿用原JSON摘要。

DONE reason：1 EOS、2长度、3用户停止。ERROR编号依次为1坏请求、2非递增ID、3忙、4未就绪、5模型身份不匹配或装载失败、6 epoch不符、7前缀不符、8长度、9词表外token、10计算失败、11设备LOST、12协议版本。错误不等于自动重放或CPU回退。坏magic、未知帧版本、保留位或超长帧属于不可继续解析的连接错误，直接断连；编号12保留，不承诺对无法解析的头再发送ERROR帧。

## 资产启动文件

旁置`chat-model.json`绑定模型源锁、tokenizer/模板、.gpq及reference。另生成128B `chat-model.bin`供无JSON依赖的guest读取：magic[8]=`GCHATM1\0`，version/context/vocab/stop_count四个u32，两个stop ID:u32，清单SHA[32]、.gpq metadata SHA[32]、.gpq完整SHA[32]。两端核对同一清单；guest核对128B长度、所有配置与模型文件摘要，不信任host发送的任意EOS。

### chat-model.json字段约束

| 字段 | 类型与规则 |
| --- | --- |
| `format` | 字符串，固定`gpgpu-chat-model-v1` |
| `model_id`、`revision` | 固定Instruct ID及完整40位revision，不能替换为Base/main |
| `precision` | 仅`fp32`或`mixed`；分别对应仓库索引中的独立清单/boot摘要 |
| `context`、`vocab` | 整数，正式产品固定256、151936；tiny为另链接的独立诊断身份 |
| `stop_ids` | 有序数组`[151645,151643]`，不能只校验数量或默认用Base EOS |
| `metadata_sha256` | GPQ v2元数据的64个十六进制字符SHA256，与boot和容器核对 |
| `chat_template_sha256` | 官方tokenizer所用模板UTF-8文本SHA256 |
| `files` | 相对文件名→`{bytes:非负整数,sha256:64个十六进制字符串}`；路径解析后须仍在资产目录内 |
| `source_files` | 锁定官方源文件的长度/摘要；与Base资产目录隔离 |
| `source_lock_sha256` | 独立Instruct源锁文件的SHA256 |
| `acceptance_sha256` | 冻结问题、预算、质量及数值规则文件的SHA256 |
| `reference_source` | 独立CPU参考版本与来源身份，仅验收元数据，不进入产品forward路径 |

SHA256始终是256 bit/32 byte，JSON用64个十六进制字符保存这32字节。`files`覆盖GPQ、导出元数据、参考文件、tokenizer/config及LICENSE；boot与chat-model.json不递归列在自身files中。清单全体原字节的SHA再由仓库`chat-model-assets-v1.json`冻结，所以未知字段/值改变也会导致摘要不符；不是仅校验几个字段后就信任任意清单。

产品启动前校验全部文件，worker第一次装载再检查GPQ完整SHA及metadata。日常每个问题不重复哈希整份大权重。参考重建只核对冻结索引，不能自动更新信任锚；模型或精度变更需要显式新版契约。

## 生命周期

HELLO触发一次装载，随后多个GENERATE共享权重。只有计算线程访问model；I/O线程只收发消息和设置停止标记。单活跃请求、有界输出队列，读写均支持部分进度。停止/断连等待当前GenerateStep及其fence结束，再清KV/增加epoch；不提前释放在途BO。正常EOS/长度保留计算前缀。最后采样的next不在KV中，TOKEN数量与valid不得混用。

host重新模板化/分词，严格比较实际账本前缀；不匹配则RESET/re-prefill。历史裁剪以完整轮次进行；最新问题放不下则提交前拒绝。设备LOST需要Destroy/Close/Open，逻辑Reset不能伪恢复。默认max_new=16，上限64，context=256，公式为base+输入+max_new-1≤context。

本文件仅冻结契约，完成状态以真实测试/证据为准。

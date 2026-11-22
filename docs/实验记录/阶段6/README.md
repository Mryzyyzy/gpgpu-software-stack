# 阶段6实验记录（已完成）

2026-11-19整合收尾。完整边界见[实施记录](../../03-实现与复审/阶段6-问答与性能/阶段6实现记录.md)、[学习报告](../../项目总结文档/阶段6任务总结报告.md)及[启动说明](../../../gpgpu-chat/README.md)。原失败、中断和各版本日志保留，不能把最终PASS回填为初版从未失败。

## 当前门禁

| 范围 | 实际结果 | 证据 |
| --- | --- | --- |
| 最终host/入口/协议 | 32项普通与同范围ASan/UBSan/LSan PASS | [最终整合](最终整合回归/manifest.json) |
| C边界 | attention12场景、终态发布并发、指标5场景PASS | 同上；负例6_VERIFY_FAIL为预期拒绝，最终看6_VERIFY_METRIC及退出码 |
| 真实完整mixed聊天 | 四问、三轮、/new、prefill/decode取消恢复，65个全词表GPU step PASS | [真实问答与优化](真实问答与优化门禁/manifest.json) |
| 优化多轮/长输入 | 多轮16步；24层256输入14090.757786秒PASS，原14400秒预算不变 | 同上；长组max_abs 0.00040563941、cosine 0.99999999974、top5=5、next=271 |
| 分层 | 前1/2/4层各1个8-token输入、1 step，全151936项对照PASS | 同上 |
| 正式性能 | direct/snapshot/causal各3轮，TTFT median943.909/1303.567/889.564秒；一次Create、上传恒定、资源零 | [正式三策略性能](正式三策略性能/manifest.json) |
| 最终真实诊断 | KASAN/lockdep tiny两次生命周期、在途断连PASS；断连72次fast、fallback0、13类资源零 | [最终整合](最终整合回归/manifest.json) |
| 原兼容 | 129QTest、runtime/ops/llm host、Base142坏格式/4生命周期PASS | [初轮](初轮已结束组/manifest.json) |
| CPU质量 | 24-INT4：四个原问题41步teacher forcing，均值cosine0.9907011、top5均值4.36585 | [参考补充](补充host与参考/manifest.json) |

首个模型锁为Qwen2.5-0.5B-Instruct revision `7ae557604adf67be50417f59c2c2f167def9a775`。知识错误和长度截断原文保留；cosine均值不是知识准确率。完整GPU主配置是mixed普通内核；FP32 CPU参考和tiny真实诊断单列，本轮未新增旧Base完整guest重跑。

## 逐批档案

| 档案 | 用途 |
| --- | --- |
| [初轮62文件](初轮已结束组/manifest.json) | 旧host22/sanitizer、原129题、初始前1层、tiny；40-INT4质量FAIL和原256输入TIMEOUT FAIL |
| [参考与host7文件](补充host与参考/manifest.json) | 中间23/24项与参考摘要、模型清单 |
| [host25阶段5文件](最终host25/manifest.json) | 当时25项及文字库/CLI统计/无torch导入验证，后由最终32项覆盖 |
| [初轮真实断连6文件](真实断连诊断/manifest.json) | 真实在途窗口/资源与并发环境说明；不作正式性能样本 |
| [逐层基线8文件](逐层基线定位/manifest.json) | 同一冻结首问首step定位；软件submit/wait计时不当纯GPU时间 |
| [问答与优化27文件](真实问答与优化门禁/manifest.json) | 完整问答/分层/多轮/优化长组与profile/host29等 |
| [性能中断及并发16文件](性能中断与并发复查/manifest.json) | 原性能direct3完整、snapshot2+未完第三轮，interruption及旧发布窗口失败/隔离修复 |
| [隔离修复与指标7文件](隔离修复与验收器边界/manifest.json) | host入口、发布修复及验收器全零NaN负例；87条真实GPU统计均有限 |
| [正式性能14文件](正式三策略性能/manifest.json) | 三策略完整结果、检查点、CLI事件/文字、身份和监督器状态 |
| [最终整合18文件](最终整合回归/manifest.json) | 合入修复后的32项host/sanitizer、部署和真实tiny诊断 |

`补充归档失败-重名/`保留同名chat-model.json碰撞导致的部分拷贝，没有完整manifest，不计为最终证据。归档器修正重名源隔离后另建成功档案，没有修改旧字节。

## 版本与保存规则

- 每批manifest逐文件记录SHA256及原始路径，文本不覆盖。模型、根盘、ELF和源tar留run/build，不入Git。
- 原256输入组14400秒超时，即使清理QEMU得到exit_code=0也仍FAIL；优化后同预算另组PASS。性能中断也不是数值通过或超时，未完成第三轮不拼接到新VM。
- 性能v2从完整旧direct三轮逐项恢复，新snapshot与causal各在单进程三轮；恢复核数学C/H、host文字/RPC、共有产物、模型、内核和CPU配置。当前修复后的新源码/根盘不能直接复用不匹配旧baseline。
- 正式性能冻结后合入busy/state原子发布与验收器finite检查，最后用32项host/sanitizer、C负例与真实tiny回归。正式模型/性能的旧源码、ELF、数据不冒充整合后的新版本。
- 最早两数值run的模型副本是启动后保存，model-preservation.json明确标记并核对启动SHA；没有伪造捕获时间。旧chat/long的C闭包由独立源码快照按原SHA补定位，sidecar说明事后保存。
- [首批源tar保留](源码快照保留.json)、[性能源tar保留](性能源码快照保留.json)、[最终源tar保留](最终源码快照保留.json)将实际源归档按SHA存到被忽略的build/6-chat/source-cache，避免只依赖/tmp；保存时间不冒充启动时间。
- 应用超时/TTFT使用单调时钟；文件mtime年龄曾出现误报，结合持锁和事件推进确认未中断，没有重启。监控改用内容变化与单调观测，UTC时间只描述身份。

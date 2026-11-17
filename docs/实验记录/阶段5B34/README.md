# 阶段5B-3/4冻结证据

完整原24层、hidden896/intermediate4864、完整151936词表，固定Qwen2.5-0.5B base revision；未缩模型。

小目录：[运行集合](#运行集合) · [质量和内存](#质量和内存) · [Host资源补测](#host资源补测) · [版本与失败记录](#版本与失败记录) · [复查](#复查)

## 运行集合

primary为8轮独立guest，共160步完整logits，362408次fast dispatch、fallback=0。每轮均正常退出、资源归零；原始CRLF串口保留。新旧FP32宿主补测各8步/12304次dispatch、普通mixed small-window补测8步/26008次dispatch均单列，未重复累计。

|运行|步数|fast dispatch|峰值RSS MiB|峰值VRAM MiB|本轮秒数|
|---|---:|---:|---:|---:|---:|
|fp32-case0|32|49216|1889.86|1897.65|2022.57|
|fp32-resident-case1|32|64864|1889.80|1897.65|2646.18|
|fp32-resident-case2|32|60736|1889.87|1897.65|2498.42|
|mixed-cost-case0|16|41648|717.70|15.34|2668.65|
|mixed-cost-case1|16|55616|717.58|15.34|3046.90|
|mixed-cost-case2|16|52016|717.70|15.34|2960.64|
|fp32-stream-debug-final|8|12304|1889.87|15.34|6649.02|
|mixed-debug-window-final|8|26008|717.70|726.90|6924.46|

秒数只用于核对每轮冻结7200秒预算。多guest共享宿主、TCG时钟源可能降级，不作受控吞吐报告。

## 质量和内存

混合方案：40个MLP矩阵INT4，其余敏感矩阵BF16。相对原模型固定历史质量均值cosine=0.992863645255，top-5=4.20833333333/5，三条短语料平均NLL变化=-0.0798313617706。没有降低0.98/3-of-5门禁。

GPU实现另与同一量化权重CPU reference逐步比较。RSS为进程历史峰值，MemAvailable为Create后及step结束采样最小；VRAM/SYSTEM来自runtime，不混作guest RAM。2GiB量化guest只挂压缩模型盘，没有全模型FP32解压副本。

|配置矩阵|范围|结论|
|---|---|---|
|普通FP32 / resident / 4GiB VRAM|三prompt各greedy三轮及teacher|PASS|
|普通mixed / stream / 64MiB VRAM / 2GiB guest|三prompt及teacher|PASS|
|FP32诊断 / stream / 64MiB VRAM|case0 greedy一轮8步|PASS|
|mixed-debug-final / stream / 64MiB VRAM|case2，与FP32诊断并发；7200秒仅完成6/8步|FAILED|
|mixed-debug-resident-final / resident / 4GiB VRAM|case2，首步未完成，主控QMP quit|INTERRUPTED_NOT_PASS|
|mixed-debug-serial-final / stream / 64MiB VRAM / 2GiB guest|串行case2，仅完成1/8步后QMP quit|INTERRUPTED_NOT_PASS|
|mixed-debug-window-final / resident / 4GiB VRAM / 2GiB guest|case2、greedy一轮8步、26008 dispatch、原7200秒预算|PASS（仅在本轮validate后生成）|
|mixed-resident-small-window / 普通resident / 4GiB VRAM|case2、8步/26008 dispatch，新策略补测，不计primary|PASS（仅在本轮validate后生成）|

普通mixed三个prompt在64MiB配置通过，不推出所有VRAM/诊断矩阵通过。旧并发stream诊断6/8步为FAILED，旧resident首步未完成和串行stream仅1/8步均为INTERRUPTED_NOT_PASS；停止采样不等于完整wait4。新window运行缺少完整结果时collector拒绝冻结，绝不预填成功。

provider优化仅把mixed resident窗口上限改为max(512KiB,最大typed tile)，FP32仍为64MiB，stream不变；未改KMD、输入或7200秒预算。旧resident的大窗口PTE成本、stream共享t4重复H2D成本分别保留为排查背景，不拿新策略通过抹去旧配置失败。

## Host资源补测

新版fp32-host-memory-window-final独立补测：case0、greedy一轮、8步、12304 dispatch；QEMU退出wait4精确峰值=4350892 KiB，user=492.275515秒，system=108.696441秒。数值只取已完成的raw JSON，不硬编码未测值；与raw log/lock/validate及runner输出逐项一致，不计primary。旧fp32-host-memory-final的4367900 KiB、user=517.486952秒、system=30.124609秒另保留为历史测量，绝不移植到新版。

CPU reference重建：reference-memory-runner.log明确PASS，GNU time退出码0、峰值3214208 KiB；reference JSON和约28MiB fixture与冻结锁完全一致。

mixed CPU reference独立重建：reference-mixed-memory-runner.log精确marker通过，GNU time退出码0、实测峰值=3214816 KiB。三条原模型及三条量化模型greedy序列、质量数值、fresh reference JSON和约28MiB fixture均与对应冻结锁一致；此CPU补测不计primary步数/dispatch，峰值不使用FP32结果代填。

mixed window诊断的host峰值来自本轮runner自动wait4：2963968 KiB，user=9265.226137秒，system=384.294906秒。primary不依赖live observer。

resident-hostmem JSON/CSV另作已停止实验的旁路观测；若收集则要求complete=true并与原始样本一致。VmHWM只是存活期间观测的内核历史峰值，不是退出wait4值，也不证明实验通过。

导出复现同时核对export-reproduce-final.log/JSON和实际双导出repro-gate-final.log/report：两个profile原始manifest字节、模型bytes/SHA均PASS。后者小报告归档为repro-gate-report.json，不复制run-dir内的大模型。

## 版本与失败记录

manifest逐轮保留启动时已记录的artifact hash、命令、lock SHA、日志SHA。最早普通FP32 case0的旧runner没有artifact字段，不能事后拿当前ELF填进去；当时部署SHA见deploy-reviewed.log。不同构建阶段没有冒充同一个ELF，最终候选另有最终诊断和budget/cache-off专项。父HEAD固定为实施开始时值，不回填未来commit。

三种简单INT4策略的CPU质量失败、编译/夹具首次失败及中断尝试也保留。smoke、旧并发mixed诊断timeout、resident和serial中断均不计primary通过集合。不同VRAM/并发/provider配置按上表分别报告，不用一次成功抹去旧失败。

时钟source降级/remote CPU watchdog提示是已记录环境事件，见逐轮clocksource_events与raw日志；未关闭时钟或GPU watchdog。无GPGPU错误、WARN_ON、KASAN、lockdep；这不等于宣称所有kernel日志级别均无warning。

原129 QTest、新旧算子、旧tiny、12case/640tensor prefix、142资产负例、88fixture检查及ASan/UBSan/LSan通过。三轮大尺寸A/B 72条，另有8条特殊工作/缓存记录；CSV仅局部软件模拟器观测。

## 复查

- [实现、真实问题与带注释命令](../../阶段5B3-5B4实现记录.md)
- [完整资产/存储/KV/数值契约](../../gpgpu-qwen-full-v1.md)
- `manifest.json`包含当前源码hash、各轮实际结果、memory/errors与本目录文件hash；大权重/模型盘/二进制留在忽略的build中。
- 日志`.gitattributes`禁用文本过滤，复查直接计算SHA，不改CRLF。

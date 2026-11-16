# 阶段5B-1/2冻结证据

固定Qwen2.5-0.5B base真实权重；不是完整GPU24层生成。父HEAD保留验收时值，不倒填后续commit。原始串口保留CRLF，`.gitattributes`禁止Git换行过滤；旧阶段证据未修改。

## 目录

- [完整清单/源码与产物hash](manifest.json)
- [数值/资源汇总](summary.json)
- [资产manifest](model.json)、[源版本锁](source-lock.json)、[CPU完整24层及tokenizer参考](reference.json)
- [87项FP64大K校核](calibration.json)、[原冻结容差](tolerances.json)
- [普通完整矩阵](normal.log)、[KASAN/lockdep完整矩阵](debug.log)
- [最终扩展观测真实4层中文](stats.log)、[两版测试程序差异](stats-observation.diff)、[矩阵版测试源码](matrix-test-source.c.txt)
- [当前生产源码重建矩阵版二进制逐字节一致证明](production-identity.json)
- [坏资产/错误tokenizer/SHA向量/日志防漏](host-verified.log)
- [条带数值三轮A/B、缺页恢复与周期计费](stripe.log)
- [129项QTest](qtest.log)、[既有算子设备回归](operators-device.log)
- [旧tiny真实guest](tiny.log)、[runtime](runtime.log)、[算子host](ops-host.log)、[tiny/脚本host](llm-host.log)
- [原/导出CPU往返](reference.log)、[第二次导出字节一致](reexport.log)、[FP64校核日志](calibration.log)

| 组别 | case / Evaluate / tensor | fast / fallback | tensor最大绝对误差 | 最小top5重合 | 峰值VRAM / SYSTEM |
| --- | --- | --- | --- | --- | --- |
| 普通 | 12 / 15 / 640 | 8846 / 0 | 0.00378417969 | 5/5 | 3,866,624 / 2,097,152 B |
| KASAN/lockdep | 12 / 15 / 640 | 8846 / 0 | 0.00378417969 | 5/5 | 3,866,624 / 2,097,152 B |

两组均退出0，无内核告警，context/job/BO/映射/附件/DMA映射/页表归零。普通组全部末位置logits的最大绝对误差6.95735216e-5、最低cosine0.999999999989。两组逐阶段误差相同；模型RAM4GiB、显存64MiB，原24层资产的前1/2/4层截断执行，H896/F4864/V151936保持不变。

原预算在GPU前冻结，FP64依据于收尾补充（报告标postcheck），没有看到GPU结果后修改预算。87个实际投影样本保留完整K896/4864，与FP64对照的最大误差0.000171248857，最大预算占比0.00188006317。最终观测版补max_rel/NaN/Inf字段，额外真实4层中文71个tensor、943次dispatch；合法causal mask Inf336个，异常非有限值0。max_rel最大2.80791592来自近零量，使用已冻结abs+rel组合全部通过，不能孤立据此判断不合格。

测试程序区分：完整矩阵使用86930ce…版；最终观测版40bccdd…只改测试统计与非有限检查，生产层执行器/算子/QEMU不变。用当前生产源码加已存矩阵版测试源码重建，整个旧二进制逐字节一致，见identity证明；不把旧log改成含max_rel的新log。首轮128×2048是探索记录（first-*），不作为最终策略的性能A/B；正式条带A/B另见stripe.log。

普通总耗时约1979s，诊断约3163s；本轮有并行运行，不能拿它们作公平性能比较或硬件tokens/s。每轮总时限事先7200s，单job/watchdog未放宽。模型/大golden/镜像不入Git，可按实现记录重建。首次meta失败临时日志已被覆盖；报告中的失败片段来自当时终端转录，不伪造原始文件。

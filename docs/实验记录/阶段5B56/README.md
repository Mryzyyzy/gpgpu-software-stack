# 阶段5B-5/6冻结证据

[原始六轮CSV](raw.csv) · [性能JSON](performance.json) · [managed三轮](managed.json) · [版本/来源清单](manifest.json) · [实际GPU文本解码](gpu-text-decode.json)

同一完整原24层mixed模型、Hello输入、固定8步。普通六轮为snapshot/direct/direct/snapshot/snapshot/direct，双方各三轮；KASAN/lockdep数据另分组。

|策略|warm 8步 median秒|p95秒|7次decode median秒|参数submit median秒|wait median秒|BO分配 median|COPY median|
|---|---:|---:|---:|---:|---:|---:|---:|
|snapshot|393.149|424.236|345.201|136.596|225.004|41680|41680|
|direct|305.466|315.204|267.424|45.842|228.282|20856|32|

总时延median snapshot/direct=1.2865，本机结果为positive；保留全部原始轮次，不据此外推真实GPU。Create与CPU导出/解码见各JSON，Create只做一次、没有偏算给A。

|模式|三轮fault|准备页|PRIVATE PTE|计算+Wait median ms|
|---|---|---|---|---:|
|0|[46, 46, 46]|[0, 0, 0]|[0, 0, 0]|27.533|
|1|[46, 46, 46]|[0, 0, 0]|[46, 46, 46]|30.386|
|2|[46, 46, 46]|[0, 0, 0]|[46, 46, 46]|10.740|
|3|[0, 0, 0]|[46, 46, 46]|[0, 0, 0]|7.876|
|4|[0, 0, 0]|[46, 46, 46]|[46, 46, 46]|11.036|
|5|[45, 45, 45]|[0, 0, 0]|[0, 0, 0]|10.208|

peak_pin_since_probe是实验整体高水位，不冒称每个PRIVATE模式都GUP了46页。mode1生命周期含第二任务，不能与单任务样本直接比总耗时。栈页释放可直接丢弃，所以H2D46页、A/W/C回迁45页是正确结果。

失败分类、初版完整诊断与最终观察器的版本差异见manifest.notes/failures；没有把不同ELF或旧父HEAD混成最终源码通过。普通模型无HMM依赖，片段才启用受控PRIVATE实验。

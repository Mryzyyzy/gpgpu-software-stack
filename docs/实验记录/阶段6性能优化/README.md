# 阶段6性能优化证据

2026-11-19。说明与带注释的复现命令见[性能优化记录](../../阶段6性能优化记录.md)。冻结对象为同一完整Qwen2.5-0.5B-Instruct、mixed/24个INT4矩阵、2GiB guest/4GiB VRAM。

| 目录 | 实际范围 | 结果 |
|---|---|---|
| `micro-debug` | 原-O0构建，缓存开/关交错各三轮，384次真实QMAT | PASS |
| `micro-optimized-idle` | 独立-O2构建，原idle续跑，同样384次QMAT | PASS |
| `micro-kasan-idle` | 真实KASAN/lockdep，idle，384次QMAT、最终13类资源全0 | PASS |
| `qwen-pooled-eager` | 新默认，同一问题三轮，首token中位129.624秒 | PASS |
| `qwen-causal-eager` | 相同构建/调度，关闭参数缓存，三轮中位285.458秒 | PASS |
| `qwen-verified-eager` | 独立黄金比较，两步各151,936项logits、next及top-5 | PASS |
| `micro-kasan-eager` | 真实KASAN/lockdep，eager，384次QMAT、最终13类资源全0 | PASS |
| `qtest-idle`、`qtest-eager` | 同一优化QEMU，两种调度各129项，逐题TAP与退出码 | 各129/129 |
| `工具与构建` | 构建/部署、runtime与33项host、ASan、入口路由及初版错误 | 按各日志分别判断 |
| `探索-缺少Python依赖` | 首次误用系统Python，未开始模型数值/性能测试 | FAIL，保留 |
| `探索-idle仍慢主动结束` | O2＋缓存、idle，首轮等待超过330秒后主动结束 | 未完成，不能计PASS |

普通性能使用不含黄金比较器的产品ELF。每轮29个输入token、`/new`、不复用KV、生成`[17,151645]`（文字`2`及EOS）、54,239次COMPUTE；每策略只Create一次。两步中的第二个是EOS，其间隔不等于长回答平均吞吐。

原约889.564秒/50.721秒取自[阶段6原正式三策略](../阶段6/正式三策略性能/manifest.json)，新三轮没有覆盖旧证据。跨组小样本不是随机化大样本，也不代表实体显卡性能。

`manifest.json`冻结文本字节摘要；`汇总核验.json`记录完整模型/源摘要交叉检查。原始CRLF日志按字节保存；早期过滤器错误、缺依赖和主动结束不改写成成功。较早诊断run的Python文件快照与后续入口默认值变化区分，完整模型的实际命令、二进制摘要和产品C/头闭包分别核对。

`源码保留.json`指向本地被忽略的`gpgpu-chat/build/6-chat/source-cache/`，保留每run的原始tar及SHA。源码tar、QEMU/worker ELF、根盘、模型盘和权重不纳入Git；这些本地缓存不会随Git克隆自动获得。测试结果应按实际产物摘要与对应源码重建，不拿当前文件冒充旧run。

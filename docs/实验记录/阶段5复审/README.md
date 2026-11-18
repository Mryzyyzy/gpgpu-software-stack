# 阶段5整阶段复审证据

[逐项核对及问题复盘](../../阶段5A-5B复审记录.md) · [源码/真实产物/原始记录](manifest.json) · [历史只读审计](history.json)

| 当前组 | 内核 | 总秒数（含启动/装载） | fast |
| --- | --- | ---: | ---: |
| primitives | 正常 | 13.89 | 40 |
| primitives | KASAN/lockdep | 42.53 | 40 |
| tiny | 正常 | 29.51 | 5499 |
| tiny | KASAN/lockdep | 476.61 | 5499 |
| recovery | 正常 | 31.44 | 3516 |
| recovery | KASAN/lockdep | 267.43 | 3516 |
| full | 正常 | 542.14 | 20824 |

7组定向guest独立于原5B78的14组；129QTest本轮重跑。primitives每组验证17/31/256行，tiny每组5499fast/12个模型，recovery每组11例和16×8 token。完整mixed组为context=256容量、原短prompt、24层8步，不宣称256-token完整长prompt已运行。

日志保留CRLF和启动SHA；收集时再从该轮不可变root dump ELF/module。失败原文与最终成功分别保留；源码变化仅测试/工具补充，产品C/H在7组运行后均未改变。历史性能及完整诊断是旧版本证据，不冒称本轮重跑。

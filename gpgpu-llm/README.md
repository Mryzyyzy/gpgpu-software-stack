# GPGPU 层执行器、tiny 与真实 Qwen 验证

想按调用树阅读源码，可以从[《GPGPU LLM 架构与函数调用详解》](../docs/01-学习指南/02-阶段3及之后/11-GPGPU-LLM架构与函数调用详解.md)入手，顺着一轮 prefill 和 decode 看权重装载、KV cache、算子提交和 token 生成。

2026-11-18整阶段复审见[逐项核对、问题与中文源码路线](../docs/03-实现与复审/阶段5-算子与模型/11-阶段5A-5B复审记录.md)。本轮修复统计区间未闭合、长prefill的norm/RoPE超单次预算，并减少打包重复清零。独立镜像/运行/证据入口均使用“阶段5复审”名称，原5B78冻结日志不改写。

5B-7/8限定任务完成：[模型恢复/总验收与真实问题](../docs/03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)、[整阶段学习路线](../docs/05-项目总结文档/12-阶段5A-5B任务总结报告.md)、[14组当前证据](../docs/实验记录/阶段5B78/README.md)。统一入口`scripts/运行阶段5B验收.sh --help`，完整mixed在普通/真实KASAN-lockdep各8步，原容限和7200秒总预算保持；历史版本/失败/负结果不回填或删除。本轮未commit/push。

5B-5/6限定任务已完成：[合同](../docs/02-接口协议/07-gpgpu-prefetch-start-v1.md)、[实现、真实问题与调试](../docs/03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)、[原始CSV/JSON与性能证据](../docs/实验记录/阶段5B56/README.md)。完整24层普通六轮48步/诊断8步、当前direct tiny、真实片段/准备生命周期和原129题均通过。参数策略本机TCG中位393.88→306.15秒（约1.2865×）；三轮片段cold46fault、准备后0fault，PRIVATE驻留预取无fault下降亦保留。5B-7/8仍待后续，4.5跳过，未commit/push。下方为历史。

阶段5B-3/4限定门禁已完成：[完整契约](../docs/02-接口协议/13-gpgpu-qwen-full-v1.md)、[实现、真实问题与调试](../docs/03-实现与复审/阶段5-算子与模型/08-阶段5B3-5B4实现记录.md)、[冻结证据](../docs/实验记录/阶段5B34/README.md)。完整原24层，主集合160步、362408次fast dispatch、fallback=0；FP32三prompt三轮及teacher、2GiB混合普通/诊断路径通过。64MiB混合流式诊断曾超时，最终诊断采用4GiB显存/512KiB view，失败与中断记录单列。5B-5/6尚未实施，4.5继续跳过。下方较早进度保留为历史。

5A-7/8保留**固定随机权重 tiny**；5B-1/2新增真实Qwen资产与前1/2/4层验证，详见[资产契约](../docs/02-接口协议/12-gpgpu-qwen-assets-v1.md)和[实现/调试/复现](../docs/03-实现与复审/阶段5-算子与模型/07-阶段5B1-5B2实现记录.md)。原prefix接口不裁hidden/词表，用于少层验证；完整24层GPU生成使用顶部的新接口。tiny支持1/2/4层、FP32、batch1、causal GQA、half-rotate RoPE、QKV bias、双残差、gated SiLU、tied embedding/LM head。真实资产路径复用相同层执行顺序，并采用有界FP32权重tile；tiny首版维度限制独立保留。

- [层接口](include/gpgpu_llm.h)：Create/Append/Reset/Destroy与KV失败语义。
- [执行器](llm.c)：只编排正式GPU算子，模型层号不进入KMD/设备。
- [配置范围](layout.c)、[受控tiny资产解析](asset.c)：先验证再分配，不能当通用模型文件解析器。
- [独立CPU参考](tools/tiny_reference.py)：double完整前缀重计算，不借GPU KV实现生成期望。
- [真实guest](tests/gpgpu-tiny-test.c)、[严格日志门禁](tests/acceptance.py)：逐张量、prefill/decode、三次8-token greedy、错误与显存耗尽。
- [契约与源码路线](../docs/02-接口协议/11-gpgpu-tiny-v1.md)、[真实问题/学习记录](../docs/03-实现与复审/阶段5-算子与模型/06-阶段5A7-5A8实现记录.md)。

```bash
# host：进入软件栈；所有产物放build/，不会污染源码目录。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
# 构建并检查受控资产、坏输入和验收器；host检查不冒充GPU模型已运行。
make -C gpgpu-llm check
# host：查看完整门禁帮助；需要本地QTest Unix socket权限。
bash gpgpu-ops/scripts/运行阶段5A验收.sh --help
# host：一次跑完整5A门禁，目录必须不存在，无skip选项。
bash gpgpu-ops/scripts/运行阶段5A验收.sh --run-dir /tmp/gpgpu-5a-study-new
# host：只想学习tiny时，部署独立镜像并运行一个模型。
bash gpgpu-llm/scripts/部署阶段5A78镜像.sh
python3 gpgpu-llm/scripts/运行阶段5A78验收.py --layers 1 --backend fast --log /tmp/tiny1-study-new.log
```

接口当前要求caller串行使用同一model。Append中途失败会poison会话，不声称已写入的KV被回滚；Reset只清逻辑有效长度，底层设备LOST仍需Close/Open。所有中间张量在GPU BO，tap只下载诊断值，不把CPU计算结果喂回设备。CPU token检查、bias排布和标量参数准备不等于CPU推理回退。

5B-1/2入口：[源版本锁](config/qwen2.5-0.5b-v1.json)、[只读资产接口](include/gpgpu_qwen.h)、[导出器](tools/qwen_assets.py)、[独立官方参考](tools/qwen_reference.py)、[guest对照](tests/gpgpu-qwen-test.c)。准备环境/部署/运行命令见实现记录，所有大产物在build/。


## 模型剖析与受控参数A/B

- `gpgpuLlmDirectArgs(model,0/1)`：在已完成边界切换同一参数策略；默认旧路径。
- `gpgpuLlmProfileReset(model,1)`：清本轮op/layer/move/KV计数并启用；0关闭逐算子/逐层计时。
- `gpgpuLlmGetProfile()`：获取固定26×20桶；0–23为真实层、24为embedding、25为head/greedy。
- `gpgpuLlmSetProfileObserver()`：只有边界观察，不重入或改张量；开销单列且仍计入端到端。

provider的weight_pack/upload/map/bytes/windows及创建时verify_ns是生命周期累计量，不被ProfileReset清掉，按前后差分读取。
wait包含原fence和runtime收尾；run/queue/sync/PT由KMD补充，存在统计重叠，不能相加冒充纯GPU compute。
完整模型A/B只做一次Create/首次H2D，每轮重置逻辑KV；host导出和文本解码另计。
统一内存是单独46页Q投影片段，不把普通模型的BO路径写成“全模型HMM”。

```bash
# host：本轮独立全门禁，需已有冻结Qwen资产；按顺序跑诊断和普通完整模型。
bash gpgpu-llm/scripts/运行阶段5B56全门禁.sh /tmp/一个不存在的5b56验收目录
```

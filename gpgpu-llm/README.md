# GPGPU 层执行器与 tiny 验证

当前交付是5A-7/8的**固定随机权重 tiny**，不是已训练的Qwen模型。支持1/2/4层、FP32、batch1、causal GQA、half-rotate RoPE、QKV bias、双残差、gated SiLU、tied embedding/LM head。后续5B资产装载和大矩阵策略复用相同层执行顺序，但当前首版维度有明确限制。

- [层接口](include/gpgpu_llm.h)：Create/Append/Reset/Destroy与KV失败语义。
- [执行器](llm.c)：只编排正式GPU算子，模型层号不进入KMD/设备。
- [配置范围](layout.c)、[受控tiny资产解析](asset.c)：先验证再分配，不能当通用模型文件解析器。
- [独立CPU参考](tools/tiny_reference.py)：double完整前缀重计算，不借GPU KV实现生成期望。
- [真实guest](tests/gpgpu-tiny-test.c)、[严格日志门禁](tests/acceptance.py)：逐张量、prefill/decode、三次8-token greedy、错误与显存耗尽。
- [契约与源码路线](../docs/gpgpu-tiny-v1.md)、[真实问题/学习记录](../docs/阶段5A7-5A8实现记录.md)。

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

# GPGPU算子与计算包

读源码可从 [GPGPU ops 架构与函数调用详解](../docs/01-学习指南/02-阶段3及之后/10-GPGPU-ops架构与函数调用详解.md) 开始。手册用调用树串起参数、session、设备后端、低精度分块以及模型常用的算子链。

5B-3/4新增ID19全词表候选归约，以及可选native RNE的三路/IEEE/重放/单步预算测试，见[完整契约](../docs/02-接口协议/13-gpgpu-qwen-full-v1.md)。

当前提供计算包、tensor元数据校验、登记表、误差/基准格式和实际builtin样例；已实现最小SoftFloat/数学基础及fast连续FP32 vector/GEMV/GEMM；九个FP32算子已在5A-4补齐，5A-5/6现已增加量化、分块与online attention，tiny、真实少层和完整Qwen执行器位于[gpgpu-llm](../gpgpu-llm/README.md)。详细协议见[计算包ABI](../docs/02-接口协议/08-gpgpu-kernel-abi-v1.md)。

```sh
# host：编译并运行协议/边界单测，生成84B包和hash清单，检查QEMU副本。
make -C gpgpu-ops check
# host：部署独立5A1镜像；需已有5P工作镜像和实际内核依赖。
bash gpgpu-ops/scripts/部署阶段5A1镜像.sh
# host：真实guest验证容量、9项包执行/错误用例；日志路径必须尚不存在。
python3 gpgpu-ops/scripts/运行阶段5A1验收.py --log /tmp/5a1-study.log
# host：实际诊断内核的模块和镜像必须分别部署。
DIAGNOSTIC=1 bash gpgpu-ops/scripts/部署阶段5A1镜像.sh
python3 gpgpu-ops/scripts/运行阶段5A1验收.py --diagnostic --log /tmp/5a1-study-debug.log
```

以上从软件栈根目录执行。源代码和测试有中文注释，产物位于`gpgpu-ops/build/`以及`gpgpu-accel/build/5a1/`；不污染源码目录或历史5P证据。关闭能力可用runner的`--no-contract`与guest的`--probe-only`验证明确不支持。

阅读顺序：公共ABI头→`include/gpgpu_ops.h`/`contract.c`→`tests/contract-test.c`→`tests/guest-contract.c`→QEMU `gpgpu_core_contract()`→KMD `gpgpu_compute_info()`。host单测只证明格式，guest实际执行42和错误fence才证明设备链路。


5A-2/3新增入口（同样从软件栈根目录执行）：

```sh
# host：检查固定RV32工具链、反汇编/零栈、机器码和host契约。
make -C gpgpu-ops check
# host：真正设备级CPU/builtin/fast与故障恢复，不是宿主数学函数单测。
make -C gpgpu-ops check-device
# host：独立镜像部署及真实runtime/fence验证，日志不能覆盖。
bash gpgpu-ops/scripts/部署阶段5A23镜像.sh
python3 gpgpu-ops/scripts/运行阶段5A23验收.py --backend fast --log /tmp/5a23-study.log
```

[实现与调试记录](../docs/03-实现与复审/阶段5-算子与模型/03-阶段5A2-5A3实现记录.md)包含NaN宿主断言、PTE格式/时钟测试误设、持续快照和K/输出恢复的解释。新产物在`gpgpu-ops/build/`和`gpgpu-accel/build/5a23/`，不会覆写冻结5A1镜像。不要为了只回归旧9题重新覆盖旧镜像；5A23已额外安装兼容的新`/gpgpu-contract-test`。


5A-4已增加九个FP32算子和同步`gpgpuOperatorRun()`；native scalar/BO绑定、slot7栈、layout、特殊值及边界见[算子契约](../docs/02-接口协议/09-gpgpu-operators-v1.md)，问题定位见[实现记录](../docs/03-实现与复审/阶段5-算子与模型/04-阶段5A4实现记录.md)。`make check`也构建`build/libgpgpu_ops.a`，应用另链接accel runtime；新接口的legacy路径明确不支持。

```sh
# host：从软件栈根目录构建/验证新算子与原门禁。
make -C gpgpu-ops check check-device
# host：新镜像只写5a4目录，不覆写历史5A23镜像。
bash gpgpu-ops/scripts/部署阶段5A4镜像.sh
python3 gpgpu-ops/scripts/运行阶段5A4验收.py --backend fast --log /tmp/5a4-study.log
```

## 5A-5/6：低精度与有界执行

[详细契约](../docs/02-接口协议/10-gpgpu-stream-v1.md)、[真实问题与性能负结果](../docs/03-实现与复审/阶段5-算子与模型/05-阶段5A5-5A6实现记录.md)。新ID14..18保留旧包，新增`gpgpu_stream.h`、`quantize.c`、`stream.c`、`chains.c`与可复用session。`make check`含codec/内存计划，`make check-device`含新旧QTest数值和恢复；不是仅编译通过。

应用链接`build/libgpgpu_ops.a`和accel runtime，并链接`-pthread -lm`。Host量化要求FE_TONEAREST；双缓冲/缓存显式选择，默认单缓冲。实际构建与guest带注释命令见实现记录。二进制、镜像在build/，不覆盖旧5A4冻结证据。

## 5A-7/8：层执行器和完整验收

[用户态层执行器](../gpgpu-llm/README.md)复用本库实现QKV bias/GQA/RoPE/KV/残差/MLP/tied head，未新增设备模型ID。tiny与真实Qwen明确分开；[实现记录](../docs/03-实现与复审/阶段5-算子与模型/06-阶段5A7-5A8实现记录.md)含真实失败、修复、参考和性能边界。

```bash
# host：完整5A门禁，输出目录必须不存在，禁止用skip冒充通过。
bash gpgpu-ops/scripts/运行阶段5A验收.sh --run-dir /tmp/gpgpu-5a-full-study
```


## 5B-5参数策略

空闲session可显式`gpgpuOperatorDirectArgs(session,1)`，按CPU值准备独占参数快照。
0保留原GPU args BO快照。切换在途session返回BUSY；不改变包、数值、权重分块或同步对象集合。
默认仍为0；本轮只比较这一种策略变化，完整模型性能门禁与负结果独立记录。
见[参数与观测合同](../docs/02-接口协议/07-gpgpu-prefetch-start-v1.md)。

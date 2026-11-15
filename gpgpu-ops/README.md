# GPGPU算子契约（当前完成5A-1）

当前提供计算包、tensor元数据校验、登记表、误差/基准格式和实际builtin样例；尚未实现通用算子或fast后端。详细协议见[计算包ABI](../docs/gpgpu-kernel-abi-v1.md)。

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

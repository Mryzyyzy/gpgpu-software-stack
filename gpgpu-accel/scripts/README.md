# accel脚本说明


## 4B-5/6独立验收

`部署阶段4B56镜像.sh`复用实际DEVICE_PRIVATE内核构建新normal/debug模块与新rootfs，写入后dump/cmp核对。`运行阶段4B56验收.sh`显式开启四项实验属性并snapshot启动，最多1800秒；严格验证新算子/7项PRIVATE生命周期、普通内核972+270性能矩阵和全部旧4B34/4B12/4B0/HMM/4A。

`运行阶段4B56全门禁.sh`再加129项QTest、旧ABI1.0/1.1 accel、legacy cdev和兼容模块构建。设置新的RUN_DIR并把stdout存为RUN_DIR/all.log；`保存阶段4B56证据.py RUN_DIR 新证据目录`重验原始日志/实际配置后冻结HEAD、dirty与源码/产物hash，已有manifest拒绝覆盖。`汇总阶段4B56性能.py`仅接受完整普通内核矩阵，不拿KASAN时间做性能结论。

手工命令和详细失败复盘见[实现记录](../../docs/03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。这些脚本都不会自动commit/push。

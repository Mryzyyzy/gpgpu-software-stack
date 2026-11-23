# 阶段3：DRM/accel、GEM/PRIME、调度与GPUVM

读驱动源码可从 [GPGPU accel 架构与函数调用详解](../docs/01-学习指南/02-阶段3及之后/08-GPGPU-accel架构与函数调用详解.md) 开始。手册用调用树串起 BO、VM_BIND、COPY/SUBMIT、fence、缺页和迁移，并附有带注释的 guest 实验。

测试的用途、操作顺序、通过条件及带注释的运行命令见 [GPGPU accel 测试逐项详解](../docs/01-学习指南/02-阶段3及之后/23-GPGPU-accel测试逐项详解.md)。

5B-6新增有界PREFETCH_ON_START：在原短租期中，依赖之后、COMPUTE之前复用HMM准备≤64页。reserved/96B布局、原故障token和终态撤销保持原合同。新增准备/sync/PT/queue统计只作诊断。见[合同](../docs/02-接口协议/07-gpgpu-prefetch-start-v1.md)与[实现/实际问题](../docs/03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)。

阶段5P支持启动可配64MiB–16GiB显存；大BO由独立同步邮箱分段零化后发布，SYSTEM/PRIVATE应急预算独立。部署/门禁与详细限制见[5P记录](../docs/03-实现与复审/阶段5-算子与模型/01-阶段5P实现记录.md)。

这里是独立于Linux源码树的驱动正本。3A/3B提供PCI/accel和GEM/PRIME；3C提供调度同步；3E接通drm_gpuvm、事务化VM_BIND、GPUVA SUBMIT/COPY及runtime。完整接口见 [UAPI v1](../docs/02-接口协议/03-gpgpu-accel-uapi-v1.md)、[设备ABI v2](../docs/02-接口协议/04-gpgpu-device-abi-v2.md)。不要同时加载阶段2的 `gpgpu.ko`，两者匹配同一个PCI ID。

学习与复审：[3C–3F总结](../docs/05-项目总结文档/09-阶段3C-3F任务总结报告.md)。对外完成fence独立于scheduler/device；新增真实EMFILE、CPU接管顺序、完成fd跨模块卸载和32位DMA mask测试。`force_dma32=1`是只读加载参数，实际经DMA API限制streaming/coherent寻址，不是32位用户compat开关。完整脚本可用`STAGE3_EVIDENCE`另存证据，避免覆盖历史记录。

## 目录

- [准备和构建](#宿主机准备和构建)
- [单设备 QUERY 回归](#宿主机启动专用-guest)
- [3B 三设备完整验收](#3b-三设备完整验收)
- [3C 调度同步验收](#3c-调度同步验收)
- [3E 正式GPUVA验收](#3e-正式gpuva验收)
- [3F 恢复与压力验收](#3f-恢复与压力验收)
- [4A-3 最小主动镜像](#4a-3-最小主动镜像)
- [4A-4 自动缺页COPY](#4a-4-自动缺页copy)
- [4A-5 并发撤销与诊断验收](#4a-5-并发撤销与诊断验收)
- [4A-6/7 managed与全阶段门禁](#4a-67-managed与全阶段门禁)
- [源码阅读顺序](#源码阅读顺序)
- [阶段边界](#阶段边界)

## 宿主机：准备和构建

```bash
# 把小补丁应用到 Linux 7.2 的 drivers/accel/Kconfig/Makefile，链接驱动源码，
# 复制 UAPI 头，并把配置 fragment 合并到 O=build 输出目录。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/准备阶段3A内核.sh

# 新增 DRM_ACCEL 和内核 helper 后必须重编内核及模块；旧 bzImage 不能加载新模块。
make -C /home/yzy/work/gpgpu/linux-7.2 \
  O=/home/yzy/work/gpgpu/linux-7.2/build -j4 bzImage modules

# 单独验证树外构建。生成的 .ko/.o/.cmd 放在本目录 build/。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build

# 用宿主机编译器检查 UAPI 结构布局；不需要先启动 QEMU。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/tests
/home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/tests/gpgpu-uapi-layout

# 从已编译模块与 Buildroot 工具链制作独立测试镜像；不改基础 rootfs.ext2。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段3A镜像.sh
```

内核集成补丁在 [`kernel-integration/`](kernel-integration/)，`drivers/accel/gpgpu` 是指向本目录的符号链接；在 Linux 源码目录里编译时会得到树内同名模块。隐藏的 DRM_SCHED、DRM_GPUVM、DRM_EXEC helper 在当前配置下是 `m`，部署脚本会一起打包，并在镜像里生成 `modules.dep`。配置脚本首次运行备份 `linux-7.2/build/.config.before-stage3a`，不会删除原始配置。需要 clangd 时运行 `make compile_commands`。

## 宿主机：启动专用 guest

```bash
# 新镜像与新 bzImage 必须配对；这里用独立镜像，避免锁住阶段2的 rootfs.ext2。
cd /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy
./build/qemu-system-x86_64 \
  -M q35,hpet=off -m 2G -smp 2 -nographic -monitor none -serial stdio -no-reboot \
  -kernel /home/yzy/work/gpgpu/linux-7.2/build/arch/x86/boot/bzImage \
  -append 'console=ttyS0 root=/dev/vda rw nokaslr' \
  -drive file=/home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/build/rootfs-stage3a.ext2,format=raw,if=none,id=rootfs \
  -device virtio-blk-pci,drive=rootfs -device gpgpu,addr=04.0
```

guest 以 `root` 登录后：

```sh
# 加载模块、查看 PCI 绑定和 accel 节点、做 QUERY/负向测试，卸载并重新探测。
sh /usr/bin/gpgpu-stage3a-guest

# 手工看模块和内核版本是否一致。
uname -r
cat /sys/bus/pci/devices/0000:00:04.0/uevent

# 手工看字符设备主次设备号和绑定状态。
ls -l /dev/accel/accel*
lspci -k -s 00:04.0
```

3A 历史验收输出 ABI 1.0、caps `0x3f`、VRAM 64 MiB、`accel_caps=0`。当前 3B 的 QUERY 应报告 `accel_caps=0x9`（BO/PRIME）、`page_size=4096`，但 `gpuva_bits=0`。当前 QEMU fork 不支持 `-no-hpet`，使用已验证的 `-M q35,hpet=off` 可避开已知 HPET Rust/BQL 关机崩溃并正常退出；这是环境规避，不是 GPGPU 功能修复。

## 3B 三设备完整验收

先按上文构建**树内模块**（部署脚本从内核输出目录取 `.ko`），再执行：

```bash
# 宿主机：制作新的独立3B镜像；每次刷新模块，逐文件比对镜像内内容。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段3B镜像.sh

# 宿主机：启动三块设备，自动登录、运行测试、卸载/重载并关机。
# 原始串口日志在 gpgpu-accel/build/stage3b-guest.log；超时/guest失败/QEMU崩溃均算失败。
python3 /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3B验收.py
```

设备0导出，设备1/2各自导入，确保确实存在**两个不同设备的 attachment/DMA 映射**。仅向导出设备自导入会命中 GEM 引用快路径，不能代替这个测试。

测试覆盖：两种 domain 清零、子范围 mmap、fork、handle/fd 关闭后保留 VMA、跨 file 授权拒绝、越界/私有/可执行映射拒绝、CPU 访问配对、128 MiB/file 配额、SCM_RIGHTS 传递、关闭原 handle、共享数据可见性、分配失败、attach/map 后导入失败及恢复。另实际解绑 exporter，验证导入端 FINI 返回 ENODEV、旧 VRAM VMA 触发预期 SIGBUS、释放后重新绑定。测试中的 root 故障注入参数只影响一次合格调用，之后自动回到 `-1`：

```sh
# guest：观察故障注入是否已经关闭；正常值均为 -1。
cat /sys/module/gpgpu_accel/parameters/fail_alloc_after
cat /sys/module/gpgpu_accel/parameters/fail_import_after

# guest：只读观察，不通过 devmem 改写驱动正在管理的寄存器。
lspci -nnk -s 00:04.0
ls -l /dev/accel/
dmesg | tail -n 60
```

当前 CPU_PREP 最多等5秒；SYSTEM 对本地与各 attachment 的 DMA mapping 做 cache 同步。它不是互斥锁，也不阻止另一个不合作进程直接写 mmap。GPU job/fence 的异步共享冲突由下面的3C独立验收，不把历史3B的CPU数据测试混称为GPU同步。

2026-10-29 最终实测：三设备完整通过、卸载/重载后再次通过、QEMU exit=0。原始日志保留在 `build/stage3b-guest.log`；设计与问题详见 [本轮实现记录](../docs/03-实现与复审/阶段3-DRM与GPUVM/01-阶段3B与3D-1实现记录.md)。

## 3C 调度同步验收

按前文重新构建树内模块后运行：

```bash
# host：构建专用镜像，包含最新驱动、标准DRM依赖和调度测试。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段3C镜像.sh
# host：研究线设备ABI1.1，使用保留显存的engine reset及终态中断协商。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3C验收.sh --gpuvm
# host：默认ABI1.0兼容回归；使用不同日志名保留两份证据。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3C验收.sh --log /tmp/stage3c-v1.log
```

guest脚本用标准RR并显式启用特权TEST_JOB；此入口默认关闭。当前只有研究线ABI1.1为普通用户开放正式GPUVA能力caps0xf，默认ABI1.0仍为0x9。

测试包含 SG/尾部/H2D/D2H/VRAM复制、丢IRQ轮询、RAW/WAR/WAW/多reader、binary/timeline/sync_file、依赖错误、超时/旧epoch取消/恢复、整job容量和双file公平性；之后回归3B的解绑、PRIME/VMA，再卸载重载重复3C。进度wait与错误检查分开，错误来自预先保留的sync_file叶fence快照，不能把旧timeline点当永久错误日志。

设计、实际内核崩溃/错误状态测试的排查，以及带注释的 lspci/sysfs/proc 命令见 [3C与3D-2实现记录](../docs/03-实现与复审/阶段3-DRM与GPUVM/02-阶段3C与3D-2实现记录.md)。

## 3E 正式GPUVA验收

先按前文构建树内模块，再运行：

```bash
# host：生成独立3E镜像，交叉编译VM行为测试和accel runtime smoke。
PHASE=3e bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段3A镜像.sh
# host：显式开启研究线ABI1.1，自动登录、验收、重载并关机。
python3 /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3B验收.py --phase 3e --gpuvm
```

正式GPUVA用例不启用TEST_JOB；覆盖失败batch与输出校验回滚、部分unmap、重映射、旧TLB权限降级、handle关闭、恶意kernel隔离、三算子、并发args、双进程与全部D2H收尾。末尾混合回归才显式开启3C特权入口，验证GPUVA file关闭后旧COPY仍可用，再关闭测试参数返回正式计算，避免重载掩盖全局ring状态问题。原始日志在 `build/stage3e-guest.log`，实际问题、锁序和引用关系见 [3E实现记录](../docs/03-实现与复审/阶段3-DRM与GPUVM/03-阶段3E实现记录.md)。fault后旧file为FAULT/LOST，关闭重开，不自动重放。

## 3F 恢复与压力验收

```bash
# host：完整构建、旧新QTest、普通/KASAN+lockdep guest、旧驱动回归、三轮性能和证据。
# 初次要编译独立调试内核；基础rootfs不改，诊断guest使用snapshot。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3F完整验收.sh

# host：已有普通镜像时，只复跑生命周期；内核/模块要与镜像配对。
python3 /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3B验收.py \
  --phase 3f --gpuvm --timeout 600
```

debugfs实际入口是 `/sys/kernel/debug/accel/0000:00:04.0/gpgpu/`，提供stats、contexts/vm_mappings、root专用control。trace分组 `gpgpu_accel`。普通与调试配置分开，性能不使用KASAN内核。RR参数通过镜像 `/etc/modprobe.d/gpgpu-scheduler.conf`在首次加载依赖前落实，避免3E先加载FIFO后3C改不动。

engine reset保留VRAM；full reset清VRAM并让旧file报告CONTENT_LOST；两者都不重放旧job。SIGKILL、hung job、真实页表预算、pending拔除、保留VMA/dma-buf及probe unwind均有独立用例。设计/实际失败/手工命令见 [3F记录](../docs/03-实现与复审/阶段3-DRM与GPUVM/04-阶段3F实现记录.md)，原始结果见 [证据索引](../docs/实验记录/阶段3F/README.md)。

## 4A-3 最小主动镜像

新增 `gpgpu_userptr.[ch]` 管理低地址匿名私有范围、MMU interval notifier、HMM快照和操作期短pin。主动USERPTR_COPY沿用已有调度器、COPY descriptor与完成fence，返回前撤销临时根并归还DMA mapping/pin。接口/限额见[UAPI](../docs/02-接口协议/03-gpgpu-accel-uapi-v1.md#30-userptr主动镜像接口)，真实问题及验证见[4A-3实现记录](../docs/03-实现与复审/阶段4-统一内存/02-阶段4A3最小镜像实现记录.md)。

```sh
# host：从现有阶段3配置建立独立HMM内核并编译；不改普通build/.config。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/准备阶段4A3内核.sh

# host：打包配套内核模块、测试和脚本到独立rootfs-stage4a3.ext2。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段4A3镜像.sh

# host：用snapshot启动单设备ABI1.1 guest，执行11项主动镜像及reset/unbind回归。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4A3验收.sh
```

上述ABI1.1脚本保持主动COPY语义。当前驱动另支持ABI1.2的DEMAND自动缺页路径，见下一节；手工设备恢复QTest继续独立运行，详见[设备协议](../docs/02-接口协议/05-gpgpu-abi-v1.2.md)。

## 4A-4 自动缺页COPY

新增 `gpgpu_fault.[ch]` 管理coherent FQ及IRQ/轮询唤醒；`gpgpu_userptr_repair()` 在后台对正确mm做HMM/remote GUP/DMA，再经独立mailbox换根并RESUME。新入口是原USERPTR_COPY的DEMAND flag，返回前归还全部短pin，不提供通用异步userptr kernel。详细设计、真实问题、21项测试和带注释命令见[4A-4实现记录](../docs/03-实现与复审/阶段4-统一内存/03-阶段4A4缺页闭环实现记录.md)。

```bash
# host：HMM内核尚未准备时，先执行上一节的准备脚本；已有时只编独立模块。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3 \
  BUILD_DIR=build/4a4-module W=1 -j4
# host：打包独立4A4镜像，不覆盖基础rootfs或4A3镜像。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段4A4镜像.sh
# host：snapshot启动单设备ABI1.2并验收真实缺页、丢IRQ轮询与主动/算子兼容。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4A4验收.sh
```

## 4A-5 并发撤销与诊断验收

合法invalidation现在精确暂停、清空临时PTE并取得失效ACK、归还旧页，后台验证新VMA后继续原COPY游标。注销/mm退出/权限失效走错误终态；DEMAND等待不持SRCU，unbind能够主动取消补页。旧主动COPY增加start gate，将可回收分配移到lease锁外。真实抓到的lockdep回收锁循环、SRCU收尾等待环及修复见[实现记录](../docs/03-实现与复审/阶段4-统一内存/04-阶段4A5并发撤销实现记录.md)。

```bash
# host：首次准备独立HMM+KASAN/lockdep内核，不覆盖正常内核或历史3F配置。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/准备阶段4A5调试内核.sh
# host：正常/诊断模块分别匹配各自KDIR，产物仅写驱动build目录。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3 BUILD_DIR=build/4a5-module W=1 -j4
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel \
  KDIR=/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a5-debug BUILD_DIR=build/4a5-debug-module W=1 -j4
# host：各自部署独立镜像，普通/诊断运行完全相同的20+21+11项及生命周期/算子门禁。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段4A5镜像.sh
DIAGNOSTIC=1 bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段4A5镜像.sh
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4A5验收.sh
DIAGNOSTIC=1 bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4A5验收.sh
```

## 源码阅读顺序

1. `../include/uapi/drm/gpgpu_accel.h`：看用户拿到的是 handle/fake mmap offset，而非 VRAM 或 DMA 物理地址。
2. `gpgpu_drv.c`：probe、QUERY、ioctl 表、file 的打开关闭。
3. `gpgpu_gem.c`：SYSTEM/VRAM 两套 object funcs、配额、mmap fault 与引用释放。
4. `gpgpu_prime.c`：导出、attach/map/unmap、导入共享 resv、各设备 cache 同步。
5. `tests/gpgpu-bo-test.c`：按测试断言反查上述路径，尤其关注错误回收和 VMA 延长生命周期。
6. `gpgpu_sched.c`：先看 test_submit 的发布事务，再看 run_job、complete、job_free；区分两种 fence 和三种序号。
7. `tests/gpgpu-sched-test.c`：看如何证明依赖、错误传播与恢复，而不是只测 ioctl 返回0。
8. `gpgpu_vm.c`：区分planned/active快照，跟踪drm_gpuvm拆分、SG填PTE、换根与ACK后回收。
9. `gpgpu_sched.c`的三个正式ioctl，以及`tests/gpgpu-vm-test.c`：验证事务回滚和设备权限隔离。
10. `../gpgpu-runtime/gpgpu_runtime.c`：GPUVA分配、SYSTEM staging、独立args和CPU收尾。
11. `gpgpu_debugfs.c`、`gpgpu_trace.h`、`tests/gpgpu-lifecycle-test.c`：统计、观测、故障注入和最后引用回收。
12. `gpgpu_userptr.c`、`gpgpu_fault.c`、`tests/gpgpu-userptr-race-test.c`：从注册generation、HMM快照、暂停撤销到worker继续，按20项确定性竞争反查锁和引用。

完整阅读问题清单和面试复盘见 [阶段3总结](../docs/05-项目总结文档/07-阶段3任务总结报告.md)。

## 阶段边界

- `../include/uapi/drm/gpgpu_accel.h` 是native ioctl正本；当前含正式VM_BIND/SUBMIT/COPY与默认关闭的特权TEST_JOB。
- VRAM PRIME export 明确拒绝；SYSTEM 使用标准 PRIME handle/fd 接口和共享 reservation。
- GPUVM/SCHED能力在研究线ABI1.1/1.2开启；旧ABI1.0拒绝正式GPUVA ioctl，不能静默当成VRAM offset解释。
- 普通bind采用不可变快照，计算保守同步全部映射；DEMAND的独占临时根允许暂停时补叶/撤销并推进代次。4A-5已有自身HMM+KASAN/lockdep竞争验收；4A-6/7现已增加单范围managed异步kernel及L2 COW实验；4B-0已通过默认关闭的单页真迁移门禁，完整迁移仍待后续。

## 4A-6/7 managed与全阶段门禁

复用原SUBMIT与独立sync_file，新增heap短租期、跨线程可归还的单名额semaphore、注销/关闭/MM退出/解绑收尾。fault可选择1/4/16页窗口，L2 COW先共享普通BO表、修改前独占化；完整原理、失败复盘、中文注释阅读路线及216样本见[实现记录](../docs/03-实现与复审/阶段4-统一内存/05-阶段4A6-4A7实现记录.md)。

```bash
# host：先增量构建再部署新镜像，不覆盖已验收的4A5或基础rootfs。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段4A6镜像.sh
# host：managed算子、17项生命周期、普通内核性能及完整4A5/4A4/4A3。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4A6验收.sh
# host：全阶段门禁还包括诊断内核、115项QTest、旧accel和legacy cdev。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4A7回归.sh
```

只在设备ABI1.2/replay与驱动HMM/coherent门禁就绪时声明USERPTR_COMPUTE bit6。每任务一个注册范围、每设备一个managed租期，满时EBUSY；不是任意64位SVA或VRAM迁移。COW默认关闭，不能把减少表分配直接说成端到端稳定提速。

## 4B-0 单页真实迁移可行性

默认关闭。仅在显式 `experimental-maintenance=on` 的ABI1.2设备、DEVICE_PRIVATE内核和 `private_spike=1` 模块参数共同满足时开放64B特权实验入口。PRIVATE PFN仅存身份，数据真正存于共用drm_mm的4KiB VRAM槽；CPU普通访问经migrate_to_ram和独立维护D2H回迁，不保留有效RAM shadow。

本地申请2MiB元数据区间被资源分配器扩为128MiB，struct page估算约2MiB；数据配额仍只有一页。普通与独立KASAN/lockdep各14项单页测试、3项内核HMM selftest及完整旧4A通过，设备121项QTest通过。完整锁/引用、失败复盘、实际成本及运行命令见[4B-0可行性报告](../docs/03-实现与复审/阶段4-统一内存/06-阶段4B0真实迁移可行性报告.md)。

```bash
# host：独立普通/诊断内核、镜像、121项设备回归与旧内核兼容构建。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段4B0全门禁.sh
```

本轮设备最新数据由维护RMW验证，不能当作SIMT kernel已支持PRIVATE GPU PTE；managed runtime依旧是4A SYSTEM镜像。4B-1至4B-6、批量/超售/LRU/完整故障压力未完成。

## 4B-1/2：独立多页真实迁移

默认关闭，`private_migrate=1 migration_pages=2048`启用8MiB保留池，与`private_spike`互斥。112B批量ioctl一次最多64页，逐页报告状态/错误/代次；普通BO和private池共用drm_mm，CPU缺页使用专属应急页真实回迁。XOR/INSPECT/幂等迁入均核对实际PTE，防mremap后旧VA缓存误用；共享COW页不允许诊断设备写。详细中文注释见gpgpu_migrate.c/h及gpgpu-migrate-test.c。

```bash
# host：独立模块/镜像、普通与KASAN+lockdep，复用已验收的真实4B0内核。
bash gpgpu-accel/scripts/运行阶段4B12全门禁.sh
```

普通/诊断各26项新测试、旧14项单页、3项HMM和完整4A回归，设备121题；布局/ABI副本、46项host自测及旧内核兼容构建。真实编译错误、mremap失败及修复见[4B-1/2记录](../docs/03-实现与复审/阶段4-统一内存/07-阶段4B1-4B2实现记录.md)和[证据索引](../docs/实验记录/阶段4B1-4B2/README.md)。LRU/超售/正式runtime预取和SIMT PRIVATE GPU PTE仍待后续，不由显式迁移能力推导。

## 4B-3/4：采样策略和生命周期压力

显式`private_migrate=1 migration_lru=1`开启，设备还需`experimental-access=on`；默认关闭。新136B策略接口查询/设置90%/75%水位、有限扫描、1/4/16预取、防抖与特权注入。旧112B请求以ALLOW_SYSTEM选择软策略，严格请求仍ENOSPC。CPU回迁继续用预留目标；持久复制失败隔离旧pgmap到最后VMA消失，CPU明确SIGBUS。

```bash
# host：标准小池压力、实际KASAN/lockdep、旧26/14/HMM/4A与129题设备回归。
bash gpgpu-accel/scripts/运行阶段4B34全门禁.sh
```

普通/诊断各18项与三次模块重载通过。真实全局RESET遗漏、隔离minor变化和小窗口槽复用结果污染见[4B-3/4实现记录](../docs/03-实现与复审/阶段4-统一内存/08-阶段4B3-4B4实现记录.md)；原始配置/hash/日志见[证据目录](../docs/实验记录/阶段4B3-4B4/README.md)。正式runtime/PRIVATE GPU PTE/完整性能矩阵仍待后续，不以迁移字节下降冒称物理GPU性能提升。


## 4B-5/6：PRIVATE GPU页表与应用闭环

此前各节中“PRIVATE GPU PTE/runtime待后续”是相应历史阶段的范围。本轮`private_migrate=1 migration_lru=1`提供PRIVATE_COMPUTE bit10，MANAGED可加PRIVATE bit3允许真实fault单页迁入。HMM识别自有PRIVATE PFN，驱动转换VRAM offset；不GUP该页、不DMA-map其元数据PFN。SYSTEM与PRIVATE在同一租期下分别持pin/map和普通页引用，撤根ACK后归还。

```bash
# host：运行新算子/生命周期、普通/诊断、129题QTest与旧accel/cdev。
# 新RUN_DIR放本次日志/独立镜像；禁止覆盖已冻结证据目录。
mkdir -p /tmp/gpgpu-4b56-run
RUN_DIR=/tmp/gpgpu-4b56-run bash gpgpu-accel/scripts/运行阶段4B56全门禁.sh \
  > /tmp/gpgpu-4b56-run/all.log 2>&1
```

详细中文实现注释覆盖PRIVATE引用/锁序/地址域、fault迁移的mm身份、runtime窗口/部分成功、CPU reference与失败收尾。正式数据/负结果、实际失败、手动lspci/sysfs/debugfs验证见[4B-5/6记录](../docs/03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。


## 4A–4B整阶段复审

本次将PRIVATE_COMPUTE声明收紧到策略、replay和userptr支持条件同时满足；SYSTEM与PRIVATE所有权合同不变。`private_resident_fastpath=1`默认让HMM已确认的热PRIVATE页跳过幂等迁移准备；0仅供root受控A/B，不跳过权限、序号或ACK。

新增`gpgpu_accel_memory`独立trace事件，观察fault、装页、停止、撤销、unmap、释放、恢复与迁移，默认关闭，不打印PFN/DMA地址。`gpgpu-private-review-test`执行4项真实guest竞争/边界测试、采集并验证事件链，普通模式另有三轮×两档热页对照；诊断模式明确不计时。

当前`运行阶段4B56全门禁.sh`已包含本轮测试，并拒绝复用旧RUN_DIR。单独部署默认使用`rootfs-stage4b56-current{,-debug}.ext2`，保留历史验收镜像；正式完整门禁为每轮分配独立镜像/模块目录。脚本默认phase为4review，仍执行完整旧4B56及4A门禁。协议、完成范围、失败与手动调试见[复审记录](../docs/03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)。

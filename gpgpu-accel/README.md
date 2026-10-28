# 阶段 3A/3B/3C：DRM/accel、GEM/PRIME 与调度同步

这里是独立于 Linux 源码树的驱动正本。3A 提供 PCI probe、accel 节点和 QUERY；3B 增加 SYSTEM/VRAM GEM、CPU 访问和 SYSTEM PRIME；3C 增加 scheduler/entity、独立 hardware fence、resv/syncobj/sync_file、MSI-X/poll 和特权 NOP/COPY 验收。正式 GPUVA 用户提交仍待3E；完整接口见 [UAPI v1](../docs/gpgpu-accel-uapi-v1.md)、[设备 ABI v2](../docs/gpgpu-device-abi-v2.md)。不要同时加载阶段2的 `gpgpu.ko`，两者匹配同一个 PCI ID。

## 目录

- [准备和构建](#宿主机准备和构建)
- [单设备 QUERY 回归](#宿主机启动专用-guest)
- [3B 三设备完整验收](#3b-三设备完整验收)
- [3C 调度同步验收](#3c-调度同步验收)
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

2026-10-29 最终实测：三设备完整通过、卸载/重载后再次通过、QEMU exit=0。原始日志保留在 `build/stage3b-guest.log`；设计与问题详见 [本轮实现记录](../docs/阶段3B与3D-1实现记录.md)。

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

guest 脚本先 `modprobe gpu-sched sched_policy=0` 使用标准 RR，再 `modprobe gpgpu_accel enable_test_submit=1`。验收入口同时要求 CAP_SYS_ADMIN，默认关闭；普通用户 QUERY 仍是 caps0x9，不声称正式 SUBMIT/COPY 已开放。

测试包含 SG/尾部/H2D/D2H/VRAM复制、丢IRQ轮询、RAW/WAR/WAW/多reader、binary/timeline/sync_file、依赖错误、超时/旧epoch取消/恢复、整job容量和双file公平性；之后回归3B的解绑、PRIME/VMA，再卸载重载重复3C。进度wait与错误检查分开，错误来自预先保留的sync_file叶fence快照，不能把旧timeline点当永久错误日志。

设计、实际内核崩溃/错误状态测试的排查，以及带注释的 lspci/sysfs/proc 命令见 [3C与3D-2实现记录](../docs/阶段3C与3D-2实现记录.md)。

## 源码阅读顺序

1. `../include/uapi/drm/gpgpu_accel.h`：看用户拿到的是 handle/fake mmap offset，而非 VRAM 或 DMA 物理地址。
2. `gpgpu_drv.c`：probe、QUERY、ioctl 表、file 的打开关闭。
3. `gpgpu_gem.c`：SYSTEM/VRAM 两套 object funcs、配额、mmap fault 与引用释放。
4. `gpgpu_prime.c`：导出、attach/map/unmap、导入共享 resv、各设备 cache 同步。
5. `tests/gpgpu-bo-test.c`：按测试断言反查上述路径，尤其关注错误回收和 VMA 延长生命周期。
6. `gpgpu_sched.c`：先看 test_submit 的发布事务，再看 run_job、complete、job_free；区分两种 fence 和三种序号。
7. `tests/gpgpu-sched-test.c`：看如何证明依赖、错误传播与恢复，而不是只测 ioctl 返回0。

## 阶段边界

- `../include/uapi/drm/gpgpu_accel.h` 是 native ioctl 正本；当前注册 QUERY、BO、CPU_PREP/FINI、CONTEXT_STATUS 与特权 TEST_JOB。
- VRAM PRIME export 明确拒绝；SYSTEM 使用标准 PRIME handle/fd 接口和共享 reservation。
- 正式 VM_BIND/SUBMIT/GPUVA COPY 仍未注册，GPUVM/SCHED 用户能力位仍为零；CONTEXT_STATUS 当前只提供在线状态/恢复epoch。
- 设备 3D 已完成两级页表、多context/TLB/reset，但受信 QTest 与 DRM 用户入口是两个边界，不能用前者绕过后者的权限检查。

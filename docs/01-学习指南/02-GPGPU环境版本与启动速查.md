# GPGPU 环境版本与启动速查

**查 PCIe 设备或跑旧驱动用阶段 2 启动脚本，查 DRM/accel 用阶段 3A 专用根盘，跑 Qwen 用阶段 6 聊天脚本。** 启动 guest 时配好 QEMU、Linux 内核镜像和根盘。编译 `.ko` 的 `KDIR` 指向该 guest 所用的内核构建目录。

## 1. 版本和构建目录

| 组件 | 本地版本 | 产物怎么选 |
| --- | --- | --- |
| QEMU | camp 源码树，二进制显示 **10.2.50** | `build/` 是 `-O0` 调试构建，供手动实验和阶段验收使用。阶段 6 聊天默认用 `build-inference/` 的 `-O2` 推理构建。两套都编出了 x86_64 和 riscv64，下面的 Buildroot guest 用 x86_64，课程 QTest 用 riscv64。 |
| Linux | **7.2.0** | 同一份 `linux-7.2/` 源码有六个构建目录。每个目录里的 `arch/x86/boot/bzImage` 是传给 QEMU 的内核镜像。 |
| Buildroot | **2025.02** | `buildroot-2025.02/output/images/rootfs.ext2` 是基础根盘，`output/host/bin/` 提供 guest 程序的交叉编译工具。阶段根盘是在已有根盘上装入对应的驱动和程序得到的。 |

阶段根盘里的模块要与所选 Linux 内核配套。表中阶段 3、4、5 的根盘路径以 `gpgpu-accel/build/` 为起点，阶段 6 的根盘在 `gpgpu-chat/build/6-chat/`。

| `linux-7.2/` 下的目录 | 用途 | 根盘示例 |
| --- | --- | --- |
| `build` | 阶段 0、1 手动查 PCI，阶段 2 旧 KMD，阶段 3 普通验收，后期也用于无 HMM 兼容编译 | 基础 `rootfs.ext2`（阶段 2），`rootfs-stage3a.ext2` 或 `rootfs-stage3f.ext2`（阶段 3） |
| `build-gpgpu-debug` | 阶段 3F 的 KASAN、lockdep 内核，用于查内存和锁问题 | `rootfs-stage3f-debug.ext2` |
| `build-gpgpu-4a3` | 阶段 4A-3 到 4A-7 普通内核，开启 HMM，支持用户页映射和缺页处理 | `rootfs-stage4a3.ext2`、`rootfs-stage4a6.ext2` |
| `build-gpgpu-4a5-debug` | 阶段 4A-5 和 4A-6 的 HMM 调试内核，开启 KASAN、lockdep | `rootfs-stage4a5-debug.ext2`、`rootfs-stage4a6-debug.ext2` |
| `build-gpgpu-4b0` | 阶段 4B 到阶段 6 的普通内核，开启 HMM 和 `DEVICE_PRIVATE`，支持设备私有页迁移 | `rootfs-stage4b0.ext2`、`5p/rootfs.ext2`、阶段 6 的 `rootfs.ext2` |
| `build-gpgpu-4b0-debug` | 阶段 4B 到阶段 6 的诊断内核，另外开启 KASAN、lockdep | `rootfs-stage4b0-debug.ext2`、`5p/rootfs-debug.ext2`、阶段 6 的 `rootfs-debug.ext2` |

## 2. 手动启动和加载驱动

QEMU 的 `-device gpgpu,addr=04.0` 创建 PCI 设备。guest 里的 `insmod` 或 `modprobe` 加载 Linux 驱动，驱动匹配设备后才会出现对应的 `/dev` 节点。手动实验结束后，在 guest 执行 `poweroff` 关机。

### 阶段 0、1、2 的基础环境

```bash
# WSL 宿主机。使用 QEMU build/、Linux build/ 和 Buildroot 基础根盘。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
bash scripts/启动QEMU-GPGPU.sh
```

```sh
# 看到 buildroot login: 后用 root 登录，以下在 guest 里执行。
# 查看 QEMU 创建的 PCI 设备。只检查枚举和 BAR 时执行这一条就够了。
lspci -nnvv -s 00:04.0

# 跑阶段 2 时，再加载根盘内的旧驱动并检查设备节点。
insmod /gpgpu.ko
ls -l /dev/gpgpu0
```

如果 guest 缺少 `/gpgpu.ko`，先关机，在宿主机运行 `bash scripts/部署阶段2A测试模块.sh`，再启动。部署脚本会编译模块，并向根盘写入模块和测试程序。 [阶段 2 部署说明](../../scripts/README.md)

### 阶段 3A 的 DRM/accel 环境

```bash
# WSL 宿主机。沿用普通内核，换成带 accel 模块和依赖的阶段 3A 根盘。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
WS=$(dirname "$PWD")
QEMU="$WS/qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64"
KERNEL="$WS/linux-7.2/build/arch/x86/boot/bzImage"
ROOTFS="$PWD/gpgpu-accel/build/rootfs-stage3a.ext2"

# -snapshot 让本次磁盘修改进入临时层。hpet=off 避开已记录的关机问题。
# virtio-blk 把根盘交给 guest 作为 /dev/vda，gpgpu 在 PCI 00:04.0 实例化。
TMPDIR=/tmp/ "$QEMU" -M q35,hpet=off -m 2G -smp 2 -nographic \
  -monitor none -serial stdio -nic none -snapshot -kernel "$KERNEL" \
  -append 'console=ttyS0 root=/dev/vda rw nokaslr' \
  -drive "file=$ROOTFS,format=raw,if=none,id=rootfs" \
  -device virtio-blk-pci,drive=rootfs -device gpgpu,addr=04.0
```

```sh
# 在 guest 里执行，由 modprobe 按根盘中的模块依赖表加载驱动和依赖。
modprobe gpgpu_accel
ls -l /dev/accel/accel*
```

缺少阶段 3A 根盘时，按说明构建模块并运行 `bash gpgpu-accel/scripts/部署阶段3A镜像.sh`。两个驱动都匹配 `1234:1337`，同一个 PCI 设备一次只绑定一个驱动。 [阶段 3A 构建与部署](../../gpgpu-accel/README.md#宿主机准备和构建)

## 3. 启动各阶段验收或聊天

下列命令在软件栈根目录的 **WSL 宿主机**执行，使用已部署的阶段根盘。验收入口会带上所需的 QEMU 功能开关，在 guest 内加载模块、跑测试并关机。给每次运行准备独立日志目录。

```bash
# 供下表命令使用，在 /tmp 创建本次验收的日志目录。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
LOG=$(mktemp -d /tmp/gpgpu-boot.XXXXXX)
```

| 要启动的环境 | 宿主机命令 |
| --- | --- |
| 阶段 3F 普通 | `python3 gpgpu-accel/scripts/运行阶段3B验收.py --phase 3f --gpuvm --timeout 600 --log "$LOG/3f.log"` |
| 阶段 3F 诊断 | `python3 gpgpu-accel/scripts/运行阶段3B验收.py --phase 3f --gpuvm --kernel ../linux-7.2/build-gpgpu-debug/arch/x86/boot/bzImage --image gpgpu-accel/build/rootfs-stage3f-debug.ext2 --timeout 900 --log "$LOG/3f-debug.log"` |
| 阶段 4A-3 普通 | `bash gpgpu-accel/scripts/运行阶段4A3验收.sh --log "$LOG/4a3.log"` |
| 阶段 4A-5 诊断 | `DIAGNOSTIC=1 bash gpgpu-accel/scripts/运行阶段4A5验收.sh --log "$LOG/4a5-debug.log"` |
| 阶段 4B-0 普通或诊断 | `bash gpgpu-accel/scripts/运行阶段4B0验收.sh --log "$LOG/4b0.log"`。诊断版在 `bash` 前加 `DIAGNOSTIC=1`，日志名也换成 `4b0-debug.log`。 |
| 阶段 5 前置，验证 8 GiB 显存 | `python3 gpgpu-accel/scripts/运行阶段5P验收.py --size 8G --log "$LOG/5p.log"`。诊断版追加 `--diagnostic`，日志名换成 `5p-debug.log`。 |

更多阶段验收和对应的镜像部署入口见 [accel README](../../gpgpu-accel/README.md)、[阶段 5 文档索引](../03-实现与复审/阶段5-算子与模型/README.md)。

```bash
# 阶段 6 默认连续聊天。使用 -O2 QEMU、4B0 普通内核和阶段 6 普通根盘。
bash gpgpu-chat/scripts/启动聊天演示.sh

# 需要查 QEMU 设备模型时，切到 -O0 构建，guest 仍用普通内核。
bash gpgpu-chat/scripts/启动聊天演示.sh --qemu-build debug

# 需要查 guest 内核问题时，选择 KASAN/lockdep 内核和诊断根盘。
bash gpgpu-chat/scripts/启动聊天演示.sh --diagnostic
```

阶段 6 由宿主机脚本拉起 QEMU。guest 启动后自动执行 `/etc/init.d/S99gpgpu-chat`，把只读模型盘 `/dev/vdb` 挂到 `/model`，用 `modprobe` 加载依赖，再执行 `insmod /gpgpu_accel.ko`。聊天终端会显示串口日志 `guest.log` 的路径。 [聊天资产与启动说明](../../gpgpu-chat/README.md) · [guest 加载驱动脚本](../../gpgpu-chat/scripts/guest-start.sh)

## 4. 确认内核、设备和驱动

```sh
# 以下在手动启动的 guest 里执行。
uname -r                                  # 实际启动的内核及其版本后缀
lspci -nnk -s 00:04.0                      # 看 Kernel driver in use
readlink /sys/bus/pci/devices/0000:00:04.0/driver  # 看 PCI 设备绑定到哪个驱动
dmesg | grep -i gpgpu | tail -20           # 看 probe 和模块加载报错
grep -i gpgpu /proc/interrupts             # 看分配到的 MSI-X 中断和计数
```

- **能看到 `1234:1337`、没有 `Kernel driver in use`**，说明 PCI 设备已枚举，继续查 guest 的驱动加载日志。
- **报 `Invalid module format` 或 `Unknown symbol`**，先用 `dmesg` 看版本或缺失的符号，再检查 `bzImage`、根盘里的模块及依赖是否配套。普通 `build` 和 `4a3` 都可能显示 `7.2.0`，配对时以实际构建目录为准。
- **报 `Failed to get "write" lock`**，检查是否已有 guest 在使用同一块根盘。正常关闭原 guest 后再用该镜像，也可以使用独立副本。

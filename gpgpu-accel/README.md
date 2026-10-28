# 阶段 3A：DRM/accel 驱动

这里是独立于 Linux 源码树的驱动正本。3A 只实现 PCI probe、`/dev/accel/accel*`、每次 open 的逻辑 context ID、QUERY 和 remove/reprobe。GEM、GPUVM、作业提交还没有实现；完整接口布局见 [UAPI v1](../docs/gpgpu-accel-uapi-v1.md)，未来设备协议见 [设备 ABI v2](../docs/gpgpu-device-abi-v2.md)。不要同时加载阶段 2 的 `gpgpu.ko`，两者匹配同一个 PCI ID。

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

当前 guest 已实测 QUERY 输出 ABI 1.0、caps `0x3f`、VRAM 64 MiB、`accel_caps=0`；卸载/重新加载通过。当前 QEMU fork 不支持 `-no-hpet`，使用已验证的 `-M q35,hpet=off` 可避开已知 HPET Rust/BQL 关机崩溃并正常退出；这是环境规避，不是 GPGPU 功能修复。

## 阶段边界

- `include/uapi/drm/gpgpu_accel.h` 是 native Linux ioctl 结构正本，`QUERY` 以外编号冻结但**未注册**。
- `include/hw/gpgpu_abi_v2.h` 是设备未来协议正本；当前 QEMU 仍为 v1，不能对其写 v2 寄存器。
- 后续 3B–3E 才能逐项设置 QUERY 的 `accel_caps`、GPUVA 位宽和真实限额。

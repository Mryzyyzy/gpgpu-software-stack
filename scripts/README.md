# 阶段 2 脚本说明

阶段3的完整双内核/故障/性能验收位于 [运行阶段3F完整验收.sh](../gpgpu-accel/scripts/运行阶段3F完整验收.sh)，说明见 [3F记录](../docs/03-实现与复审/阶段3-DRM与GPUVM/04-阶段3F实现记录.md)。本目录旧脚本仍保留cdev基线。

本目录有两类脚本：**host 脚本在 WSL/Ubuntu 宿主机运行**，**guest 脚本在 QEMU 启动后的 Buildroot shell 运行**。不要把它们混用。

## 推荐顺序

```bash
# 1. 在宿主机编译 KMD、测试和 runtime，并写入 rootfs。
#    QEMU 必须处于关闭状态，因为脚本会用 debugfs 修改 ext2 镜像。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh

# 2. 在宿主机启动 QEMU，并自动挂载 00:04.0 的 GPGPU PCIe 设备。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/启动QEMU-GPGPU.sh
```

进入 guest 后，任选一条：

```sh
# 完整验收：加载模块，执行 UAPI、DMA、COMPUTE、并发、UMD、debugfs、tracepoint 和重载测试。
sh /gpgpu-stage2-accept.sh

# 独立性能基线：只加载驱动并记录 BAR2 mmap 与 DMA 的当前吞吐。
sh /gpgpu-bar2-baseline.sh
```

两条 guest 脚本最后都会执行 `poweroff -f` 关闭虚拟机。这是正常行为；若只想手工单步调试，请不要运行它们，改为自行 `insmod /gpgpu.ko` 后运行 `/gpgpu-info`、`/gpgpu-2b-test` 等程序。

## 脚本清单

| 文件 | 运行位置 | 做什么 | 常见前提 |
| --- | --- | --- | --- |
| `部署阶段2A测试模块.sh` | host | 编译 KMD、guest 测试、runtime，并写入 rootfs | QEMU 已关闭；`linux-7.2/build` 已成功构建；Buildroot 工具链存在 |
| `启动QEMU-GPGPU.sh` | host | 启动 x86_64 QEMU，挂载 virtio rootfs 和 `00:04.0` GPGPU | QEMU 已编译进自定义 `gpgpu` 设备；rootfs 未被其他 QEMU 占用 |
| `guest阶段2完整验收.sh` | guest | 完整自动回归，部署后位于 `/gpgpu-stage2-accept.sh` | 已由部署脚本写入 rootfs |
| `guest阶段2BAR2基线.sh` | guest | BAR2 与 DMA 基线，部署后位于 `/gpgpu-bar2-baseline.sh` | 已由部署脚本写入 rootfs |

## 可选环境变量

```bash
# 使用另一份 Linux 输出目录，例如调试配置的内核。
KERNEL_BUILD=/home/yzy/work/gpgpu/linux-7.2/build-debug \
  bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh

# 使用另一份 rootfs 或调整 QEMU 内存、vCPU 数量。
ROOTFS=/home/yzy/work/gpgpu/rootfs-debug.ext2 \
QEMU_MEMORY=4G QEMU_SMP=4 \
  bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/启动QEMU-GPGPU.sh
```

`-device gpgpu,addr=04.0` 只是在 QEMU 中创建 PCIe 设备；真正加载 Linux 驱动发生在 guest 的 `insmod /gpgpu.ko`。


## 4A–4B当前完整入口

当前DRM/accel迁移验收脚本在`../gpgpu-accel/scripts/`，本目录保留旧阶段2部署用途。使用新的RUN_DIR运行`运行阶段4B56全门禁.sh`，包含本轮4review（原4B56加4项真实复审、热页A/B与内存trace）。不要在已冻结目录重跑部署/证据保存。实际命令及失败排查见[4A–4B复审记录](../docs/03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)。

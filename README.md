# gpgpu-software-stack

这是 GPGPU 项目的软件栈仓库，与同级的 GPU-guide 配套使用。

仓库内容：

- gpgpu-kmd/：Linux 树外 PCIe KMD，负责 UAPI、BO、DMA、command ring、MSI-X 和错误恢复。
- gpgpu-runtime/：最小用户态 runtime 和 smoke 测试。
- scripts/：Buildroot rootfs 部署、guest 回归和 BAR2 基准脚本。
- docs/：QEMU 设备与 KMD 共用的 ABI/UAPI 文档。
- 项目总结文档/：阶段总结、调试手册、环境记录和面试复盘。

QEMU 设备源码、Linux 内核、Buildroot 和阶段实现计划位于同级的 GPU-guide 仓库或工作区目录。

## 快速构建

```bash
# 在工作区根目录执行，编译树外 KMD。
make -C /home/yzy/work/gpgpu/linux-7.2 \
  M=/home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd modules

# 使用 Buildroot 交叉工具链构建用户态 runtime。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-runtime \
  CC=/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc

# 将模块和 guest 测试程序部署到 rootfs。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh
```

详细实现计划和 QEMU 启动方法见同级的 GPU-guide 仓库。

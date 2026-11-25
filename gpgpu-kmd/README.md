# GPGPU KMD（树外模块）

这是教学 GPGPU 的 Linux 内核模块源码。它有意放在 Linux 源码树外，以便由
`gpgpu-software-stack` Git 仓库独立跟踪；编译时仍使用 `linux-7.2` 提供的 Kbuild、配置和头文件。

读源码可以从[阶段 2 KMD 架构与函数调用详解](../docs/01-学习指南/01-阶段2-KMD与UMD/13-阶段2-KMD架构与函数调用详解.md)开始，沿 BO、DMA、计算提交和中断的调用树走一遍。

## 编译

```bash
# 进入本目录；KDIR 要指向已配置好的 Linux 输出目录。
# 模块的所有生成物会进入本目录的 build/，而不是与 .c/.h 源码混在一起。
make KDIR=/home/yzy/work/gpgpu/linux-7.2/build
```

构建产物为 `build/gpgpu.ko`。`build/` 中的 `*.o`、`*.cmd`、`gpgpu.mod.c`、
`Module.symvers` 等均为 Kbuild 自动生成文件，已由 `.gitignore` 忽略，不需要阅读或提交。

```bash
# 生成 clangd 的编译数据库；完成后 KMD 内的“转到定义”和“查找引用”才能正确工作。
make KDIR=/home/yzy/work/gpgpu/linux-7.2/build compile_commands

# 只删除 build/ 中的 Kbuild 产物；不会删除任何 .c、.h 或 UAPI 文件。
make KDIR=/home/yzy/work/gpgpu/linux-7.2/build clean

# guest 测试程序也集中在 build/tests/。
make -C tests \
  CC=/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc
```

`gpgpu-kmd/*.c` 的 clangd 索引使用 Kbuild 生成的编译数据库。`tests/*.c` 是
用户态程序，`.clangd` 为它们使用默认的用户态头文件路径，并加上
`-I../include/uapi`，这样从测试里也能跳到 `linux/gpgpu.h` 的定义。

## Guest 验收

```bash
# 从工作区根目录执行，编译并把模块放入 Buildroot rootfs 的 /gpgpu.ko。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh

# 启动 QEMU 后，在 Buildroot guest 内加载模块。
insmod /gpgpu.ko

# 确认 PCI 驱动绑定、设备节点和 DMA MSI-X 自检中断。
lspci -k -s 00:04.0
ls -l /dev/gpgpu0
cat /proc/interrupts | grep gpgpu

# 验证阶段 2B/2C：BO、非页对齐 DMA、COMPUTE、WAIT/poll/REAP 与输入校验。
/gpgpu-2b-test

# 验证 UAPI 协商、双进程 BO 隔离、并发 DMA、SIGKILL 与 close 收尾。
/gpgpu-info
/gpgpu-stress-test

# 用 debugfs 前后计数验证一个 DMA job 只敲一次 doorbell，并产生一次终态 IRQ。
/gpgpu-terminal-test

# 验证阶段 2D：最小 UMD、vector add、ReLU、8x8 GEMM、timeout/reset 和恢复提交。
/gpgpu-smoke
```

## 阶段 2B/2C 接口

公开 UAPI 位于 `include/uapi/linux/gpgpu.h`，字段和语义说明见
[`../docs/02-接口协议/02-gpgpu-uapi-v0.md`](../docs/02-接口协议/02-gpgpu-uapi-v0.md)。当前已实现：

- `GPGPU_IOCTL_GET_INFO`：协商 UAPI/设备 ABI、caps、VRAM、ring 容量和 args 大小；
- `GPGPU_IOCTL_BO_CREATE`：以 4 KiB 粒度分配每文件私有 BO，返回 handle 和 mmap offset token；
- `GPGPU_IOCTL_BO_DESTROY`：移除当前文件的 handle/token；
- `GPGPU_IOCTL_MEMCPY`：异步 H2D/D2H，用户页只在 job 生命周期内短期 pin；
- `GPGPU_IOCTL_SUBMIT`：以 kernel/args BO handle 和相对 offset 提交 COMPUTE；
  kernel offset 必须 4 字节对齐，args 只能是对齐的 64B ABI 参数块；
  指针类型参数通过 `address_arg_mask + bindings[]` 的 BO handle/相对 offset 传入，
  KMD 在提交时写入内部 VRAM offset，UMD 不会得到该地址；
- `GPGPU_IOCTL_WAIT`：只查询指定 job 的完成状态，不销毁 job；
- `GPGPU_IOCTL_REAP`：按当前 file 的完成 FIFO 取 job ID、status 和 terminal seqno，
  并在此时释放 job；完成但未 REAP 时 `poll()` 会返回 `POLLIN`。

低 64 KiB VRAM 固定保留，不会被 BO allocator 使用。`../gpgpu-runtime/` 已提供
线程安全的最小 UMD API 和三算子 smoke。

## 可观察性与基线

读取只读观察节点前，需要挂载 debugfs 并加载模块。两步顺序可以互换。

```sh
# debugfs 只用于查看 ring、job、BO、统计和最近错误，不参与正常工作。
mkdir -p /sys/kernel/debug
mount -t debugfs none /sys/kernel/debug
insmod /gpgpu.ko
cat /sys/kernel/debug/gpgpu0/stats
```

`events/gpgpu/` 提供 submit、complete、DMA-map、reset 四类 tracepoint。`/gpgpu-bar2-bench`
记录 IO-backed BAR2 mmap 与分块 DMA 基线；当前 64 MiB 设备上 mmap 约 21-22 MiB/s、DMA 约
1.0-1.1 GiB/s（受宿主负载影响），因此大块数据应走 DMA。

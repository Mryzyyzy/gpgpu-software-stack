# GPGPU Runtime（阶段 2D）

这是教学 GPGPU 的最小用户态运行时。它只包装 `/dev/gpgpu0` 的稳定 UAPI，不向应用暴露
command ring、BAR4 doorbell、DMA 地址或 VRAM 原始 offset。

## API

- `gpgpuOpen/Close`：打开设备、协商 UAPI 并管理 runtime mutex；
- `gpgpuGetInfo`：获取打开时协商得到的 ABI、capability、VRAM 和 ring 信息；
- `gpgpuMalloc/Free`：管理当前 file 私有 BO handle；
- `gpgpuMemcpyH2D/D2H`：返回可等待的异步 job；
- `gpgpuLaunchKernel`：提交 RV32 kernel、64B args BO 和地址参数绑定；
- `gpgpuWait/DeviceSynchronize`：等待并按 KMD 的 FIFO 语义 REAP job；
- `gpgpuReset`：请求受控设备级 reset。

`gpgpu_arg_binding` 使用 `buffer + offset`，而不是 VRAM 地址。KMD 会在提交的最后阶段将
绑定写为内部 VRAM offset，并保持 BO 引用直到 job 完成；这让应用和 UMD 不需要也无法伪造
另一个进程的设备地址。

同一 `gpgpu_device` 可供多个提交线程使用；但 `gpgpuClose()` 是所有持有该 device 或其 buffer
的线程都结束后的最终操作，不能与其他 runtime API 并发调用。

KMD 的 `REAP` 按完成 FIFO 工作，但 `gpgpuWait()` 可以等待任意一个已提交 job。若等待较晚 job
时先回收到了较早 job，runtime 会缓存其最终状态，之后仍可等待该较早 job；应用不需要人为按
提交顺序调用 wait。

## 构建与验收

```sh
# 使用 Buildroot guest 交叉工具链构建 UMD 与 smoke。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-runtime \
  CC=/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc

# 部署模块、2B/2C 回归和 2D smoke 到 rootfs。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh
```

在 guest 内：

```sh
# 加载树外模块，创建 /dev/gpgpu0。
insmod /gpgpu.ko

# 验证 UMD 的 vector add、ReLU、8x8 GEMM、timeout/reset 和 reset 后恢复提交。
/gpgpu-smoke
```

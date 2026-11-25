# 阶段 2 KMD 中断与 MSI-X 详解

[`gpgpu_irq.c`](../../../gpgpu-kmd/gpgpu_irq.c) 只做三件事：

1. probe 时注册三路 MSI-X；
2. 硬中断顶半部读状态、ACK、记录原因；
3. 线程化下半部刷新 ring、收割 job、必要时安排复位。

这篇文档回答四个问题：

- 中断什么时候注册、什么时候触发？
- 顶半部和线程化下半部各做什么？
- 它和提交、WAIT/poll、ring 等待、reset、remove 怎么接？
- 哪些地方最容易理解错？

job 生命周期的整体流程见 [13 第 7 节](13-阶段2-KMD架构与函数调用详解.md#7-irqwaitpoll-和-reap)，DMA 建表见 [31](31-阶段2-KMD-DMA建表与Ring描述符匹配详解.md)。

- [1. 先看整体](#1-先看整体)
- [2. 三路 MSI-X 向量](#2-三路-msi-x-向量)
- [3. 初始化：probe 时注册](#3-初始化probe-时注册)
  - [3.1 probe 顺序](#31-probe-顺序)
  - [3.2 申请三路 MSI-X](#32-申请三路-msi-x)
  - [3.3 request_threaded_irq](#33-request_threaded_irq)
  - [3.4 失败回滚](#34-失败回滚)
- [4. 设备什么时候发中断](#4-设备什么时候发中断)
  - [4.1 QEMU 侧 raise 和 notify](#41-qemu-侧-raise-和-notify)
  - [4.2 一次 DMA job 可能多次 IRQ](#42-一次-dma-job-可能多次-irq)
  - [4.3 IRQ_ENABLE 和 IRQ_STATUS](#43-irq_enable-和-irq_status)
- [5. 顶半部](#5-顶半部)
- [6. 线程化下半部](#6-线程化下半部)
  - [6.1 取走本轮原因](#61-取走本轮原因)
  - [6.2 刷新 ring](#62-刷新-ring)
  - [6.3 收割 job](#63-收割-job)
  - [6.4 错误与复位](#64-错误与复位)
- [7. 和其他路径的关系](#7-和其他路径的关系)
  - [7.1 提交路径](#71-提交路径)
  - [7.2 WAIT 和 poll](#72-wait-和-poll)
  - [7.3 ring 等待](#73-ring-等待)
  - [7.4 reset](#74-reset)
- [8. 注销与 remove 顺序](#8-注销与-remove-顺序)
- [9. 完整时序图](#9-完整时序图)
- [10. 常见问题](#10-常见问题)
- [11. 一页速查](#11-一页速查)
- [12. 相关文档与源码](#12-相关文档与源码)

## 1. 先看整体

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    wrappingWidth: 320
    nodeSpacing: 30
    rankSpacing: 40
---
flowchart TB
    subgraph Probe["probe"]
        P["gpgpu_probe()"] --> I["gpgpu_irq_init()"]
        I --> V["pci_alloc_irq_vectors()<br/>申请 3 路 MSI-X"]
        I --> R["request_threaded_irq() × 3"]
    end
    subgraph Device["设备侧"]
        HW["QEMU GPGPU"] -->|MSI-X| TOP["gpgpu_irq_top()<br/>硬中断"]
    end
    TOP -->|IRQ_WAKE_THREAD| THR["gpgpu_irq_thread()<br/>线程化下半部"]
    THR --> Q["gpgpu_queue_handle_irq()<br/>刷新 HEAD / completed_seqno"]
    THR --> J["gpgpu_job_complete()<br/>收割已完成 job"]
    THR -->|ERROR| S["gpgpu_schedule_reset()"]
    S --> W["schedule_work()"]
    W --> F["gpgpu_finish_reset()"]
```

一句话：

> 顶半部只负责“确认设备有事件”；线程化下半部才做“刷新 ring、释放资源、唤醒等待者、安排复位”。

## 2. 三路 MSI-X 向量

设备 ABI 定义了三路 MSI-X，见 [gpgpu_hw.h:104](../../../gpgpu-kmd/gpgpu_hw.h#L104)：

| 向量 | 名字 | 触发事件 | 驱动统计 |
| ---: | --- | --- | --- |
| 0 | `gpgpu-kernel` | COMPUTE 正常完成 | `GPGPU_IRQ_KERNEL_DONE` |
| 1 | `gpgpu-dma` | DMA 描述符或 FENCE 完成 | `GPGPU_IRQ_DMA_DONE` |
| 2 | `gpgpu-error` | descriptor、DMA、kernel 错误 | `GPGPU_IRQ_ERROR` |

对应 IRQ 状态位在 [gpgpu_hw.h:61](../../../gpgpu-kmd/gpgpu_hw.h#L61)：

```c
#define GPGPU_IRQ_KERNEL_DONE  BIT(0)
#define GPGPU_IRQ_DMA_DONE     BIT(1)
#define GPGPU_IRQ_ERROR        BIT(2)
```

注意：**三路向量共用同一个顶半部和同一个线程化下半部**。处理函数不看 `irq` 参数，而是统一读 `IRQ_STATUS` 判断原因。

## 3. 初始化：probe 时注册

### 3.1 probe 顺序

`gpgpu_irq_init()` 在 [gpgpu_drv.c:588](../../../gpgpu-kmd/gpgpu_drv.c#L588) 被调用，位置很关键：

```text
gpgpu_bo_init()
gpgpu_irq_init()          ← 先注册中断
gpgpu_queue_init()        ← 再分配 ring、打开 IRQ_ENABLE
state = ONLINE
gpgpu_queue_probe_selftest()
misc_register()
```

为什么 IRQ 要早于 `gpgpu_queue_init()`：

- `gpgpu_queue_init()` 会写 `GPGPU_REG_IRQ_ENABLE = GPGPU_IRQ_ALL`；
- 后面的 `gpgpu_queue_probe_selftest()` 要提交 NOP/FENCE/DMA 并等待完成；
- handler 必须先注册好，设备中断来了才有人接。

probe 代码里的注释也是这个意思：

```c
/* IRQ 必须先注册：ring 自检提交后需要真实 MSI-X 或轮询路径来得到完成。 */
ret = gpgpu_queue_init(gdev);
```

`gpgpu_queue_probe_selftest()` 会提交 NOP、FENCE 和 VRAM DMA，然后用 `gpgpu_queue_wait_seqno()` 等完成。IRQ 是低延迟唤醒；即使中断丢了，20 ms 轮询仍会主动读 `completed_seqno` 兜底。

### 3.2 申请三路 MSI-X

[gpgpu_irq.c:86](../../../gpgpu-kmd/gpgpu_irq.c#L86)：

```c
ret = pci_alloc_irq_vectors(gdev->pdev, GPGPU_MSIX_VECTORS,
                            GPGPU_MSIX_VECTORS, PCI_IRQ_MSIX);
```

参数含义：

| 参数 | 值 | 含义 |
| --- | ---: | --- |
| `min_vecs` | 3 | 至少 3 条 |
| `max_vecs` | 3 | 最多 3 条 |
| `flags` | `PCI_IRQ_MSIX` | 只要 MSI-X |

`min = max = 3` 表示：

- 驱动不接受少于 3 条向量；
- 也不回退到 MSI 或 INTx；
- 如果设备只给 1 条或 2 条，probe 失败。

成功后 `pci_irq_vector(pdev, i)` 把向量索引换成 Linux IRQ 号。

### 3.3 request_threaded_irq

[gpgpu_irq.c:97](../../../gpgpu-kmd/gpgpu_irq.c#L97)：

```c
ret = request_threaded_irq(pci_irq_vector(gdev->pdev, i),
                           gpgpu_irq_top, gpgpu_irq_thread,
                           IRQF_ONESHOT, irq_names[i], gdev);
```

这里注册的是 **“顶半部 + 线程化下半部”**：

```text
硬件中断
  → gpgpu_irq_top()      硬中断上下文，不能睡眠
  → gpgpu_irq_thread()   内核 IRQ 线程，可以睡眠
```

`IRQF_ONESHOT` 的作用：

> 在对应的线程化处理函数结束前，屏蔽这条中断线，防止同一个向量重入。

为什么需要它：

- 线程化下半部会拿 mutex；
- `gpgpu_job_complete()` 会 `dma_unmap_sgtable()`、`unpin_user_pages()`，可能睡眠；
- 如果不屏蔽，同一向量可能在处理过程中再次进入。

### 3.4 失败回滚

```c
err_free_irqs:
        while (--i >= 0)
                free_irq(pci_irq_vector(gdev->pdev, i), gdev);
        pci_free_irq_vectors(gdev->pdev);
```

按注册的逆序释放已经成功的向量，再释放 MSI-X 向量表。

## 4. 设备什么时候发中断

### 4.1 QEMU 侧 raise 和 notify

QEMU 设备先把原因锁存到 `irq_status`，再决定是否发 MSI-X。见 [gpgpu.c:72](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L72)：

```c
void gpgpu_raise_irq(GPGPUState *s, uint32_t irq_bits)
{
        s->irq_status |= irq_bits;
        gpgpu_notify_irqs(s, irq_bits);
}
```

`gpgpu_notify_irqs()` 在 [gpgpu.c:49](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L49)：

```c
if ((pending & s->irq_enable & GPGPU_IRQ_KERNEL_DONE) != 0)
        msix_notify(pdev, GPGPU_MSIX_VEC_KERNEL);

if ((pending & s->irq_enable & GPGPU_IRQ_DMA_DONE) != 0)
        msix_notify(pdev, GPGPU_MSIX_VEC_DMA);

if ((pending & s->irq_enable & GPGPU_IRQ_ERROR) != 0)
        msix_notify(pdev, GPGPU_MSIX_VEC_ERROR);
```

三个条件：

1. MSI-X 已经被驱动启用；
2. 对应原因位在 `irq_status` 里；
3. 对应位在 `irq_enable` 里被打开。

即使 MSI-X 没发出去，`irq_status` 仍然保留，软件可以通过轮询 `IRQ_STATUS` 恢复。

### 4.2 一次 DMA job 可能多次 IRQ

一笔 DMA job 可能包含：

```text
DMA 描述符 1
DMA 描述符 2
FENCE
```

QEMU 的 `gpgpu_queue_execute_dma()` 在每条 DMA 描述符完成后都可能发 `DMA_DONE`，见 [gpgpu.c:226](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L226)：

```c
if (!(desc->flags & GPGPU_V2_DESC_QUIET)) {
        gpgpu_raise_irq(s, GPGPU_IRQ_DMA_DONE);
}
```

FENCE 完成时还会再发一次，见 [gpgpu.c:580](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L580)：

```c
s->queue.completed_seqno = le64_to_cpu(desc.seqno_le);
if (desc.opcode == GPGPU_CMD_FENCE) {
        /* 终态 IRQ 必须晚于 completed_seqno，驱动只信完成寄存器。 */
        gpgpu_raise_irq(s, GPGPU_IRQ_DMA_DONE);
}
```

所以：

> **IRQ 次数不等于 job 数。** 驱动不按中断次数计数，而是看 `terminal_seqno <= completed_seqno`。

中间 DMA 描述符完成时，`completed_seqno` 还没到 FENCE 的 seqno，job 不会被误判完成。

### 4.3 IRQ_ENABLE 和 IRQ_STATUS

`gpgpu_queue_program_locked()` 在 [gpgpu_queue.c:57](../../../gpgpu-kmd/gpgpu_queue.c#L57) 里打开中断：

```c
gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, GPGPU_IRQ_ALL);
```

复位时先关闭：

```c
gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
```

remove 时也会先关闭，再 `gpgpu_irq_fini()`。

`IRQ_STATUS` 是写 1 清除。顶半部写 `IRQ_ACK` 清掉本次处理的位。

## 5. 顶半部

[gpgpu_irq.c:14](../../../gpgpu-kmd/gpgpu_irq.c#L14)：

```c
static irqreturn_t gpgpu_irq_top(int irq, void *data)
{
        struct gpgpu_device *gdev = data;
        u32 status;

        if (READ_ONCE(gdev->state) != GPGPU_STATE_ONLINE)
                return IRQ_NONE;

        status = gpgpu_readl(gdev, GPGPU_REG_IRQ_STATUS) & GPGPU_IRQ_ALL;
        if (!status)
                return IRQ_NONE;

        gpgpu_writel(gdev, GPGPU_REG_IRQ_ACK, status);
        atomic64_inc(&gdev->interrupts);
        atomic_or(status, &gdev->pending_irq_bits);
        return IRQ_WAKE_THREAD;
}
```

逐步看：

| 步骤 | 代码 | 作用 |
| --- | --- | --- |
| 1 | `state != ONLINE` | reset/remove 时不碰 BAR |
| 2 | 读 `IRQ_STATUS` | 得到本次中断原因 |
| 3 | `status == 0` | 不是本设备的事件，返回 `IRQ_NONE` |
| 4 | 写 `IRQ_ACK` | 写 1 清除，避免反复进入 |
| 5 | `atomic_or()` | 合并多个原因，不丢位 |
| 6 | `IRQ_WAKE_THREAD` | 唤醒线程化下半部 |

顶半部不做：

- 不拿 mutex；
- 不释放 DMA 映射；
- 不 `unpin` 用户页；
- 不睡眠。

## 6. 线程化下半部

[gpgpu_irq.c:41](../../../gpgpu-kmd/gpgpu_irq.c#L41)：

```c
static irqreturn_t gpgpu_irq_thread(int irq, void *data)
{
        struct gpgpu_device *gdev = data;
        u32 reasons = atomic_xchg(&gdev->pending_irq_bits, 0);

        gpgpu_queue_handle_irq(gdev);
        gpgpu_job_complete(gdev);

        if (reasons & GPGPU_IRQ_ERROR) {
                s32 status = (gpgpu_readl(gdev, GPGPU_REG_QUEUE_ERROR) &
                              GPGPU_QUEUE_ERR_TIMEOUT) ? -ETIMEDOUT : -EIO;

                dev_err(...);
                atomic64_inc(&gdev->error_count);
                atomic_set(&gdev->last_error, status);
                gpgpu_schedule_reset(gdev, status);
        }

        return IRQ_HANDLED;
}
```

### 6.1 取走本轮原因

```c
u32 reasons = atomic_xchg(&gdev->pending_irq_bits, 0);
```

`atomic_xchg()` 原子地“读取并清零”：

- 本轮处理 `reasons`；
- 新到达的中断会在 `pending_irq_bits` 里重新置位；
- 不会把新中断的原因覆盖掉。

### 6.2 刷新 ring

```c
gpgpu_queue_handle_irq(gdev);
```

[gpgpu_queue.c:171](../../../gpgpu-kmd/gpgpu_queue.c#L171)：

```c
mutex_lock(&ring->lock);
gpgpu_queue_refresh_locked(gdev);
mutex_unlock(&ring->lock);

complete_all(&ring->irq_completion);
wake_up_all(&ring->space_wq);
```

`gpgpu_queue_refresh_locked()`：

1. 读 `QUEUE_HEAD`，更新 `head_shadow`；
2. 读 `QUEUE_COMPLETED_HI/LO`，按“高-低-高”更新 `completed_seqno`。

然后：

- `complete_all(&ring->irq_completion)` 唤醒等 ring 空间或等 seqno 的提交者；
- `wake_up_all(&ring->space_wq)` 目前没有实际等待者，是遗留字段。

### 6.3 收割 job

```c
gpgpu_job_complete(gdev);
```

[gpgpu_dma.c:325](../../../gpgpu-kmd/gpgpu_dma.c#L325)：

```c
completed = gdev->ring.completed_seqno;

list_for_each_entry_safe(job, tmp, &gdev->pending_jobs, pending_node) {
        if (job->terminal_seqno <= completed)
                list_move_tail(&job->pending_node, &done);
}
```

对每个完成的 job：

```text
gpgpu_job_release_resources(job)   // unmap → free SG → unpin → put BO
job->status = 0
job->completed_node 挂到 gfile->completed_jobs
wake_up_all(&job->gfile->job_wq)
```

这一步会调用：

- `dma_unmap_sgtable()`
- `sg_free_table()`
- `unpin_user_pages[_dirty_lock]()`
- `gpgpu_bo_put()`

这些操作可能睡眠，所以必须在 IRQ 线程里做，不能放在顶半部。

### 6.4 错误与复位

```c
if (reasons & GPGPU_IRQ_ERROR) {
        s32 status = (gpgpu_readl(gdev, GPGPU_REG_QUEUE_ERROR) &
                      GPGPU_QUEUE_ERR_TIMEOUT) ? -ETIMEDOUT : -EIO;
        ...
        gpgpu_schedule_reset(gdev, status);
}
```

错误码：

- `QUEUE_ERR_TIMEOUT`：kernel 执行超时，返回 `-ETIMEDOUT`；
- 其他错误：返回 `-EIO`。

注意：这里 **不直接复位**，而是 `gpgpu_schedule_reset()`。

原因：

- 完整复位要拿 `submit_lock`；
- 要关闭 `IRQ_ENABLE`；
- 要 abort 所有在途 job；
- 要重新写 MMIO、重配 ring；
- 这些操作可能睡眠，放到 workqueue 更安全。

`gpgpu_schedule_reset()` 在 [gpgpu_drv.c:149](../../../gpgpu-kmd/gpgpu_drv.c#L149)：

```c
if (gpgpu_begin_reset(gdev, status) > 0)
        schedule_work(&gdev->reset_work);
```

- `begin_reset` 返回 1：当前调用者成为 owner，调度 work；
- 返回 0：已有复位在进行，不再重复调度；
- 返回负：设备 DEAD/REMOVING，不能复位。

## 7. 和其他路径的关系

### 7.1 提交路径

```text
用户 ioctl MEMCPY/SUBMIT
  → gpgpu_dma_submit() / gpgpu_compute_submit()
  → gpgpu_queue_submit_dma_job() / gpgpu_queue_submit_compute_job()
  → 写 descriptor
  → 挂 pending_jobs
  → dma_wmb()
  → 写 BAR4 doorbell
```

设备消费 descriptor 后发 MSI-X：

```text
MSI-X
  → gpgpu_irq_top()
  → gpgpu_irq_thread()
      → gpgpu_job_complete()
          → job 从 pending_jobs 移到 completed_jobs
          → wake_up_all(&gfile->job_wq)
```

### 7.2 WAIT 和 poll

`gpgpu_job_wait()` 在 [gpgpu_dma.c:413](../../../gpgpu-kmd/gpgpu_dma.c#L413)：

```c
wait_event_interruptible_timeout(gfile->job_wq,
        !list_empty_careful(&gfile->completed_jobs), timeout);
```

`gpgpu_poll()` 在 [gpgpu_drv.c:447](../../../gpgpu-kmd/gpgpu_drv.c#L447)：

```c
poll_wait(file, &gfile->job_wq, wait);
...
if (!list_empty(&gfile->completed_jobs))
        mask |= EPOLLIN | EPOLLRDNORM;
```

关系：

```text
IRQ 线程：job 完成 → completed_jobs → wake job_wq
WAIT/poll：被唤醒 → 查 completed_jobs → 读 status / REAP
```

### 7.3 ring 等待

`gpgpu_queue_wait_seqno()` 和 `gpgpu_queue_lock_space()` 等的是：

```c
ring->irq_completion
```

IRQ 线程里的 `complete_all(&ring->irq_completion)` 会唤醒它们。

如果中断丢了，这两个函数还有 20 ms 轮询兜底，会主动读 `completed_seqno`。

### 7.4 reset

```text
gpgpu_irq_thread()
  → gpgpu_schedule_reset()
      → gpgpu_begin_reset()
          → ONLINE：state = RESETTING，schedule_work(reset_work)
          → RESETTING：什么也不做
          → DEAD/REMOVING：返回 -ENODEV
      → gpgpu_reset_workfn()
          → gpgpu_finish_reset()
              → IRQ_ENABLE = 0
              → gpgpu_abort_all_jobs()
              → gpgpu_queue_reset()
              → state = ONLINE / DEAD
```

[gpgpu_drv.c:106](../../../gpgpu-kmd/gpgpu_drv.c#L106)：

```c
gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
gpgpu_abort_all_jobs(gdev, status);
ret = gpgpu_queue_reset(gdev);
```

`gpgpu_queue_reset()` 会重新执行 `gpgpu_queue_program_locked()`，其中会重新写：

```c
gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, GPGPU_IRQ_ALL);
gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_ENABLE);
```

所以复位成功后中断重新打开。

## 8. 注销与 remove 顺序

[gpgpu_irq.c:115](../../../gpgpu-kmd/gpgpu_irq.c#L115)：

```c
for (i = 0; i < gdev->irq_vectors; i++)
        free_irq(pci_irq_vector(gdev->pdev, i), gdev);

if (gdev->irq_vectors)
        pci_free_irq_vectors(gdev->pdev);

gdev->irq_vectors = 0;
```

`free_irq()` 会等待对应 handler 和线程化下半部结束。返回后不会再有回调进来。

remove 顺序在 [gpgpu_drv.c:644](../../../gpgpu-kmd/gpgpu_drv.c#L644)：

```text
state = REMOVING              ← 顶半部开始返回 IRQ_NONE
misc_deregister()
debugfs_fini()
cancel_work_sync(&reset_work) ← 等 reset worker 结束
gpgpu_abort_all_jobs(-EIO)    ← 在途 job 标错误，唤醒等待者
IRQ_ENABLE = 0                ← 设备停止发中断
gpgpu_irq_fini()              ← free_irq，等待 handler 结束
gpgpu_queue_fini()            ← STOP/RESET，释放 coherent ring
pci_clear_master()
state = DEAD
gpgpu_device_put()
```

关键顺序：

1. 先把状态改成 `REMOVING`，让顶半部不再碰 BAR；
2. 先关 `IRQ_ENABLE`，再 `free_irq`；
3. `free_irq` 返回后，才能释放 ring；
4. `cancel_work_sync` 保证 reset worker 不会在资源释放后继续访问 `gdev`。

## 9. 完整时序图

```text
用户态
  │ ioctl MEMCPY / SUBMIT
  ▼
gpgpu_dma_submit()
  │ 写 descriptor + pending_jobs + dma_wmb + BAR4 doorbell
  ▼
QEMU GPGPU
  │ 消费 descriptor
  │ DMA/COMPUTE 完成 → gpgpu_raise_irq()
  │ 错误 → gpgpu_queue_fail() → gpgpu_raise_irq(ERROR)
  ▼
MSI-X
  ▼
gpgpu_irq_top()                硬中断
  │ 读 IRQ_STATUS
  │ 写 IRQ_ACK
  │ atomic_or(pending_irq_bits)
  │ return IRQ_WAKE_THREAD
  ▼
gpgpu_irq_thread()             线程化下半部
  │ atomic_xchg(pending_irq_bits)
  ├─ gpgpu_queue_handle_irq()
  │    ├─ 读 HEAD / completed_seqno
  │    ├─ complete_all(irq_completion)
  │    └─ wake_up_all(space_wq)
  ├─ gpgpu_job_complete()
  │    ├─ terminal_seqno <= completed 的 job 出队
  │    ├─ release_resources()
  │    ├─ 挂入 completed_jobs
  │    └─ wake_up_all(job_wq)
  └─ if ERROR
       └─ gpgpu_schedule_reset()
            └─ schedule_work(reset_work)
                 └─ gpgpu_finish_reset()
                      ├─ IRQ_ENABLE = 0
                      ├─ gpgpu_abort_all_jobs()
                      ├─ gpgpu_queue_reset()
                      └─ state = ONLINE / DEAD
```

## 10. 常见问题

**Q1：中断次数等于 job 数吗？**

不等于。一笔 DMA job 可能因为多条 DMA 描述符和 FENCE 收到多次 `DMA_DONE`。驱动只信 `terminal_seqno <= completed_seqno`。

**Q2：IRQ 到了，为什么还要读 `completed_seqno`？**

IRQ 只是提醒。设备可能先发 IRQ 后更新完成序号，或者多个中断合并。`completed_seqno` 才是完成事实。

**Q3：为什么顶半部不直接 `gpgpu_job_complete()`？**

因为 `gpgpu_job_complete()` 会 `dma_unmap_sgtable()`、`unpin_user_pages()`、拿 mutex，可能睡眠。硬中断上下文不能睡眠。

**Q4：为什么错误 IRQ 不直接 reset？**

复位要拿 `submit_lock`、关闭中断、abort 所有 job、重配 ring，可能睡眠。`gpgpu_schedule_reset()` 只是 `schedule_work()`，真正复位在 workqueue 里做。

**Q5：`IRQF_ONESHOT` 有什么用？**

线程化处理函数结束前屏蔽这条中断线，防止同一向量重入。因为下半部会睡眠，不能让同一中断反复打断它。

**Q6：`free_irq()` 会等待吗？**

会。`free_irq()` 等待对应 handler 和线程化下半部结束；返回后不会再有回调。所以 remove 里先关 `IRQ_ENABLE`，再 `gpgpu_irq_fini()`，最后才 `gpgpu_queue_fini()`。

**Q7：`space_wq` 是干什么的？**

`ring->space_wq` 目前在 `gpgpu_queue_init()` 初始化、在 `gpgpu_queue_handle_irq()` 唤醒，但没有等待者。实际等 ring 空间和等 seqno 用的是 `ring->irq_completion`。这是遗留字段，不影响功能。

**Q8：中断丢了会怎样？**

- ring 空间等待和 seqno 等待有 20 ms 轮询兜底；
- 用户 job 进入 `completed_jobs` 依赖 IRQ 线程；
- 如果 MSI-X 丢失，WAIT 最终会超时，需要走 RESET 让在途 job 进入错误终态。

## 11. 一页速查

```text
probe
  └─ gpgpu_irq_init()
       ├─ pci_alloc_irq_vectors(min=3, max=3, PCI_IRQ_MSIX)
       └─ request_threaded_irq(top, thread, IRQF_ONESHOT) × 3

设备完成/出错
  └─ gpgpu_raise_irq()
       └─ gpgpu_notify_irqs()
            └─ msix_notify()

CPU
  └─ gpgpu_irq_top()
       ├─ state == ONLINE ?
       ├─ 读 IRQ_STATUS
       ├─ 写 IRQ_ACK
       ├─ atomic_or(pending_irq_bits)
       └─ IRQ_WAKE_THREAD
            └─ gpgpu_irq_thread()
                 ├─ atomic_xchg(pending_irq_bits)
                 ├─ gpgpu_queue_handle_irq()
                 │    ├─ HEAD / completed_seqno
                 │    └─ complete_all(irq_completion)
                 ├─ gpgpu_job_complete()
                 │    ├─ terminal_seqno <= completed
                 │    ├─ release_resources()
                 │    └─ wake_up_all(job_wq)
                 └─ ERROR
                      └─ gpgpu_schedule_reset()
                           └─ schedule_work(reset_work)
                                └─ gpgpu_finish_reset()

remove
  ├─ state = REMOVING
  ├─ cancel_work_sync(reset_work)
  ├─ gpgpu_abort_all_jobs()
  ├─ IRQ_ENABLE = 0
  ├─ gpgpu_irq_fini()
  └─ gpgpu_queue_fini()
```

一句话面试版：

> 三路 MSI-X 在 probe 时注册；顶半部只读 `IRQ_STATUS`、写 `IRQ_ACK`、用 `atomic_or` 记录原因并唤醒线程。线程化下半部先刷新 `HEAD` 和 `completed_seqno`，再用 `terminal_seqno <= completed` 收割 job、释放 DMA 资源并唤醒 WAIT/poll；遇到 ERROR 位只调度 workqueue，由 `gpgpu_finish_reset()` 关闭中断、abort 在途 job、重建 ring 后再打开中断。

## 12. 相关文档与源码

- [13 阶段 2 KMD 架构与函数调用详解](13-阶段2-KMD架构与函数调用详解.md#7-irqwaitpoll-和-reap)：job 从注册到 REAP 的整体流程。
- [30 阶段 2 KMD 内存与 DMA 地址详解](30-阶段2-KMD内存与DMA地址详解.md)：ring、BAR0/BAR2/BAR4 和地址路径。
- [31 阶段 2 KMD DMA 建表与 Ring 描述符匹配详解](31-阶段2-KMD-DMA建表与Ring描述符匹配详解.md)：descriptor、FENCE 和 seqno。
- [16 GPGPU Trace 与 ftrace 调试入门](16-GPGPU-Trace与ftrace调试入门.md)：抓提交、IRQ 和完成事件。

源码：

- [gpgpu_irq.c:14](../../../gpgpu-kmd/gpgpu_irq.c#L14)：顶半部
- [gpgpu_irq.c:41](../../../gpgpu-kmd/gpgpu_irq.c#L41)：线程化下半部
- [gpgpu_irq.c:77](../../../gpgpu-kmd/gpgpu_irq.c#L77)：IRQ 初始化
- [gpgpu_irq.c:115](../../../gpgpu-kmd/gpgpu_irq.c#L115)：IRQ 注销
- [gpgpu_queue.c:171](../../../gpgpu-kmd/gpgpu_queue.c#L171)：刷新 ring 进度
- [gpgpu_dma.c:325](../../../gpgpu-kmd/gpgpu_dma.c#L325)：收割已完成 job
- [gpgpu_drv.c:106](../../../gpgpu-kmd/gpgpu_drv.c#L106)：完整复位
- [gpgpu_drv.c:149](../../../gpgpu-kmd/gpgpu_drv.c#L149)：调度复位
- [gpgpu_drv.c:588](../../../gpgpu-kmd/gpgpu_drv.c#L588)：probe 中注册 IRQ
- [gpgpu_drv.c:644](../../../gpgpu-kmd/gpgpu_drv.c#L644)：remove 顺序
- [QEMU IRQ 通知](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L49) · [QEMU 队列错误](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L94) · [QEMU FENCE 中断](../../../../qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c#L580)

# 树外模块：make -C <linux> M=$PWD modules 会构建 gpgpu.ko。
# 不依赖 CONFIG_GPGPU，因此无需修改 Linux 源码或 .config。
ccflags-y += -I$(src)
obj-m += gpgpu.o
gpgpu-y := gpgpu_drv.o gpgpu_queue.o gpgpu_irq.o gpgpu_bo.o gpgpu_dma.o \
	gpgpu_debugfs.o gpgpu_trace.o

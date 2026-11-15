STACK := ../..
QEMU := ../../../qemu-camp-2026-exper-Mryzyyzy
CC ?= cc
# UAPI 测试使用已安装的 DRM 头；设备布局测试额外读取当前 QEMU v1 头。
CPPFLAGS += -I$(STACK)/include/uapi -I$(STACK)/include/hw -I$(QEMU)/hw/gpgpu
CFLAGS += -std=c11 -O2 -Wall -Wextra -D_GNU_SOURCE
.PHONY: all check clean
all: gpgpu-private-review-test gpgpu-private-compute-test gpgpu-policy-test
all: gpgpu-migrate-test gpgpu-private-test gpgpu-managed-lifecycle-test gpgpu-userptr-race-test gpgpu-userptr-fault-test gpgpu-userptr-test gpgpu-uapi-layout gpgpu-device-abi-v2-layout gpgpu-query gpgpu-bo-test gpgpu-sched-test gpgpu-vm-test gpgpu-lifecycle-test
gpgpu-uapi-layout: gpgpu-uapi-layout.c $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-device-abi-v2-layout: gpgpu-device-abi-v2-layout.c $(STACK)/include/hw/gpgpu_abi_v3.h $(STACK)/include/hw/gpgpu_abi_v2.h $(QEMU)/hw/gpgpu/gpgpu_abi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-query: gpgpu-query.c $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-bo-test: gpgpu-bo-test.c $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-sched-test: gpgpu-sched-test.c $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-vm-test: gpgpu-vm-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-lifecycle-test: gpgpu-lifecycle-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
check: all
	cmp $(STACK)/include/hw/gpgpu_abi_v6.h $(QEMU)/hw/gpgpu/gpgpu_abi_v6.h
	./gpgpu-uapi-layout
	./gpgpu-device-abi-v2-layout
	cmp $(STACK)/include/hw/gpgpu_abi_v4.h $(QEMU)/hw/gpgpu/gpgpu_abi_v4.h
	cmp $(STACK)/include/hw/gpgpu_abi_v5.h $(QEMU)/hw/gpgpu/gpgpu_abi_v5.h
	cmp $(STACK)/include/hw/gpgpu_abi_v3.h $(QEMU)/hw/gpgpu/gpgpu_abi_v3.h
	cmp $(STACK)/include/hw/gpgpu_abi_v2.h $(QEMU)/hw/gpgpu/gpgpu_abi_v2.h
	python3 -B test_guest_runner.py
	python3 -B test_perf_report.py
	python3 -B test_4a6_perf.py
	python3 -B test_kernel_setup.py
	python3 -B test_4b56_perf.py
	python3 -B test_4ab_review.py
clean:
	rm -f gpgpu-private-review-test
	rm -f gpgpu-private-compute-test
	rm -f gpgpu-policy-test
	rm -f gpgpu-migrate-test
	rm -f gpgpu-private-test
	rm -f gpgpu-managed-lifecycle-test
	rm -f gpgpu-userptr-race-test
	rm -f gpgpu-userptr-fault-test gpgpu-userptr-test gpgpu-uapi-layout gpgpu-device-abi-v2-layout gpgpu-query gpgpu-bo-test gpgpu-sched-test gpgpu-vm-test gpgpu-lifecycle-test

gpgpu-userptr-test: gpgpu-userptr-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ $<

# 4A-4 实机验收单独运行，不能在没有 accel/debugfs/sysfs 的 host check 中冒报通过。
gpgpu-userptr-fault-test: gpgpu-userptr-fault-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ $<

# 真实MM/进程/解绑竞争只能在guest运行；host check只编译，不能假报功能通过。
gpgpu-userptr-race-test: gpgpu-userptr-race-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -pthread -o $@ $<

# managed异步生命周期需真实guest；host check只编译，不能当作运行通过。
gpgpu-managed-lifecycle-test: gpgpu-managed-lifecycle-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -o $@ $<

# PRIVATE真实迁移仅在独立启用spike的guest执行，host check只编译。
gpgpu-private-test: gpgpu-private-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -o $@ $<

# 批量迁移需真实DEVICE_PRIVATE guest；线程竞争要链接pthread，主机只编译。
gpgpu-migrate-test: gpgpu-migrate-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -pthread -o $@ $<

# 真实位图/压力/回调竞争需guest，host只编译；不能把编译当功能验收。
gpgpu-policy-test: gpgpu-policy-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -pthread -o $@ $<

# 新PRIVATE页表/CPU MM竞争只能在guest跑；主机仅检查编译及日志门禁。
gpgpu-private-compute-test: gpgpu-private-compute-test.c gpgpu-test.h $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -pthread -o $@ $<

# runtime与KMD混合真实路径由guest执行；host仅编译，避免把mock当DEVICE_PRIVATE成果。
gpgpu-private-review-test: gpgpu-private-review-test.c gpgpu-test.h $(STACK)/gpgpu-runtime/gpgpu_runtime.c $(STACK)/gpgpu-runtime/include/gpgpu.h
	$(CC) -I$(STACK)/gpgpu-runtime/include $(CPPFLAGS) $(CFLAGS) -Werror -pthread $(STACK)/gpgpu-runtime/gpgpu_runtime.c $< -o $@

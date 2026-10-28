STACK := ../..
QEMU := ../../../qemu-camp-2026-exper-Mryzyyzy
CC ?= cc
# UAPI 测试使用已安装的 DRM 头；设备布局测试额外读取当前 QEMU v1 头。
CPPFLAGS += -I$(STACK)/include/uapi -I$(STACK)/include/hw -I$(QEMU)/hw/gpgpu
CFLAGS += -std=c11 -O2 -Wall -Wextra -D_GNU_SOURCE
.PHONY: all clean
all: gpgpu-uapi-layout gpgpu-device-abi-v2-layout gpgpu-query
gpgpu-uapi-layout: gpgpu-uapi-layout.c $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-device-abi-v2-layout: gpgpu-device-abi-v2-layout.c $(STACK)/include/hw/gpgpu_abi_v2.h $(QEMU)/hw/gpgpu/gpgpu_abi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
gpgpu-query: gpgpu-query.c $(STACK)/include/uapi/drm/gpgpu_accel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<
clean:
	rm -f gpgpu-uapi-layout gpgpu-device-abi-v2-layout gpgpu-query

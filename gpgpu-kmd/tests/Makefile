# 这些程序运行在 Buildroot guest 中，只依赖公开 UAPI，不链接 runtime。
CC ?= gcc
CFLAGS += -O2 -g -Wall -Wextra -I../include/uapi

all: gpgpu-2b-test gpgpu-info gpgpu-stress-test gpgpu-terminal-test gpgpu-bar2-bench

gpgpu-2b-test: gpgpu-2b-test.c ../include/uapi/linux/gpgpu.h
	$(CC) $(CFLAGS) $< -o $@

gpgpu-info: gpgpu-info.c ../include/uapi/linux/gpgpu.h
	$(CC) $(CFLAGS) $< -o $@

gpgpu-stress-test: gpgpu-stress-test.c ../include/uapi/linux/gpgpu.h
	$(CC) $(CFLAGS) $< -o $@

gpgpu-terminal-test: gpgpu-terminal-test.c ../include/uapi/linux/gpgpu.h
	$(CC) $(CFLAGS) $< -o $@

gpgpu-bar2-bench: gpgpu-bar2-bench.c ../include/uapi/linux/gpgpu.h
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f gpgpu-2b-test gpgpu-info gpgpu-stress-test gpgpu-terminal-test gpgpu-bar2-bench

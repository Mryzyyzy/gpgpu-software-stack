# runtime 只依赖 libc、pthread 和 KMD 的公开 UAPI 头文件。
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
CFLAGS += -Iinclude -I../gpgpu-kmd/include/uapi
LDLIBS += -pthread

all: gpgpu-smoke

gpgpu_runtime.o: gpgpu_runtime.c include/gpgpu.h ../gpgpu-kmd/include/uapi/linux/gpgpu.h
	$(CC) $(CFLAGS) -c $< -o $@

gpgpu-smoke: gpgpu_runtime.o tests/gpgpu-smoke.c include/gpgpu.h
	$(CC) $(CFLAGS) gpgpu_runtime.o tests/gpgpu-smoke.c $(LDLIBS) -o $@

clean:
	rm -f gpgpu_runtime.o gpgpu-smoke

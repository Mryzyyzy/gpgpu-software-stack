# 这些程序运行在 Buildroot guest 中，只依赖公开 UAPI，不链接 runtime。
# 与 KMD 一样，默认把可执行文件放到 ../build/tests，避免遮住测试源码。
CC ?= gcc
CFLAGS += -O2 -g -Wall -Wextra -I../include/uapi
BUILD_DIR ?= $(abspath ../build/tests)
BINS := $(BUILD_DIR)/gpgpu-2b-test $(BUILD_DIR)/gpgpu-info \
	$(BUILD_DIR)/gpgpu-stress-test $(BUILD_DIR)/gpgpu-terminal-test \
	$(BUILD_DIR)/gpgpu-bar2-bench

all: $(BINS)

$(BUILD_DIR):
	mkdir -p "$@"

$(BUILD_DIR)/gpgpu-2b-test: gpgpu-2b-test.c ../include/uapi/linux/gpgpu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD_DIR)/gpgpu-info: gpgpu-info.c ../include/uapi/linux/gpgpu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD_DIR)/gpgpu-stress-test: gpgpu-stress-test.c ../include/uapi/linux/gpgpu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD_DIR)/gpgpu-terminal-test: gpgpu-terminal-test.c ../include/uapi/linux/gpgpu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD_DIR)/gpgpu-bar2-bench: gpgpu-bar2-bench.c ../include/uapi/linux/gpgpu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

# 只删除 build/tests 内的测试可执行文件，不触碰 .c 或 UAPI 头文件。
clean:
	rm -f $(BINS)

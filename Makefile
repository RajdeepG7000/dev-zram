# Makefile for dev-zram v2 (QNX SDP 8.0 Resource Manager + Physical AI RT Ctrl + Host Suite)
#
# Targets:
#   make test-host  - Compile & run Linux host gcc unit + multi-threaded stress tests
#   make qnx        - Cross-compile x86_64 and aarch64le QNX OS 8.0 binaries via qcc
#   make all        - Run test-host and build QNX binaries
#   make clean      - Remove build/ artifacts

HOST_CC        ?= gcc
HOST_CFLAGS    := -O2 -Wall -Wextra -Werror -std=gnu11 -Iinclude -Isrc -pthread
HOST_LDFLAGS   := -pthread -llz4 -lzstd

QCC            ?= qcc
QNX_CFLAGS     := -O2 -Wall -Wextra -Werror -std=gnu11 -Iinclude -Isrc
QNX_CODEC_LIBS := -llz4 -lzstd
QNX_ZRAM_LIBS  := -llz4 -lzstd -lslog2
QNX_X86_ARCH   := -Vgcc_ntox86_64
QNX_ARM_ARCH   := -Vgcc_ntoaarch64le

CORE_SRCS      := src/zram_lz4.c src/zram_store.c
HEADERS        := include/zram_protocol.h src/zram_lz4.h src/zram_store.h

HOST_BIN       := build/host/test_store_host

QNX_X86_DIR    := build/x86_64
QNX_ARM_DIR    := build/aarch64le

QNX_X86_BINS   := $(QNX_X86_DIR)/dev-zram $(QNX_X86_DIR)/zramctl $(QNX_X86_DIR)/zram-bench $(QNX_X86_DIR)/hello-cow-snap $(QNX_X86_DIR)/test-store-qnx
QNX_ARM_BINS   := $(QNX_ARM_DIR)/dev-zram $(QNX_ARM_DIR)/zramctl $(QNX_ARM_DIR)/zram-bench $(QNX_ARM_DIR)/hello-cow-snap $(QNX_ARM_DIR)/test-store-qnx

ifneq ($(wildcard tools/qnx_arm_rt_ctrl.c),)
QNX_X86_BINS   += $(QNX_X86_DIR)/qnx-arm-rt-ctrl
QNX_ARM_BINS   += $(QNX_ARM_DIR)/qnx-arm-rt-ctrl
endif

.PHONY: all test-host qnx qnx-x86_64 qnx-aarch64le clean

all: test-host qnx

$(HOST_BIN): tests/test_store_host.c $(CORE_SRCS) $(HEADERS)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) tests/test_store_host.c $(CORE_SRCS) -o $@ $(HOST_LDFLAGS)

test-host: $(HOST_BIN)
	./$(HOST_BIN)

qnx: qnx-x86_64 qnx-aarch64le

qnx-x86_64: $(QNX_X86_BINS)

qnx-aarch64le: $(QNX_ARM_BINS)

$(QNX_X86_DIR)/dev-zram: src/dev_zram.c $(CORE_SRCS) $(HEADERS)
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_X86_ARCH) $(QNX_CFLAGS) src/dev_zram.c $(CORE_SRCS) -o $@ $(QNX_ZRAM_LIBS)

$(QNX_X86_DIR)/zramctl: src/zramctl.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_X86_ARCH) $(QNX_CFLAGS) src/zramctl.c -o $@

$(QNX_X86_DIR)/zram-bench: tools/zram_bench.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_X86_ARCH) $(QNX_CFLAGS) tools/zram_bench.c -o $@

$(QNX_X86_DIR)/hello-cow-snap: examples/hello_cow_snap.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_X86_ARCH) $(QNX_CFLAGS) examples/hello_cow_snap.c -o $@

$(QNX_X86_DIR)/test-store-qnx: tests/test_store_host.c $(CORE_SRCS) $(HEADERS)
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_X86_ARCH) $(QNX_CFLAGS) tests/test_store_host.c $(CORE_SRCS) -o $@ $(QNX_CODEC_LIBS)

$(QNX_X86_DIR)/qnx-arm-rt-ctrl: tools/qnx_arm_rt_ctrl.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_X86_ARCH) $(QNX_CFLAGS) tools/qnx_arm_rt_ctrl.c -o $@ -lsocket -lm

$(QNX_ARM_DIR)/dev-zram: src/dev_zram.c $(CORE_SRCS) $(HEADERS)
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_ARM_ARCH) $(QNX_CFLAGS) src/dev_zram.c $(CORE_SRCS) -o $@ $(QNX_ZRAM_LIBS)

$(QNX_ARM_DIR)/zramctl: src/zramctl.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_ARM_ARCH) $(QNX_CFLAGS) src/zramctl.c -o $@

$(QNX_ARM_DIR)/zram-bench: tools/zram_bench.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_ARM_ARCH) $(QNX_CFLAGS) tools/zram_bench.c -o $@

$(QNX_ARM_DIR)/hello-cow-snap: examples/hello_cow_snap.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_ARM_ARCH) $(QNX_CFLAGS) examples/hello_cow_snap.c -o $@

$(QNX_ARM_DIR)/test-store-qnx: tests/test_store_host.c $(CORE_SRCS) $(HEADERS)
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_ARM_ARCH) $(QNX_CFLAGS) tests/test_store_host.c $(CORE_SRCS) -o $@ $(QNX_CODEC_LIBS)

$(QNX_ARM_DIR)/qnx-arm-rt-ctrl: tools/qnx_arm_rt_ctrl.c include/zram_protocol.h
	@mkdir -p $(dir $@)
	$(QCC) $(QNX_ARM_ARCH) $(QNX_CFLAGS) tools/qnx_arm_rt_ctrl.c -o $@ -lsocket -lm

clean:
	rm -rf build

CXX       ?= g++
CC        ?= cc
CLANGXX   ?= clang++
LLVM_NM   ?= llvm-nm
LLVM_OBJDUMP ?= llvm-objdump
CPPFLAGS  += -Iinclude
CXXFLAGS  += -std=c++17 -O2 -Wall -Wextra -Werror
CFLAGS    += -std=c11 -O2 -Wall -Wextra -Werror
SANITIZE  ?= -fsanitize=address,undefined -fno-omit-frame-pointer -g
BUILD_DIR ?= build

TEGRA_COMMON_DIR ?= ../UniXNU-tegra234-common/kits/Tegra234Platform

CORE_SRCS = src/core/TegraHost1xHw.cpp \
            src/core/TegraNvdecHw.cpp \
            src/core/TegraNvencHw.cpp \
            src/core/NvdecClc7b0.cpp \
            src/core/NvdecH264Core.cpp \
            src/core/NvdecHevcCore.cpp

KEXT_SRCS = src/kext/OrinHost1x.cpp \
            src/kext/OrinNvdec.cpp \
            src/kext/OrinNvenc.cpp \
            src/kext/OrinVtParavirt.cpp \
            src/kext/OrinVtHost.cpp \
            src/kext/OrinVideoBoot.cpp

USER_SRCS = src/userspace/h264_annexb.c \
            src/userspace/tegra234_video.c

.PHONY: all test cli kext-check clean

all: test cli

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/asan:
	mkdir -p $(BUILD_DIR)/asan

$(BUILD_DIR)/TegraHost1xHw.o: src/core/TegraHost1xHw.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/TegraNvdecHw.o: src/core/TegraNvdecHw.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/TegraNvencHw.o: src/core/TegraNvencHw.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/NvdecClc7b0.o: src/core/NvdecClc7b0.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/NvdecH264Core.o: src/core/NvdecH264Core.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/NvdecHevcCore.o: src/core/NvdecHevcCore.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/h264_annexb.o: src/userspace/h264_annexb.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
$(BUILD_DIR)/tegra234_video.o: src/userspace/tegra234_video.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

OBJS = $(BUILD_DIR)/TegraHost1xHw.o $(BUILD_DIR)/TegraNvdecHw.o \
       $(BUILD_DIR)/TegraNvencHw.o $(BUILD_DIR)/NvdecClc7b0.o \
       $(BUILD_DIR)/NvdecH264Core.o $(BUILD_DIR)/NvdecHevcCore.o \
       $(BUILD_DIR)/h264_annexb.o $(BUILD_DIR)/tegra234_video.o

$(BUILD_DIR)/asan/TegraHost1xHw.o: src/core/TegraHost1xHw.cpp | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/TegraNvdecHw.o: src/core/TegraNvdecHw.cpp | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/TegraNvencHw.o: src/core/TegraNvencHw.cpp | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/NvdecClc7b0.o: src/core/NvdecClc7b0.cpp | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/NvdecH264Core.o: src/core/NvdecH264Core.cpp | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/NvdecHevcCore.o: src/core/NvdecHevcCore.cpp | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/h264_annexb.o: src/userspace/h264_annexb.c | $(BUILD_DIR)/asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/tegra234_video.o: src/userspace/tegra234_video.c | $(BUILD_DIR)/asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SANITIZE) -c $< -o $@
$(BUILD_DIR)/asan/OrinVtHost.o: src/kext/OrinVtHost.cpp include/OrinVtWire.h | $(BUILD_DIR)/asan
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -pthread -DORIN_VT_HOST_TEST=1 -c $< -o $@

TEST_OBJS = $(BUILD_DIR)/asan/TegraHost1xHw.o $(BUILD_DIR)/asan/TegraNvdecHw.o \
            $(BUILD_DIR)/asan/TegraNvencHw.o $(BUILD_DIR)/asan/NvdecClc7b0.o \
            $(BUILD_DIR)/asan/NvdecH264Core.o $(BUILD_DIR)/asan/NvdecHevcCore.o \
            $(BUILD_DIR)/asan/h264_annexb.o $(BUILD_DIR)/asan/tegra234_video.o \
            $(BUILD_DIR)/asan/OrinVtHost.o

$(BUILD_DIR)/test_host1x_nvdec: $(TEST_OBJS) tests/test_host1x_nvdec.cpp include/OrinVtWire.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SANITIZE) -pthread -DORIN_VT_HOST_TEST=1 \
		tests/test_host1x_nvdec.cpp $(TEST_OBJS) -o $@

$(BUILD_DIR)/orin-vdec-cli: $(OBJS) src/userspace/orin_vdec_cli.c
	$(CC) $(CPPFLAGS) $(CFLAGS) src/userspace/orin_vdec_cli.c $(OBJS) -o $@

test: $(BUILD_DIR)/test_host1x_nvdec
	./$(BUILD_DIR)/test_host1x_nvdec

kext-check:
	mkdir -p $(BUILD_DIR)/kext-check
	for src in $(CORE_SRCS) $(KEXT_SRCS); do \
		obj="$(BUILD_DIR)/kext-check/$$(basename $$src .cpp).o"; \
		$(CLANGXX) --target=arm64-apple-darwin -std=c++17 -ffreestanding -mgeneral-regs-only \
			-DKERNEL=1 -D__APPLE__=1 -fno-exceptions -fno-rtti -Wall -Wextra -Werror \
			-Iinclude -I$(TEGRA_COMMON_DIR) -Itests/xnu-stub -c $$src -o $$obj || exit 1; \
	done
	@if $(LLVM_NM) -m $(BUILD_DIR)/kext-check/*.o | grep -i "undefined.*weak"; then \
		echo "FAIL: forbidden weak undefined imports"; exit 1; \
	fi
	@if $(LLVM_NM) $(BUILD_DIR)/kext-check/*.o | grep -E "__Znwm|__Znam|__ZdlPv|__ZdaPv"; then \
		echo "FAIL: forbidden global operator new/delete imports"; exit 1; \
	fi
	@if $(LLVM_OBJDUMP) -d $(BUILD_DIR)/kext-check/*.o | grep -E '	(fmov|fadd|fsub|fmul|fdiv|fcmp|fcvt|scvtf|ucvtf|ld1|st1|dup|movi|eor	v|orr	v|and	v|shl	v|ldr	q|str	q|stp	q|ldp	q)'; then \
		echo "FAIL: forbidden FP/NEON instructions in kernel objects"; exit 1; \
	fi
	@echo "[PASS] kext-check: 12 arm64-apple-darwin objects, 0 warnings, 0 weak undefined imports, 0 FP/NEON instructions"

cli: $(BUILD_DIR)/orin-vdec-cli

clean:
	rm -rf $(BUILD_DIR)

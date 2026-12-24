CXX ?= g++
CC  ?= cc
CPPFLAGS += -Iinclude
CXXFLAGS += -std=c++17 -O2 -Wall -Wextra -Werror
CFLAGS   += -std=c11 -O2 -Wall -Wextra -Werror
BUILD_DIR ?= build

CORE_SRCS = src/core/TegraHost1xHw.cpp \
            src/core/TegraNvdecHw.cpp \
            src/core/TegraNvencHw.cpp \
            src/core/NvdecClc7b0.cpp

USER_SRCS = src/userspace/h264_annexb.c \
            src/userspace/tegra234_video.c

.PHONY: all test cli clean

all: test cli

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/TegraHost1xHw.o: src/core/TegraHost1xHw.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/TegraNvdecHw.o: src/core/TegraNvdecHw.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/TegraNvencHw.o: src/core/TegraNvencHw.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/NvdecClc7b0.o: src/core/NvdecClc7b0.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/h264_annexb.o: src/userspace/h264_annexb.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
$(BUILD_DIR)/tegra234_video.o: src/userspace/tegra234_video.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

OBJS = $(BUILD_DIR)/TegraHost1xHw.o $(BUILD_DIR)/TegraNvdecHw.o \
       $(BUILD_DIR)/TegraNvencHw.o $(BUILD_DIR)/NvdecClc7b0.o \
       $(BUILD_DIR)/h264_annexb.o $(BUILD_DIR)/tegra234_video.o

$(BUILD_DIR)/test_host1x_nvdec: $(OBJS) tests/test_host1x_nvdec.cpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) tests/test_host1x_nvdec.cpp $(OBJS) -o $@

$(BUILD_DIR)/orin-vdec-cli: $(OBJS) src/userspace/orin_vdec_cli.c
	$(CC) $(CPPFLAGS) $(CFLAGS) src/userspace/orin_vdec_cli.c $(OBJS) -o $@

test: $(BUILD_DIR)/test_host1x_nvdec
	./$(BUILD_DIR)/test_host1x_nvdec

cli: $(BUILD_DIR)/orin-vdec-cli

clean:
	rm -rf $(BUILD_DIR)

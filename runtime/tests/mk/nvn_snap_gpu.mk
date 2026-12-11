# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# native-test-nvn_snap_gpu：本单测的构建规则（runtime/build.mk 按 runtime/tests/mk/*.mk 自动收入）：即时存档 gfx_gpu 只存读档那头会写回的 GPU 私有贴图
NATIVE_TEST_OWN += nvn_snap_gpu
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_snap_gpu: graphics/nvn/tests/t_nvn_snap_gpu.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_snap_gpu.m $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_snap_gpu
native-test-nvn_snap_gpu: $(BUILD)/tests/t_nvn_snap_gpu
	NXGAL_BE=mtl4 $(BUILD)/tests/t_nvn_snap_gpu
	NXGAL_BE=mtl3 $(BUILD)/tests/t_nvn_snap_gpu
TEST_TARGETS += native-test-nvn_snap_gpu
endif

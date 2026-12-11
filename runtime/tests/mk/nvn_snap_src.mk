# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# native-test-nvn_snap_src：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
# 即时读档：游戏改了还没传到显卡的预排布贴图，不被存档里的旧显卡内容盖回去（nvn_snap_src.inc）
NATIVE_TEST_OWN += nvn_snap_src
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_snap_src: graphics/nvn/tests/t_nvn_snap_src.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_snap_src.m $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_snap_src
native-test-nvn_snap_src: $(BUILD)/tests/t_nvn_snap_src
	NXGAL_BE=mtl4 $(BUILD)/tests/t_nvn_snap_src
	NXGAL_BE=mtl3 $(BUILD)/tests/t_nvn_snap_src
TEST_TARGETS += native-test-nvn_snap_src
endif

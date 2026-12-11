# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# native-test-nvn_vpool_rscale_swap：本单测的构建规则（runtime/build.mk 按 runtime/tests/mk/*.mk 自动收入）。内部分辨率换掉虚拟池上 GPU 写过的共享存储后，经页表读的描述仍读到画的内容
NATIVE_TEST_OWN += nvn_vpool_rscale_swap
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_vpool_rscale_swap: graphics/nvn/tests/t_nvn_vpool_rscale_swap.m graphics/nvn/gfx/nvn/nvn_protos.h graphics/nvn/gfx/nvn/include/nvn.h $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -fobjc-arc $(NATIVE_INC) -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include \
	  -o $@ graphics/nvn/tests/t_nvn_vpool_rscale_swap.m $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_vpool_rscale_swap
native-test-nvn_vpool_rscale_swap: $(BUILD)/tests/t_nvn_vpool_rscale_swap
	NXGAL_BE=mtl4 DM_NVN_ENC_THREAD=0 $(BUILD)/tests/t_nvn_vpool_rscale_swap
	NXGAL_BE=mtl4 DM_NVN_ENC_THREAD=1 $(BUILD)/tests/t_nvn_vpool_rscale_swap
	NXGAL_BE=mtl3 DM_NVN_ENC_THREAD=0 $(BUILD)/tests/t_nvn_vpool_rscale_swap
	@echo '✓ t_nvn_vpool_rscale_swap：Metal 4（编码线程 0 / 1）/ Metal 3 三遍均通过'
TEST_TARGETS += native-test-nvn_vpool_rscale_swap
endif

# native-test-snap_dw：即时存档写游戏内存文件直写（runtime/src/snap_dw.h：不经文件缓存，与 fwrite 逐字节相同）、扫描前多核先取回，与 snapshot.c 的接线
NATIVE_TEST_OWN += snap_dw
ifeq ($(S2A_UNAME),Darwin)
# F_NOCACHE、mincore 的换出标志、vm_remap 只有 Darwin 有（snapshot.c 本身也只在 Darwin 编）
.PHONY: native-test-snap_dw
native-test-snap_dw:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -Wall -Wextra -Werror -o $(BUILD)/tests/t_snap_dw runtime/tests/t_snap_dw.c
	$(BUILD)/tests/t_snap_dw
TEST_TARGETS += native-test-snap_dw
endif

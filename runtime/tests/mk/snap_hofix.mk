# native-test-snap_hofix：即时存档恢复时换算宿主指针不误改游戏数据（runtime/src/snap_hofix.h）与 snapshot.c 的接线
NATIVE_TEST_OWN += snap_hofix
.PHONY: native-test-snap_hofix
native-test-snap_hofix:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -Wall -Wextra -Werror -o $(BUILD)/tests/t_snap_hofix runtime/tests/t_snap_hofix.c
	$(BUILD)/tests/t_snap_hofix
TEST_TARGETS += native-test-snap_hofix

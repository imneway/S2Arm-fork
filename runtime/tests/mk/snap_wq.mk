# native-test-snap_wq：即时存档写盘队列（runtime/src/snap_wq.h：压缩不等写盘、游戏内存读完就放开游戏，写出的字节不变）与 snapshot.c 的接线
NATIVE_TEST_OWN += snap_wq
ifeq ($(S2A_UNAME),Darwin)
# 同 snap_dw：F_NOCACHE、pthread_cond_timedwait_relative_np 只有 Darwin 有（snapshot.c 本身也只在 Darwin 编）
.PHONY: native-test-snap_wq
native-test-snap_wq:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -Wall -Wextra -Werror -o $(BUILD)/tests/t_snap_wq runtime/tests/t_snap_wq.c
	$(BUILD)/tests/t_snap_wq
TEST_TARGETS += native-test-snap_wq
endif

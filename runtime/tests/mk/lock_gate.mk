# native-test-lock_gate：爭鎖短自旋的兩道閘（runtime/include/s2a_lock_gate.h，純 C）
NATIVE_TEST_OWN += lock_gate
.PHONY: native-test-lock_gate
native-test-lock_gate:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_lock_gate runtime/tests/t_lock_gate.c
	timeout 30 $(BUILD)/tests/t_lock_gate
TEST_TARGETS += native-test-lock_gate

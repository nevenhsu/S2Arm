NATIVE_TEST_OWN += thread_wait_diag
.PHONY: native-test-thread_wait_diag
native-test-thread_wait_diag:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -DS2A_UNIT_TEST -o $(BUILD)/tests/t_thread_wait_diag runtime/tests/t_thread_wait_diag.c runtime/src/thread.c $(S2A_HOST_WEAK)
	@# 运行与判定的输出先进文件：失败时把日志尾巴打到标准输出，门禁红组摘录才看得到原因（原先 rc=2 只剩一行 make 报错）
	$(BUILD)/tests/t_thread_wait_diag off > $(BUILD)/tests/wait-diag-off.log 2>&1 || { tail -20 $(BUILD)/tests/wait-diag-off.log; exit 1; }
	$(BUILD)/tests/t_thread_wait_diag on > $(BUILD)/tests/wait-diag-on.log 2>&1 || { tail -20 $(BUILD)/tests/wait-diag-on.log; exit 1; }
	python3 runtime/tests/support/check_wait_diag.py $(BUILD)/tests/wait-diag-off.log $(BUILD)/tests/wait-diag-on.log || \
	  { echo "--- wait-diag-off.log 末尾"; tail -20 $(BUILD)/tests/wait-diag-off.log; echo "--- wait-diag-on.log 末尾"; tail -20 $(BUILD)/tests/wait-diag-on.log; exit 1; }
	@echo "✓ t_thread_wait_diag"
TEST_TARGETS += native-test-thread_wait_diag

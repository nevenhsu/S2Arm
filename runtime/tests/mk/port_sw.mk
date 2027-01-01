# native-test-port_sw：移植開關登記表（runtime/include/s2a_port_sw.h，純 C）；tests/port_ab_test.py 核各開關只從表裡讀
NATIVE_TEST_OWN += port_sw
.PHONY: native-test-port_sw
native-test-port_sw:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_port_sw runtime/tests/t_port_sw.c
	timeout 30 $(BUILD)/tests/t_port_sw
TEST_TARGETS += native-test-port_sw

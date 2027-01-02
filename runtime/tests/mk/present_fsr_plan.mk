# native-test-present_fsr_plan：上屏 FSR 1 的規劃（graphics/nvn/gfx/nvn/nvn_present_fsr_plan.h，純 C）；不需要 GPU / 遊戲
NATIVE_TEST_OWN += present_fsr_plan
.PHONY: native-test-present_fsr_plan
native-test-present_fsr_plan:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_present_fsr_plan graphics/nvn/tests/t_present_fsr_plan.c -lm
	timeout 30 $(BUILD)/tests/t_present_fsr_plan
TEST_TARGETS += native-test-present_fsr_plan

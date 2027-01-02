# native-test-nvn_churn：反覆重建的貼圖形狀（graphics/nvn/gfx/nvn/nvn_churn.h，純 C）；不需要 GPU / 遊戲
NATIVE_TEST_OWN += nvn_churn
.PHONY: native-test-nvn_churn
native-test-nvn_churn:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_nvn_churn graphics/nvn/tests/t_nvn_churn.c
	timeout 30 $(BUILD)/tests/t_nvn_churn
TEST_TARGETS += native-test-nvn_churn

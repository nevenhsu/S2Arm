# native-test-nvn_pool_mark：貼圖池讀取標記視窗的規則（graphics/nvn/gfx/nvn/nvn_pool_mark.h，純 C）；不需要 GPU / 遊戲
NATIVE_TEST_OWN += nvn_pool_mark
.PHONY: native-test-nvn_pool_mark
native-test-nvn_pool_mark:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_nvn_pool_mark graphics/nvn/tests/t_nvn_pool_mark.c
	timeout 30 $(BUILD)/tests/t_nvn_pool_mark
TEST_TARGETS += native-test-nvn_pool_mark

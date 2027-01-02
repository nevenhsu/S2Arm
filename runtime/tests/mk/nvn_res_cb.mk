# native-test-nvn_res_cb：駐留集由命令緩衝指名（DM_NVN_RES_CB）
NATIVE_TEST_OWN += nvn_res_cb
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_res_cb: graphics/nvn/tests/t_nvn_res_cb.m graphics/nvn/gfx/nvn/nvn_mtl.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_res_cb.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_res_cb
native-test-nvn_res_cb: $(BUILD)/tests/t_nvn_res_cb
	NXGAL_BE=mtl4 DM_NVN_RES_CB=1 DM_NVN_ENC_THREAD=1 $(BUILD)/tests/t_nvn_res_cb
	NXGAL_BE=mtl4 DM_NVN_RES_CB=1 DM_NVN_ENC_THREAD=0 $(BUILD)/tests/t_nvn_res_cb
	NXGAL_BE=mtl4 DM_NVN_RES_CB=0 DM_NVN_ENC_THREAD=1 $(BUILD)/tests/t_nvn_res_cb
	NXGAL_BE=mtl4 DM_NVN_RES_CB=0 DM_NVN_ENC_THREAD=0 $(BUILD)/tests/t_nvn_res_cb
	NXGAL_BE=mtl3 DM_NVN_RES_CB=1 $(BUILD)/tests/t_nvn_res_cb
TEST_TARGETS += native-test-nvn_res_cb
endif

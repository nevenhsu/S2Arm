# native-test-nvn_dlss_queue：MetalFX 走獨立佇列時的次序（DM_NVN_DLSS_QUEUE）
NATIVE_TEST_OWN += nvn_dlss_queue
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_dlss_queue: graphics/nvn/tests/t_nvn_dlss_queue.m graphics/nvn/gfx/nvn/nvn_mtl.m graphics/nvn/gfx/nvn/nvn_dlss.inc $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_dlss_queue.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_dlss_queue
native-test-nvn_dlss_queue: $(BUILD)/tests/t_nvn_dlss_queue
	NXGAL_BE=mtl4 DM_NVN_DLSS_QUEUE=1 DM_NVN_ENC_THREAD=1 $(BUILD)/tests/t_nvn_dlss_queue
	NXGAL_BE=mtl4 DM_NVN_DLSS_QUEUE=1 DM_NVN_ENC_THREAD=0 $(BUILD)/tests/t_nvn_dlss_queue
	NXGAL_BE=mtl4 DM_NVN_DLSS_QUEUE=0 DM_NVN_ENC_THREAD=1 $(BUILD)/tests/t_nvn_dlss_queue
	NXGAL_BE=mtl4 DM_NVN_DLSS_QUEUE=0 DM_NVN_ENC_THREAD=0 $(BUILD)/tests/t_nvn_dlss_queue
	NXGAL_BE=mtl3 DM_NVN_DLSS_QUEUE=1 $(BUILD)/tests/t_nvn_dlss_queue
TEST_TARGETS += native-test-nvn_dlss_queue
endif

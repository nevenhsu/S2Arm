# native-test-nvn_pkg_recycle：反覆重建的小張隨包貼圖重用回收堆（DM_NVN_PKG_RECYCLE）
NATIVE_TEST_OWN += nvn_pkg_recycle
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_pkg_recycle: graphics/nvn/tests/t_nvn_pkg_recycle.m graphics/nvn/gfx/nvn/nvn_mtl.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_pkg_recycle.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_pkg_recycle
native-test-nvn_pkg_recycle: $(BUILD)/tests/t_nvn_pkg_recycle
	NXGAL_BE=mtl4 DM_NVN_PKG_RECYCLE=1 $(BUILD)/tests/t_nvn_pkg_recycle
	NXGAL_BE=mtl4 DM_NVN_PKG_RECYCLE=0 $(BUILD)/tests/t_nvn_pkg_recycle
	NXGAL_BE=mtl3 DM_NVN_PKG_RECYCLE=1 $(BUILD)/tests/t_nvn_pkg_recycle
TEST_TARGETS += native-test-nvn_pkg_recycle
endif

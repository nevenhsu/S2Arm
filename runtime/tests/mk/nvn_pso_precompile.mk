# native-test-nvn_pso_precompile：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_pso_precompile
ifeq ($(S2A_UNAME),Darwin)
# 预先编译：整张清单进归档、只编该编的深度模式、停了接着编、进度记录
$(BUILD)/tests/t_nvn_pso_precompile: graphics/nvn/tests/t_nvn_pso_precompile.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_pso_precompile.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_pso_precompile
native-test-nvn_pso_precompile: $(BUILD)/tests/t_nvn_pso_precompile
	$(BUILD)/tests/t_nvn_pso_precompile
TEST_TARGETS += native-test-nvn_pso_precompile
endif

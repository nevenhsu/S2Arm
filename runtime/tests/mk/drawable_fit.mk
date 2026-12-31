# native-test-drawable_fit：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来）
# Mac 全屏出图层的可画尺寸不超过屏幕面板（macos/drawable_fit.h，纯 C）：缩放过的 HiDPI 桌面后备像素比面板多，先放大再被系统缩回
NATIVE_TEST_OWN += drawable_fit
.PHONY: native-test-drawable_fit
native-test-drawable_fit:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_drawable_fit macos/tests/t_drawable_fit.c
	timeout 30 $(BUILD)/tests/t_drawable_fit
TEST_TARGETS += native-test-drawable_fit

// 全屏出图层可画尺寸（macos/drawable_fit.h，front_mac.m -layout 用的同一份）。期望值手算
#include "../drawable_fit.h"
#include <stdio.h>
static int bad, n;
static void eq(const char *what, double got, double want) { n++; if (got != want) { bad++; printf("✗ %s：%g（期望 %g）\n", what, got, want); } }
int main(void) {
    eq("4K 屏、桌面看起来像 2560×1440（后备 5120×2880）→ 缩到面板", s2a_drawable_scale(1, 1, 5120, 2880, 3840, 2160), 0.75);
    eq("窗口：不改", s2a_drawable_scale(0, 1, 5120, 2880, 3840, 2160), 1);
    eq("1× 模式：不改（标成原生的模式比当前小）", s2a_drawable_scale(1, 0, 3840, 2160, 1920, 1080), 1);
    eq("原生 5K：不改", s2a_drawable_scale(1, 1, 5120, 2880, 5120, 2880), 1);
    eq("后备比面板小：不放大", s2a_drawable_scale(1, 1, 2560, 1440, 3840, 2160), 1);
    eq("读不到面板尺寸：不改", s2a_drawable_scale(1, 1, 5120, 2880, 0, 0), 1);
    eq("视图比屏矮（刘海 / 菜单栏）：按宽", s2a_drawable_scale(1, 1, 5120, 2800, 3840, 2160), 0.75);
    eq("竖屏：按高", s2a_drawable_scale(1, 1, 2800, 5120, 2160, 3840), 0.75);
    printf("%s t_drawable_fit：全屏出图层不超过面板像素 %d 项，%d 项不过\n", bad ? "✗" : "✓", n, bad);
    return bad != 0;
}

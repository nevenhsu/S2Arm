// 全屏时出图层的可画尺寸不超过屏幕面板（纯 C，单测 macos/tests/t_drawable_fit.c）。照上游参考实现（MIT）78fde7f1e front_mac_drawable_scale。
//   缩放过的 HiDPI 桌面给全屏视图的后备像素可以比面板还多：4K 屏设成「看起来像 2560×1440」时后备是 5120×2880，游戏画面先放大到 5K、
//   再由系统缩回 4K，多花填充率还多糊一次。按面板的真实像素等比缩小（菜单栏 / 刘海占掉一部分时视图比屏矮，仍按同一倍数）。
//   窗口、没有 HiDPI 缩放的 1× 模式（有的屏把较小的模式标成原生）、本来就不超过面板的、读不到面板尺寸的，一律返回 1（不改）
#pragma once
static inline double s2a_drawable_scale(int fullscreen, int hidpi, double w, double h, double native_w, double native_h) {
    if (!fullscreen || !hidpi || !(w > 0) || !(h > 0) || !(native_w > 0) || !(native_h > 0)) return 1;
    double sx = native_w / w, sy = native_h / h, k = sx < sy ? sx : sy;
    return k < 1 ? k : 1;
}

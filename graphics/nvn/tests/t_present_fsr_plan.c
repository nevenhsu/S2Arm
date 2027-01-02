// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 上屏 FSR 1 的規劃（graphics/nvn/gfx/nvn/nvn_present_fsr_plan.h）。期望都是手算的，不需要 GPU；像素結果另由 t_present_fsr.m 核
#include <stdio.h>
#include "../gfx/nvn/nvn_present_fsr_plan.h"

static int fails, checks;
#define CHECK(c, what) do { checks++; if (!(c)) { fails++; printf("FAIL %s\n", what); } } while (0)
static int eq4(const float a[4], float x, float y, float z, float w) { return fabsf(a[0] - x) < 1e-6f && fabsf(a[1] - y) < 1e-6f && fabsf(a[2] - z) < 1e-6f && fabsf(a[3] - w) < 1e-6f; }
static int ieq4(const int32_t a[4], int x, int y, int z, int w) { return a[0] == x && a[1] == y && a[2] == z && a[3] == w; }

int main(void) {
    fsr_plan p;
    // 1280×720 → 2560×1440：每輸出像素 0.5 個輸入像素，第一個中心在 0.25 − 0.5
    CHECK(present_fsr_plan_make(&p, 1280, 720, NULL, 2560, 1440, 0, 0, 0) && !p.down && p.ow == 2560 && p.oh == 1440, "放大走 EASU，視口鋪滿");
    CHECK(eq4(p.easu.con0, .5f, .5f, -.25f, -.25f) && ieq4(p.easu.src, 0, 0, 1280, 720) && !p.easu.flip[0], "EASU 常數");
    // 4:3 來源放進 16:9：高鋪滿，寬 1440，左右各 240
    CHECK(present_fsr_plan_make(&p, 960, 720, NULL, 1920, 1080, 0, 0, 0) && p.vp.x == 240 && p.vp.y == 0 && p.ow == 1440 && p.oh == 1080, "畫幅不同留黑邊");
    CHECK(present_fsr_plan_make(&p, 960, 720, NULL, 1920, 1080, 16.0 / 9, 0, 0) && p.vp.x == 0 && p.ow == 1920 && p.oh == 1080, "給了畫幅就按它鋪滿");
    // 裁剪與翻轉：沒有抗鋸齒時 EASU 自己裁、自己翻；有抗鋸齒時它讀到的圖已經裁好轉正
    const int crop[4] = {100, 50, 640, 360};
    CHECK(present_fsr_plan_make(&p, 1280, 720, crop, 1280, 720, 0, 1, 0) && ieq4(p.easu.src, 100, 50, 640, 360) && p.easu.flip[0] == 1, "EASU 裁剪加翻轉");
    CHECK(present_fsr_plan_make(&p, 1280, 720, crop, 1280, 720, 0, 1, 1) && ieq4(p.easu.src, 0, 0, 640, 360) && p.easu.flip[0] == 0 && p.cx == 100 && p.cy == 50, "先抗鋸齒時不再裁、不再翻");
    // 面積縮小：3840×2160 → 1920×1080。樣本偏移 = 0.25 × 2 個來源像素 = 0.5 / 3840、0.5 / 2160
    CHECK(present_fsr_plan_make(&p, 3840, 2160, NULL, 1920, 1080, 0, 0, 0) && p.down, "2 倍縮小走面積");
    CHECK(eq4(p.area.rect, 0, 0, 1, 1) && eq4(p.area.edge, .5f / 3840, .5f / 2160, 3839.5f / 3840, 2159.5f / 2160) && eq4(p.area.tap, .5f / 3840, .5f / 2160, 0, 0), "面積常數");
    CHECK(present_fsr_plan_make(&p, 3840, 2160, NULL, 1920, 1080, 0, 1, 1) && eq4(p.area.rect, 0, 1, 1, -1), "面積翻轉：從底往上取，與抗鋸齒無關");
    const int half[4] = {1920, 1080, 1920, 1080};
    CHECK(present_fsr_plan_make(&p, 3840, 2160, half, 960, 540, 0, 0, 0) && p.down && eq4(p.area.rect, .5f, .5f, .5f, .5f) && eq4(p.area.edge, 1920.5f / 3840, 1080.5f / 2160, 3839.5f / 3840, 2159.5f / 2160), "面積裁剪");
    // 1.25 倍的判據：正好 1.25 倍走 EASU，再多一個像素走面積；一軸比視口小就不算縮小
    CHECK(!present_fsr_down(1250, 1250, 1000, 1000) && present_fsr_down(1251, 1250, 1000, 1000) && present_fsr_down(1000, 1251, 1000, 1000) && !present_fsr_down(2000, 999, 1000, 1000), "1.25 倍判據");
    // 不接：裁剪非法、視口小到是空的。w = h = 0 的裁剪等於沒裁
    static const int bad[][4] = {{-1, 0, 10, 10}, {0, -1, 10, 10}, {0, 0, -5, 10}, {0, 0, 10, 0}, {1271, 0, 10, 10}, {0, 711, 10, 10}};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!present_fsr_plan_make(&p, 1280, 720, bad[i], 1920, 1080, 0, 0, 0), "非法裁剪");
    const int none[4] = {7, 7, 0, 0}, fit[4] = {1270, 710, 10, 10};
    CHECK(present_fsr_plan_make(&p, 1280, 720, none, 1920, 1080, 0, 0, 0) && p.cx == 0 && p.cw == 1280, "空裁剪 = 整張");
    CHECK(present_fsr_plan_make(&p, 1280, 720, fit, 1920, 1080, 0, 0, 0) && p.cx == 1270 && p.ch == 10, "裁剪貼齊右下角");
    CHECK(!present_fsr_plan_make(&p, 4000, 1, NULL, 100, 100, 0, 0, 0), "視口高不到半個像素");
    // 級別
    CHECK(present_fsr_level_parse("0") == 0 && present_fsr_level_parse("100") == 100 && present_fsr_level_parse("080") == 80, "級別合法");
    static const char *const no[] = {"", "101", "-1", "80.5", " 80", "abc", "1000", "0080"};
    for (size_t i = 0; i < sizeof no / sizeof *no; i++) CHECK(present_fsr_level_parse(no[i]) == -1, "級別非法");
    CHECK(present_fsr_level_parse(NULL) == -1 && fabsf(present_fsr_stops(80) - .3f) < 1e-6f && present_fsr_stops(100) == 0 && fabsf(present_fsr_stops(0) - 1.49985f) < 1e-6f, "級別換檔數");
    CHECK(sizeof(fsr_easu_con) == 48 && sizeof(fsr_down_con) == 48 && sizeof(fsr_rcas_con) == 16, "常數佈局與著色器相同");
    printf("t_present_fsr_plan：%d 項，%d 紅\n", checks, fails);
    return fails != 0;
}

// SPDX-License-Identifier: MIT
// Copyright 2026 S2Arm contributors; FsrEasuCon / FsrRcasCon port: Copyright (c) 2021 Advanced Micro Devices, Inc. (graphics/nvn/third_party/ffx_fsr1/LICENSE.txt)
// 上屏 FSR 1 的規劃（純 C，單測 graphics/nvn/tests/t_present_fsr_plan.c）：給來源、裁剪、畫布，算出這一幀怎麼縮放、每一遍著色器的常數。
//   模組管數字與走哪條路；著色器、管線、中間圖與編碼在 nvn_present_fsr.inc，選這些規則的理由也在那份的檔頭。
// 用法：present_fsr_plan_make 回 0 = FSR 不接這一幀（裁剪非法或視口是空的），呼叫方照原路徑走。
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include "nvn_present_fit.h"

// 三種常數的記憶體佈局就是著色器裡對應的結構，直接綁上去
typedef struct { float con0[4]; int32_t src[4]; int32_t flip[4]; } fsr_easu_con;
typedef struct { float rect[4], edge[4], tap[4]; } fsr_down_con;
typedef struct { float con[4]; } fsr_rcas_con;

typedef struct {
    size_t cx, cy, cw, ch;   // 來源裡有效的那一塊
    size_t ow, oh;           // 視口尺寸 = FSR 各張中間圖的尺寸
    pf_vp vp;                // 視口在畫布上的位置
    int down;                // 1 = 面積縮小 → RCAS（用 area）；0 = EASU → RCAS（用 easu）
    union { fsr_easu_con easu; fsr_down_con area; };
} fsr_plan;

// S2A_SCALING_FILTER_LEVEL：0…100 的整數；返回 -1 = 非法
static inline int present_fsr_level_parse(const char *e) {
    if (!e || !*e) return -1;
    int v = 0;
    for (const char *p = e; *p; p++) { if (*p < '0' || *p > '9' || p - e >= 3) return -1; v = v * 10 + (*p - '0'); }
    return v <= 100 ? v : -1;
}
static inline float present_fsr_stops(float level) { if (level < 0.01f) level = 0.01f; return 1.5f - (level * 0.01f * 1.5f); }   // FsrScalingFilter.cs：Level 下限 0.01；1.5f - (Level * 0.01f * 1.5f)

// 来源比视口大出 1.25 倍以上（两轴都不小于视口、任一轴超过）：走面积缩小，不走 EASU（nvn_present_fsr.inc 文件头第 4 条）
static inline int present_fsr_down(size_t cw, size_t ch, size_t ow, size_t oh) { return cw >= ow && ch >= oh && (cw * 4 > ow * 5 || ch * 4 > oh * 5); }

// sw×sh 來源，crop = {x, y, w, h}（NULL 或 w = h = 0：整張），dw×dh 畫布。aspect > 0：視口按這個畫幅取，不按來源的。
// flip：來源上下顛倒。aa：EASU 之前有抗鋸齒。那一遍會輸出裁好、轉正的圖，所以 EASU 從 0,0 讀、不再翻轉
static inline int present_fsr_plan_make(fsr_plan *p, size_t sw, size_t sh, const int crop[4], size_t dw, size_t dh, double aspect, int flip, int aa) {
    *p = (fsr_plan){.cw = sw, .ch = sh};
    if (crop && (crop[2] || crop[3])) {
        if (crop[0] < 0 || crop[1] < 0 || crop[2] <= 0 || crop[3] <= 0 || (uint64_t)crop[0] + crop[2] > sw || (uint64_t)crop[1] + crop[3] > sh) return 0;
        p->cx = crop[0]; p->cy = crop[1]; p->cw = crop[2]; p->ch = crop[3];
    }
    p->vp = aspect > 0 ? pf_viewport(dw, dh, aspect, 1) : pf_viewport(dw, dh, p->cw, p->ch);
    p->ow = (size_t)p->vp.w; p->oh = (size_t)p->vp.h;
    if (!p->ow || !p->oh) return 0;
    const size_t cx = p->cx, cy = p->cy, cw = p->cw, ch = p->ch, ow = p->ow, oh = p->oh;
    p->down = present_fsr_down(cw, ch, ow, oh);
    if (p->down) {   // 來源裡的取樣範圍、鉗邊、四個樣本的偏移（±1/4 輸出像素），都是貼圖座標
        p->area = (fsr_down_con){{(float)cx / sw, (float)cy / sh, (float)cw / sw, (float)ch / sh},
                                 {(cx + 0.5f) / sw, (cy + 0.5f) / sh, (cx + cw - 0.5f) / sw, (cy + ch - 0.5f) / sh},
                                 {0.25f * (float)cw / ((float)sw * (float)ow), 0.25f * (float)ch / ((float)sh * (float)oh), 0, 0}};
        if (flip) { p->area.rect[1] += p->area.rect[3]; p->area.rect[3] = -p->area.rect[3]; }
    } else {         // con0 是 FsrEasuCon 的第一組：輸出像素 → 輸入像素
        p->easu = (fsr_easu_con){{(float)cw * (1.0f / (float)ow), (float)ch * (1.0f / (float)oh), 0.5f * (float)cw * (1.0f / (float)ow) - 0.5f, 0.5f * (float)ch * (1.0f / (float)oh) - 0.5f},
                                 {aa ? 0 : (int32_t)cx, aa ? 0 : (int32_t)cy, (int32_t)cw, (int32_t)ch}, {flip && !aa, 0, 0, 0}};
    }
    return 1;
}

// Geometric proof of a full-coverage first draw (pure function, unit test tests/t_cover.c): whether this draw touches every pixel of the whole block of that attachment level.
// Conditions (all must hold): the scissor covers the whole block; the viewport is exactly (0, 0, W, H) (NDC [-1,1]^2 is the whole block); some non-culled triangle, or two that share an edge and make one convex quad (nvn_cover_pair), encloses the four corners in NDC (closed containment:
// pixel centers are all inside the square, so the four corners being in the closed triangle means the whole block is inside); every vertex has w = 1 and z in [0,1] (unchanged by perspective divide and depth clipping).
// Winding: in NDC (y up) counter-clockwise is front; odd-numbered triangles of a strip have reversed vertex order. Anything unrecognized does not hold.
#pragma once
#include <math.h>

enum { NVN_COVER_TRIANGLES = 4, NVN_COVER_TRIANGLE_STRIP = 5 };   // NVNdrawPrimitive
enum { NVN_COVER_CULL_NONE = 0, NVN_COVER_CULL_FRONT = 1, NVN_COVER_CULL_BACK = 2, NVN_COVER_CULL_BOTH = 3 };   // NVNface

// The three vertices of triangle k in winding order, and twice its signed area; 0 when it is degenerate or culled
static inline int nvn_cover_tri(const float (*v)[4], int k, int prim, int cull, int front_ccw, double p[3][2], double *area) {
    int i[3] = {prim == NVN_COVER_TRIANGLES ? 3 * k : k, 0, 0}; i[1] = i[0] + 1; i[2] = i[0] + 2;
    if (prim == NVN_COVER_TRIANGLE_STRIP && (k & 1)) { int x = i[1]; i[1] = i[2]; i[2] = x; }
    for (int c = 0; c < 3; c++) { p[c][0] = v[i[c]][0]; p[c][1] = v[i[c]][1]; }
    double d = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) - (p[1][1] - p[0][1]) * (p[2][0] - p[0][0]);
    *area = d;
    if (d == 0) return 0;
    int front = front_ccw ? d > 0 : d < 0;
    return !((cull == NVN_COVER_CULL_BACK && !front) || (cull == NVN_COVER_CULL_FRONT && front));
}
// Two visible triangles with one edge in common (both ends bit-equal: the fill rule then gives every sample on it to exactly one of them) and their third vertices on
// opposite sides of it: their union is the quad a c b d. When that quad is convex and holds the four corners it holds the whole square
static inline int nvn_cover_pair(double p[3][2], double q[3][2]) {
    int mp[3] = {-1, -1, -1}, mq[3] = {-1, -1, -1}, ns = 0;
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++)
        if (mq[j] < 0 && mp[i] < 0 && p[i][0] == q[j][0] && p[i][1] == q[j][1]) { mp[i] = j; mq[j] = i; ns++; }
    if (ns != 2) return 0;
    int c = mp[0] < 0 ? 0 : mp[1] < 0 ? 1 : 2, d = mq[0] < 0 ? 0 : mq[1] < 0 ? 1 : 2, a = (c + 1) % 3, b = (c + 2) % 3;
    const double *Q[4] = {p[c], p[a], q[d], p[b]};   // around the quad
    double s = 0;
    for (int i = 0; i < 4; i++) {
        const double *A = Q[i], *B = Q[(i + 1) & 3], *D = Q[(i + 2) & 3];
        double x = (B[0] - A[0]) * (D[1] - B[1]) - (B[1] - A[1]) * (D[0] - B[0]);
        if (x == 0 || (s != 0 && (x > 0) != (s > 0))) return 0;   // not strictly convex (also: the third vertices on the same side)
        s = x;
    }
    static const double C[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (int k = 0; k < 4; k++) for (int i = 0; i < 4; i++) {
        const double *A = Q[i], *B = Q[(i + 1) & 3];
        double e = (B[0] - A[0]) * (C[k][1] - A[1]) - (B[1] - A[1]) * (C[k][0] - A[0]);
        if (s > 0 ? e < 0 : e > 0) return 0;
    }
    return 1;
}
// Whether the scissor and the viewport take the whole block (the part of the proof that needs no vertex)
// 整張深度 / 模板清除會不會結束開著的繪製遍、改由下一遍的載入動作做（回放 OP_CLEAR_DS 的規則；前瞻用，答 0 = 說不準）：
//   clears_run 0 = 條件繪製可能跳過它；has_ds 0 = 目前目標沒有深度附件，遍照樣結束；模板遮罩只蓋一部分、或裁剪沒蓋滿附件 → 在遍裡畫三角形，不結束
static inline int nvn_ds_clear_ends(int clears_run, int has_ds, unsigned stencil_mask, int has_sc, const int sc[4], long W, long H) {
    unsigned sm = stencil_mask & 0xff;
    if (!clears_run) return 0;
    if (!has_ds) return 1;
    if (sm && sm != 0xff) return 0;
    return !has_sc || (sc[0] <= 0 && sc[1] <= 0 && (long long)sc[0] + sc[2] >= W && (long long)sc[1] + sc[3] >= H);
}
static inline int nvn_cover_area(int has_vp, const float vp[4], int has_sc, const int sc[4], long W, long H) {
    if (W <= 0 || H <= 0) return 0;
    if (has_sc && !(sc[0] <= 0 && sc[1] <= 0 && (long)sc[0] + sc[2] >= W && (long)sc[1] + sc[3] >= H)) return 0;
    return !(has_vp && !(vp[0] == 0 && vp[1] == 0 && vp[2] == (float)W && vp[3] == (float)H));
}
static inline int nvn_cover(const float (*v)[4], int n, int prim, int cull, int front_ccw,
                            int has_vp, const float vp[4], int has_sc, const int sc[4], long W, long H) {
    if (n < 3 || !nvn_cover_area(has_vp, vp, has_sc, sc, W, H)) return 0;
    if (prim != NVN_COVER_TRIANGLES && prim != NVN_COVER_TRIANGLE_STRIP) return 0;
    if (cull == NVN_COVER_CULL_BOTH) return 0;
    for (int k = 0; k < n; k++)
        if (v[k][3] != 1.0f || !(v[k][2] >= 0.0f && v[k][2] <= 1.0f) || !isfinite(v[k][0]) || !isfinite(v[k][1])) return 0;
    static const double C[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    int ntri = prim == NVN_COVER_TRIANGLES ? n / 3 : n - 2;
    for (int k = 0; k < ntri; k++) {
        double P[3][2], Q[3][2], d, dq;
        if (!nvn_cover_tri(v, k, prim, cull, front_ccw, P, &d)) continue;
        const double *A = P[0], *B = P[1], *D = P[2];
        int in = 1;
        for (int c = 0; c < 4 && in; c++) {
            const double *p = C[c];
            double e0 = (B[0] - A[0]) * (p[1] - A[1]) - (B[1] - A[1]) * (p[0] - A[0]);
            double e1 = (D[0] - B[0]) * (p[1] - B[1]) - (D[1] - B[1]) * (p[0] - B[0]);
            double e2 = (A[0] - D[0]) * (p[1] - D[1]) - (A[1] - D[1]) * (p[0] - D[0]);
            in = d > 0 ? (e0 >= 0 && e1 >= 0 && e2 >= 0) : (e0 <= 0 && e1 <= 0 && e2 <= 0);
        }
        if (in) return 1;
        if (k + 1 < ntri && nvn_cover_tri(v, k + 1, prim, cull, front_ccw, Q, &dq) && nvn_cover_pair(P, Q)) return 1;
    }
    return 0;
}

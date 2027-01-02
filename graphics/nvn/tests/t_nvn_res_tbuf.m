// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 建在緩衝上的貼圖視圖不各自進駐留集（DM_NVN_RES_TBUF，nvn_mtl.m res_tbuf_covered；做法參考 nxnative fd263e30c，MIT）。期望按語義手寫：
//   開：① 緩衝已在集裡：視圖、視圖的格式視圖都不登記，也不引起 commit，緩衝被記下不可移出
//       ② 移出這樣的視圖不影響緩衝 ③ 緩衝不在集裡：視圖照舊登記 ④ 一般貼圖照舊登記
//   關：①③④ 全部照舊登記
//   反證：res_tbuf_covered 不查緩衝在不在集裡 → ③ 紅；不看 parentTexture → ① 的格式視圖紅
#include "nvn_mtl_view.h"   // nvn_mtl.m 的聲明視圖（tools/nvn_mtl_view.py），鏈 $(NVN_MTL_VIEW_LIB)

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static id<MTLBuffer> mk(void) { id<MTLBuffer> b = [g_dev newBufferWithLength:65536 options:MTLResourceStorageModeShared]; REQUIRE(b); return b; }
static id<MTLTexture> tb(id<MTLBuffer> b) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:4 mipmapped:NO];
    d.resourceOptions = b.resourceOptions; d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [b newTextureWithDescriptor:d offset:0 bytesPerRow:256]; REQUIRE(t); return t;
}
static int in_set(id r) { return [g_res_objects containsObject:r]; }

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(60);
        setenv("DM_PSO_MANIFEST", "off", 1); setenv("DM_PSO_ARCHIVE", "0", 1);
        mtl_init();
        const char *e = getenv("DM_NVN_RES_TBUF"); const int on = e && !strcmp(e, "1");
        printf("DEVICE %s backend=Metal%d on=%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4, on);
        id<MTLBuffer> b = mk(), loose = mk(); res_add(b); res_commit();
        id<MTLTexture> t = tb(b), v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint], l = tb(loose); REQUIRE(v);
        g_res_dirty = 0;
        res_add(t); res_add(v);
        CHECK(in_set(t) == !on && in_set(v) == !on, "① 緩衝已在集裡：視圖登記 %d、格式視圖登記 %d（期望 %d）", in_set(t), in_set(v), !on);
        CHECK(!!g_res_dirty == !on, "① 要不要 commit：%d（期望 %d）", !!g_res_dirty, !on);
        CHECK(!!objc_getAssociatedObject(b, &g_pool_tview_key) == on, "① 緩衝記下有視圖：期望 %d", on);
        res_commit(); res_remove(t); res_remove(v); res_commit();
        CHECK(in_set(b) && [g_res containsAllocation:b] && !in_set(t), "② 移出視圖後緩衝還在集裡");
        res_add(l); CHECK(in_set(l), "③ 緩衝不在集裡：視圖照舊登記");
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO]; d.storageMode = MTLStorageModePrivate;
        id<MTLTexture> p = [g_dev newTextureWithDescriptor:d]; res_add(p); res_commit();
        CHECK(in_set(p) && [g_res containsAllocation:p], "④ 一般貼圖照舊登記");
{ char line[4096]; alarm(20); nvn_be_res_stats(line, sizeof line); alarm(0);   // 每 300 幀印一次的統計：曾在持鎖時再取同一把鎖，整局停在第 300 幀
          CHECK(!strncmp(line, "commits ", 8), "駐留統計印得出來、不會鎖死：%.60s", line); }
                printf("%s t_nvn_res_tbuf: %u checks %u failures, backend Metal%d\n", failures ? "✗" : "✓", checks, failures, g_m3 ? 3 : 4);
        return failures != 0;
    }
}

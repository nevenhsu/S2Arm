// MetalFX 走獨立佇列（DM_NVN_DLSS_QUEUE，nvn_dlss.inc dlss_q_run）的次序單測。
// 每輪一個提交：GPU 把輸入色清成這一輪的顏色 → 求值（歷史每輪重置）→ GPU 把輸出中央拷進緩衝。ROUNDS 輪連續送出，最後才等。
// 期望（不跑被測實作就能定）：純色輸入、零運動、歷史重置，輸出就是那個純色。放大器早於輸入清除，或拷貝早於放大器，
//   讀到的會是別輪的顏色（相鄰兩輪至少差 0.25）。開關關著、或 Metal 3 時走原路，同一組期望也要成立。
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py），链 $(NVN_MTL_VIEW_LIB)

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

enum { POOL = 16 << 20, ROUNDS = 12, W = 320, H = 180 };
static size_t g_at;
static void make_texture(tex_t *t, pool_t *pool, int format, uint32_t w, uint32_t h, int image) {
    memset(t, 0, sizeof *t); t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    t->d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = format, .flags = image ? NVN_TEXTURE_FLAGS_IMAGE : 0, .width = w, .height = h, .depth = 1, .levels = 1};
    t->pool = pool; t->off = g_at; t->mem = pool->mem + g_at; nvn_tex_layout(&t->d, &t->L); nvn_be_tex_init(t);
    REQUIRE(t->L.size && g_at + t->L.size <= pool->size);
    g_at = (g_at + t->L.size + 65535) & ~(size_t)65535;
}
static float want(int r, int c) { return c == 3 ? 1.0f : (float)((r * (c + 1)) % 3 + 1) * 0.25f; }   // 相鄰兩輪每個通道都不同（c = 2 時恆為 0.25）

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
        mtl_init();
        const char *sw = getenv("DM_NVN_DLSS_QUEUE"); int queued = sw && !strcmp(sw, "1") && !g_m3;
        printf("DEVICE %s backend=Metal%d queue=%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4, queued);
        REQUIRE(dlss_class("MTLFXTemporalScalerDescriptor"));
        uint8_t *memory = NULL; REQUIRE(!posix_memalign((void **)&memory, 65536, POOL)); memset(memory, 0, POOL);
        pool_t *pool = calloc(1, sizeof *pool); REQUIRE(pool);
        *pool = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = memory, .size = POOL};
        nvn_be_pool_add(memory, POOL);
        static tex_t color, depth, motion, out;
        make_texture(&color, pool, NVN_FORMAT_RGBA16F, W, H, 0); make_texture(&depth, pool, NVN_FORMAT_DEPTH32F, W, H, 0);
        make_texture(&motion, pool, NVN_FORMAT_RG16F, W, H, 0); make_texture(&out, pool, NVN_FORMAT_RGBA16F, 2 * W, 2 * H, 1);
        id<MTLBuffer> back = [g_dev newBufferWithLength:ROUNDS * 256 options:MTLResourceStorageModeShared]; REQUIRE(back); res_add(back);
        p_dlss d; memset(&d, 0, sizeof d);
        d.tex[DLT_COLOR] = &color; d.tex[DLT_DEPTH] = &depth; d.tex[DLT_MOTION] = &motion; d.tex[DLT_OUTPUT] = &out;
        d.reset = 1; d.mv_scale[0] = d.mv_scale[1] = 1; d.pre_exposure = 1; d.out_w = 2 * W; d.out_h = 2 * H; d.network = 0x1000;
        uint64_t fence = 0;
        for (int r = 0; r < ROUNDS; r++) {
            nvn_be_sub_begin();
            p_clear_tex c; memset(&c, 0, sizeof c);
            c.tex = &color; c.value_type = CLEAR_TEX_FLOAT; c.mask = 0xf; c.r = (NVNcopyRegion){0, 0, 0, W, H, 1};
            for (int k = 0; k < 4; k++) c.c.f[k] = want(r, k);
            clear_tex(&c);
            dlss_eval(&d, sizeof d);
            [blit() copyFromTexture:tex_mtl(&out) sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(W, H, 0) sourceSize:MTLSizeMake(1, 1, 1)
                           toBuffer:back destinationOffset:(NSUInteger)r * 256 destinationBytesPerRow:256 destinationBytesPerImage:256];
            enc_close_blit();
            fence = nvn_be_sub_commit();
        }
        REQUIRE(nvn_be_wait(fence, 20000000000ull));
        CHECK(!mtl_last_commit_error(), "no command buffer error");
        CHECK(g_dlss_evals == ROUNDS && !g_dlss_skips, "evaluations %llu, skipped %llu", (unsigned long long)g_dlss_evals, (unsigned long long)g_dlss_skips);
        CHECK(atomic_load(&g_dlssq_n) == (queued ? ROUNDS : 0), "evaluations on their own queue %llu, expected %d", (unsigned long long)atomic_load(&g_dlssq_n), queued ? ROUNDS : 0);
        for (int r = 0; r < ROUNDS; r++) {
            const __fp16 *p = (const __fp16 *)((const uint8_t *)back.contents + r * 256); int ok = 1;
            for (int k = 0; k < 3; k++) ok &= fabsf((float)p[k] - want(r, k)) < 0.05f;
            CHECK(ok, "round %d: output %.3f %.3f %.3f, expected %.3f %.3f %.3f", r, (float)p[0], (float)p[1], (float)p[2], want(r, 0), want(r, 1), want(r, 2));
        }
        nvn_be_drain();
        printf("%s t_nvn_dlss_queue: %u checks %u failures, backend Metal%d\n", failures ? "✗" : "✓", checks, failures, g_m3 ? 3 : 4);
        return failures != 0;
    }
}

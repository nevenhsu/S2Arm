// 高级混合状态位的布局与语义边界（#270 N12，BlendState 高级混合组）：blend_st 长在游戏给的 NVNblendState（8 字节）里，
// 又被 PSO 键按 8 个 blend_st 原样收进去（nvn_pso_skey.h），所以只许在同一个 uint64_t 内加位：
//   · sizeof(blend_st) 必须还是 8（否则越界写游戏对象 / PSO 键布局漂移）；
//   · adv_mode 要装得下 NVN 的最大值 0x32（50），adv_overlap 要装下 0..2；
//   · adv_* 与既有的 target / src_rgb / … 互不别名。
// 纯 C，不需要 GPU、不需要起局。
#include <stdio.h>
#include <string.h>
#include "../gfx/nvn/nvn_obj.h"

int main(void) {
    int bad = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("✗ "); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

    CHECK(sizeof(blend_st) == 8, "blend_st 应为 8 字节（实际 %zu）", sizeof(blend_st));
    CHECK(sizeof(blend_st) <= sizeof(NVNblendState), "blend_st 不得大于 NVNblendState（%zu > %zu）",
          sizeof(blend_st), sizeof(NVNblendState));

    blend_st s;
    memset(&s, 0, sizeof s);
    CHECK(s.adv_mode == 0 && s.adv_overlap == 0 && s.adv_premul == 0 && s.adv_normdst == 0, "零初始化后 adv_* 应为 0");

    // adv_mode：装得下规范最大值 0x32（50），并原样读回
    s.adv_mode = 0x32;
    CHECK(s.adv_mode == 0x32, "adv_mode 存不下 0x32（读到 %u）", (unsigned)s.adv_mode);
    // adv_overlap：0..2 三个合法值
    for (unsigned v = 0; v <= 2; v++) {
        s.adv_overlap = v;
        CHECK(s.adv_overlap == v, "adv_overlap 存不下 %u（读到 %u）", v, (unsigned)s.adv_overlap);
    }

    // 互不别名：写满既有字段 + adv_*，逐项读回
    memset(&s, 0, sizeof s);
    s.target = 7; s.src_rgb = 0x12; s.dst_rgb = 0x34; s.src_a = 0x56; s.dst_a = 0x78;
    s.eq_rgb = 5; s.eq_a = 6;
    s.adv_mode = 0x2E; s.adv_overlap = 2; s.adv_premul = 1; s.adv_normdst = 1;
    CHECK(s.target == 7 && s.src_rgb == 0x12 && s.dst_rgb == 0x34 && s.src_a == 0x56 && s.dst_a == 0x78 &&
          s.eq_rgb == 5 && s.eq_a == 6, "写 adv_* 后既有 blend 字段被改（别名）");
    CHECK(s.adv_mode == 0x2E && s.adv_overlap == 2 && s.adv_premul == 1 && s.adv_normdst == 1,
          "adv_* 读回不一致（mode=%u overlap=%u premul=%u norm=%u）",
          (unsigned)s.adv_mode, (unsigned)s.adv_overlap, (unsigned)s.adv_premul, (unsigned)s.adv_normdst);

    // 反向：改既有字段不能动 adv_*
    s.src_rgb = 0x7F; s.eq_a = 1; s.target = 0;
    CHECK(s.adv_mode == 0x2E && s.adv_overlap == 2 && s.adv_premul == 1 && s.adv_normdst == 1,
          "改既有字段后 adv_* 变了");

    {   // 会不会改模板（nvn_obj.h nvn_stencil_face_writes）：3 位模板值上穷举——比较 8 种 × 三个操作各 8 种 × 读写掩码 × 深度测试开关，
        //   按 NVN 规则逐个（原值、参考值、深度过不过）算出写后值。判「不改」的状态里任何一个值变了 = 会丢写回（红）；反过来判「会改」却从没变的，只许是保守（计数打出来）
        unsigned lost = 0, spare = 0, states = 0, elided = 0;
        for (unsigned cmp = 1; cmp <= 8; cmp++) for (unsigned op = 0; op < 512; op++) for (unsigned mk = 0; mk < 64; mk++) for (int dt = 0; dt < 2; dt++) {
            const unsigned f = (op & 7) + 1, zf = (op >> 3 & 7) + 1, zp = (op >> 6) + 1, wm = mk & 7, rm = mk >> 3; int changed = 0;
            for (unsigned v = 0; v < 8 && !changed; v++) for (unsigned ref = 0; ref < 8 && !changed; ref++) for (int zpass = dt ? 0 : 1; zpass < 2; zpass++) {
                const unsigned a = ref & rm, b = v & rm;
                const int pass = cmp == 1 ? 0 : cmp == 2 ? a < b : cmp == 3 ? a == b : cmp == 4 ? a <= b : cmp == 5 ? a > b : cmp == 6 ? a != b : cmp == 7 ? a >= b : 1;
                const unsigned o = !pass ? f : zpass ? zp : zf;
                const unsigned n = o == 1 ? v : o == 2 ? 0 : o == 3 ? ref : o == 4 ? (v < 7 ? v + 1 : 7) : o == 5 ? (v ? v - 1 : 0) : o == 6 ? ~v & 7 : o == 7 ? (v + 1) & 7 : (v - 1) & 7;
                if (((v & ~wm) | (n & wm)) != v) changed = 1;
            }
            const int w = nvn_stencil_face_writes(wm, rm, cmp, f, zf, zp, dt);
            states++; lost += !w && changed; spare += w && !changed; elided += !w;
        }
        CHECK(NVN_STENCIL_FUNC_ALWAYS == 8 && NVN_STENCIL_FUNC_EQUAL == 3 && NVN_STENCIL_OP_REPLACE == 3, "模板枚举值与穷举用的编号不同");
        CHECK(!lost, "模板：%u 个状态判成不改却会改（写回会被省掉）", lost);
        CHECK(elided * 8 > states, "模板：%u 个状态里只有 %u 个判成不改", states, elided);
        ds_st d; memset(&d, 0, sizeof d); d.dw = 1; d.df = NVN_DEPTH_FUNC_ALWAYS;
        CHECK(!nvn_depth_writes(d), "深度测试关着时不写深度"); d.dt = 1; CHECK(nvn_depth_writes(d), "深度测试与写入都开：会写");
        d.df = NVN_DEPTH_FUNC_NEVER; CHECK(!nvn_depth_writes(d), "深度比较恒不过：不写");
        printf("  模板写入判定：%u 个状态，不改 %u，保守判成会改 %u\n", states, elided, spare);
    }
    {   // 深度 / 模板状态缓存键（nvn_obj.h nvn_dss_key_of，#2393）：Metal 描述里不出现的东西不许让键不同，出现的必须让键不同
        uint32_t vm[2] = {0xff, 0xff}, wm[2] = {0xff, 0xff}, vm2[2] = {0x0f, 0xff}, wm2[2] = {0x12, 0x34};
        ds_st a; memset(&a, 0, sizeof a); a.dt = 1; a.dw = 1; a.df = 4;   // 深度测试开、模板关
        ds_st b = a; uint64_t raw; memcpy(&raw, &b, 8); raw |= 0xABCDull << 40; memcpy(&b, &raw, 8);   // 只改 25 位填充
        ds_st c = a; c.sf_f = 3; c.zpass_b = 5;                                                     // 模板关着时改模板字段
        nvn_dss_key ka = nvn_dss_key_of(a, vm, wm, 1, 1), kb = nvn_dss_key_of(b, vm, wm, 1, 1), kc = nvn_dss_key_of(c, vm2, wm2, 1, 1);
        CHECK(!memcmp(&ka, &kb, sizeof ka), "dss 键：只差填充位的两份状态键不同");
        CHECK(!memcmp(&ka, &kc, sizeof ka), "dss 键：模板关着时模板字段 / 掩码不同，键却不同");
        ds_st d = a; d.dt = 0; ds_st e = d; e.df = 7; e.dw = 0;                                   // 深度测试关：比较函数 / 写入不进键
        nvn_dss_key kd = nvn_dss_key_of(d, vm, wm, 1, 0), ke = nvn_dss_key_of(e, vm, wm, 1, 0);
        CHECK(!memcmp(&kd, &ke, sizeof kd), "dss 键：深度测试关着时比较函数 / 写入不同，键却不同");
        nvn_dss_key kf = nvn_dss_key_of(a, vm, wm, 0, 0), kg = nvn_dss_key_of(d, vm, wm, 1, 1);  // 本遍没深度附件 = 与深度测试关同一个描述
        CHECK(!memcmp(&kf, &kg, sizeof kf), "dss 键：本遍没有深度附件时深度字段仍进了键");
        ds_st f = a; f.df = 5; nvn_dss_key kh = nvn_dss_key_of(f, vm, wm, 1, 1);                   // 生效字段变了：键必须变
        CHECK(memcmp(&ka, &kh, sizeof ka), "dss 键：深度比较函数不同，键却相同");
        ds_st g = a; g.st = 1; g.sf_f = 3; nvn_dss_key ki = nvn_dss_key_of(g, vm, wm, 1, 1), kj = nvn_dss_key_of(g, vm2, wm, 1, 1);
        CHECK(memcmp(&ki, &kj, sizeof ki) && memcmp(&ki, &ka, sizeof ki), "dss 键：模板开着时读掩码 / 模板开关不同，键却相同");
    }
    printf("%s t_nvn_blend：blend_st %zu 字节，adv_* 与既有字段不别名、范围可容纳；深度 / 模板状态键只含生效字段\n",
           bad ? "✗" : "✓", sizeof(blend_st));
    return bad != 0;
}

// 预先编译（nvn_mtl.m nvn_pso_precompile，Mac）：不开游戏把整张清单编进本机归档，随时能停、下次接着编，进度记在 precompile.json。
// 夹具同 t_nvn_pso_prebuild：兜底目录里一支顶点着色器（GL / near=0 两个入口），随包种子 3 行（只差一项状态）。每次都在子进程里跑（一个进程只建一次图形层）。
//   ① 没记过深度模式、归档是空的：分不出，两种都编——6 条真现编，done = total = 6，modes 2
//   ② 之后开一局（near=0）：全从归档取、0 条现编；state 改记成这一局的：done 3 / 3，depth zero
//   ③ 随包种子多一行（游戏更新，seed 对不上）再预先编译：仍只编记着的那一种深度模式——4 行、真现编 1
//   ④ 一开始就收到停：回 2，phase paused，进度不倒退（同一份清单上次 4 / 4 → 仍是 4）
//   ④b 停下时记着编到第几条、清单没变：从那条接着编，前面的不再碰（归档清空后仍只编剩下的 1 条）
//   ⑥ 整张编完之后开一局（pc_ready）：清单一行都不跑；游戏登记到这支着色器才取它的行，全从归档取
//   ⑦ 编完之后本机清单又录了新的一行：开局只编这一行，记下清单的新大小
//   ⑧ 没有 fn 的旧记录（归档里没存特化函数）：不算编完，这一局照旧跑整张，跑完补上 fn
//   ⑨ 特化函数、从源码现编的库：第一个进程编、存，第二个进程直接取；库内容换了、键没换：不取旧的
//   ⑩ 编完之后删掉每个键都已被更新的批取代的批文件；还有键在用的、收到停的那次、索引空着的都不删
//   ⑪ 编完之后批文件被人删掉一个：开局不再当整张编完，再预先编译把少的补回来；索引被删同理
//   ⑤ 系统 / 清单换了（seed 对不上）：从 0 数，深度模式照旧记着
#include "nvn_mtl_view.h"
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
static unsigned checks, fails;
#define REQUIRE(...) do { if (!(__VA_ARGS__)) { fprintf(stderr, "FAIL setup %s:%d %s\n", __FILE__, __LINE__, #__VA_ARGS__); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
const char *s2a_dsh_xfp(void) { return "0123456789abcdef"; }
static NSString *const vertex_source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "float4 pos(uint i) { const float2 p[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)}; return float4(p[i], 0, 1); }\n"
    "vertex V plain(uint i [[vertex_id]]) { return {pos(i)}; }\n"
    "vertex V zero(uint i [[vertex_id]]) { V v = {pos(i)}; v.p.z = 0.5; return v; }\n";
static NSString *const F = @"f0f0f0f0f0f0f0f0";
static NSString *seed_of(int n) {
    NSMutableString *s = [NSMutableString stringWithString:@"# seed\n"];
    const int fmt[4] = {MTLPixelFormatInvalid, MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float};
    for (int i = 0; i < n; i++) { pso_skey sk; memset(&sk, 0, sizeof sk); snprintf(sk.vs, sizeof sk.vs, "%s_b", F.UTF8String); sk.k.cfmt[0] = fmt[i];
        char hx[sizeof sk * 2 + 1]; pso_skey_hex(&sk, hx); [s appendFormat:@"R\t%s\n", hx]; }
    return s;
}
static void env_for(NSString *root) {
    setenv("DM_NVN_SHMAP", [root stringByAppendingPathComponent:@"shader_map.tsv"].fileSystemRepresentation, 1);
    setenv("DM_MSL_DIR", root.fileSystemRepresentation, 1);
    setenv("DM_MSL_FALLBACK", [root stringByAppendingPathComponent:@"fallback"].fileSystemRepresentation, 1);
    setenv("DM_PSO_USER", [root stringByAppendingPathComponent:@"wire/G/pso_user.tsv"].fileSystemRepresentation, 1);
    setenv("S2A_PROGRESS", [root stringByAppendingPathComponent:@"progress"].fileSystemRepresentation, 1);
    setenv("DM_PSO_PREPARE_MAX_MS", "0", 1); unsetenv("DM_PSO_MANIFEST"); unsetenv("DM_PSO_ARCHIVE"); unsetenv("DM_SAVE");
}
// ⑥⑦：回码 1 = 没走 pc_ready；2 = 开局那段多建了；4 = 登记之后没取齐；8 = 有真现编以外的；16 = 拉取基础管线该不该取判错；其余低位见用处
static int child_ready(int fresh) {
    mtl_init(); nvn_be_set_depth_zero(1); shmap_load(); int bad = 0;
    for (int i = 0; i < 3000 && atomic_load(&g_warm_running); i++) usleep(10000);
    if (!atomic_load(&g_pc_ready) || g_pc_sweep != fresh) bad |= 1;
    if ((int)g_warm_rps != fresh) bad |= 2;
    NSArray *pair = [g_wu_pairs.allKeys.firstObject componentsSeparatedByString:@"|"];   // 清单里有的一对不再另取拉取基础管线；没有的照旧
    if (pair.count != 2 || !pc_ready_pair(pair[0], pair[1]) || pc_ready_pair(pair[0], @"0123456789abcdef_b")) bad |= 16;
    warm_bump_stage([F stringByAppendingString:@"_b"].UTF8String);
    for (int i = 0; i < 500 && (int)g_warm_rps < 4 + fresh; i++) usleep(10000);
    if ((int)g_warm_rps != 4 + fresh) bad |= 4;
    if ((int)atomic_load(&g_par_compiled) != fresh) bad |= 8;
    atomic_store(&g_cur_frame, 1); usleep(2500000); par_seal_all(0);
    return bad;
}
// ⑨：回码 = 特化函数取到 | 现特化 << 1 | 库取到 << 2 | 库存下 << 3 | 画得出管线 << 4
static int child_fn(int variant) {
    mtl_init(); nvn_be_set_depth_zero(1); shmap_load(); pc_tiny();
    for (int i = 0; i < 3000 && atomic_load(&g_warm_running); i++) usleep(10000);
    uint64_t h0 = atomic_load(&g_parf_hit), m0 = atomic_load(&g_parf_made), l0 = atomic_load(&g_parl_hit), k0 = atomic_load(&g_parl_made); NSError *e = nil;
    NSString *src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nconstant float c [[function_constant(0)]];\nkernel void k(device float *o [[buffer(0)]]) { o[0] = c * %d.0f; }\n", variant];
    par_write_in_place = 1; id<MTLLibrary> l = s2a_src_lib(g_dev, src, dm_msl_opts(), &e); float c = 3;
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new]; [cv setConstantValue:&c type:MTLDataTypeFloat atIndex:0];
    id<MTLFunction> f = fn_spec_k(l, @"k", cv, @"t|k|3", &e); par_write_in_place = 0;
    id<MTLComputePipelineState> ps = f ? [g_dev newComputePipelineStateWithFunction:f error:&e] : nil; int drawn = 0;
    if (ps) { id<MTLBuffer> b = [g_dev newBufferWithLength:16 options:MTLResourceStorageModeShared]; id<MTLCommandBuffer> cb = [[g_dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> en = [cb computeCommandEncoder];
        [en setComputePipelineState:ps]; [en setBuffer:b offset:0 atIndex:0]; [en dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)]; [en endEncoding]; [cb commit]; [cb waitUntilCompleted];
        drawn = *(float *)b.contents == 3.0f * (float)variant; }
    par_seal_all(0);
    return (atomic_load(&g_parf_hit) > h0) | (atomic_load(&g_parf_made) > m0) << 1 | (atomic_load(&g_parl_hit) > l0) << 2 | (atomic_load(&g_parl_made) > k0) << 3 | drawn << 4;
}
// 子进程：回码 = 预先编译的回码 × 16 + 真现编条数（≤ 15）
static int child(NSString *root, const char *how) {
    env_for(root); int rc = 0;
    if (!strncmp(how, "ready", 5)) return child_ready(atoi(how + 5));
    if (!strncmp(how, "fn", 2)) return child_fn(atoi(how + 2));
    if (!strcmp(how, "play")) {
        mtl_init(); nvn_be_set_depth_zero(1); shmap_load();
        for (int i = 0; i < 3000 && atomic_load(&g_warm_running); i++) usleep(10000);
        atomic_store(&g_cur_frame, 1); usleep(2500000);   // 出过一帧：进度记录记下这局的深度模式
    } else { if (!strcmp(how, "stop")) atomic_store(&g_pc_stop, 1); rc = nvn_pso_precompile(); }
    return rc * 16 + (int)atomic_load(&g_par_compiled);
}
static int run(const char *self, NSString *root, const char *how) {
    char *argv[] = {(char *)self, "--child", (char *)root.fileSystemRepresentation, (char *)how, NULL}; pid_t pid; int st = 0;
    if (posix_spawn(&pid, self, NULL, NULL, argv, environ) || waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static NSDictionary *state(NSString *root) {
    NSData *d = [NSData dataWithContentsOfFile:[root stringByAppendingPathComponent:@"wire/G/precompile.json"]];
    return d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
}
static int is(NSDictionary *s, const char *phase, long done, long total, int modes, const char *depth) {
    return [s[@"phase"] isEqual:@(phase)] && [s[@"done"] longValue] == done && [s[@"total"] longValue] == total && [s[@"modes"] intValue] == modes && [s[@"depth"] isEqual:@(depth)];
}
int main(int argc, char **argv) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "--child")) return child(@(argv[2]), argv[3]);
    char tmp[] = "/tmp/t_nvn_pso_precompile_XXXXXX"; REQUIRE(mkdtemp(tmp)); NSString *root = @(tmp); NSFileManager *fm = NSFileManager.defaultManager;
    for (NSString *d in @[@"fallback", @"wire/G", @"b-" DMSH_CHAIN]) REQUIRE([fm createDirectoryAtPath:[root stringByAppendingPathComponent:d] withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([@"original\t0\tvertex\t1111111111111111\n" writeToFile:[root stringByAppendingPathComponent:@"shader_map.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    REQUIRE([vertex_source writeToFile:[root stringByAppendingFormat:@"/fallback/%@_b.metal", F] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSDictionary *j = @{@"chain": @DMSH_CHAIN, @"xfp": @"0123456789abcdef", @"route": @"B", @"stage": @"vs", @"bindings": @[], @"entry": @"plain", @"entry_z": @"zero"};
    REQUIRE([[NSJSONSerialization dataWithJSONObject:j options:0 error:nil] writeToFile:[root stringByAppendingFormat:@"/fallback/%@_b.json", F] atomically:YES]);
    NSString *seed = [root stringByAppendingPathComponent:@"pso_manifest.tsv"];
    REQUIRE([seed_of(3) writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    int rc = run(argv[0], root, "compile"); NSDictionary *s = state(root);
    VERIFY(rc == 6 && is(s, "done", 6, 6, 2, ""), "① 分不出深度模式：两种都编，回码 %d（期望 0×16+6），%s", rc, s.description.UTF8String);
    NSString *pr = [NSString stringWithContentsOfFile:[root stringByAppendingPathComponent:@"progress"] encoding:NSUTF8StringEncoding error:nil];
    VERIFY([pr containsString:@"\t画面预先编译\t6\t6\n"], "① 进度文件最后是 6 / 6");
    rc = run(argv[0], root, "play"); s = state(root);
    VERIFY(rc == 0 && is(s, "done", 3, 3, 1, "zero"), "② 开局全从归档取，记下深度模式：真现编 %d，%s", rc, s.description.UTF8String);
    REQUIRE([seed_of(4) writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    rc = run(argv[0], root, "compile"); s = state(root);
    VERIFY(rc == 1 && is(s, "done", 4, 4, 1, "zero"), "③ 清单换了（游戏更新）：只编记着的深度模式、只编新的那条：回码 %d（期望 1），%s", rc, s.description.UTF8String);
    NSString *user = [root stringByAppendingPathComponent:@"wire/G/pso_user.tsv"], *rec = [root stringByAppendingPathComponent:@"wire/G/precompile.json"];
    rc = run(argv[0], root, "ready0"); s = state(root);
    VERIFY(rc == 0 && is(s, "done", 4, 4, 1, "zero") && [s[@"fn"] intValue] == 1, "⑥ 编完之后开一局：清单不重跑、登记才取，回码 %d（期望 0），%s", rc, s.description.UTF8String);
    { pso_skey sk; memset(&sk, 0, sizeof sk); snprintf(sk.vs, sizeof sk.vs, "%s_b", F.UTF8String); sk.k.cfmt[0] = MTLPixelFormatR32Float; char hx[sizeof sk * 2 + 1]; pso_skey_hex(&sk, hx);
      REQUIRE([[NSString stringWithFormat:@"R\t%s\n", hx] writeToFile:user atomically:YES encoding:NSUTF8StringEncoding error:nil]); }
    rc = run(argv[0], root, "ready1"); s = state(root); { struct stat st; REQUIRE(!stat(user.fileSystemRepresentation, &st));
      VERIFY(rc == 0 && is(s, "done", 5, 5, 1, "zero") && [s[@"user"] longLongValue] == st.st_size, "⑦ 新录的一行：开局就编它、别的照旧登记才取，回码 %d（期望 0），%s", rc, s.description.UTF8String); }
    NSMutableDictionary *m = [s mutableCopy]; [m removeObjectForKey:@"fn"]; REQUIRE([[NSJSONSerialization dataWithJSONObject:m options:0 error:nil] writeToFile:rec atomically:YES]);
    rc = run(argv[0], root, "ready0"); s = state(root);
    VERIFY((rc & 1) && is(s, "done", 5, 5, 1, "zero") && [s[@"fn"] intValue] == 1, "⑧ 没有 fn 的旧记录：照旧跑整张，跑完补上，回码 %d（最低位期望 1），%s", rc, s.description.UTF8String);
    rc = run(argv[0], root, "fn2"); VERIFY(rc == (2 | 8 | 16), "⑨ 第一个进程：现特化、现编库都存下，回码 %d（期望 26）", rc);
    rc = run(argv[0], root, "fn2"); VERIFY(rc == (1 | 4 | 16), "⑨ 第二个进程：都直接取到、算得对，回码 %d（期望 21）", rc);
    rc = run(argv[0], root, "fn5"); VERIFY(rc == (2 | 8 | 16), "⑨ 库换了、键没换：不取旧的、算得对，回码 %d（期望 26）", rc);
    REQUIRE([fm removeItemAtPath:user error:nil]); m = [state(root) mutableCopy]; m[@"user"] = @0; m[@"done"] = m[@"total"] = @4; REQUIRE([[NSJSONSerialization dataWithJSONObject:m options:0 error:nil] writeToFile:rec atomically:YES]);
    rc = run(argv[0], root, "stop"); s = state(root);
    VERIFY(rc == 32 && is(s, "paused", 4, 4, 1, "zero"), "④ 收到停：回码 %d（期望 2×16），%s", rc, s.description.UTF8String);
    m = [s mutableCopy]; m[@"next"] = @3; m[@"done"] = @3; NSString *pl = [root stringByAppendingPathComponent:@"wire/G/pipelines"];
    REQUIRE([[NSJSONSerialization dataWithJSONObject:m options:0 error:nil] writeToFile:[root stringByAppendingPathComponent:@"wire/G/precompile.json"] atomically:YES]);
    for (NSString *f in [fm contentsOfDirectoryAtPath:pl error:nil]) if (![f isEqual:@"identity.json"]) REQUIRE([fm removeItemAtPath:[pl stringByAppendingPathComponent:f] error:nil]);
    rc = run(argv[0], root, "compile"); s = state(root);
    VERIFY(rc == 1 && is(s, "done", 4, 4, 1, "zero") && !s[@"next"], "④b 从上次停的那条接着编：回码 %d（期望 1），%s", rc, s.description.UTF8String);
    {   // ⑩
        NSString *ix = [pl stringByAppendingPathComponent:@"batches.tsv"], *idx = [NSString stringWithContentsOfFile:ix encoding:NSUTF8StringEncoding error:nil];
        NSArray *c = [[idx componentsSeparatedByString:@"\n"].firstObject componentsSeparatedByString:@"\t"]; REQUIRE(c.count == 2);
        NSString *(^at)(NSString *) = ^(NSString *f) { return [pl stringByAppendingPathComponent:f]; };
        NSString *old = @"batch-0-1.metalarchive", *mixed = @"batch-0-2.metalarchive", *orphan = @"batch-0-3.metalarchive";
        for (NSString *f in @[old, mixed, orphan]) REQUIRE([fm copyItemAtPath:at(c[1]) toPath:at(f) error:nil]);
        NSString *full = [NSString stringWithFormat:@"%@\t%@\n%@\t%@\nother\t%@\n%@", c[0], old, c[0], mixed, mixed, idx];
        int (^has)(NSString *) = ^(NSString *f) { return (int)[fm fileExistsAtPath:at(f)]; };
        REQUIRE([full writeToFile:ix atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        rc = run(argv[0], root, "stop"); VERIFY(rc == 32 && has(old) && has(mixed) && has(orphan), "⑩ 收到停：一份都不删，回码 %d", rc);
        REQUIRE([@"" writeToFile:ix atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        m = [state(root) mutableCopy]; m[@"next"] = @4; m[@"phase"] = @"paused"; REQUIRE([[NSJSONSerialization dataWithJSONObject:m options:0 error:nil] writeToFile:rec atomically:YES]);   // 一条都不编：索引保持空
        rc = run(argv[0], root, "compile"); VERIFY(rc == 0 && has(old) && has(mixed) && has(orphan) && has(c[1]), "⑩ 索引是空的：一份都不删，回码 %d", rc);
        REQUIRE([full writeToFile:ix atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        rc = run(argv[0], root, "compile"); VERIFY(!has(old) && !has(orphan) && has(mixed) && has(c[1]), "⑩ 编完：被取代的、没人指的删掉，还有键在用的留着，回码 %d", rc);
        rc = run(argv[0], root, "compile"); VERIFY(rc == 0 && is(state(root), "done", 4, 4, 1, "zero"), "⑩ 删完再来一遍：全从归档取，真现编 %d（期望 0）", rc);
    }
    {   // ⑪
        s = state(root); REQUIRE([s[@"batches"] longValue] > 0);
        NSString *one = nil; for (NSString *f in [fm contentsOfDirectoryAtPath:pl error:nil]) if ([f hasPrefix:@"batch-"] && ![f hasPrefix:@"batch-0-"]) one = f;
        REQUIRE([fm removeItemAtPath:[pl stringByAppendingPathComponent:one] error:nil]);
        rc = run(argv[0], root, "ready0"); VERIFY(rc & 1, "⑪ 少了一个批文件：开局不当整张编完，回码 %d（最低位期望 1）", rc);
        rc = run(argv[0], root, "compile"); s = state(root); VERIFY(is(s, "done", 4, 4, 1, "zero") && [s[@"batches"] longValue] > 0, "⑪ 再预先编译：编完，%s", s.description.UTF8String);
        rc = run(argv[0], root, "ready0"); VERIFY(rc == 0, "⑪ 补齐之后开局照旧登记才取，回码 %d（期望 0）", rc);
        REQUIRE([fm removeItemAtPath:[pl stringByAppendingPathComponent:@"batches.tsv"] error:nil]);
        rc = run(argv[0], root, "compile"); VERIFY(rc == 4 && is(state(root), "done", 4, 4, 1, "zero"), "⑪ 索引没了：4 条重编，回码 %d（期望 4）", rc);
    }
    REQUIRE([seed_of(2) writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    rc = run(argv[0], root, "stop"); s = state(root);
    VERIFY([s[@"done"] longValue] == 0 && [s[@"phase"] isEqual:@"paused"] && [s[@"depth"] isEqual:@"zero"], "⑤ 清单换了从 0 数：回码 %d，%s", rc, s.description.UTF8String);
    printf("%s t_nvn_pso_precompile：%u 项，%u 项失败\n", fails ? "✗" : "✓", checks, fails);
    [fm removeItemAtPath:root error:nil];
    return fails ? 1 : 0;
} }

// 预先编译（nvn_mtl.m nvn_pso_precompile，Mac）：不开游戏把整张清单编进本机归档，随时能停、下次接着编，进度记在 precompile.json。
// 夹具同 t_nvn_pso_prebuild：兜底目录里一支顶点着色器（GL / near=0 两个入口），随包种子 3 行（只差一项状态）。每次都在子进程里跑（一个进程只建一次图形层）。
//   ① 没记过深度模式、归档是空的：分不出，两种都编——6 条真现编，done = total = 6，modes 2
//   ② 之后开一局（near=0）：全从归档取、0 条现编；state 改记成这一局的：done 3 / 3，depth zero
//   ③ 随包种子多一行再预先编译：只编记着的那一种深度模式——4 行、真现编 1
//   ④ 一开始就收到停：回 2，phase paused，进度不倒退（同一份清单上次 4 / 4 → 仍是 4）
//   ④b 停下时记着编到第几条、清单没变：从那条接着编，前面的不再碰（归档清空后仍只编剩下的 1 条）
//   ⑤ 系统 / 清单换了（seed 对不上）：从 0 数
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
// 子进程：回码 = 预先编译的回码 × 16 + 真现编条数（≤ 15）
static int child(NSString *root, const char *how) {
    env_for(root); int rc = 0;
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
    NSMutableDictionary *m = [s mutableCopy]; { struct stat st; REQUIRE(!stat(seed.fileSystemRepresentation, &st)); m[@"seed"] = [NSString stringWithFormat:@"%lld:%ld", (long long)st.st_size, (long)st.st_mtimespec.tv_sec]; }
    REQUIRE([[NSJSONSerialization dataWithJSONObject:m options:0 error:nil] writeToFile:[root stringByAppendingPathComponent:@"wire/G/precompile.json"] atomically:YES]);
    rc = run(argv[0], root, "compile"); s = state(root);
    VERIFY(rc == 1 && is(s, "done", 4, 4, 1, "zero"), "③ 只编记着的深度模式、只编新的那条：回码 %d（期望 1），%s", rc, s.description.UTF8String);
    rc = run(argv[0], root, "stop"); s = state(root);
    VERIFY(rc == 32 && is(s, "paused", 4, 4, 1, "zero"), "④ 收到停：回码 %d（期望 2×16），%s", rc, s.description.UTF8String);
    m = [s mutableCopy]; m[@"next"] = @3; m[@"done"] = @3; NSString *pl = [root stringByAppendingPathComponent:@"wire/G/pipelines"];
    REQUIRE([[NSJSONSerialization dataWithJSONObject:m options:0 error:nil] writeToFile:[root stringByAppendingPathComponent:@"wire/G/precompile.json"] atomically:YES]);
    for (NSString *f in [fm contentsOfDirectoryAtPath:pl error:nil]) if (![f isEqual:@"identity.json"]) REQUIRE([fm removeItemAtPath:[pl stringByAppendingPathComponent:f] error:nil]);
    rc = run(argv[0], root, "compile"); s = state(root);
    VERIFY(rc == 1 && is(s, "done", 4, 4, 1, "zero") && !s[@"next"], "④b 从上次停的那条接着编：回码 %d（期望 1），%s", rc, s.description.UTF8String);
    REQUIRE([seed_of(2) writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    rc = run(argv[0], root, "stop"); s = state(root);
    VERIFY([s[@"done"] longValue] == 0 && [s[@"phase"] isEqual:@"paused"], "⑤ 清单换了从 0 数：回码 %d，%s", rc, s.description.UTF8String);
    printf("%s t_nvn_pso_precompile：%u 项，%u 项失败\n", fails ? "✗" : "✓", checks, fails);
    [fm removeItemAtPath:root error:nil];
    return fails ? 1 : 0;
} }

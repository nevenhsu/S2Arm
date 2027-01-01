// 右上角的数字（macos/perf_brief.m，#2207；01-01 改版）离屏单测：真建 NSView，核每一项开关出什么内容、位置、鼠标穿透、上屏计时开关，和编译进度的写法。
//   数字来自 runtime/src/hud.c（t_hud 核过）和引擎的预先编译进度，这里桩成固定值；画面是 SwiftUI 库（InGameUI），这里只核送过去的内容。期望按需求手写。
#import <AppKit/AppKit.h>
#include <stdio.h>
#import "../perf_brief.h"
#import "../ingame_panel.h"
#include "../../runtime/include/s2a_hud.h"
#include "../../graphics/nvn/gfx/nvn/s2a_warm.h"

static int g_set = -1, g_fails, g_sent, g_state = 1;
static s2a_hud_nums g_nums = {60, 0, 1.25};
static s2a_warm_state g_warm = {.phase = WARM_BG, .total = 52470, .done = 27280, .rate = 20};
void s2a_hud_brief_set(int on) { g_set = on; }
void s2a_hud_numbers(s2a_hud_nums *o) { *o = g_nums; }
int s2a_warm_progress(s2a_warm_state *o) { *o = g_warm; return 1; }
int s2a_precompile_progress(long *done, long *total) { *done = 27280; *total = 52470; return g_state; }
NSString *s2a_mac_cheat_text(NSString *key, NSString *fallback) { (void)key; return fallback; }
NSString *s2a_mac_cheat_language(void) { return @"en"; }
NSView *s2a_ingame_make(NSString *kind, NSDictionary *config, void (^event)(NSDictionary *)) {
    (void)kind; (void)config; (void)event; NSView *v = [NSView new]; v.translatesAutoresizingMaskIntoConstraints = NO;
    [v.widthAnchor constraintEqualToConstant:128].active = YES; [v.heightAnchor constraintEqualToConstant:30].active = YES; return v;
}
void s2a_ingame_update(NSView *view, NSDictionary *state) { (void)view; (void)state; g_sent++; }

static void ck(const char *what, BOOL ok, id got) { printf("%s %s%s%s\n", ok ? "✓" : "✗", what, got ? " → " : "", got ? [got description].UTF8String : ""); g_fails += !ok; }
static NSArray<NSView *> *briefs(NSView *v) { return [v.subviews filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSView *s, id b) { (void)b; return [s.accessibilityIdentifier isEqual:@"hud.brief"]; }]]; }

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)];
        ck("关着时没有浮层", briefs(view).count == 0 && s2a_perf_brief_refresh() == nil, nil);
        s2a_perf_brief_apply(view, S2APerfFPS);
        NSDictionary *d = s2a_perf_brief_refresh();
        ck("只开帧率：一枚，只有帧率", briefs(view).count == 1 && [d isEqual:(@{@"fps": @"60 fps", @"rows": @[]})], d);
        ck("开帧率：上屏计时打开", g_set == 1, nil);
        [view layoutSubtreeIfNeeded]; NSRect f = briefs(view).firstObject.frame;
        ck("位置：右上角，距右、上各 8 点", fabs(NSMaxX(f) - 632) < 0.5 && fabs(NSMaxY(f) - 352) < 0.5 && f.size.width > 20, NSStringFromRect(f));
        ck("点数字的位置：鼠标落到下面的画面", [view hitTest:NSMakePoint(NSMidX(f), NSMidY(f))] == view, nil);
        int sent = g_sent; s2a_perf_brief_refresh(); ck("内容没变不重画", g_sent == sent, nil);
        g_nums.mid = 60; d = s2a_perf_brief_refresh();
        ck("补帧时写出游戏自己的帧数", [d[@"fps"] isEqual:@"120 fps · game 60"], d[@"fps"]); g_nums.mid = 0;
        s2a_perf_brief_apply(view, S2APerfFPS | S2APerfMemory | S2APerfCompile); d = s2a_perf_brief_refresh();
        ck("三项都开：仍只一枚，内存和编译各一行，编译不进位", briefs(view).count == 1 && [d[@"rows"] isEqual:(@[@[@"Memory", @"1.2 GB"], @[@"Compiling", @"51%"]])], d);
        s2a_perf_brief_apply(view, S2APerfMemory); ck("不看帧率：上屏计时关", g_set == 0 && !s2a_perf_brief_refresh()[@"fps"], nil);
        s2a_perf_brief_apply(view, S2APerfCompile);
        for (g_state = 0; g_state <= 2; g_state += 2) ck(g_state ? "暂停着：没有编译那一行" : "编完：没有编译那一行", [s2a_perf_brief_refresh()[@"rows"] count] == 0, nil);
        g_state = 2;
        NSDictionary *info = s2a_perf_compile_info();
        ck("面板：暂停着写明", [info[@"detail"] isEqual:@"27,280 / 52,470 items · paused"], info);
        g_state = 1; info = s2a_perf_compile_info();
        ck("面板：编译中写百分比、几项、约几分", [info[@"title"] isEqual:@"Precompile 51%"] && [info[@"detail"] isEqual:@"27,280 / 52,470 items · about 21 min left"], info);
        g_state = 0; ck("面板：没有进度也没编完，不出", s2a_perf_compile_info() == nil, nil);
        g_warm.phase = WARM_DONE; info = s2a_perf_compile_info();
        ck("面板：编完写总数", [info isEqual:(@{@"title": @"Precompiled", @"detail": @"52,470 items in all"})], info);
        s2a_perf_brief_apply(view, 0); ck("全关：浮层去掉、计时关", briefs(view).count == 0 && s2a_perf_brief_refresh() == nil && g_set == 0, nil);
        s2a_perf_brief_apply(nil, S2APerfFPS); ck("没有游戏画面时开：不建浮层、计时不开", s2a_perf_brief_refresh() == nil && g_set == 0, nil);
    }
    printf("%s t_perf_brief：不通 %d\n", g_fails ? "✗" : "✓", g_fails);
    return g_fails ? 1 : 0;
}

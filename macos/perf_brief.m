// 画面右上角的数字（约定见 perf_brief.h）：每 0.5 秒刷新（开菜单 / 拖窗时也刷新），内容没变就不重画。
//   不接鼠标：点画面照旧锁视角；它是 NSView，游戏纹理读回（截图 / 存帧）不含它。
#import "perf_brief.h"
#import "ingame_panel.h"
#include "../runtime/include/s2a_hud.h"
#include "../graphics/nvn/gfx/nvn/s2a_warm.h"
// 直连后端提供（graphics/nvn/gfx/nvn/nvn_mtl.m）；没链进来时不出编译进度
int s2a_precompile_progress(long *done, long *total) __attribute__((weak_import));

static NSString *const kKeys[3] = {@"S2APerfHUD", @"S2APerfHUDMem", @"S2APerfHUDCompile"};
S2APerfItems s2a_perf_items(void) {
    S2APerfItems items = 0;
    for (int i = 0; i < 3; i++) if ([NSUserDefaults.standardUserDefaults boolForKey:kKeys[i]]) items |= 1u << i;
    return items;
}
void s2a_perf_set(S2APerfItems item, BOOL on) { for (int i = 0; i < 3; i++) if (item & (1u << i)) [NSUserDefaults.standardUserDefaults setBool:on forKey:kKeys[i]]; }

static NSString *number(double value, NSNumberFormatterStyle style, int digits) {
    static NSNumberFormatter *f; if (!f) { f = [NSNumberFormatter new]; f.locale = [NSLocale localeWithLocaleIdentifier:s2a_mac_cheat_language()]; }
    f.numberStyle = style; f.minimumFractionDigits = f.maximumFractionDigits = digits; f.roundingMode = digits ? NSNumberFormatterRoundHalfEven : NSNumberFormatterRoundDown;
    return [f stringFromNumber:@(value)];
}
static NSString *fill(NSString *format, NSString *a, NSString *b) {
    return [[format stringByReplacingOccurrencesOfString:@"%1$@" withString:a] stringByReplacingOccurrencesOfString:@"%2$@" withString:b ?: @""];
}
static NSString *percent(long done, long total) { return number(MIN(done / (double)total, 0.99), NSNumberFormatterPercentStyle, 0); }

NSDictionary *s2a_perf_compile_info(void) {
    s2a_warm_state w = {0};
    if (!&s2a_precompile_progress || !&s2a_warm_progress || !s2a_warm_progress(&w) || w.total <= 0) return nil;
    long done = 0, total = 0;
    int state = s2a_precompile_progress(&done, &total);
    if (!state) {
        if (w.phase != WARM_DONE) return nil;
        return @{@"title": s2a_mac_cheat_text(@"ingame.display.compiled", @"Precompiled"),
                 @"detail": fill(s2a_mac_cheat_text(@"ingame.display.all", @"%1$@ items in all"), number(w.total, NSNumberFormatterDecimalStyle, 0), nil)};
    }
    NSString *detail = fill(s2a_mac_cheat_text(@"ingame.display.items", @"%1$@ / %2$@ items"), number(done, NSNumberFormatterDecimalStyle, 0), number(total, NSNumberFormatterDecimalStyle, 0));
    if (state == 2) detail = [detail stringByAppendingFormat:@" · %@", s2a_mac_cheat_text(@"ingame.display.paused", @"paused")];
    else if (w.rate > 0 && w.done >= done) {   // 还在取上次编好的那一段时，速度不是编译的速度，不估
        double minutes = (total - done) / w.rate / 60;
        detail = [detail stringByAppendingFormat:@" · %@", minutes < 1 ? s2a_mac_cheat_text(@"ingame.display.soon", @"less than 1 min left")
                  : fill(s2a_mac_cheat_text(@"ingame.display.left", @"about %1$@ min left"), number(ceil(minutes), NSNumberFormatterDecimalStyle, 0), nil)];
    }
    return @{@"title": [NSString stringWithFormat:@"%@ %@", s2a_mac_cheat_text(@"ingame.display.precompile", @"Precompile"), percent(done, total)], @"detail": detail};
}

@interface S2APerfBrief : NSView
@property(nonatomic, strong) NSView *content;
@property(nonatomic, copy) NSDictionary *shown;
@property(nonatomic) S2APerfItems items;
@end
@implementation S2APerfBrief
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
@end

static S2APerfBrief *g_brief; static NSTimer *g_timer;

NSDictionary *s2a_perf_brief_refresh(void) {
    if (!g_brief) return nil;
    s2a_hud_nums n; s2a_hud_numbers(&n);
    NSMutableDictionary *now = [NSMutableDictionary dictionary]; NSMutableArray *rows = [NSMutableArray array];
    if (g_brief.items & S2APerfFPS) {
        NSString *all = @(n.game + n.mid).stringValue;
        now[@"fps"] = n.mid ? fill(s2a_mac_cheat_text(@"ingame.hud.fps.fi", @"%1$@ fps · game %2$@"), all, @(n.game).stringValue) : fill(s2a_mac_cheat_text(@"ingame.hud.fps", @"%1$@ fps"), all, nil);
    }
    if (g_brief.items & S2APerfMemory)
        [rows addObject:@[s2a_mac_cheat_text(@"ingame.display.memory", @"Memory"), n.gb < 0 ? @"–" : fill(s2a_mac_cheat_text(@"ingame.hud.gb", @"%1$@ GB"), number(n.gb, NSNumberFormatterDecimalStyle, 1), nil)]];
    long done = 0, total = 0;
    if ((g_brief.items & S2APerfCompile) && &s2a_precompile_progress && s2a_precompile_progress(&done, &total) == 1)   // 编完、暂停着都没有这一行
        [rows addObject:@[s2a_mac_cheat_text(@"ingame.hud.compile", @"Compiling"), percent(done, total)]];
    now[@"rows"] = rows;
    if (![now isEqual:g_brief.shown]) { g_brief.shown = now; s2a_ingame_update(g_brief.content, now); }
    return now;
}

void s2a_perf_brief_apply(NSView *view, S2APerfItems items) {
    s2a_hud_brief_set(view && (items & S2APerfFPS));   // 开着才记上屏时间戳（runtime/src/ap_host.c）
    if (!items || !view) { [g_timer invalidate]; g_timer = nil; [g_brief removeFromSuperview]; g_brief = nil; return; }
    if (g_brief.superview != view) {
        [g_brief removeFromSuperview]; g_brief = nil;
        NSView *content = s2a_ingame_make(@"hud", @{}, ^(NSDictionary *event) { (void)event; });
        if (!content) return;   // 面板库装不上：原因已记日志
        g_brief = [S2APerfBrief new]; g_brief.translatesAutoresizingMaskIntoConstraints = NO; g_brief.accessibilityIdentifier = @"hud.brief";
        g_brief.content = content; [g_brief addSubview:content]; [view addSubview:g_brief];
        [NSLayoutConstraint activateConstraints:@[
            [content.topAnchor constraintEqualToAnchor:g_brief.topAnchor], [content.bottomAnchor constraintEqualToAnchor:g_brief.bottomAnchor],
            [content.leadingAnchor constraintEqualToAnchor:g_brief.leadingAnchor], [content.trailingAnchor constraintEqualToAnchor:g_brief.trailingAnchor],
            [g_brief.topAnchor constraintEqualToAnchor:view.topAnchor constant:8], [g_brief.trailingAnchor constraintEqualToAnchor:view.trailingAnchor constant:-8]]];
    }
    g_brief.items = items;
    if (!g_timer) {
        g_timer = [NSTimer timerWithTimeInterval:0.5 repeats:YES block:^(NSTimer *t) { (void)t; s2a_perf_brief_refresh(); }];
        [[NSRunLoop mainRunLoop] addTimer:g_timer forMode:NSRunLoopCommonModes];
    }
    s2a_perf_brief_refresh();
}

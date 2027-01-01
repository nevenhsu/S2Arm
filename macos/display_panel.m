// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#import "display_panel.h"
#import "perf_brief.h"

@implementation S2ADisplayPanel {
    void (^_changed)(void);
    NSTimer *_timer;
}
- (instancetype)initWithChanged:(void (^)(void))changed close:(void (^)(void))close {
    if (!(self = [super initWithKind:@"display" config:@{} close:close])) return nil;
    _changed = [changed copy];
    self.accessibilityIdentifier = @"display.panel";
    [self publish];
    return self;
}
- (CGFloat)fixedHeight { return 352; }
- (void)viewDidMoveToSuperview {
    [super viewDidMoveToSuperview];
    [_timer invalidate]; _timer = nil;
    if (!self.superview) return;
    __weak S2ADisplayPanel *weakSelf = self;
    _timer = [NSTimer timerWithTimeInterval:0.5 repeats:YES block:^(NSTimer *t) { (void)t; [weakSelf publish]; }];   // ⌃⌘P 也会改开关
    [[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
}
- (void)publish { [self show:@{@"items": @(s2a_perf_items()), @"compile": s2a_perf_compile_info() ?: @{}}]; }
- (void)event:(NSDictionary *)event {
    if (![event[@"type"] isEqual:@"toggle"]) return;
    s2a_perf_set([event[@"item"] unsignedIntegerValue], [event[@"on"] boolValue]);
    _changed();
    [self publish];
}
@end

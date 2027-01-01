// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#import "ingame_dialog.h"
#import "ingame_panel.h"
#include <stdatomic.h>

static _Atomic uint32_t sheet_buttons;
void s2a_mac_player_sheet_sample(uint32_t buttons) { atomic_store(&sheet_buttons, buttons); }
uint32_t s2a_mac_sheet_buttons(void) { return atomic_load(&sheet_buttons); }

static NSMutableSet<S2ADialog *> *open_dialogs;   // 开着的自己留住
static NSDictionary *glyphs;

@interface S2ADialogPanel : NSPanel
@property (nonatomic, weak) S2ADialog *dialog;
@end
@implementation S2ADialogPanel
- (BOOL)canBecomeKeyWindow { return YES; }
- (void)keyDown:(NSEvent *)event {
    if (event.isARepeat) return;
    if (event.keyCode == 36 || event.keyCode == 76) [self.dialog pressPrimary];
    else if (event.keyCode == 53) [self.dialog pressCancel];
}
- (void)cancelOperation:(id)sender { (void)sender; [self.dialog pressCancel]; }
@end

@implementation S2ADialog {
    NSString *_title;
    NSArray *_lines, *_buttons;
    NSTextField *_field;
    void (^_answer)(NSString *);
    NSView *_view;
    NSAlert *_alert;
    NSDictionary *_shown;
    NSTimer *_timer;
}
- (instancetype)initWithTitle:(NSString *)title lines:(NSArray *)lines buttons:(NSArray *)buttons field:(NSTextField *)field answer:(void (^)(NSString *))answer {
    if (!(self = [super init])) return nil;
    _title = [title copy]; _lines = [lines copy]; _buttons = [buttons copy]; _field = field; _answer = [answer copy]; _primaryEnabled = YES;
    return self;
}
- (NSDictionary *)state {
    NSMutableArray *buttons = [NSMutableArray array];
    for (NSDictionary *b in _buttons) {
        NSMutableDictionary *one = [b mutableCopy];
        one[@"enabled"] = @(![b[@"primary"] boolValue] || _primaryEnabled);
        [buttons addObject:one];
    }
    NSMutableDictionary *state = [@{@"title": _title, @"lines": _lines, @"buttons": buttons, @"glyphs": glyphs ?: @{}} mutableCopy];
    if (_field) state[@"field"] = _field;
    return state;
}
- (void)refresh {
    for (NSUInteger i = 0; i < _alert.buttons.count; i++) if ([_buttons[_buttons.count - 1 - i][@"primary"] boolValue]) _alert.buttons[i].enabled = _primaryEnabled;
    NSDictionary *now = [self state];
    if (_view && ![now isEqual:_shown]) { _shown = now; s2a_ingame_update(_view, now); }
}
- (void)setPrimaryEnabled:(BOOL)enabled { _primaryEnabled = enabled; [self refresh]; }
- (void)showOn:(NSWindow *)window {
    if (!open_dialogs) open_dialogs = [NSMutableSet set];
    [open_dialogs addObject:self];
    __weak S2ADialog *weakSelf = self;
    _shown = [self state];
    _view = s2a_ingame_make(@"dialog", _shown, ^(NSDictionary *event) { [weakSelf press:event[@"id"]]; });
    if (_view) {
        S2ADialogPanel *panel = [[S2ADialogPanel alloc] initWithContentRect:NSMakeRect(0, 0, 420, 160) styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        panel.dialog = self; panel.opaque = NO; panel.backgroundColor = NSColor.clearColor; panel.hasShadow = YES; panel.releasedWhenClosed = NO;
        NSView *root = [NSView new]; panel.contentView = root; [root addSubview:_view];
        [NSLayoutConstraint activateConstraints:@[
            [_view.leadingAnchor constraintEqualToAnchor:root.leadingAnchor], [_view.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [_view.topAnchor constraintEqualToAnchor:root.topAnchor], [_view.bottomAnchor constraintEqualToAnchor:root.bottomAnchor]]];
        [panel setContentSize:_view.fittingSize];
        _window = panel;
    } else {
        _alert = [NSAlert new];
        _alert.messageText = _title; _alert.informativeText = [_lines componentsJoinedByString:@"\n"]; _alert.accessoryView = _field;
        for (NSDictionary *b in _buttons.reverseObjectEnumerator) {   // 系统对话框的主按钮排第一
            NSButton *button = [_alert addButtonWithTitle:b[@"title"]];
            button.target = self; button.action = @selector(alertTapped:); button.identifier = b[@"id"];
            if ([b[@"pad"] isEqual:@"b"]) button.keyEquivalent = @"\e";
        }
        [_alert layout];
        _window = _alert.window;
    }
    [self refresh];
    if (window && !window.attachedSheet) [window beginSheet:_window completionHandler:nil];
    else { [_window center]; _window.level = NSModalPanelWindowLevel; [_window makeKeyAndOrderFront:nil]; }
    if (_field) [_window makeFirstResponder:_field];
    // 手柄：先前按着的不算，开出来 0.4 秒内按的也不算（玩家正在游戏里连按）
    __block uint32_t before = UINT32_MAX;
    NSTimeInterval ready = NSProcessInfo.processInfo.systemUptime + 0.4;
    _timer = [NSTimer timerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *timer) { (void)timer;
        [weakSelf refresh];
        uint32_t now = s2a_mac_sheet_buttons(), pressed = now & ~before;
        before = now;
        if (pressed && NSProcessInfo.processInfo.systemUptime >= ready) [weakSelf pad:pressed];
    }];
    [[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
}
- (void)alertTapped:(NSButton *)sender { [self press:sender.identifier]; }
- (void)pad:(uint32_t)pressed {
    if (!_window.isKeyWindow) return;
    for (NSDictionary *b in _buttons) {
        NSUInteger key = [@[@"a", @"b", @"x"] indexOfObject:b[@"pad"] ?: @""];
        if (key != NSNotFound && pressed & (1u << key)) { [self press:b[@"id"]]; return; }
    }
}
- (void)press:(NSString *)button {
    for (NSDictionary *b in _buttons) {
        if (![b[@"id"] isEqual:button] || ([b[@"primary"] boolValue] && !_primaryEnabled)) continue;
        void (^answer)(NSString *) = _answer;
        [self dismiss];
        if (answer) answer(button);
        return;
    }
}
- (void)pressPrimary { for (NSDictionary *b in _buttons) if ([b[@"primary"] boolValue]) { [self press:b[@"id"]]; return; } [self pressCancel]; }
- (void)pressCancel { for (NSDictionary *b in _buttons) if ([b[@"pad"] isEqual:@"b"]) { [self press:b[@"id"]]; return; } }
- (void)dismiss {
    _answer = nil;
    [_timer invalidate]; _timer = nil;
    if (_window.sheetParent) [_window.sheetParent endSheet:_window];
    [_window orderOut:nil];
    [open_dialogs removeObject:self];
}
@end

void s2a_mac_sheet_glyphs(NSDictionary *next) { glyphs = [next copy]; }   // 开着的对话框下一拍自己换

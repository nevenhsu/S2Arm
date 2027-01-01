// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 游戏窗口里要玩家回答的对话框（画面卡住、回到存下的那一刻、本地联机权限、输入文字）：挂成窗口的表单，
//   按钮带手柄键图示，手柄、键盘（回车 / Esc）、鼠标都能按。画面在 InGameUI 的 InGameDialog；库装不上时退回系统对话框。只在主线程用。
#import <AppKit/AppKit.h>

@interface S2ADialog : NSObject
// buttons：{id, title, icon, pad: a/b/x, primary}，从左到右。回车 = primary 那颗，Esc = pad 为 b 的那颗（没有就不收）
- (instancetype)initWithTitle:(NSString *)title lines:(NSArray<NSString *> *)lines buttons:(NSArray<NSDictionary *> *)buttons
                        field:(NSTextField *)field answer:(void (^)(NSString *button))answer;
// window 为 nil 或已经挂着别的表单：自己开一个窗口
- (void)showOn:(NSWindow *)window;
- (void)press:(NSString *)button;   // 置灰的、不存在的不算
- (void)pressPrimary;
- (void)pressCancel;
- (void)dismiss;                    // 收掉，不回答
@property (nonatomic) BOOL primaryEnabled;
@property (nonatomic, readonly) NSWindow *window;
@end

// 手柄（macos/front_mac.m 每次采样时送）：按着的键（A 1、B 2、X 4、上下见 textinput_mac.m）和按键图示
void s2a_mac_player_sheet_sample(uint32_t buttons);
uint32_t s2a_mac_sheet_buttons(void);
void s2a_mac_sheet_glyphs(NSDictionary<NSString *, NSString *> *glyphs);

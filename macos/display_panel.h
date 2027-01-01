// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#import "ingame_panel.h"

// 「显示」面板：右上角三项数字（帧率、内存、编译进度）各一个开关，下面写预先编译到哪了。画面在 InGameUI 的 DisplayPanel
@interface S2ADisplayPanel : S2AInGamePanel
- (instancetype)initWithChanged:(void (^)(void))changed close:(void (^)(void))close;
@end

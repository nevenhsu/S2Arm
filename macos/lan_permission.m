// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 本地联机·同一 Wi-Fi 的 Mac 适配（共用 iOS 那份 Bonjour 发现 ios/ldn_lan.m，Mac 宿主原先只链了 host_main.c 的空实现，Mac 与 iPhone 互相搜不到）。
//   ① s2a_lan_permission_then：直接开始。macOS 的「本地网络」授权框由系统按宿主 Info.plist 的 NSLocalNetworkUsageDescription 弹（pack/jobs/build.py compile_host），
//      不另弹说明框，也不替系统说「已授权」。
//   ② s2a_lan_permission_failed：发布本机中继或浏览失败 → 日志报红；每次启动最多提示一次（无人值守局只写日志），说清去哪里查本地网络权限和防火墙。
#import <AppKit/AppKit.h>
#import "ingame_dialog.h"
#import "ingame_panel.h"
#include "../runtime/src/native.h"
#include "../runtime/include/s2a_unattended.h"

void s2a_lan_permission_then(int dev_mode, void (^go)(void)) {
    (void)dev_mode;
    go();
}

void s2a_lan_permission_failed(const char *what, NSDictionary *error) {
    NSInteger code = [error[NSNetServicesErrorCode] integerValue];
    NSInteger domain = [error[NSNetServicesErrorDomain] integerValue];
    LOG("【红】Mac 局域网：%s失败（domain=%ld code=%ld）", what, (long)domain, (long)code);
    static BOOL shown;
    if (shown || s2a_unattended()) return;
    NSWindow *window = NSApp.keyWindow;
    if (!window || window.attachedSheet) return;
    shown = YES;
    // 错误码只进上面那行日志，玩家看的是要做的事
    [[[S2ADialog alloc] initWithTitle:s2a_mac_cheat_text(@"ingame.lan.title", @"Local play can’t find other devices")
                                lines:@[s2a_mac_cheat_text(@"ingame.lan.step1", @"1. Connect both devices to the same Wi-Fi"),
                                        s2a_mac_cheat_text(@"ingame.lan.step2", @"2. Allow S2Arm Game under Local Network in System Settings"),
                                        s2a_mac_cheat_text(@"ingame.lan.step3", @"3. Let the firewall accept connections for S2Arm Game"),
                                        s2a_mac_cheat_text(@"ingame.lan.then", @"Then open the game again")]
                              buttons:@[@{@"id": @"close", @"title": s2a_mac_cheat_text(@"ingame.close", @"Close"), @"icon": @"xmark", @"pad": @"b"}]
                                field:nil answer:nil] showOn:window];
}

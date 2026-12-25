// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import SwiftUI

extension View {
    /// 正在进行的文字（正在升级 37%、第 1 款 / 共 2 款）：平常的文字颜色，一道亮光从左往右慢慢扫过；不用金色、黄色这类颜色表示「在跑」。
    /// 只用在真的在走的那一句：排队、做完、出错都不用。自己写颜色的地方先去掉 `.foregroundStyle`，不然盖不住
    package func launcherProcessing(_ active: Bool = true) -> some View { modifier(LauncherProcessing(active: active)) }
}

private struct LauncherProcessing: ViewModifier {
    let active: Bool
    @State private var sweep = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @ViewBuilder func body(content: Content) -> some View {
        if active, !reduceMotion {
            content.foregroundStyle(LauncherTheme.Colors.text)
                .mask {
                    GeometryReader { g in   // 渐层三倍宽，从最左滑到最右：中段亮、两头暗，首尾接得上
                        LinearGradient(stops: [.init(color: .black.opacity(0.5), location: 0), .init(color: .black.opacity(0.5), location: 0.36), .init(color: .black, location: 0.5),
                                               .init(color: .black.opacity(0.5), location: 0.64), .init(color: .black.opacity(0.5), location: 1)], startPoint: .leading, endPoint: .trailing)
                            .frame(width: g.size.width * 3, height: g.size.height + LauncherTheme.Space.small)
                            .offset(x: LauncherMotion.still ? -g.size.width * 0.9 : sweep ? 0 : -g.size.width * 2, y: -LauncherTheme.Space.xSmall)
                            .animation(.linear(duration: 1.8).repeatForever(autoreverses: false), value: sweep)
                    }
                }
                .onAppear { sweep = true }
        } else {
            content.foregroundStyle(LauncherTheme.Colors.text)
        }
    }
}

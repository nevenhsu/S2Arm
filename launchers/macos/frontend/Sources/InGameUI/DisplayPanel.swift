// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import SwiftUI
import NXLauncher

/// 右上角三项数字的开关。偏好和进度由游戏窗口（macos/display_panel.m、perf_brief.m）读写；这里只画和选
@MainActor final class DisplayModel: PanelModel {
    /// 与 macos/perf_brief.h 的 S2APerfItems 同值
    enum Item: Int, CaseIterable, Identifiable {
        case fps = 1, memory = 2, compile = 4
        var id: String { "item \(rawValue)" }
    }
    @Published private(set) var items = 0
    /// 编译进度那一行的小字；空 = 这款没有要编的
    @Published private(set) var compile = ""
    override var stops: [[String]] { Item.allCases.map { [$0.id] } + [["close"]] }
    var hints: [(String, String)] { [("a", text("ingame.cheats.toggle", "Toggle")), ("b", text("ingame.close", "Close"))] }
    func on(_ item: Item) -> Bool { items & item.rawValue != 0 }
    func toggle(_ item: Item) { send(["type": "toggle", "item": item.rawValue, "on": !on(item)]) }
    override func press(_ id: String) {
        if id == "close" { close(); return }
        if let item = Item.allCases.first(where: { $0.id == id }) { toggle(item) }
    }
    override func apply(_ state: [String: Any]) {
        guard let items = state["items"] as? Int else { return }   // 只换按键图示的那种更新
        if items != self.items { self.items = items }
        let now = state["compile"] as? String ?? ""
        if now != compile { compile = now }
    }
}

struct DisplayPanel: View {
    @ObservedObject var model: DisplayModel
    var body: some View {
        let t = model.text
        PanelFrame(model: model, title: t("ingame.display.title", "On-Screen Stats"), status: PanelStatus(), busy: false, hints: model.hints) {
            VStack(spacing: PanelMetrics.gap) {
                row(.fps, t("ingame.display.fps", "Frame rate"), t("ingame.display.fps.detail", "Frames per second, shortcut ⌃⌘P"))
                row(.memory, t("ingame.display.memory", "Memory"), t("ingame.display.memory.detail", "Used by the game, may slow down when too high"))
                row(.compile, t("ingame.display.compile", "Compile progress"), model.compile.isEmpty ? t("ingame.display.none", "Nothing to precompile") : model.compile)
                Spacer(minLength: 0)
            }
            .padding(.horizontal, PanelMetrics.inset)
        } extra: { EmptyView() }
    }
    private func row(_ item: DisplayModel.Item, _ title: String, _ detail: String) -> some View {
        PanelSwitchRow(model: model, id: item.id, title: title, hint: detail, on: model.on(item), height: PanelMetrics.tallRow, name: "ingame.display.\(item)") { model.toggle(item) }
    }
}

/// 画面右上角的数字：纯文字，没有底板，一项一行靠右对齐；字的四周有一圈细暗影，亮的画面上也看得清。不接鼠标
struct InGameHud: View {
    let state: [String: Any]
    var body: some View {
        let fps = state["fps"] as? String ?? "", rows = state["rows"] as? [[String]] ?? []
        VStack(alignment: .trailing, spacing: 3) {
            if !fps.isEmpty { Text(fps).font(LauncherTheme.TypeStyle.captionStrong).accessibilityIdentifier("hud.fps") }
            ForEach(rows, id: \.first) { row in
                HStack(spacing: 6) {
                    Text(row.first ?? "").font(LauncherTheme.TypeStyle.caption)
                    Text(row.last ?? "").font(LauncherTheme.TypeStyle.captionStrong)
                }
                .accessibilityElement(children: .combine).accessibilityIdentifier("hud.rows")
            }
        }
        .foregroundStyle(LauncherTheme.Colors.text).monospacedDigit().lineLimit(1).fixedSize()
        .shadow(color: .black.opacity(0.9), radius: 1).shadow(color: .black.opacity(0.5), radius: 3)
        .padding(4)   // 暗影不被视图边界切掉
        .allowsHitTesting(false).environment(\.colorScheme, .dark)
    }
}

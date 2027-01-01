// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import AppKit
import SwiftUI
import NXLauncher

// 游戏窗口（macos/ingame_panel.m，Objective-C）装载这个库，画面板用的是启动器那一套共用元件。
// 两边只经下面三个 C 函数来往：建视图、送状态、送手柄 / 键盘操作。全部在主线程调用

/// 面板视图：Objective-C 那边只当它是 NSView
@MainActor final class InGameView: NSHostingView<AnyView> {
    var model: PanelModel?
    var apply: ([String: Any]) -> Void = { _ in }
    /// 提示条：只有按钮接鼠标，其余点落到下面的游戏画面。nil = 整块都接
    var buttons: [CGRect]?
    override func hitTest(_ point: NSPoint) -> NSView? {
        if let buttons, !buttons.contains(where: { $0.contains(convert(point, from: superview)) }) { return nil }
        return super.hitTest(point)
    }
    override var isOpaque: Bool { false }
    override var acceptsFirstResponder: Bool { false }
    /// 游戏在别的窗口后面时，点一下开关就算数
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    /// 搜索框：按 A / 回车停在框上时进去打字
    func editText() { if let field = Self.field(in: self) { window?.makeFirstResponder(field) } }
    private static func field(in view: NSView) -> NSTextField? {
        if let field = view as? NSTextField, field.isEditable { return field }
        for child in view.subviews { if let found = field(in: child) { return found } }
        return nil
    }
}

@_cdecl("s2a_ingame_view") public func s2aInGameView(_ kind: NSString, _ config: NSDictionary, _ text: @escaping @convention(block) (NSString, NSString) -> NSString,
                                                    _ event: @escaping @convention(block) (NSDictionary) -> Void) -> NSView {
    MainActor.assumeIsolated {
        let words = PanelText { text($0 as NSString, $1 as NSString) as String }
        let send: ([String: Any]) -> Void = { event($0 as NSDictionary) }
        let config = config as? [String: Any] ?? [:]
        let view: InGameView
        switch kind {
        case "cheats":
            let model = CheatsModel(text: words, send: send)
            view = InGameView(rootView: AnyView(CheatsPanel(model: model))); view.model = model
        case "amiibo":
            let model = AmiiboModel(text: words, send: send, config: config)
            view = InGameView(rootView: AnyView(AmiiboPanel(model: model))); view.model = model
            model.edit = { [weak view] in view?.editText() }
            model.window = { [weak view] in view?.window }
        case "display":
            let model = DisplayModel(text: words, send: send)
            view = InGameView(rootView: AnyView(DisplayPanel(model: model))); view.model = model
        case "hud":
            view = InGameView(rootView: AnyView(InGameHud(state: config)))
            view.apply = { [weak view] in view?.rootView = AnyView(InGameHud(state: $0)) }
        case "dialog":
            let field = config["field"] as? NSTextField
            view = InGameView(rootView: AnyView(InGameDialog(config: config, field: field, send: send)))
            view.apply = { [weak view] in view?.rootView = AnyView(InGameDialog(config: $0, field: field, send: send)) }
        default:
            view = InGameView(rootView: AnyView(EmptyView())); view.buttons = []
            view.apply = { [weak view] in view?.rootView = AnyView(InGameBanner(config: $0, send: send) { [weak view] in view?.buttons = $0 }) }
            view.apply(config)
        }
        if let model = view.model { view.apply = { model.common($0); model.apply($0) }; view.sizingOptions = [] } else { view.sizingOptions = [.intrinsicContentSize] }
        view.appearance = NSAppearance(named: .darkAqua)
        view.translatesAutoresizingMaskIntoConstraints = false
        return view
    }
}
@_cdecl("s2a_ingame_update") public func s2aInGameUpdate(_ view: NSView, _ state: NSDictionary) {
    MainActor.assumeIsolated { (view as? InGameView)?.apply(state as? [String: Any] ?? [:]) }
}
@_cdecl("s2a_ingame_input") public func s2aInGameInput(_ view: NSView, _ input: Int32) {
    MainActor.assumeIsolated { if let input = PanelInput(rawValue: Int(input)) { (view as? InGameView)?.model?.input(input) } }
}

extension PanelModel {
    /// 几个面板都有的状态：手柄的按键图示
    func common(_ state: [String: Any]) {
        if let glyphs = state["glyphs"] as? [String: String] {
            if glyphs != self.glyphs { self.glyphs = glyphs }
        }
    }
}

/// 提示条和对话框上的按钮：接着手柄时画那颗键，没接时画一般图示
struct InGameButton: View {
    /// id、title、icon；`pad` = a / b / x（这颗键也能按），`primary` = 奶油色主按钮
    let button: [String: Any], glyphs: [String: String]
    let send: ([String: Any]) -> Void
    var body: some View {
        let id = button["id"] as? String ?? "", title = button["title"] as? String ?? ""
        let press = { send(["type": "button", "id": id]) }
        let label = HStack(spacing: LauncherTheme.Space.small) {
            Group {
                if let pad = button["pad"] as? String, let symbol = glyphs[pad] { PadGlyph(symbol).font(.system(size: LauncherTheme.IconSize.row)) }
                else { Image(systemName: button["icon"] as? String ?? LauncherIcon.close).font(.system(size: LauncherTheme.IconSize.button, weight: .medium)) }
            }
            .frame(width: 20, height: 20)   // 换手柄、插拔时按钮不变宽
            Text(title)
        }
        Group {
            if button["primary"] as? Bool == true {
                Button(action: press) { label }.controllerButtonStyle(LauncherPrimaryButtonStyle())
            } else {
                Button(action: press) { label }.controllerButtonStyle(LauncherSecondaryButtonStyle())
            }
        }
        .fixedSize().disabled(button["enabled"] as? Bool == false).accessibilityIdentifier("ingame.button." + id)
    }
}

/// 画面顶部的提示（同一位置只有一条）：图示、一句话加一行说明，右边是按键、按钮或收起
struct InGameBanner: View {
    let config: [String: Any]
    let send: ([String: Any]) -> Void
    /// 按钮在提示条里的位置变了
    let hot: ([CGRect]) -> Void
    private struct HotKey: PreferenceKey {
        static var defaultValue: [CGRect] { [] }
        static func reduce(value: inout [CGRect], nextValue: () -> [CGRect]) { value += nextValue() }
    }
    var body: some View {
        let icon = config["icon"] as? String ?? "", tone = PanelTone(rawValue: config["tone"] as? String ?? "") ?? .good
        let keys = config["keys"] as? [String] ?? [], detail = config["detail"] as? String ?? ""
        let buttons = config["buttons"] as? [[String: Any]] ?? [], glyphs = config["glyphs"] as? [String: String] ?? [:]
        HStack(spacing: LauncherTheme.Space.medium) {
            if !icon.isEmpty {
                Image(systemName: icon).font(.system(size: LauncherTheme.IconSize.row, weight: .medium)).foregroundStyle(tone == .plain ? LauncherTheme.Colors.text : tone.color).frame(width: 22, height: 22)
            }
            PanelTextFit(limit: 320) {   // 最窄的窗口 640：放不下就折行，不撑出画面
                VStack(alignment: .leading, spacing: 2) {
                    Text(config["title"] as? String ?? "").font(LauncherTheme.TypeStyle.section).foregroundStyle(LauncherTheme.Colors.text)
                    if !detail.isEmpty { Text(detail).font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.secondary) }
                }
            }
            .accessibilityElement(children: .combine)
            if !keys.isEmpty {
                HStack(spacing: 6) {
                    if let pad = config["pad"] as? [String], !pad.isEmpty {   // 这只手柄上的键：Home，或同时按的两颗
                        ForEach(pad, id: \.self) { PadKeyCap(name: $0) }
                        Text(config["or"] as? String ?? "").font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.secondary)
                    }
                    ForEach(keys, id: \.self) { key in
                        Text(key).font(LauncherTheme.TypeStyle.captionStrong).foregroundStyle(LauncherTheme.Colors.text)
                            .frame(minWidth: 24, minHeight: 24)
                            .background(LauncherTheme.Colors.control, in: RoundedRectangle(cornerRadius: LauncherTheme.Radius.small))
                            .overlay { RoundedRectangle(cornerRadius: LauncherTheme.Radius.small).strokeBorder(LauncherTheme.Colors.borderStrong) }
                    }
                }
                .lineLimit(1)
            }
            if !buttons.isEmpty {
                HStack(spacing: LauncherTheme.Space.small) { ForEach(buttons.indices, id: \.self) { measured(InGameButton(button: buttons[$0], glyphs: glyphs, send: send)) } }
                    .padding(.leading, LauncherTheme.Space.small)
            }
            if let dismiss = config["dismiss"] as? String {
                measured(PanelGlyphButton(symbol: LauncherIcon.close, label: dismiss, focused: false) { send(["type": "button", "id": "dismiss"]) })
            }
        }
        .fixedSize()
        .padding(.horizontal, LauncherTheme.Space.large).padding(.vertical, LauncherTheme.Space.medium)
        .launcherFloatingSurface(radius: PanelMetrics.radius)
        .background { RoundedRectangle(cornerRadius: PanelMetrics.radius, style: .continuous).fill(LauncherPalette.floating.opacity(0.3)) }
        .overlay { RoundedRectangle(cornerRadius: PanelMetrics.radius, style: .continuous).strokeBorder(LauncherTheme.Colors.border).allowsHitTesting(false) }
        .coordinateSpace(name: "banner").onPreferenceChange(HotKey.self) { rects in MainActor.assumeIsolated { hot(rects) } }
        .accessibilityElement(children: .contain)
        .environment(\.colorScheme, .dark)
    }
    private func measured<V: View>(_ view: V) -> some View {
        view.background { GeometryReader { Color.clear.preference(key: HotKey.self, value: [$0.frame(in: .named("banner"))]) } }
    }
}

/// 要玩家回答的对话框（macos/ingame_dialog.m 挂成窗口的表单）：标题、几行说明、输入框、按钮
struct InGameDialog: View {
    let config: [String: Any]
    let field: NSTextField?
    let send: ([String: Any]) -> Void
    var body: some View {
        let lines = config["lines"] as? [String] ?? [], buttons = config["buttons"] as? [[String: Any]] ?? []
        let glyphs = config["glyphs"] as? [String: String] ?? [:], shape = RoundedRectangle(cornerRadius: PanelMetrics.radius, style: .continuous)
        VStack(alignment: .leading, spacing: LauncherTheme.Space.small) {
            Text(config["title"] as? String ?? "").font(LauncherTheme.TypeStyle.panelTitle).foregroundStyle(LauncherTheme.Colors.text).accessibilityAddTraits(.isHeader)
            ForEach(lines.indices, id: \.self) { Text(lines[$0]).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherTheme.Colors.secondary) }
            if let field {
                DialogField(field: field).frame(height: 20).padding(.horizontal, LauncherTheme.Space.medium).frame(height: 36)
                    .background(LauncherTheme.Colors.control, in: RoundedRectangle(cornerRadius: LauncherTheme.Metrics.controlRadius, style: .continuous))
                    .overlay { RoundedRectangle(cornerRadius: LauncherTheme.Metrics.controlRadius, style: .continuous).strokeBorder(LauncherTheme.Colors.borderStrong) }
            }
            HStack(spacing: LauncherTheme.Space.medium) {
                Spacer(minLength: 0)
                ForEach(buttons.indices, id: \.self) { InGameButton(button: buttons[$0], glyphs: glyphs, send: send) }
            }
            .padding(.top, LauncherTheme.Space.small)
        }
        .fixedSize(horizontal: false, vertical: true)
        .padding(20).frame(width: 420, alignment: .leading)
        .background { shape.fill(LauncherPalette.floating) }   // 自己一个窗口，后面透不到画面，用实底
        .overlay { shape.strokeBorder(LauncherTheme.Colors.border) }
        .environment(\.colorScheme, .dark)
    }
}
/// 输入框用 AppKit 那边给的同一个：输入法、过滤、字数都由它的代理管（macos/textinput_mac.m）
private struct DialogField: NSViewRepresentable {
    let field: NSTextField
    func makeNSView(context: Context) -> NSTextField { field }
    func updateNSView(_ view: NSTextField, context: Context) {}
}

/// 提示里的手柄键：系统符号名，或 `create`（PlayStation 的 Create，系统没有公开的图示）
struct PadKeyCap: View {
    let name: String
    var body: some View {
        Group {
            if name == "create" { CreateRays().stroke(style: StrokeStyle(lineWidth: 1.6, lineCap: .round)).frame(width: 12, height: 9) }
            else { Image(systemName: PadKeyArt.drawable(name)).font(.system(size: LauncherTheme.IconSize.small, weight: .semibold)) }
        }
        .foregroundStyle(LauncherTheme.Colors.text)
        .frame(width: 24, height: 24).background(LauncherTheme.Colors.borderStrong, in: Circle())
    }
}
/// 三道往上散开的短线，跟手柄上印的一样
private struct CreateRays: Shape {
    func path(in r: CGRect) -> Path {
        var path = Path()
        for (from, to) in [(CGPoint(x: 0.27, y: 1), CGPoint(x: 0, y: 0.25)), (CGPoint(x: 0.5, y: 0.85), CGPoint(x: 0.5, y: 0)), (CGPoint(x: 0.73, y: 1), CGPoint(x: 1, y: 0.25))] {
            path.move(to: CGPoint(x: r.minX + from.x * r.width, y: r.minY + from.y * r.height))
            path.addLine(to: CGPoint(x: r.minX + to.x * r.width, y: r.minY + to.y * r.height))
        }
        return path
    }
}

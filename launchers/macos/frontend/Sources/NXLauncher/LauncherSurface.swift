// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import SwiftUI
import AppKit

// 全站的底和面都在这里：柔光背景、无框列表行、选项块、提醒条、底线分页。
// 界面代码不自己画卡片框（LauncherStyleTests 会查）。

// ---- 柔光背景 ----

private struct LauncherGlowArtKey: EnvironmentKey { static var defaultValue: NSImage? { LauncherGlow.current } }
extension EnvironmentValues {
    /// 当前这款游戏的画面，窗口最外层给一次；整页和弹窗的底都从它取柔光，没有就用默认的深蓝
    package var launcherGlowArt: NSImage? {
        get { self[LauncherGlowArtKey.self] }
        set { self[LauncherGlowArtKey.self] = newValue }
    }
}

/// 整页和弹窗共用的底：游戏画面化开成一片柔光，压到够暗，上面不用再垫卡片也看得清字
package struct LauncherWindowMaterial: View {
    private let raised: Bool
    @Environment(\.launcherGlowArt) private var art
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// `raised`：弹窗比它下面那页亮一点点，看得出浮在上面
    package init(raised: Bool = false) { self.raised = raised }
    package var body: some View {
        let glow = art.flatMap(LauncherGlow.image)
        ZStack {
            LauncherPalette.background
            if let glow {
                Color.clear.overlay { Image(nsImage: glow).resizable().interpolation(.high).aspectRatio(contentMode: .fill) }
                    .clipped().id(ObjectIdentifier(glow)).transition(.opacity)
            } else {
                GeometryReader { g in
                    let r = max(g.size.width, g.size.height)
                    RadialGradient(colors: [Color(red: 0.13, green: 0.21, blue: 0.38), .clear], center: .init(x: 0.85, y: 0), startRadius: 0, endRadius: r * 0.9)
                    RadialGradient(colors: [Color(red: 0.08, green: 0.13, blue: 0.26), .clear], center: .init(x: 0, y: 1), startRadius: 0, endRadius: r * 0.8)
                }
            }
            LinearGradient(colors: [LauncherPalette.background.opacity(0.15), LauncherPalette.background.opacity(0.55)], startPoint: .top, endPoint: .bottom)
            if raised { Color.white.opacity(0.025) }
        }
        .animation(reduceMotion ? nil : .easeInOut(duration: 0.32), value: glow.map(ObjectIdentifier.init))
        .ignoresSafeArea()
        .allowsHitTesting(false)
        .accessibilityHidden(true)
    }
}

package extension View {
    /// 浮在页面或弹窗上的一层（下拉、选单、浮动提示、四键布局）：和弹窗同一套柔光，再亮一阶。不用系统材质和中性灰，那样会和周围不是一个色调
    func launcherFloatingSurface(radius: CGFloat = LauncherTheme.Metrics.cardRadius) -> some View {
        let shape = RoundedRectangle(cornerRadius: radius, style: .continuous)
        return background { LauncherWindowMaterial(raised: true).overlay(Color.white.opacity(0.04)).clipShape(shape) }
    }
}

package extension View {
    /// 按钮、下拉这类能点的控件的底：一层淡淡的 `tint`（平时 / 指到 / 按下），透得出底下的柔光。
    /// `overArt`：直接压在游戏画面上的控件，另外用毛玻璃化开后面的画面。只给这种用：系统材质自带中性灰，铺在柔光底上会变成灰底
    func launcherGlass<S: Shape>(_ tint: Color = LauncherTheme.Colors.control, in shape: S, overArt: Bool = false) -> some View {
        background {
            if overArt { shape.fill(.thinMaterial) }
            shape.fill(tint)
        }
    }
    /// 封面上的小角标：毛玻璃底加一圈同色的边
    func launcherCoverBadge<S: InsettableShape>(_ color: Color, in shape: S) -> some View {
        launcherGlass(.clear, in: shape, overArt: true).overlay(shape.strokeBorder(color))
    }
    /// 奶油色主按钮的底：奶油色的毛玻璃，鼠标指到（或手柄选中）时一团很淡的柔光飘过一次
    func launcherCreamGlass<S: Shape>(in shape: S, hovered: Bool, pressed: Bool) -> some View {
        background { LauncherCreamGlass(shape: shape, hovered: hovered, pressed: pressed) }
    }
}

private struct LauncherCreamGlass<S: Shape>: View {
    let shape: S
    let hovered: Bool
    let pressed: Bool
    @Environment(\.padControls) private var registry
    var body: some View {
        shape.fill(.thinMaterial)
            .overlay(shape.fill(LauncherPalette.cream.opacity(pressed ? 0.72 : 0.86)))
            .overlay {
                Group {
                    if let presentation = registry?.presentation { LauncherPadSheen(hovered: hovered, presentation: presentation) }
                    else { LauncherSheen(on: hovered) }
                }
                .clipShape(shape).allowsHitTesting(false).accessibilityHidden(true)
            }
    }
}

private struct LauncherPadSheen: View {
    let hovered: Bool
    @ObservedObject var presentation: PadPresentation
    @Environment(\.padToken) private var token
    var body: some View { LauncherSheen(on: hovered || (token != nil && presentation.focusedToken == token)) }
}

package extension View {
    /// 鼠标指到时的边：一段亮、其余渐渐透明的渐层，淡入淡出，`spins` 时沿着边慢慢绕。`outset`：奶油底按钮画在外面一圈（贴边看不见）
    func launcherHoverEdge<S: InsettableShape>(_ shape: S, on: Bool, outset: CGFloat = 0, spins: Bool = true) -> some View {
        overlay {
            ZStack { if on { LauncherHoverEdge(shape: shape.inset(by: -outset), spins: spins).transition(.opacity) } }
                .animation(.easeOut(duration: on ? 0.28 : 0.45), value: on)
                .allowsHitTesting(false).accessibilityHidden(true)
        }
    }
}

private struct LauncherHoverEdge<S: InsettableShape>: View {
    let shape: S
    let spins: Bool
    @State private var start = Date()
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    private static var turn: Double { 5 }   // 一圈几秒
    var body: some View {
        if spins, !reduceMotion, !LauncherMotion.still {
            TimelineView(.animation(minimumInterval: 1 / 60)) { context in
                edge(max(0, context.date.timeIntervalSince(start)) / Self.turn * 360)
            }
        } else { edge(0) }
    }
    /// 从左上角亮起
    private func edge(_ degrees: Double) -> some View {
        let light = LauncherTheme.Colors.focus
        return shape.strokeBorder(AngularGradient(stops: [.init(color: light, location: 0), .init(color: light.opacity(0.42), location: 0.22),
                                                          .init(color: light.opacity(0.04), location: 0.42), .init(color: light.opacity(0.04), location: 0.62),
                                                          .init(color: light.opacity(0.42), location: 0.82), .init(color: light, location: 1)],
                                                  center: .center, angle: .degrees(degrees - 150)),
                                  lineWidth: LauncherTheme.Focus.hoverWidth)
    }
}

/// 手柄 / 键盘焦点停在这里：奶油色的一圈，最暗的地方也看得见；一段亮光沿着边慢慢绕，亮的那段往外微微发光，
/// 正中最宽、往两边收窄到没有。
/// 光晕只画在外面，不占版面、不照进控件里。鼠标指到的 `launcherHoverEdge` 没有光晕，两种分得开
package struct LauncherFocusRing: View {
    private let radius: CGFloat
    private let lineWidth: CGFloat
    package init(radius: CGFloat, lineWidth: CGFloat = LauncherTheme.Focus.lineWidth) { self.radius = radius; self.lineWidth = lineWidth }
    /// 光晕往外最多到这里，放它的视图要留出这么宽
    package static let reach: CGFloat = 8
    private static var turn: Double { 5 }
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    package var body: some View {
        Group {
            if reduceMotion || LauncherMotion.still { ring(0) }
            else {
                TimelineView(.animation(minimumInterval: 1 / 30)) { context in   // 按时钟算角度：焦点换到别的控件时亮光接着绕，不重来
                    ring(context.date.timeIntervalSinceReferenceDate.truncatingRemainder(dividingBy: Self.turn) / Self.turn * 360)
                }
            }
        }
        .allowsHitTesting(false).accessibilityHidden(true)
    }
    private func ring(_ degrees: Double) -> some View {
        let shape = RoundedRectangle(cornerRadius: radius, style: .circular)
        return ZStack {
            LauncherFocusGlow(radius: radius, degrees: degrees, reach: Self.reach).padding(-Self.reach)
            shape.strokeBorder(light(0.92, 0.64, 0.42, degrees), lineWidth: lineWidth)
        }
    }
    /// 从左上角亮起，绕半圈暗到 `low`
    private func light(_ high: Double, _ middle: Double, _ low: Double, _ degrees: Double) -> AngularGradient {
        let c = LauncherPalette.cream
        return AngularGradient(stops: [.init(color: c.opacity(high), location: 0), .init(color: c.opacity(middle), location: 0.2),
                                       .init(color: c.opacity(low), location: 0.4), .init(color: c.opacity(low), location: 0.62),
                                       .init(color: c.opacity(middle), location: 0.82), .init(color: c.opacity(high), location: 1)],
                               center: .center, angle: .degrees(degrees - 150))
    }
}

/// 月牙形的光晕：沿着边在亮点两侧排一串小光斑，离亮点越远越小越淡，所以不是等宽的一圈。中间挖空，不照进控件里
private struct LauncherFocusGlow: View {
    let radius: CGFloat
    let degrees: Double
    let reach: CGFloat
    var body: some View {
        Canvas { context, size in
            let rect = CGRect(origin: .zero, size: size).insetBy(dx: reach, dy: reach)
            guard rect.width > 0, rect.height > 0 else { return }
            var outside = Path(CGRect(origin: .zero, size: size))
            outside.addPath(RoundedRectangle(cornerRadius: radius, style: .circular).path(in: rect))
            context.clip(to: outside, style: FillStyle(eoFill: true))
            let middle = Self.distance(degrees: degrees - 150, in: rect)
            // 光斑小、排得密、拉得长：贴着边的一道细光，不是鼓出来的一团
            let step = min(3, (rect.width + rect.height) * 0.022)
            let density = Double(step / 3)   // 小控件的光斑挤在一起，按疏密压暗，亮度才和大按钮一样
            for k in -16...16 {
                let weight = pow(cos(Double(k) / 17 * .pi / 2), 2)
                let strength = weight * density
                let point = Self.point(at: middle + CGFloat(k) * step, in: rect, radius: min(radius, rect.width / 2, rect.height / 2))
                let spot = 1.5 + 4 * CGFloat(weight) * CGFloat(max(0.7, density))
                let cream = LauncherPalette.cream
                context.fill(Path(ellipseIn: CGRect(x: point.x - spot, y: point.y - spot, width: spot * 2, height: spot * 2)),
                             with: .radialGradient(Gradient(stops: [.init(color: cream.opacity(0.09 * strength), location: 0),
                                                                    .init(color: cream.opacity(0.035 * strength), location: 0.5),
                                                                    .init(color: cream.opacity(0), location: 1)]),
                                                   center: point, startRadius: 0, endRadius: spot))
            }
        }
    }
    /// 从中心朝这个角度看出去，碰到边的地方离左上角多远（顺时针沿着边量）。和渐层的亮点是同一个方向
    static func distance(degrees: Double, in rect: CGRect) -> CGFloat {
        let u = CGFloat(cos(degrees * .pi / 180)), v = CGFloat(sin(degrees * .pi / 180)), w = rect.width, h = rect.height
        let across = w / 2 / max(abs(u), 1e-6), down = h / 2 / max(abs(v), 1e-6)
        if across < down { let y = h / 2 + v * across; return u > 0 ? w + y : 2 * (w + h) - y }
        let x = w / 2 + u * down
        return v < 0 ? x : 2 * w + h - x
    }
    static func point(at distance: CGFloat, in rect: CGRect, radius r: CGFloat) -> CGPoint {
        let w = rect.width, h = rect.height, around = 2 * (w + h)
        var s = distance.truncatingRemainder(dividingBy: around); if s < 0 { s += around }
        var p: CGPoint
        if s < w { p = CGPoint(x: s, y: 0) } else if s < w + h { p = CGPoint(x: w, y: s - w) }
        else if s < 2 * w + h { p = CGPoint(x: 2 * w + h - s, y: h) } else { p = CGPoint(x: 0, y: around - s) }
        // 直角改成圆角：落在角上的点拉回圆弧
        let corner = CGPoint(x: min(w - r, max(r, p.x)), y: min(h - r, max(r, p.y)))
        let dx = p.x - corner.x, dy = p.y - corner.y, d = hypot(dx, dy)
        if d > r, d > 0 { p = CGPoint(x: corner.x + dx / d * r, y: corner.y + dy / d * r) }
        return CGPoint(x: p.x + rect.minX, y: p.y + rect.minY)
    }
}

/// 飘过按钮的柔光：一团边缘化开的椭圆，一指到就在左侧亮起，再慢慢往右飘开（从按钮外面进来会显得迟钝，飘快了又太抢眼）。开了「减弱动态效果」时不动，只整体亮一点点
private struct LauncherSheen: View {
    let on: Bool
    @State private var progress: CGFloat = 1
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    private var still: Bool { reduceMotion || LauncherMotion.still }
    var body: some View {
        Group {
            if still { Color.white.opacity(on ? 0.12 : 0) }
            else { Color.clear.modifier(LauncherSheenGlow(progress: progress)) }
        }
        .onChange(of: on) { inside in
            guard inside, !still else { return }
            var reset = Transaction(); reset.disablesAnimations = true
            withTransaction(reset) { progress = 0 }
            DispatchQueue.main.async { withAnimation(.linear(duration: 1.7)) { progress = 1 } }
        }
    }
}

private struct LauncherSheenGlow: ViewModifier, Animatable {
    var progress: CGFloat
    var animatableData: CGFloat { get { progress } set { progress = newValue } }
    /// 亮起和飘动分开算：0.15 秒内就在左侧亮起，位置匀缓地往右走，后半段边走边淡
    private var glow: Double {
        func smooth(_ x: Double) -> Double { let t = min(1, max(0, x)); return t * t * (3 - 2 * t) }
        let t = Double(progress)
        return smooth(t / 0.09) * (1 - smooth((t - 0.4) / 0.6))
    }
    func body(content: Content) -> some View {
        content.overlay {
            GeometryReader { g in
                let width = max(g.size.height * 2.8, g.size.width * 0.6)
                EllipticalGradient(stops: [.init(color: .white.opacity(0.5), location: 0), .init(color: .white.opacity(0.26), location: 0.4),
                                           .init(color: .white.opacity(0.07), location: 0.75), .init(color: .white.opacity(0), location: 1)])
                    .frame(width: width, height: g.size.height * 2)
                    .position(x: g.size.width * (0.1 + sin(progress * .pi / 2)), y: g.size.height * 0.45)
                    .opacity(glow)
            }
        }
    }
}

package extension View {
    /// 能点的东西鼠标移上去换成手指。`controllerButtonStyle` / `controllerControl` 已经带上，只有不经过它们的（菜单、链接、整行点按）才另外写
    @ViewBuilder func launcherHandCursor(_ on: Bool = true) -> some View {
        if #available(macOS 15.0, *) { pointerStyle(on ? .link : nil) }
        else { onHover { inside in if inside, on { NSCursor.pointingHand.set() } else { NSCursor.arrow.set() } } }
    }
}

/// 把一张封面化成柔光：缩到很小、糊开、压到固定亮度以下。每张图只算一次，之后只是放大一张小图
package enum LauncherGlow {
    /// 当前这款的画面。独立窗口（手柄面板、悬停提示、小横幅）不在主窗口的视图树里，环境传不过去，从这里取
    package static var current: NSImage?
    /// 化开以后最亮的地方也不超过这个亮度：纯白封面上，次要文字的对比度仍够 4.5:1
    package static let peak: Float = 0.34
    private static let width = 48, height = 27
    private static let cache: NSCache<NSImage, NSImage> = { let c = NSCache<NSImage, NSImage>(); c.countLimit = 32; return c }()

    package static func image(_ source: NSImage) -> NSImage? {
        if let done = cache.object(forKey: source) { return done }
        guard let cg = source.cgImage(forProposedRect: nil, context: nil, hints: nil), let made = blurred(cg) else { return nil }
        let image = NSImage(cgImage: made, size: NSSize(width: width, height: height))
        cache.setObject(image, forKey: source)
        return image
    }

    package static func blurred(_ cg: CGImage) -> CGImage? {
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        let space = CGColorSpace(name: CGColorSpace.sRGB)!, info = CGImageAlphaInfo.noneSkipLast.rawValue
        let fit = max(CGFloat(width) / CGFloat(cg.width), CGFloat(height) / CGFloat(cg.height))
        let size = CGSize(width: CGFloat(cg.width) * fit, height: CGFloat(cg.height) * fit)
        let drawn = bytes.withUnsafeMutableBytes { raw -> Bool in
            guard let context = CGContext(data: raw.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4, space: space, bitmapInfo: info) else { return false }
            context.interpolationQuality = .high
            context.draw(cg, in: CGRect(x: (CGFloat(width) - size.width) / 2, y: (CGFloat(height) - size.height) / 2, width: size.width, height: size.height))
            return true
        }
        guard drawn else { return nil }
        var channels = (0..<3).map { c in (0..<width * height).map { Float(bytes[$0 * 4 + c]) / 255 } }
        for c in 0..<3 { for _ in 0..<3 { channels[c] = box(channels[c], radius: 4, step: 1, line: width, count: height, next: width); channels[c] = box(channels[c], radius: 4, step: width, line: height, count: width, next: 1) } }
        let brightest = channels.compactMap { $0.max() }.max() ?? 0
        let scale = brightest > peak ? peak / brightest : 1
        for i in 0..<width * height { for c in 0..<3 { bytes[i * 4 + c] = UInt8(min(max(channels[c][i] * scale, 0), 1) * 255) }; bytes[i * 4 + 3] = 255 }
        guard let provider = CGDataProvider(data: Data(bytes) as CFData) else { return nil }
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4, space: space,
                       bitmapInfo: CGBitmapInfo(rawValue: info), provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    /// 沿一个方向取平均，边上重复最外那一格
    private static func box(_ v: [Float], radius: Int, step: Int, line: Int, count: Int, next: Int) -> [Float] {
        var out = v
        for l in 0..<count {
            for i in 0..<line {
                var sum: Float = 0
                for k in -radius...radius { sum += v[l * next + min(max(i + k, 0), line - 1) * step] }
                out[l * next + i * step] = sum / Float(2 * radius + 1)
            }
        }
        return out
    }
}

// ---- 列表 ----

/// 一行（或一个选项块）：平时没有框，指到时浮出渐层亮边加一层淡底；选中的选项块底色一直留着，不靠框来分
private struct LauncherHighlight: ViewModifier {
    let selected: Bool
    let interactive: Bool
    let radius: CGFloat
    var rest: Color = .clear
    /// 整行很宽，亮边绕起来太抢眼：只有按钮大小的控件才转
    var spins = false
    @Environment(\.isEnabled) private var enabled
    @State private var hovered = false
    func body(content: Content) -> some View {
        let shape = RoundedRectangle(cornerRadius: radius, style: .continuous)
        let hot = hovered && interactive && enabled
        content
            .background(selected ? LauncherTheme.Colors.active : hot ? LauncherTheme.Colors.hover : rest, in: shape)
            .launcherHoverEdge(shape, on: hot, spins: spins)
            .contentShape(shape)
            .onHover { hovered = $0 }
            .animation(.easeOut(duration: 0.12), value: hovered)
    }
}

package extension View {
    /// 列表里的一行：文字、分隔线和标题共用同一条左右缘，只有指到时的亮框往两侧伸出去。放在 `launcherList()` 里；行与行之间放 `CardDivider()`。
    ///   选中由行里的勾选框 / 圆点表示，不垫底色：底色比分隔线宽，看起来就是没对齐
    ///   `interactive`：整行就是一个按钮（展开、勾选）时才给；右边有按钮、下拉、开关的行不给，亮框在那个控件上
    func launcherRow(interactive: Bool = false, vertical: CGFloat = LauncherTheme.Space.medium) -> some View {
        frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, LauncherTheme.Metrics.rowInset).padding(.vertical, vertical)
            .modifier(LauncherHighlight(selected: false, interactive: interactive, radius: LauncherTheme.Focus.rowRadius))
    }

    /// 装行的一列：把行左右那点留白抵回去，行里的字就和上面的标题对齐
    func launcherList() -> some View { padding(.horizontal, -LauncherTheme.Metrics.rowInset) }

    /// 下拉、按键格这类自己画底的控件：指到时和按钮一样浮出亮边
    func launcherControlHover() -> some View {
        modifier(LauncherHighlight(selected: false, interactive: true, radius: LauncherTheme.Metrics.controlRadius, spins: true))
    }

    /// 并排的几个选项（安装方式、出包平台）：一层淡底，没有框；指到和选中的样子和列表行一样
    func launcherTile(selected: Bool = false, interactive: Bool = true) -> some View {
        modifier(LauncherHighlight(selected: selected, interactive: interactive, radius: LauncherTheme.Metrics.cardRadius, rest: LauncherTheme.Colors.card))
    }

    /// 整页里唯一的一块面板（欢迎页的步骤）：淡底加一圈细边。内容自己留白 24（在面板里滚动时，留白要跟着内容走）
    func launcherPanel() -> some View {
        let shape = RoundedRectangle(cornerRadius: LauncherTheme.Radius.large)
        return background(shape.fill(LauncherTheme.Colors.card))
            .overlay(shape.strokeBorder(LauncherTheme.Colors.border, lineWidth: 1))
    }

    /// 要用户看一眼或动手的话：左边一道色条。琥珀 = 要你处理，红 = 出错了；别的内容不用
    func launcherNotice(_ color: Color = LauncherPalette.warning) -> some View {
        frame(maxWidth: .infinity, alignment: .leading)
            .padding(.leading, LauncherTheme.Space.large).padding(.vertical, LauncherTheme.Space.small)
            .overlay(alignment: .leading) { Capsule(style: .circular).fill(color).frame(width: 3).accessibilityHidden(true) }
    }
}

/// 一组内容：标题（右边可以放这一组的动作）、一条细线、内容。不画框
package struct LauncherSection<Actions: View, Content: View>: View {
    let title: String
    let note: String
    let actions: Actions
    let content: Content
    package init(_ title: String, note: String = "", @ViewBuilder actions: () -> Actions, @ViewBuilder content: () -> Content) {
        self.title = title; self.note = note; self.actions = actions(); self.content = content()
    }
    package var body: some View {
        VStack(alignment: .leading, spacing: LauncherTheme.Space.medium) {
            ViewThatFits(in: .horizontal) {   // 放不下时动作换到标题下面
                HStack(spacing: LauncherTheme.Space.large) { heading.frame(idealWidth: 280, maxWidth: .infinity, alignment: .leading); actions }
                VStack(alignment: .leading, spacing: LauncherTheme.Space.medium) { heading; actions }
            }
            Rectangle().fill(LauncherTheme.Colors.border).frame(height: 1).accessibilityHidden(true)
            content
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }
    private var heading: some View {
        VStack(alignment: .leading, spacing: LauncherTheme.Space.xSmall) {
            Text(title).launcherLabel()
            if !note.isEmpty { Text(LauncherCopy.note(note)).font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.tertiary).launcherWrap() }
        }
    }
}

package extension LauncherSection where Actions == EmptyView {
    init(_ title: String, note: String = "", @ViewBuilder content: () -> Content) { self.init(title, note: note, actions: { EmptyView() }, content: content) }
}

// ---- 分页 ----

/// 分页名下面那条线：首页的分类和弹窗里的分页同一条
package struct LauncherTabUnderline: View {
    let on: Bool
    package init(_ on: Bool) { self.on = on }
    package var body: some View {
        Capsule(style: .circular).fill(on ? LauncherTheme.Colors.text : .clear).frame(height: 2).accessibilityHidden(true)
    }
}

/// 同一个弹窗里切换几页：图标 + 字，选中的那页字变白、下面一条线。在一行设置里选一个值用 LauncherSegmented
package struct LauncherTabs: View {
    let options: [(value: String, label: String)]
    let selection: String
    let idPrefix: String
    let symbols: [String: String]
    let dots: [String: Color]
    let choose: (String) -> Void
    @State private var hovered: String?
    /// `idPrefix` + 值 = 手柄和辅助功能用的编号；`dots`：字后面的状态点
    package init(options: [(value: String, label: String)], selection: String, idPrefix: String, symbols: [String: String] = [:],
                 dots: [String: Color] = [:], choose: @escaping (String) -> Void) {
        self.options = options; self.selection = selection; self.idPrefix = idPrefix; self.symbols = symbols; self.dots = dots; self.choose = choose
    }
    package var body: some View {
        HStack(spacing: LauncherTheme.Space.section) {
            ForEach(options, id: \.value) { o in
                let on = o.value == selection
                Button { withAnimation(.easeOut(duration: 0.15)) { choose(o.value) } } label: {
                    HStack(spacing: 6) {
                        if let symbol = symbols[o.value] { Image(systemName: symbol).font(.system(size: LauncherTheme.IconSize.button, weight: .semibold)).accessibilityHidden(true) }
                        ZStack {   // 加重的字一直占着宽度，换页时旁边的不挪
                            Text(o.label).font(LauncherTheme.TypeStyle.section).hidden()
                            Text(o.label).font(on ? LauncherTheme.TypeStyle.section : LauncherTheme.TypeStyle.body)
                        }
                        .lineLimit(1).minimumScaleFactor(0.85)
                        if let dot = dots[o.value] { Circle().fill(dot).frame(width: 6, height: 6) }
                    }
                    .foregroundStyle(on || hovered == o.value ? LauncherTheme.Colors.text : LauncherTheme.Colors.secondary)
                    .transaction { $0.animation = nil }   // 换页的动画里字重会变：跟着动画走，粗细两份字会叠着淡入淡出，看起来在闪
                    .frame(height: LauncherControl.height)
                    .overlay(alignment: .bottom) { LauncherTabUnderline(on) }
                    .contentShape(Rectangle())
                }
                .controllerButtonStyle(.launcherSteady)
                .controllerID(idPrefix + o.value).accessibilityIdentifier(idPrefix + o.value)
                .accessibilityAddTraits(on ? .isSelected : [])
                .onHover { hovered = $0 ? o.value : (hovered == o.value ? nil : hovered) }
            }
        }
        .onAppear { PadTabs.selected[idPrefix] = selection }.onChange(of: selection) { PadTabs.selected[idPrefix] = $0 }
    }
}

/// 只显示、不能点的状态标签（目前玩家、游戏运行中）：淡底胶囊，图标加一两个词。名字太长时尾端省略，鼠标停上去看全名
package struct LauncherStateTag: View {
    let symbol: String?, text: String, warning: Bool
    package init(_ text: String, symbol: String? = nil, warning: Bool = false) { self.text = text; self.symbol = symbol; self.warning = warning }
    package var body: some View {
        HStack(spacing: 6) {
            if let symbol { Image(systemName: symbol).font(.system(size: LauncherTheme.IconSize.small, weight: .semibold)) }
            Text(text).font(LauncherTheme.TypeStyle.captionStrong).lineLimit(1).truncationMode(.tail)
        }
        .foregroundStyle(warning ? LauncherPalette.warning : LauncherTheme.Colors.text)
        .padding(.horizontal, LauncherTheme.Space.medium).frame(height: 26)
        .background(LauncherTheme.Colors.control, in: Capsule(style: .circular))
        .help(text).accessibilityElement(children: .combine)
    }
}

/// 要玩家看一眼的两级提醒：左边色条，一行黄色粗体说是什么事，下面次要色说怎么办
package struct LauncherWarning: View {
    let title: String, note: String
    package init(_ title: String, _ note: String) { self.title = title; self.note = note }
    package var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            Text(title).font(LauncherTheme.TypeStyle.captionStrong).foregroundStyle(LauncherPalette.warning).launcherWrap()
            Text(note).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).launcherWrap()
        }
        .padding(.leading, LauncherTheme.Space.medium).padding(.vertical, 2)
        .overlay(alignment: .leading) { Capsule(style: .circular).fill(LauncherPalette.warning).frame(width: 3).accessibilityHidden(true) }
        .frame(maxWidth: .infinity, alignment: .leading)
        .accessibilityElement(children: .combine)
    }
}

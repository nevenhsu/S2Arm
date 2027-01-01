// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 预先编译的按钮，和开始游戏前「别的任务要不要先暂停」
import SwiftUI
import NXCore
import NXModel
import NXLauncher
import S2ArmAppleAdapter

/// 游戏库那一排的「预先编译」：几种状态占同一个宽度（这个语言里最长的那句），换字时旁边的按钮不动
struct HeroPrecompileButton: View {
    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    let game: GameSummary

    private func percent(_ key: String, _ f: Double?) -> String { loc.t(key).replacingOccurrences(of: "{0}", with: "\(Int((f ?? 0) * 100))%") }
    private func title(_ s: PrecompileButton) -> String {
        switch s {
        case .hidden, .idle: return loc.t("home.precompile")
        case .queued: return loc.t("task.queued")
        case .running(let f): return percent("home.precompile.running", f)
        case .paused(let f): return percent("home.precompile.resume", f)
        case .done: return loc.t("home.precompile.done")
        }
    }
    private func tip(_ s: PrecompileButton) -> String {
        switch s {
        case .running, .queued: return loc.t("home.currentTask")
        case .done, .hidden: return ""
        default: return loc.t("home.precompile.tip")
        }
    }

    var body: some View {
        let s = model.precompileButton(game)
        if s != .hidden {
            Button { model.pressPrecompile(game) } label: {
                ViewThatFits(in: .horizontal) {
                    HeroSteadyLabel(title: title(s), all: ([.idle, .queued, .running(1), .paused(1), .done] as [PrecompileButton]).map(title)) { icon(s) }
                    icon(s).heroIconOnly()
                }
                .foregroundStyle(s == .done ? LauncherPalette.ready : LauncherTheme.Colors.text)
            }
            .controllerButtonStyle(ConsolePillButtonStyle()).disabled(s == .done)
            .controllerID("hero.precompile").accessibilityIdentifier("hero.precompile").accessibilityLabel(title(s))
            .modifier(LauncherFocusTooltip(text: tip(s), id: "hero.precompile", placement: .below))
        }
    }

    @ViewBuilder private func icon(_ s: PrecompileButton) -> some View {
        switch s {
        case .running: LauncherSpinner()
        case .done: Image(systemName: "checkmark")
        default: Image(systemName: LauncherIcon.precompile)
        }
    }
}

struct PlayAskHost: View {
    @ObservedObject var model: S2ArmLauncherModel
    @ObservedObject var covers: CoverCache
    @EnvironmentObject var loc: Localizer
    var body: some View {
        Color.clear.frame(width: 0, height: 0)
            .sheet(item: $model.playAsk) { ask in PlayAskSheet(model: model, covers: covers, ask: ask).environmentObject(loc) }
    }
}

/// 开始游戏前：别的任务还在跑或排着，先暂停还是直接开始
struct PlayAskSheet: View {
    @ObservedObject var model: S2ArmLauncherModel
    @ObservedObject var covers: CoverCache
    @EnvironmentObject var loc: Localizer
    let ask: PlayAsk
    /// 弹出时的那几件：看着的时候做完了也不跳动
    @State private var shown: [LauncherTask] = []
    private var text: TaskText { TaskText(loc: loc) }

    private func count(_ key: String, _ n: Int) -> String? { n == 0 ? nil : loc.t(key).replacingOccurrences(of: "{0}", with: "\(n)") }
    private func line(_ t: LauncherTask) -> String {
        if t.state == .queued { return text.noun(t) + " · " + loc.t("task.queued") }
        let doing = (t.device == nil ? text.noun(t) : text.sub(t)) + (t.fraction.map { " \(Int($0 * 100))%" } ?? "")
        return S2ArmLauncherModel.pausable(t) ? doing : doing + " · " + loc.t("play.ask.keeps")
    }

    var body: some View {
        let now = model.tasksBesidePlay(ask.game.id)
        let tasks = (shown.isEmpty ? now : shown).map { old in now.first { $0.id == old.id } ?? old }
        let queued = tasks.filter { $0.state == .queued }.count
        let canPause = queued > 0 || tasks.contains(where: S2ArmLauncherModel.pausable)
        VStack(alignment: .leading, spacing: 0) {
            LauncherSheetHeading(loc.t("library.play"), game: ask.game.name).launcherSheetHeader()
            VStack(alignment: .leading, spacing: LauncherTheme.Space.medium) {
                Text([count("play.ask.running", tasks.count - queued), count("play.ask.queued", queued)].compactMap { $0 }.joined(separator: loc.t("task.and")) + loc.t("play.ask.slow"))
                    .font(LauncherTheme.TypeStyle.detailStrong).foregroundStyle(LauncherPalette.warning).monospacedDigit().launcherWrap()
                ForEach(tasks) { t in
                    HStack(spacing: LauncherTheme.Space.medium) {
                        TaskArtwork(covers: covers, game: t.game(in: model.games)).frame(width: 70, height: 40)
                            .clipShape(RoundedRectangle(cornerRadius: LauncherTheme.Radius.small, style: .continuous)).accessibilityHidden(true)
                        VStack(alignment: .leading, spacing: LauncherTheme.Space.xSmall) {
                            Text(text.name(t)).font(LauncherTheme.TypeStyle.detailStrong).lineLimit(1)
                            Text(line(t)).font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.secondary).monospacedDigit().launcherWrap()
                        }
                    }
                    .accessibilityElement(children: .combine)
                }
                if canPause { Text(loc.t("play.ask.note")).font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.secondary).launcherWrap() }
            }
            .launcherSheetBody()
            LauncherSheetFooter {
                Spacer()
                Button(loc.t("task.cancel"), icon: "xmark") { model.playAsk = nil }
                    .controllerButtonStyle(LauncherSecondaryButtonStyle()).keyboardShortcut(.cancelAction).controllerID("play.ask.cancel").controllerShortcut(.back)
                if canPause {
                    Button(loc.t("play.ask.direct"), icon: "play.fill") { model.answerPlay(ask, pausing: false) }
                        .controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerID("play.ask.direct")
                    Button(loc.t("play.ask.pause"), icon: "pause.fill") { model.answerPlay(ask, pausing: true) }
                        .controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger).controllerID("play.ask.pause")
                } else {
                    Button(loc.t("play.ask.direct"), icon: "play.fill") { model.answerPlay(ask, pausing: false) }
                        .controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger).controllerID("play.ask.direct")
                }
            }
        }
        .launcherSheet(.compact, height: nil)
        .onAppear { shown = now }
        .accessibilityElement(children: .contain).accessibilityIdentifier("play.ask")
    }
}

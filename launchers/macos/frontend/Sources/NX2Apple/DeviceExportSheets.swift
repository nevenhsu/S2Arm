// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 导出 Android 包、安装到 Apple TV：和 iPhone 的导出确认页同一套排法——勾要做的事，设备在右边选，底栏开始。
import SwiftUI
import NXCore
import NXModel
import NXLauncher
import S2ArmAppleAdapter

struct DeviceExportRequest: Identifiable, Equatable {
    enum Kind: String { case android, appleTV }
    let kind: Kind
    let gameID: String
    var id: String { kind.rawValue + gameID }
}

struct DeviceExportSheet: View {
    @ObservedObject var model: S2ArmLauncherModel
    let request: DeviceExportRequest
    /// 出现时现查设备；离屏截图测试关掉
    var refreshOnAppear = true
    var body: some View {
        switch request.kind {
        case .android: AndroidExportSheet(model: model, id: request.gameID, refreshOnAppear: refreshOnAppear)
        case .appleTV: AppleTVSheet(model: model, id: request.gameID, refreshOnAppear: refreshOnAppear)
        }
    }
}

private struct DeviceSheetFrame<Badge: View, Content: View, Footer: View>: View {
    @Environment(\.dismiss) private var dismiss
    @EnvironmentObject var loc: Localizer
    let title: String
    let game: String
    /// 底栏左下角的按钮
    var leading: AnyView? = nil
    @ViewBuilder let badge: Badge
    @ViewBuilder let content: Content
    @ViewBuilder let footer: Footer
    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            VStack(alignment: .leading, spacing: LauncherTheme.Space.xSmall) {
                HStack(spacing: LauncherTheme.Space.small) {
                    Text(title).font(LauncherTheme.TypeStyle.title).accessibilityAddTraits(.isHeader)
                    badge
                }
                Text(game).font(LauncherTheme.TypeStyle.detail).foregroundStyle(.secondary).lineLimit(1).truncationMode(.middle).help(game)
            }
            .launcherSheetHeader()
            LauncherSheetScroll { content }
            LauncherSheetFooter {
                leading
                Spacer(minLength: 0)
                Button(loc.t("s2arm.job.cancel")) { dismiss() }.controllerButtonStyle(LauncherSecondaryButtonStyle())
                    .keyboardShortcut(.cancelAction).controllerShortcut(.back).controllerID("devicesheet.cancel")
                footer
            }
        }
        .onExitCommand { dismiss() }
        .launcherSheet(.form, height: nil)
        .font(LauncherTheme.TypeStyle.detail).preferredColorScheme(.dark).tint(LauncherPalette.cream)
    }
}

// ---- 安卓 ----

extension S2ArmLauncherModel.AndroidGameState {
    /// 状态的字、图标和颜色：手机页和导出弹窗同一套
    func look(_ loc: Localizer) -> (text: String, symbol: String, color: Color) {
        switch self {
        case .same: return (loc.t("console.android.same"), "checkmark", LauncherPalette.ready)
        case .changed: return (loc.t("console.android.changed"), "exclamationmark.triangle", LauncherPalette.warning)
        case .present: return (BackendText.launcherText("console.game.present", language: loc.lang.sharedCode), "checkmark", LauncherPalette.ready)
        case .notSent: return (loc.t("console.android.notSent"), "", LauncherTheme.Colors.secondary)
        }
    }
}

private struct AndroidExportSheet: View {
    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    @Environment(\.dismiss) private var dismiss
    let id: String
    let refreshOnAppear: Bool
    /// nil = 玩家没动过：有手机就传，没有就导出到文件夹
    @State private var send: Bool?
    @State private var toFolder: Bool?
    @State private var folder = ExportFolder.chosen

    private var game: GameSummary? { model.games.first { $0.id == id } }
    /// 这台手机上的这款；没出过包、还没读到装了什么 → nil，不写
    private func state(_ row: [String: Any]) -> S2ArmLauncherModel.AndroidGameState? {
        guard game?.androidReady == true, S2ArmLauncherModel.androidUsable(row) else { return nil }
        return S2ArmLauncherModel.androidGameState(id, installed: S2ArmLauncherModel.androidInstalled(row))
    }
    /// 选单每一行：名称 · 状态
    private var phones: [(value: String, label: String)] {
        model.androidPhones.compactMap { d in
            guard let serial = d["serial"] as? String else { return nil }
            let name = S2ArmLauncherModel.androidPhoneName(d)
            guard S2ArmLauncherModel.androidUsable(d) else { return (serial, loc.t("export.phone.unauthorized").replacingOccurrences(of: "{0}", with: name)) }
            return (serial, state(d).map { name + " · " + $0.look(loc).text } ?? name)
        }
    }
    private var row: [String: Any]? { model.androidPhones.first { $0["serial"] as? String == phone } }
    /// 选单按钮上只写手机名，状态已经写在左边
    private var phoneTitle: String? { row.flatMap { S2ArmLauncherModel.androidUsable($0) ? S2ArmLauncherModel.androidPhoneName($0) : nil } }
    private var stale: String? { game.flatMap(model.androidStale).map { loc.t("androidsheet.stale." + $0) } }
    private var phone: String { model.androidPhone ?? phones.first?.value ?? "" }
    private var sends: Bool { !phones.isEmpty && (send ?? true) }
    private var exports: Bool { toFolder ?? phones.isEmpty }
    /// 作业层写成品的地方：<游戏库>/Android，每款一个 <程序号> 子文件夹
    private var packages: String { (model.provider.client.environment.library as NSString).appendingPathComponent("Android") }
    /// 打开这款留在游戏库里的包；没出过就不放
    private var package: AnyView? {
        guard let game, game.androidReady else { return nil }
        return AnyView(Button { model.revealAndroidFiles((packages as NSString).appendingPathComponent(game.id.uppercased())) } label: { Label(loc.t("androidsheet.package"), systemImage: "folder") }
            .controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerID("androidsheet.package")
            .modifier(LauncherFocusTooltip(text: loc.t("androidsheet.package.tip"), id: "androidsheet.package")))
    }

    var body: some View {
        DeviceSheetFrame(title: loc.t("androidsheet.title"), game: game?.name ?? "", leading: package) {
            LauncherBadge.beta(LauncherTheme.Colors.secondary)
        } content: {
            VStack(alignment: .leading, spacing: 0) {
                Text(loc.t("androidsheet.to")).font(LauncherTheme.TypeStyle.card).accessibilityAddTraits(.isHeader).padding(.bottom, LauncherTheme.Space.small)
                ExportCheckRow(title: loc.t("androidsheet.phone"), on: sends, enabled: !phones.isEmpty, id: "androidsheet.phone", toggle: { send = !sends }) {
                    phoneNote
                } trailing: {
                    LauncherDropdown(options: phones, selection: phone, label: loc.t("androidsheet.phone"), title: phoneTitle, none: loc.t("dropdown.none")) { model.androidPhoneChoice = $0; send = true }
                        .accessibilityValue(phones.first { $0.value == phone }?.label ?? "")
                        .controllerID("androidsheet.phone.pick")
                    ExportRefreshButton(title: BackendText.launcherText("export.android.refresh", language: loc.lang.sharedCode), id: "androidsheet.refresh") { model.loadAndroidPhonesThenGames() }
                }
                CardDivider(full: true)
                ExportFolderRow(on: exports, folder: $folder, home: packages,
                                warning: phones.isEmpty ? stale : nil, info: loc.t("androidsheet.folder.info"), id: "androidsheet.folder") { toFolder = $0 }
            }
        } footer: {
            Button { start() } label: { Label(loc.t("exportsheet.go"), systemImage: "square.and.arrow.up") }
                .controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger)
                .disabled(model.androidUpdating.contains(id)).controllerID("androidsheet.start")
        }
        .onAppear { if refreshOnAppear { model.loadAndroidPhonesThenGames() } }
    }

    /// 只写一行：没接手机 > 会重新出包 > 这台手机上的状态 > 平常的说明
    @ViewBuilder private var phoneNote: some View {
        if phones.isEmpty {
            Text(loc.t("androidsheet.phone.none")).launcherWrap()
        } else if let stale {
            ExportStatusLine(text: stale, symbol: "exclamationmark.triangle", color: LauncherPalette.warning)
        } else if let look = row.flatMap(state)?.look(loc) {
            ExportStatusLine(text: look.text, symbol: look.symbol, color: look.color)
        } else {
            Text(loc.t("androidsheet.phone.note")).launcherWrap()
        }
    }

    private func start() {
        // 一台都没选定时点下还会现读一次列表（exportAndroid）；玩家关掉「传到手机」就只出文件
        if sends { model.androidPhoneChoice = phone }
        let send = sends || phones.isEmpty, folder = exports ? folder : nil
        Task { await model.exportAndroid(id, send: send, folder: folder) }
        dismiss()
    }
}

// ---- Apple TV ----

private struct AppleTVSheet: View {
    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    @Environment(\.dismiss) private var dismiss
    let id: String
    let refreshOnAppear: Bool
    @State private var toTV: Bool?
    @State private var toFolder: Bool?
    @State private var folder = ExportFolder.chosen

    private var tvs: [(value: String, label: String)] { model.appleTVOptions(offline: loc.t("export.tv.offline")) }
    private var installs: Bool { !tvs.isEmpty && (toTV ?? true) }
    private var exports: Bool { toFolder ?? tvs.isEmpty }
    private var game: GameSummary? { model.games.first { $0.id == id } }
    private var home: String {
        (model.provider.client.environment.library as NSString).appendingPathComponent(loc.lang.code.hasPrefix("zh") ? "S2Arm Apple TV 导出" : "S2Arm Apple TV Export")
    }

    var body: some View {
        DeviceSheetFrame(title: loc.t("tvsheet.title"), game: game?.name ?? "") {
            EmptyView()
        } content: {
            VStack(alignment: .leading, spacing: 0) {
                Text(loc.t("tvsheet.how")).font(LauncherTheme.TypeStyle.card).accessibilityAddTraits(.isHeader).padding(.bottom, LauncherTheme.Space.small)
                ExportCheckRow(title: loc.t("tvsheet.tv"), on: installs, enabled: !tvs.isEmpty, id: "tvsheet.tv", toggle: { toTV = !installs }) {
                    Text(loc.t(tvs.isEmpty ? "export.tv.none" : "tvsheet.tv.note")).launcherWrap()
                } trailing: {
                    LauncherDropdown(options: tvs, selection: model.preferredAppleTV ?? "", label: loc.t("tvsheet.tv"), none: loc.t("dropdown.none")) { model.appleTVChoice = $0; toTV = true }
                        .controllerID("tvsheet.tv.pick")
                    ExportRefreshButton(title: BackendText.launcherText("export.appleTV.refresh", language: loc.lang.sharedCode), id: "tvsheet.refresh") { model.loadAppleTVs() }
                }
                CardDivider(full: true)
                ExportFolderRow(titleKey: "tvsheet.ipa", on: exports, folder: $folder, home: home, id: "tvsheet.folder") { toFolder = $0 }
                CardDivider(full: true)
                AppleTVXcodeTeam(model: model, opensWithoutTV: true).padding(.vertical, LauncherTheme.Space.medium)
                VStack(alignment: .leading, spacing: 2) {
                    if !tvs.isEmpty { Text(loc.t("tvsheet.foot.account")).launcherWrap() }   // 没有电视时，怎么配对写在上面的步骤里
                    Text(loc.t("tvsheet.foot.ipa")).launcherWrap()
                }
                .font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                .padding(.top, LauncherTheme.Space.medium)
            }
        } footer: {
            Button {
                guard let game else { return }
                if installs { model.appleTVChoice = model.preferredAppleTV }
                model.runAppleTV(game, install: installs, export: exports, folder: folder)
                dismiss()
            } label: {
                if installs || !exports { HStack(spacing: LauncherTheme.Space.small) { AppleTVGlyph(width: LauncherTheme.IconSize.status); Text(loc.t("tvsheet.install")) } }
                else { Label(loc.t("exportsheet.go"), systemImage: "square.and.arrow.up") }
            }
                .controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger)
                .disabled(game == nil || model.busy || !(installs || exports)).busyHint(model, disabled: model.busy).controllerID("tvsheet.start")
        }
        .onAppear { if refreshOnAppear { model.loadAppleTVs() } }
    }
}

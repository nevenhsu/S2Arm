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

    private var phones: [(value: String, label: String)] {
        model.androidPhones.compactMap { d in
            guard let serial = d["serial"] as? String else { return nil }
            let name = S2ArmLauncherModel.androidPhoneName(d)
            return (serial, d["state"] as? String == "device" ? name : loc.t("export.phone.unauthorized").replacingOccurrences(of: "{0}", with: name))
        }
    }
    private var phone: String { model.androidPhone ?? phones.first?.value ?? "" }
    private var sends: Bool { !phones.isEmpty && (send ?? true) }
    private var exports: Bool { toFolder ?? phones.isEmpty }

    var body: some View {
        DeviceSheetFrame(title: loc.t("androidsheet.title"), game: model.games.first { $0.id == id }?.name ?? "") {
            LauncherBadge.beta(LauncherTheme.Colors.secondary)
        } content: {
            VStack(alignment: .leading, spacing: 0) {
                Text(loc.t("androidsheet.to")).font(LauncherTheme.TypeStyle.card).accessibilityAddTraits(.isHeader).padding(.bottom, LauncherTheme.Space.small)
                ExportCheckRow(title: loc.t("androidsheet.phone"), on: sends, enabled: !phones.isEmpty, id: "androidsheet.phone", toggle: { send = !sends }) {
                    Text(loc.t(phones.isEmpty ? "androidsheet.phone.none" : "androidsheet.phone.note")).launcherWrap()
                } trailing: {
                    if !phones.isEmpty {
                        LauncherDropdown(options: phones, selection: phone, label: loc.t("androidsheet.phone")) { model.androidPhoneChoice = $0; send = true }
                            .controllerID("androidsheet.phone.pick")
                    }
                    ExportRefreshButton(title: BackendText.launcherText("export.android.refresh", language: loc.lang.sharedCode), id: "androidsheet.refresh") { model.loadAndroidPhones() }
                }
                CardDivider(full: true)
                ExportFolderRow(on: exports, folder: $folder, home: (model.provider.client.environment.library as NSString).appendingPathComponent("Android"), id: "androidsheet.folder") { toFolder = $0 }
                Text(loc.t("androidsheet.note")).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).launcherWrap()
                    .padding(.top, LauncherTheme.Space.medium)
            }
        } footer: {
            Button { start() } label: { Label(loc.t("exportsheet.go"), systemImage: "square.and.arrow.up") }
                .controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger)
                .disabled(model.androidUpdating.contains(id)).controllerID("androidsheet.start")
        }
        .onAppear { if refreshOnAppear { model.loadAndroidPhones() } }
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
                    if !tvs.isEmpty {
                        LauncherDropdown(options: tvs, selection: model.preferredAppleTV ?? "", label: loc.t("tvsheet.tv")) { model.appleTVChoice = $0; toTV = true }
                            .controllerID("tvsheet.tv.pick")
                    }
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

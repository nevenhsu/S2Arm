// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 安装到 Apple TV：和 iPhone 的导出确认页同一套排法——勾要做的事，设备在右边选，底栏开始。
import SwiftUI
import NXCore
import NXModel
import NXLauncher
import S2ArmAppleAdapter

struct DeviceExportRequest: Identifiable, Equatable {
    let gameID: String
    var id: String { gameID }
}

struct DeviceExportSheet: View {
    @ObservedObject var model: S2ArmLauncherModel
    let request: DeviceExportRequest
    /// 出现时现查设备；离屏截图测试关掉
    var refreshOnAppear = true
    var body: some View {
        AppleTVSheet(model: model, id: request.gameID, refreshOnAppear: refreshOnAppear)
    }
}

private struct DeviceSheetFrame<Content: View, Footer: View>: View {
    @Environment(\.dismiss) private var dismiss
    @EnvironmentObject var loc: Localizer
    let title: String
    /// 标题右边的游戏名；nil = 写在内容里
    var game: String? = nil
    @ViewBuilder let content: Content
    @ViewBuilder let footer: Footer
    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            LauncherSheetHeading(title, game: game ?? "")
            .launcherSheetHeader()
            LauncherSheetScroll { content }
            LauncherSheetFooter {
                Spacer(minLength: 0)
                Button(loc.t("s2arm.job.cancel"), icon: "xmark") { dismiss() }.controllerButtonStyle(LauncherSecondaryButtonStyle())
                    .keyboardShortcut(.cancelAction).controllerShortcut(.back).controllerID("devicesheet.cancel")
                footer
            }
        }
        .onExitCommand { dismiss() }
        .launcherSheet(.form, height: nil, minHeight: 404)   // 找设备、没找到、选好是同一页换内容
        .font(LauncherTheme.TypeStyle.detail).preferredColorScheme(.dark).tint(LauncherPalette.cream)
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

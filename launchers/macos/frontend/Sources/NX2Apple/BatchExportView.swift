// S2Arm（不是上游文件）：批量出包清单页（v0.2.4，维护者批）。出包前：一批游戏、每款勾 iPhone / 安卓（Beta）/ Mac（可同时勾，表头全选）、一批共用的存放位置；
// 出包中 / 出完：每款的进度与成败、汇总、失败的重试、磁盘满暂停给「释放空间」、出好的直接「推到 iPhone」「在 Mac 上玩」。规则在 pack/jobs/batch.py。
import AppKit
import SwiftUI
import NXCore
import NXModel
import NXLauncher
import S2ArmAppleAdapter

struct BatchExportView: View {
    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    @ObservedObject var covers: CoverCache
    let install: (String) -> Void
    let freeSpace: (String) -> Void
    let uiLanguage: String

    var body: some View {
        ExportPageLayout {
            VStack(alignment: .leading, spacing: LauncherTheme.Space.section) {
                header
                if model.batchState == nil { draftList } else { progressList }
            }
        } actions: { actionBar }
        .onExitCommand { model.leaveBatch() }
    }

    private func t(_ id: String) -> String { BackendText.launcherText("batch." + id, language: uiLanguage) }

    private var header: some View {
        VStack(alignment: .leading, spacing: LauncherTheme.Space.large) {
            Text(t("title")).font(LauncherTheme.TypeStyle.hero).accessibilityAddTraits(.isHeader)
            if model.batchState != nil { summaryLine }
        }
    }

    // ---- 出包前 ----

    private var draftList: some View {
        VStack(alignment: .leading, spacing: 0) {
            locationRow
            CardDivider(always: true)
            if !model.batchDraft.isEmpty {
                HStack(spacing: LauncherTheme.Space.section) {   // 「全选」和下面每一列是同一种勾选框，左缘对齐
                    Text(t("game")).launcherLabel()
                    Spacer(minLength: 12)
                    allBox("iphone", "iPhone", \.iphone)
                    if model.androidEnabled { allBox("android", loc.t("batch.android.short"), \.android) }
                    allBox("mac", "Mac", \.mac)
                }
                .padding(.top, LauncherTheme.Space.large).launcherRow()
                CardDivider(always: true)
            }
            ForEach($model.batchDraft) { $row in
                HStack(spacing: LauncherTheme.Space.section) {
                    HStack(spacing: LauncherTheme.Space.large) { cover(row.id)
                    VStack(alignment: .leading, spacing: LauncherTheme.Space.xSmall) {
                        Text(row.name).font(LauncherTheme.TypeStyle.section).lineLimit(1)
                        if let problem = row.problem {   // 只提示、不挡（v0.3.1）：照样能勾，出包时作业层核实
                            Text(problem == "keys" ? t("keys") : loc.backend(problem)).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.warning).lineLimit(2)
                        }
                    } }
                    Spacer(minLength: 0)
                    column("iPhone") { Toggle("iPhone", isOn: $row.iphone) }
                        .accessibilityIdentifier("batch.iphone." + row.id)
                    if model.androidEnabled {
                        column(loc.t("batch.android.short")) { Toggle(loc.t("batch.android.short"), isOn: $row.android) }
                            .accessibilityIdentifier("batch.android." + row.id)
                    }
                    column("Mac") { Toggle("Mac", isOn: $row.mac) }
                        .accessibilityIdentifier("batch.mac." + row.id)
                }
                .launcherRow()
                CardDivider(always: true)
            }
            ForEach(model.batchUnrecognized) { source in
                HStack(spacing: LauncherTheme.Space.large) {
                    Image(systemName: "questionmark.square.dashed").font(.system(size: LauncherTheme.IconSize.status, weight: .light)).frame(width: 70, height: 40)
                    let check = ImportCheck(source)
                    VStack(alignment: .leading, spacing: LauncherTheme.Space.xSmall) {
                        Text(check.fileName).font(LauncherTheme.TypeStyle.section).lineLimit(1)
                        Text(check.problem(loc)).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.danger).lineLimit(2)
                    }
                    Spacer(minLength: 12)
                    CopyErrorsButton(checks: [check], id: "batch.copyErrors." + source.id, size: .compact)
                    CopyReportButton(model: model, gameID: nil, operations: nil, fallback: ImportSheet.errorText([check], loc: loc), size: .compact)
                }
                .launcherRow()
                CardDivider(always: true)
            }
            if model.androidEnabled, model.batchDraft.contains(where: \.android) { androidRow }
        }
        .launcherList()
    }

    /// 勾了安卓：推到哪台手机（同单款出包页那一行）+ 说清计划顶层的手机对这批每一款都生效、推送卡住时两个文件已出好
    private var androidRow: some View {
        VStack(alignment: .leading, spacing: LauncherTheme.Space.small) {
            AndroidPhoneRow(model: model, language: uiLanguage, id: "batch.android.phone")
            Text(loc.t("batch.android.note")).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).launcherWrap()
                .padding(.leading, LauncherTheme.IconSize.status + LauncherTheme.Space.medium)   // 对齐标题，不贴着图标
                .accessibilityIdentifier("batch.android.serial")
        }
        .launcherRow()
    }

    /// 表头「全选 …」和下面的勾选框用同一个格宽（按这个语言的「全选 …」量），左缘才上下对齐
    private func column<Box: View>(_ label: String, font: Font = LauncherTheme.TypeStyle.detail, @ViewBuilder _ box: () -> Box) -> some View {
        ZStack(alignment: .leading) {
            Toggle(allLabel(label), isOn: .constant(false)).toggleStyle(LauncherCheckboxStyle()).font(LauncherTheme.TypeStyle.detailStrong)
                .fixedSize().frame(height: 1).hidden().accessibilityHidden(true)
            box().toggleStyle(PadToggleStyle(.checkbox)).font(font).fixedSize()
        }
    }
    private func allLabel(_ label: String) -> String { t("all") + " " + label }
    /// 全勾了显示勾、勾了一部分显示一横；点一下全勾上，已经全勾就全取消
    private func allBox(_ platform: String, _ label: String, _ key: KeyPath<Binding<BatchRow>, Binding<Bool>>) -> some View {
        column(label, font: LauncherTheme.TypeStyle.detailStrong) { Toggle(allLabel(label), sources: $model.batchDraft, isOn: key) }
            .accessibilityIdentifier("batch.all." + platform)
    }

    /// 一批共用一个存放位置（游戏库结构 v3 的存放位置表，同单款出包页）
    private var locationRow: some View {
        StorageLocationRow(model: model, language: uiLanguage, id: "batch.location", selection: model.batchLocation) { model.batchLocation = $0 }
        .launcherRow()
        .onAppear { model.loadLocations() }
        .onChange(of: model.locations) { _ in model.fillBatchLocation() }
    }

    // ---- 出包中 / 出完 ----

    private var summaryLine: some View {
        let s = model.batchSummary
        let text = t("summary").replacingOccurrences(of: "{0}", with: "\(s["total"] as? Int ?? 0)")
            .replacingOccurrences(of: "{1}", with: "\(s["completed"] as? Int ?? 0)").replacingOccurrences(of: "{2}", with: "\(s["failed"] as? Int ?? 0)")
        return VStack(alignment: .leading, spacing: 6) {
            if model.batchRunning { totalProgress } else { Text(text).font(LauncherTheme.TypeStyle.section) }
            if let unsent = s["unsent"] as? Int, unsent > 0 {   // 出好了、只是没推上手机的款：单列一行、画黄，不算进失败（batch.py summary）
                Text(loc.t(unsent == 1 ? "batch.unsent.one" : "batch.unsent").replacingOccurrences(of: "{0}", with: "\(unsent)")).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.warning)
                    .launcherWrap().accessibilityIdentifier("batch.summary.unsent")
            }
            if model.batchPaused == "disk_full" {
                Text(t("paused")).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.warning).launcherWrap()
            } else if !model.batchRunning, model.batchStoppedAt > 0 {   // 上次没出完（启动器退出 / 取消）：停在第几款，「继续」只出还没出的（剃刀 H13）
                Text(t("stopped_at").replacingOccurrences(of: "{0}", with: "\(model.batchStoppedAt)")).font(LauncherTheme.TypeStyle.detail).foregroundStyle(.secondary)
                    .launcherWrap()
            }
            if let error = model.batchError {
                Text(t("stopped").replacingOccurrences(of: "{0}", with: loc.backend(error))).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.warning)
                    .launcherWrap()
            }
        }
    }

    /// 整批走到哪：一条进度 + 出完几款；正在出的那个平台按它自己的进度算进去
    private var totalProgress: some View {
        let states = model.batchItems.map { item -> [String] in
            let results = item["results"] as? [String: [String: Any]] ?? [:]
            return (item["platforms"] as? [String] ?? []).map { results[$0]?["state"] as? String ?? "pending" }
        }
        let ended = { (s: String) in s != "pending" && s != "running" }
        let all = states.joined(), done = Double(all.filter(ended).count) + (all.contains("running") ? model.session?.progress.overall ?? 0 : 0)
        return HStack(spacing: LauncherTheme.Space.medium) {
            LauncherProgressBar(value: all.isEmpty ? nil : min(1, done / Double(all.count))).accessibilityLabel(t("title"))
            Text("\(states.filter { $0.allSatisfy(ended) }.count) / \(states.count)").font(LauncherTheme.TypeStyle.detailStrong).monospacedDigit()
        }
        .accessibilityIdentifier("batch.progress")
    }

    private var progressList: some View {
        VStack(alignment: .leading, spacing: 0) {
            ForEach(Array(model.batchItems.enumerated()), id: \.offset) { k, item in
                if k > 0 { CardDivider(always: true) }
                let gid = item["gameId"] as? String ?? ""
                let results = item["results"] as? [String: [String: Any]] ?? [:]
                let platforms = item["platforms"] as? [String] ?? []
                HStack(alignment: .center, spacing: LauncherTheme.Space.large) {
                    cover(gid)
                    VStack(alignment: .leading, spacing: LauncherTheme.Space.small) {
                        Text(item["name"] as? String ?? gid).font(LauncherTheme.TypeStyle.section).lineLimit(1)
                        ForEach(platforms, id: \.self) { p in platformLine(gid, p, results[p] ?? [:]) }
                    }
                    Spacer(minLength: 12)
                    rowActions(gid, platforms, results)
                }
                .launcherRow()
            }
        }
        .launcherList()
    }

    private func platformLine(_ gid: String, _ p: String, _ r: [String: Any]) -> some View {
        let state = r["state"] as? String ?? "pending"
        let running = state == "running" && model.session?.gameID == gid
        // 安卓出好了、只是没推上手机（android_install_failed）：不当出包失败画红叉，写「已出好，没推到手机」+ 原因（两个文件在交付文件夹）
        let unsent = p == "android" && state == "failed" && r["code"] as? String == "android_install_failed"
        var text = (p == "android" ? loc.t("batch.android.short") : S2ArmLauncherModel.batchPlatformName(p, language: uiLanguage)) + " · " + (unsent ? t("android.unsent") : t("state." + state))
        if running, let overall = model.session?.progress.overall { text += " \(Int((overall * 100).rounded(.down)))%" }
        else if running, let stage = model.session?.stage, !stage.isEmpty { text += " · " + loc.backend(stage) }
        if state == "pending", r["interrupted"] as? Bool == true { text += " · " + t("interrupted") }
        if state == "failed", !unsent, let why = r["message"] as? String, !why.isEmpty { text += "：" + loc.backend(why) }
        let color: Color = unsent ? LauncherPalette.warning : state == "completed" ? LauncherPalette.ready : state == "failed" ? LauncherPalette.danger : .secondary
        return HStack(spacing: LauncherTheme.Space.small) {
            Group {
                if state == "running" { LauncherSpinner(size: LauncherTheme.IconSize.button) } else {
                    Image(systemName: unsent ? "exclamationmark.triangle" : state == "completed" ? "checkmark" : state == "failed" ? "xmark" : state == "cancelled" ? "minus" : "clock")
                        .font(.system(size: LauncherTheme.IconSize.button)).foregroundStyle(color)
                }
            }.frame(width: LauncherTheme.IconSize.row).accessibilityHidden(true)
            if state == "running" { Text(text).font(LauncherTheme.TypeStyle.caption).monospacedDigit().lineLimit(2).launcherProcessing() }
            else { Text(text).font(LauncherTheme.TypeStyle.caption).foregroundStyle(state == "failed" && !unsent ? LauncherPalette.danger : .secondary).lineLimit(2) }
        }
    }

    @ViewBuilder private func rowActions(_ gid: String, _ platforms: [String], _ results: [String: [String: Any]]) -> some View {
        let state = { (p: String) in results[p]?["state"] as? String }
        HStack(spacing: LauncherTheme.Space.medium) {
            if platforms.contains("android"), state("android") == "completed" || results["android"]?["code"] as? String == "android_install_failed" {
                // 交付文件夹 <库>/Android/<程序号>/（android_export）：出好的结果带 output，没推上的从库根推出
                let folder = (results["android"]?["output"] as? String).flatMap { $0.isEmpty ? nil : $0 }
                    ?? (model.provider.client.environment.library as NSString).appendingPathComponent("Android/" + gid)
                Button { model.revealAndroidFiles(folder) } label: { Label(BackendText.launcherText("export.done.android.reveal", language: uiLanguage), systemImage: "folder") }
                    .controllerButtonStyle(LauncherSecondaryButtonStyle(size: .compact)).accessibilityIdentifier("batch.android.reveal." + gid)
            }
            if platforms.contains(where: { state($0) == "failed" }) {
                if results.values.contains(where: { $0["code"] as? String == "disk_full" }) {
                    Button { freeSpace(gid) } label: { Label(t("free"), systemImage: "internaldrive") }.controllerButtonStyle(LauncherSecondaryButtonStyle(size: .compact)).disabled(model.busy).busyHint(model)
                }
                let held = model.mainBusy || model.batchHoldsPlay([gid])   // 正在玩这款：退出这局再重出
                Button { model.retryBatch(gid) } label: { Label(t("retry"), systemImage: "arrow.clockwise") }.controllerButtonStyle(LauncherSecondaryButtonStyle(size: .compact)).disabled(held).busyHint(model, disabled: held).controllerShortcut(.rightTrigger, focused: true)
                    .accessibilityIdentifier("batch.retry." + gid)
            }
            if state("iphone") == "completed" {
                Button { install(gid) } label: { Label(BackendText.launcherText("exportsheet.open", language: uiLanguage), systemImage: "square.and.arrow.up") }.controllerButtonStyle(LauncherSecondaryButtonStyle(size: .compact)).disabled(model.phoneQueued(gid))   // 打开导出确认页（别的作业在跑也能开，开始后排队）
            }
            if state("mac") == "completed", let game = model.games.first(where: { $0.id == gid }) {
                let blocked = !model.canPlay(gid)   // 这批还在出别的款也能玩（游戏槽）；在玩别的 / 全库动作在跑时置灰
                Button { model.play(game, uiLanguage: uiLanguage) } label: { Label(t("play"), systemImage: "play.fill") }.controllerButtonStyle(LauncherSecondaryButtonStyle(size: .compact)).disabled(blocked).busyHint(model, disabled: blocked).controllerShortcut(.rightTrigger, focused: true)
            }
        }
    }

    private func cover(_ gid: String) -> some View {
        GameArtwork(covers: covers, cover: model.games.first(where: { $0.id == gid })?.cover)
            .frame(width: 70, height: 40).clipShape(RoundedRectangle(cornerRadius: LauncherTheme.Radius.control))
    }

    // ---- 底栏 ----

    /// 和其他整页一样在右下角。结果留着，从顶部那颗胶囊回来；「关闭」才清掉这批
    private var libraryButton: some View {
        Button { model.leaveBatch() } label: { Label(loc.t("s2arm.play.back"), systemImage: "square.grid.2x2") }.accessibilityIdentifier("batch.library")
    }

    private var actionBar: some View {
        HStack(spacing: LauncherTheme.Space.small) {
            if model.batchState == nil {
                let count = model.batchDraft.filter { !$0.platforms.isEmpty }.count
                let held = model.mainBusy || model.batchHoldsPlay(model.batchDraft.filter { !$0.platforms.isEmpty }.map(\.id))   // 玩别的款不挡，玩着清单里的一款挡
                Spacer()
                libraryButton.controllerButtonStyle(LauncherSecondaryButtonStyle(prominent: true)).controllerShortcut(.back)
                Button { model.startBatch() } label: {
                    Label(loc.t(count == 1 ? "batch.go.one" : "batch.go").replacingOccurrences(of: "{0}", with: "\(count)"), systemImage: "shippingbox.fill")
                }
                .controllerButtonStyle(LauncherPrimaryButtonStyle(prominent: true)).disabled(count == 0 || held).busyHint(model, disabled: held)
                .keyboardShortcut(.defaultAction).controllerID("batch.start").controllerShortcut(.rightTrigger)
            } else {
                let s = model.batchSummary
                Spacer()
                if model.batchRunning {
                    Button { model.stop() } label: { Label(t("cancel"), systemImage: "stop.fill") }
                        .controllerButtonStyle(LauncherSecondaryButtonStyle(prominent: true)).accessibilityIdentifier("batch.cancel")
                    libraryButton   // 出包在后台接着跑
                        .controllerButtonStyle(LauncherPrimaryButtonStyle(prominent: true)).controllerShortcut(.rightTrigger, .back, focused: true)
                } else {
                    let held = model.mainBusy || model.batchHoldsPlay()
                    // 暂停着（磁盘满）只给「重试」：它解除暂停、重出失败的那个平台；「继续」不解除暂停（审计 P1-164）
                    let retry = (s["failed"] as? Int ?? 0) + (s["unsent"] as? Int ?? 0) > 0 || model.batchPaused != nil
                    let resume = model.batchPaused == nil && ((s["cancelled"] as? Int ?? 0) > 0 || (s["pending"] as? Int ?? 0) > 0)
                    Button { model.closeBatch() } label: { Label(loc.t("action.close"), systemImage: "xmark") }   // 清掉这批结果
                        .controllerButtonStyle(LauncherSecondaryButtonStyle(prominent: true)).accessibilityIdentifier("batch.close")
                    if retry || resume {
                        libraryButton.controllerButtonStyle(LauncherSecondaryButtonStyle(prominent: true)).controllerShortcut(.back)
                    } else {
                        libraryButton.controllerButtonStyle(LauncherPrimaryButtonStyle(prominent: true)).controllerShortcut(.rightTrigger, .back, focused: true)
                    }
                    if retry {
                        Button { model.retryBatch() } label: { Label(t("retry"), systemImage: "arrow.clockwise") }
                            .modifier(BatchRetryStyle(primary: !resume)).disabled(held).busyHint(model, disabled: held).controllerID("batch.retry").controllerShortcut(resume ? .secondary : .rightTrigger, focused: !resume)
                    }
                    if resume {
                        Button { model.resumeBatch() } label: { Label(t("resume"), systemImage: "play.fill") }
                            .controllerButtonStyle(LauncherPrimaryButtonStyle(prominent: true)).disabled(held).busyHint(model, disabled: held)
                            .controllerID("batch.resume").controllerShortcut(.rightTrigger, focused: true)
                    }
                }
            }
        }
    }
}

/// 「重试」：没有「继续」时是主按钮，两颗都在时让给「继续」
private struct BatchRetryStyle: ViewModifier {
    let primary: Bool
    @ViewBuilder func body(content: Content) -> some View {
        if primary { content.controllerButtonStyle(LauncherPrimaryButtonStyle(prominent: true)) } else { content.controllerButtonStyle(LauncherSecondaryButtonStyle(prominent: true)) }
    }
}

/// 存放位置一行：登记过的位置（路径 · 剩余空间）成下拉，加一项「选择其他文件夹…」。单款和批量出包页共用
struct StorageLocationRow: View {
    @ObservedObject var model: S2ArmLauncherModel
    let language: String
    let id: String
    let selection: String
    let choose: (String) -> Void
    @EnvironmentObject var loc: Localizer
    private static let other = "__other__"
    private func x(_ key: String) -> String { BackendText.launcherText("export.location." + key, language: language) }

    private var options: [(value: String, label: String)] {
        var rows: [(value: String, label: String)] = model.locations.map { l in
            let name = S2ArmLauncherModel.locationName(path: l.path, volume: l.volume)
            guard l.connected else { return (l.path, loc.t("export.location.offlineDot").replacingOccurrences(of: "{0}", with: name)) }
            guard let free = l.freeBytes else { return (l.path, name) }
            return (l.path, x("free").replacingOccurrences(of: "{0}", with: name).replacingOccurrences(of: "{1}", with: ByteCountFormatter.string(fromByteCount: free, countStyle: .file)))
        }
        if !selection.isEmpty, !rows.contains(where: { $0.value == selection }) { rows.append((selection, (selection as NSString).abbreviatingWithTildeInPath)) }
        return rows + [(Self.other, x("other"))]
    }

    var body: some View {
        VStack(alignment: .leading, spacing: LauncherTheme.Space.small) {
            HStack(spacing: 12) {
                LauncherRowIcon("externaldrive")
                Text(x("title")).font(LauncherTheme.TypeStyle.section).fixedSize()
                Spacer(minLength: 12)
                ViewThatFits(in: .horizontal) { dropdown(fill: false); dropdown(fill: true) }   // 路径太长就占满剩下的宽度、从中间省略，不挤出窗口
            }
            if let slack = model.locationSlackText(selection, language: language) {   // #444：大分配单元 / 不是 APFS
                Label(slack, systemImage: "exclamationmark.triangle").font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherPalette.warning)
                    .launcherWrap().accessibilityIdentifier(id + ".slack")
            }
        }
    }

    private func dropdown(fill: Bool) -> some View {
        LauncherDropdown(options: options, selection: selection, label: x("title"), fill: fill) { value in
            if value == Self.other { pick() } else if !value.isEmpty { choose(value) }
        }
        .truncationMode(.middle).controllerID(id).accessibilityIdentifier(id)
    }

    private func pick() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true; panel.canChooseFiles = false; panel.canCreateDirectories = true
        panel.prompt = x("choose")
        if !selection.isEmpty { panel.directoryURL = URL(fileURLWithPath: selection, isDirectory: true) }
        if LauncherWindowPresenter.current.runPanel(panel) == .OK, let url = panel.url { choose(url.path); model.loadLocations(probe: url.path) }
    }
}

/// 推到哪台安卓手机（可选）：adb 列出的手机成下拉（androidDevices 作业），加一项「不推，只出两个文件」；没连时说不连也行。
///   批量出包、单款出包页、导出确认页、总控台共用。说明放在名称下面占满整行，不挤成右边一窄栏
struct AndroidPhoneRow: View {
    @ObservedObject var model: S2ArmLauncherModel
    let language: String
    let id: String
    var games = false   // 刷新时连已装游戏一起要（只总控台）
    var required = false   // 总控台那颗按钮要选了手机才能点
    @EnvironmentObject var loc: Localizer
    private func x(_ key: String) -> String { BackendText.launcherText("export." + key, language: language) }

    var body: some View {
        let phones = model.androidPhones.compactMap { d -> (value: String, label: String)? in
            guard let serial = d["serial"] as? String else { return nil }
            let name = (d["model"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? serial
            return (serial, d["state"] as? String == "device" ? name : loc.t("export.phone.unauthorized").replacingOccurrences(of: "{0}", with: name))
        }
        return HStack(spacing: 12) {
            LauncherRowIcon("iphone")
            VStack(alignment: .leading, spacing: 4) {
                Text(loc.t("export.android.pick")).font(LauncherTheme.TypeStyle.section)
                if phones.isEmpty {
                    Text(x("android.none")).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).launcherWrap()
                }
            }
            Spacer(minLength: 12)
            LauncherDropdown(options: phones.isEmpty ? [] : phones + [("", x("android.skip"))], selection: model.androidPhone ?? "", label: x("android.device"),
                             none: loc.t("dropdown.none")) { model.androidPhoneChoice = $0 }
                .controllerID(id)
            ExportRefreshButton(title: x("android.refresh"), id: id + ".refresh") { model.loadAndroidPhones(games: games) }
        }
    }
}

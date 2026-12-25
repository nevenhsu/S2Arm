// S2Arm（不是上游文件）：添加游戏 / 放密钥弹窗（11-08 维护者）。拖进来或点按钮选；密钥选好后按「导入密钥」才导入。作业的进度和失败原因都留在弹窗里，成了自动关。
// 游戏能不能不要密钥由作业层判（解包好的游戏不要，NSP / XCI 要，keys_missing），这里不判格式。
// InlineProgress 是欢迎页下载行和这里共用的进度条。
import AppKit
import SwiftUI
import UniformTypeIdentifiers
import NXCore
import NXModel
import NXLauncher
import S2ArmAppleAdapter

struct ImportSheet: View {
    enum Kind { case games, keys }

    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    let kind: Kind
    @State private var targeted = false
    @State private var dropHint: String?
    @State var detail: ImportSource?
    @State private var copyFeedback: UUID?
    /// 选好的密钥文件，按「导入密钥」才导入；submittedKey 是上一次导入的那份
    @State var keyFile: URL?
    @State private var submittedKey: URL?
    @State private var showUnreadable = false
    @FocusState private var focusedSource: String?

    var page: S2ArmLauncherModel.ImportPage { model.importPage ?? (kind == .games ? .selection : .keys) }
    private var language: String { loc.lang.sharedCode }

    private func w(_ id: String) -> String {
        BackendText.launcherText("welcome.sheet." + (page == .selection ? "games." : "keys.") + id, language: language)
    }
    private func common(_ id: String) -> String { BackendText.launcherText("welcome.sheet." + id, language: loc.lang.sharedCode) }

    private var job: JobSession? {
        guard let s = model.session, [.keys, .importGames].contains(s.kind) else { return nil }
        return s
    }
    private var failure: String? {
        guard let f = model.inlineFailure, [.keys, .importGames].contains(f.kind) else { return nil }
        return f.message
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            VStack(alignment: .leading, spacing: 0) {
                if page == .results {
                    ZStack(alignment: .topLeading) {
                        results
                            .opacity(detail == nil ? 1 : 0)
                            .accessibilityHidden(detail != nil)
                            .allowsHitTesting(detail == nil)
                            .disabled(detail != nil)
                        if let detail { sourceDetails(detail) }
                    }
                } else {
                    picker
                }
                Spacer(minLength: page == .results ? 16 : LauncherTheme.Space.section)
            }
            footer
                .layoutPriority(1)
        }
        .launcherSheet(.form, height: page == .results ? resultsHeight : 434)
        .onExitCommand {
            if let detail { backFromDetails(detail) }
            else if page == .results { model.cancelImport() }
            else { cancel() }
        }
        .sheet(isPresented: $showUnreadable) { UnreadableGamesSheet(files: unreadable) { showUnreadable = false }.environmentObject(loc) }
    }

    /// 结果页跟着文件数长高，看详情、正在重试、有错误时用最高的那一档
    private var resultsHeight: CGFloat {
        detail != nil ? 445 : job != nil || model.importBatchFailure != nil ? 560 : min(560, 212 + CGFloat(max(1, model.pendingSources.count)) * 65)
    }

    private func resultText(_ id: String, count: Int? = nil) -> String {
        let text = common("result." + id)
        return count.map { text.replacingOccurrences(of: "{0}", with: String($0)) } ?? text
    }

    private func reason(_ source: ImportSource) -> String {
        if source.status == .unprocessed { return resultText("unprocessed") }
        // content_truncated 按码取共享规格的标题（「游戏文件不完整」，各格式通用；剃刀 M14：原先这里按扩展名另换一句）
        return source.code.flatMap { BackendText.errorTitle($0, language: language) } ??
            (source.reason.isEmpty ? resultText("unreadable") : loc.backend(source.reason))
    }

    private var results: some View {
        VStack(alignment: .leading, spacing: 0) {
            let count = model.importedSourceCount
            let remaining = model.pendingSources.count
            LauncherSheetHeading(resultText(count == 0 ? "none" : count == 1 ? "one" : "many", count: count),
                                 subtitle: resultText(remaining == 1 ? "pendingOne" : "pendingMany", count: remaining) +
                                     (count == 0 ? "" : loc.t("import.result.join") + resultText("inLibrary")))
                .launcherSheetHeader()
            VStack(alignment: .leading, spacing: 0) {
            LauncherScroll {
                LazyVStack(spacing: 0) {
                    ForEach(model.pendingSources) { source in
                        HStack(spacing: 12) {
                            VStack(alignment: .leading, spacing: 4) {
                                Text(source.name).font(LauncherTheme.TypeStyle.section).lineLimit(1).truncationMode(.middle)
                                Text(reason(source)).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).lineLimit(1).help(reason(source))
                            }
                            .frame(maxWidth: .infinity, alignment: .leading)
                            Button(resultText("view")) { detail = source }
                                .controllerButtonStyle(LauncherSecondaryButtonStyle())
                                .disabled(model.busy)
                                .accessibilityIdentifier("import.details." + source.id)
                                .focused($focusedSource, equals: source.id)
                        }
                        .padding(.vertical, 12)
                        if source.id != model.pendingSources.last?.id { CardDivider() }
                    }
                }
            }
            .scrollIndicators(.automatic)
            // Let long lists use the available space above the fixed footer.
            .frame(height: min(CGFloat(remaining) * 65, job != nil || model.importBatchFailure != nil ? 266 : 330))
            .padding(.top, LauncherTheme.Space.small)
            if let job { InlineProgress(session: job).padding(.top, 12) }
            if let message = model.importBatchFailure {
                Text(loc.backend(message)).foregroundStyle(LauncherPalette.danger)
                    .lineLimit(3).padding(.top, 12)
            }
            }
            .padding(.horizontal, LauncherTheme.Space.page)
        }
    }

    private var footer: some View {
        LauncherSheetFooter {
            if page == .keys, !keysNotice.isEmpty {   // 整个弹窗的提醒放左下角，按钮在右边
                VStack(alignment: .leading, spacing: 0) {
                    HStack(spacing: LauncherTheme.Space.small) {
                        Text(keysNotice[0]).lineLimit(keysNotice.count > 1 ? 1 : nil).truncationMode(.middle).help(unreadable.first?.fileName ?? "")
                        if keysRejected, dropHint == nil, unreadable.count > 1 {
                            Button { showUnreadable = true } label: { Text(loc.t("s2arm.keys.list")).underline().fixedSize() }
                                .controllerButtonStyle(.plain).foregroundStyle(LauncherTheme.Colors.text).controllerID("import.keys.list")
                        }
                    }
                    ForEach(keysNotice.dropFirst(), id: \.self) { Text($0) }
                }
                .font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.danger).launcherWrap()
                .accessibilityIdentifier("import.keys.notice")
            }
            Spacer(minLength: 0)
            if let detail, page == .results {
                Button(resultText("back")) { backFromDetails(detail) }
                    .controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerShortcut(.back)
            } else if page == .results {
                Button(resultText("back")) { model.backFromImportResults() }
                    .controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerShortcut(.back)
                    .disabled(model.busy)
                Button(resultText("retry")) { model.retryImport() }
                .controllerButtonStyle(LauncherPrimaryButtonStyle()).controllerShortcut(.rightTrigger)
                .disabled(model.busy)
            } else {
                Button(common("cancel")) { cancel() }
                    .controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerShortcut(.back)
                    .disabled(job?.phase == .stopping)
                if page == .keys {
                    Button(loc.t("s2arm.welcome.keysAction")) { importKey() }
                        .controllerButtonStyle(LauncherPrimaryButtonStyle()).controllerID("import.keys.submit").controllerShortcut(.rightTrigger)
                        .keyboardShortcut(.defaultAction).disabled(keyFile == nil || keysRejected || model.busy)
                }
            }
        }
    }

    /// 上一份密钥读不了，还没换成别的
    private var keysRejected: Bool { model.keysRejected && keyFile == submittedKey }
    /// 这份密钥读不了的那几个文件：读不出来就没有游戏名，写文件名
    private var unreadable: [ImportSource] { model.pendingSources.filter { $0.code == "keys_outdated" } }

    private var keysNotice: [String] {
        guard job == nil else { return [] }
        if let dropHint { return [dropHint] }
        guard keysRejected else { return [] }
        let names = unreadable
        let which = names.isEmpty ? loc.t("s2arm.keys.unusable") : loc.t(names.count == 1 ? "s2arm.keys.unusable.one" : "s2arm.keys.unusable.many")
            .replacingOccurrences(of: "{0}", with: names.count == 1 ? short(names[0].fileName) : "\(names.count)")
        return [which, loc.t("s2arm.keys.unusable.fix")]
    }

    /// 文件名太长时留开头：认得出是哪一款
    private func short(_ name: String) -> String {
        var width = 0   // 中日文一个字占两格
        let head = name.prefix { width += $0.isASCII ? 1 : 2; return width <= 24 }
        return head.count < name.count ? head + "…" : name
    }

    private func importKey() {
        guard let keyFile, !model.busy else { return }
        submittedKey = keyFile
        model.importKeys(keyFile)
    }

    private func sourceDetails(_ source: ImportSource) -> some View {
        VStack(alignment: .leading, spacing: 0) {
            LauncherSheetHeading(common("games.title")).launcherSheetHeader()
            VStack(alignment: .leading, spacing: 0) {
            Text(resultText("fileName")).launcherLabel().padding(.top, LauncherTheme.Space.xLarge)
            Text(source.fileName).font(LauncherTheme.TypeStyle.body)
                .textSelection(.enabled).launcherWrap().padding(.top, LauncherTheme.Space.small)
            HStack {
                Text(resultText("details")).launcherLabel()
                Spacer()
                Button {
                    if Self.copyDiagnostic(source) { copyFeedback = UUID() }
                } label: {
                    HStack(spacing: LauncherTheme.Space.small) {   // 复制成了：勾和「已复制」直接写出来，1.5 秒后变回图标
                        Image(systemName: copyFeedback == nil ? "document.on.document" : "checkmark")
                            .font(.system(size: LauncherTheme.IconSize.button, weight: .medium))
                            .foregroundStyle(copyFeedback == nil ? LauncherTheme.Colors.text : LauncherPalette.ready)
                        if copyFeedback != nil { Text(resultText("copied")).font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.secondary) }
                    }
                    .frame(height: 20).contentShape(Rectangle())
                }
                .controllerButtonStyle(.plain)
                .disabled(source.diagnostic.isEmpty)
                .accessibilityLabel(resultText("copy"))
                .accessibilityValue(copyFeedback == nil ? "" : resultText("copied"))
                .help(resultText(copyFeedback == nil ? "copy" : "copied"))
                .task(id: copyFeedback) {
                    guard copyFeedback != nil else { return }
                    try? await Task.sleep(for: .seconds(1.5))
                    guard !Task.isCancelled else { return }
                    copyFeedback = nil
                }
            }
            .padding(.top, LauncherTheme.Space.section)
            ImportDiagnosticView(text: source.diagnostic.contains(reason(source)) ? source.diagnostic : [reason(source), source.diagnostic].filter { !$0.isEmpty }.joined(separator: "\n")) {
                backFromDetails(source)
            }
                .padding(LauncherTheme.Space.xSmall).frame(height: 160)
                .launcherTile().padding(.top, LauncherTheme.Space.small)
            }
            .padding(.horizontal, LauncherTheme.Space.page)
        }
    }

    private func backFromDetails(_ source: ImportSource) {
        guard detail?.id == source.id else { return }
        detail = nil
        copyFeedback = nil
        Task { @MainActor in
            await Task.yield()
            focusedSource = source.id
        }
    }

    static func copyDiagnostic(_ source: ImportSource, to clipboard: ClipboardWriting = SystemClipboard()) -> Bool {
        clipboard.write(source.diagnostic)
    }

    private var picker: some View {
        VStack(alignment: .leading, spacing: 0) {
            LauncherSheetHeading(w("title")).launcherSheetHeader()
            VStack(alignment: .leading, spacing: 0) {
            Group {
                if let job {
                    VStack(alignment: .leading, spacing: 12) {
                        Text(job.name).font(LauncherTheme.TypeStyle.card).lineLimit(1)
                        InlineProgress(session: job)
                        if !job.message.isEmpty, job.message != job.stage, job.message != "操作完成" {
                            Text(loc.backend(job.message)).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).launcherWrap()
                        }
                    }
                    .padding(24)
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .center)
                } else {
                    dropZone
                }
            }
            .frame(minHeight: 96, maxHeight: .infinity)   // 占满标题和底栏之间，跟着弹窗高度伸缩；整页不滚
            .padding(.top, 20)
            .animation(.easeOut(duration: 0.2), value: job == nil)
            if hasMessages {   // 投放区先让出高度；不够时报错和按钮并成一行；还放不下才让这一段滚，滚到底栏那条线为止
                ViewThatFits(in: .vertical) {
                    messages(compact: false)
                    messages(compact: true)
                    LauncherScroll { messages(compact: true).padding(.bottom, LauncherTheme.Space.section).launcherScrollContent() }
                        .launcherScrollGutter().padding(.bottom, -LauncherTheme.Space.section)
                }.layoutPriority(1)
            }
            }
            .padding(.horizontal, LauncherTheme.Space.page)
        }
    }

    private var hasMessages: Bool {
        failure != nil || (job == nil && (page == .selection && (dropHint != nil || !model.importNoBase.isEmpty)))
    }

    private func messages(compact: Bool) -> some View {
        VStack(alignment: .leading, spacing: 0) {
            if page == .selection, job == nil, !model.importNoBase.isEmpty {   // #797：刚添加的款缺本体
                Text(model.importNoBase.map { BackendText.launcherText("import.noBase", language: loc.lang.sharedCode).replacingOccurrences(of: "{0}", with: $0) }.joined(separator: "\n"))
                    .font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.warning)
                    .launcherWrap().padding(.top, 12).accessibilityIdentifier("import.noBase")
            }
            if page == .selection, let dropHint, job == nil {
                Text(dropHint).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.danger)
                    .launcherWrap().padding(.top, 12)
            }
            if let failure {
                let text = Text(loc.backend(failure)).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.danger)
                    .fixedSize(horizontal: false, vertical: true)
                let report = CopyReportButton(model: model, gameID: nil, operations: ["import", "keys", "setup"], fallback: failure)
                if compact {
                    HStack(spacing: 12) { text; Spacer(minLength: 0); report }.padding(.top, 12)
                } else {
                    text.padding(.top, 12)
                    report.padding(.top, 8)
                    ReportHint().padding(.top, 4)
                }
            }
        }
    }

    private var dropZone: some View {
        let icon = Image(systemName: page == .selection ? "square.and.arrow.down" : "key").foregroundStyle(targeted ? LauncherTheme.Colors.text : LauncherTheme.Colors.secondary)
        let file = page == .keys ? keyFile : nil   // 选好了：写文件名和它在哪个文件夹
        let title = Text(file?.lastPathComponent ?? w("drop")).font(LauncherTheme.TypeStyle.panelTitle).lineLimit(file == nil ? nil : 1).truncationMode(.middle)
        let browseButton = Button(file == nil ? w("browse") : loc.t("s2arm.keys.change")) { browse() }
        let button = Group {   // 放密钥的主按钮在底栏，这里是次要的
            if page == .keys { browseButton.controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerID("import.keys.browse") }
            else { browseButton.controllerButtonStyle(LauncherPrimaryButtonStyle()).controllerShortcut(.rightTrigger) }
        }
        .disabled(model.busy)
        let what = Text(file.map { ($0.deletingLastPathComponent().path as NSString).abbreviatingWithTildeInPath } ?? w("what"))
            .font(LauncherTheme.TypeStyle.detail).foregroundStyle(.secondary).multilineTextAlignment(.center).lineLimit(file == nil ? nil : 1).truncationMode(.middle).launcherWrap()
        return ViewThatFits(in: .vertical) {
            VStack(spacing: LauncherTheme.Space.large) {
                icon.font(.system(size: LauncherTheme.IconSize.large, weight: .light)).frame(width: 40, height: 40)
                VStack(spacing: 6) { title; what }
                button
            }.padding(LauncherTheme.Space.large)
            VStack(spacing: LauncherTheme.Space.small) {   // 弹窗矮：图标和标题并成一行
                HStack(spacing: LauncherTheme.Space.small) { icon.font(.system(size: LauncherTheme.IconSize.status)); title }
                what
                button
            }.padding(.horizontal, LauncherTheme.Space.large)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(targeted ? LauncherTheme.Colors.hover : LauncherTheme.Colors.card, in: RoundedRectangle(cornerRadius: LauncherTheme.Radius.card))
        .overlay(RoundedRectangle(cornerRadius: LauncherTheme.Radius.card).strokeBorder(targeted ? LauncherTheme.Colors.focus : LauncherTheme.Colors.borderStrong, style: StrokeStyle(lineWidth: targeted ? 1.5 : 1, dash: [7, 5])))
        .animation(.easeOut(duration: 0.15), value: targeted)
        .onDrop(of: [UTType.fileURL], isTargeted: $targeted) { providers in
            LauncherView.fileURLs(providers) { accept($0) }
            return true
        }
    }

    private func accept(_ urls: [URL]) {
        dropHint = urls.isEmpty ? common("dropUnreadable") : model.busy ? common("dropBusy") : nil
        guard dropHint == nil else { return }
        if page == .selection { model.importGames(urls, partialResults: true) } else { keyFile = urls[0] }
    }

    private func browse() {
        let panel = NSOpenPanel()
        panel.title = w("browse")
        panel.canChooseFiles = true
        panel.canChooseDirectories = page == .selection
        panel.allowsMultipleSelection = page == .selection
        if LauncherWindowPresenter.current.runPanel(panel) == .OK { accept(panel.urls) }
    }

    private func cancel() {
        if job != nil { model.stop(); return }
        dropHint = nil
        model.cancelImport()
    }
}

/// 「查看清单」：这份密钥读不了的每个文件
struct UnreadableGamesSheet: View {
    let files: [ImportSource]
    let close: () -> Void
    @EnvironmentObject var loc: Localizer
    private static let row: CGFloat = 59

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            LauncherSheetHeading(loc.t("s2arm.keys.list.title")).launcherSheetHeader()
            LauncherScroll {
                LazyVStack(spacing: 0) {
                    ForEach(files) { file in
                        VStack(alignment: .leading, spacing: LauncherTheme.Space.info) {
                            Text(file.fileName).font(LauncherTheme.TypeStyle.section).lineLimit(1).truncationMode(.middle).help(file.fileName)
                            Text(detail(file)).font(LauncherTheme.TypeStyle.caption).foregroundStyle(LauncherTheme.Colors.secondary).lineLimit(1)
                        }
                        .frame(maxWidth: .infinity, alignment: .leading).frame(height: Self.row - 1)
                        if file.id != files.last?.id { CardDivider(full: true) }
                    }
                }
                .padding(.vertical, LauncherTheme.Space.large).launcherScrollContent()
            }
            .launcherScrollGutter().padding(.horizontal, LauncherTheme.Space.page)
            .frame(height: CGFloat(min(files.count, 6)) * Self.row + 2 * LauncherTheme.Space.large)
            LauncherSheetFooter {
                Spacer()
                Button(loc.t("action.close"), action: close).controllerButtonStyle(LauncherSecondaryButtonStyle()).controllerShortcut(.back)
            }
        }
        .launcherSheet(.form, height: nil)
        .onExitCommand(perform: close)
    }

    private func detail(_ file: ImportSource) -> String {
        let url = URL(fileURLWithPath: file.path)
        let bytes = (try? url.resourceValues(forKeys: [.fileSizeKey]))?.fileSize.map(Int64.init) ?? 0
        return [url.pathExtension.uppercased(), bytes > 0 ? ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file) : ""].filter { !$0.isEmpty }.joined(separator: " · ")
    }
}

private struct ImportDiagnosticView: NSViewRepresentable {
    final class TextView: NSTextView {
        var onExit: (() -> Void)?
        override func cancelOperation(_ sender: Any?) { onExit?() }
    }

    let text: String
    let onExit: () -> Void

    func makeNSView(context: Context) -> NSScrollView {
        let scroll = NSScrollView()
        scroll.drawsBackground = false
        scroll.hasVerticalScroller = true
        scroll.scrollerStyle = .legacy
        scroll.autohidesScrollers = true
        let editor = TextView()
        editor.isEditable = false
        editor.isSelectable = true
        editor.drawsBackground = false
        editor.isVerticallyResizable = true
        editor.autoresizingMask = [.width]
        editor.textContainer?.widthTracksTextView = true
        editor.font = .monospacedSystemFont(ofSize: 12, weight: .regular)
        editor.textContainerInset = NSSize(width: 7, height: 6)
        scroll.documentView = editor
        return scroll
    }

    func updateNSView(_ scroll: NSScrollView, context: Context) {
        guard let editor = scroll.documentView as? TextView else { return }
        editor.onExit = onExit
        if editor.string != text { editor.string = text }
    }
}

/// 进度条 + 「百分比 · 已下 / 总量 · 速度 · 已用 · 还剩」，每秒走一次倒计时。没有读数时显示作业当前阶段。
struct InlineProgress: View {
    let session: JobSession
    @EnvironmentObject var loc: Localizer

    var body: some View {
        let p = session.progress
        VStack(alignment: .leading, spacing: 6) {
            LauncherProgressBar(value: p.fraction)
            TimelineView(.periodic(from: .now, by: 1)) { timeline in
                let parts = [p.fraction.map { "\(Int($0 * 100))%" }, p.unit == "%" ? "" : p.countText, p.unit == "B" ? p.rateText : "",
                             p.fraction == nil ? loc.backend(session.stage) : p.clock(at: timeline.date, left: loc.t("prog.eta"))]
                Text(parts.compactMap { $0 }.filter { !$0.isEmpty }.joined(separator: " · "))
                    .font(LauncherTheme.TypeStyle.detail).monospacedDigit().foregroundStyle(.secondary).lineLimit(1)
            }
        }
    }
}

/// 「上传给开发者」（11-13 诊断一键上传，取代原来的「复制错误摘要 / 导出诊断包」两个入口）：点了先说清传什么、不传什么，玩家确认才传。
///   作业层打一份和「导出诊断包」相同的脱敏包，带上这次失败的错误摘要（operations 为 nil = 没有作业记录的失败，如环境检查，带 fallback 正文），
///   传完只给一个短码、只复制码。上传没成（服务没开通 / 没网 / 被拒收）就说明原因、退回「导出诊断包」，玩家照旧手动发
/// 报错页统一的一句指引（11-13 全局「故障报修」）：凡有「上传给开发者」/ 失败下一步的地方都挂它（tests/report_hint_test.py 核）
struct ReportHint: View {
    @EnvironmentObject var loc: Localizer
    var body: some View {
        Text(loc.reportHint).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary).launcherWrap()
            .accessibilityIdentifier("report.hint")
    }
}

struct CopyReportButton: View {
    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    let gameID: String?
    let operations: [String]?
    let fallback: String
    var size: LauncherTheme.ButtonSize = .regular
    @State private var showing = false

    var body: some View {
        Button(loc.t("s2arm.diagUpload.button")) { showing = true }
            .controllerButtonStyle(LauncherSecondaryButtonStyle(size: size)).accessibilityIdentifier("diag.upload")
            .sheet(isPresented: $showing) {
                UploadDiagnosticsSheet(model: model, gameID: gameID, operations: operations, fallback: fallback) { showing = false }
                    .environmentObject(loc)
            }
    }
}

struct UploadDiagnosticsSheet: View {
    @ObservedObject var model: S2ArmLauncherModel
    @EnvironmentObject var loc: Localizer
    let gameID: String?
    let operations: [String]?
    let fallback: String
    let close: () -> Void
    enum Phase: Equatable { case confirm, uploading, done(S2ArmLauncherModel.DiagUploadReceipt), failed(String) }
    @State private var phase: Phase
    @State private var copied = false
    /// 玩家写的一句「发生了什么」（选填，11-13 维护者）：随包进 manifest.json 的 note，取件放在定位卡最上面；不填照样能传
    @State private var note = ""
    /// 正在打包 / 上传的那一次：「取消」把它停掉（外层 Task 取消 = 请作业停，JobClient.perform），退回导出
    @State private var work: Task<Void, Never>?

    init(model: S2ArmLauncherModel, gameID: String?, operations: [String]?, fallback: String, close: @escaping () -> Void, phase: Phase = .confirm) {
        self.model = model; self.gameID = gameID; self.operations = operations; self.fallback = fallback; self.close = close; _phase = State(initialValue: phase)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            LauncherSheetHeading(loc.t("s2arm.diagUpload.title")).launcherSheetHeader()
            VStack(alignment: .leading, spacing: LauncherTheme.Space.xLarge) {
            switch phase {
            case .confirm:
                VStack(alignment: .leading, spacing: LauncherTheme.Space.small) {
                    HStack(alignment: .firstTextBaseline) {
                        Text(loc.t("s2arm.diagUpload.note.title")).font(LauncherTheme.TypeStyle.section)
                        Spacer(minLength: LauncherTheme.Space.medium)
                        Text(loc.t("s2arm.diagUpload.note.required")).font(LauncherTheme.TypeStyle.caption).foregroundStyle(.secondary)
                    }
                    TextField("", text: $note, axis: .vertical)
                        .lineLimit(3, reservesSpace: true).textFieldStyle(LauncherTextFieldStyle(verticalInset: LauncherTheme.Space.medium)).font(LauncherTheme.TypeStyle.detail)
                        .accessibilityLabel(loc.t("s2arm.diagUpload.note.title"))
                        .controllerID("diag.upload.note")
                        .overlay(alignment: .topLeading) {   // 自己画提示字：多行输入框的 prompt 会被外层的文字颜色盖成和正文一样亮
                            if note.isEmpty { Text(loc.t("s2arm.diagUpload.note.example")).font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherTheme.Colors.tertiary).padding(LauncherTheme.Space.medium).allowsHitTesting(false).accessibilityHidden(true) }
                        }
                }
                Grid(alignment: .topLeading, horizontalSpacing: LauncherTheme.Space.large, verticalSpacing: LauncherTheme.Space.small) {
                    ForEach(["sent", "kept", "days"], id: \.self) { row in
                        GridRow {
                            Text(loc.t("s2arm.diagUpload.\(row).label")).foregroundStyle(.secondary).lineLimit(1).fixedSize()
                            Text(loc.t("s2arm.diagUpload.\(row)")).foregroundStyle(LauncherTheme.Colors.text).launcherWrap().frame(maxWidth: .infinity, alignment: .leading)
                        }
                    }
                }
                .font(LauncherTheme.TypeStyle.caption)
            case .uploading:
                HStack(spacing: 8) { LauncherSpinner(); Text(loc.t("s2arm.diagUpload.sending")).font(LauncherTheme.TypeStyle.detail).launcherProcessing() }
                // 11-13：卡在这一步（网慢 / 代理半通）原先没有任何出口；作业层另有 90 秒总时限兜底
            case .done(let receipt):
                Text(loc.t("s2arm.diagUpload.done")).font(LauncherTheme.TypeStyle.detail).launcherWrap()
                HStack(spacing: LauncherTheme.Space.medium) {
                    Text(receipt.code).font(LauncherTheme.TypeStyle.code).textSelection(.enabled).accessibilityIdentifier("diag.upload.code")
                        .frame(maxWidth: .infinity, alignment: .leading)
                    Button(copied ? loc.t("diag.copied") : loc.t("s2arm.diagUpload.copy")) { copy(receipt.code) }.controllerButtonStyle(LauncherSecondaryButtonStyle()).accessibilityIdentifier("diag.upload.copy").controllerShortcut(.secondary)
                }
                .padding(.horizontal, LauncherTheme.Space.xLarge).padding(.vertical, LauncherTheme.Space.large).launcherTile()
                if receipt.issueURL == nil { Text(loc.t("s2arm.diagUpload.repo").replacingOccurrences(of: "{0}", with: receipt.repo)).font(LauncherTheme.TypeStyle.detail).foregroundStyle(.secondary).textSelection(.enabled) }
            case .failed(let why):
                Label(why, systemImage: "exclamationmark.triangle").font(LauncherTheme.TypeStyle.detail).foregroundStyle(LauncherPalette.danger).launcherWrap()
                    .accessibilityIdentifier("diag.upload.failed")
            }
            }
            .launcherSheetBody()
            LauncherSheetFooter {
                Spacer()
                switch phase {
                case .confirm:
                    Button(loc.t("s2arm.diagUpload.cancel")) { close() }.controllerButtonStyle(LauncherSecondaryButtonStyle()).keyboardShortcut(.cancelAction).controllerShortcut(.back)
                    Button(loc.t("s2arm.diagUpload.send")) { send() }.controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger)
                        .disabled(!noteWritten)   // 故障描述必填（11-19 维护者定：写清哪款游戏、做了什么、看到了什么，才能快速定位）
                        .accessibilityIdentifier("diag.upload.send")
                case .uploading:
                    Button(loc.t("s2arm.diagUpload.cancel")) { cancelUpload() }.controllerButtonStyle(LauncherSecondaryButtonStyle()).keyboardShortcut(.cancelAction).controllerShortcut(.back)
                        .accessibilityIdentifier("diag.upload.cancelSending")
                case .done(let receipt):
                    Button(loc.t("action.close")) { close() }.controllerButtonStyle(LauncherSecondaryButtonStyle()).keyboardShortcut(.cancelAction).controllerShortcut(.back)
                    if let url = receipt.issueURL {   // 主按钮：系统浏览器打开预填好诊断码 / 版本 / 平台的新帖页
                        Button(loc.t("s2arm.diagUpload.github")) { NSWorkspace.shared.open(url) }.controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger)
                            .accessibilityIdentifier("diag.upload.github")
                    }
                case .failed:
                    Button(loc.t("action.close")) { close() }.controllerButtonStyle(LauncherSecondaryButtonStyle()).keyboardShortcut(.cancelAction).controllerShortcut(.back)
                    Button(loc.t("s2arm.play.diagnostics")) { exportInstead() }.controllerButtonStyle(LauncherPrimaryButtonStyle()).keyboardShortcut(.defaultAction).controllerShortcut(.rightTrigger)
                        .accessibilityIdentifier("diag.upload.export")
                }
            }
        }
        .launcherSheet(.compact, height: nil)
        .onReceive(model.$diagUploadCommand) { command in   // 控制口替玩家点（只认当前这一步有的按钮）
            guard let command else { return }
            model.diagUploadCommand = nil
            switch (command.action, phase) {
            case ("send", .confirm): if noteWritten { send() }
            case ("copy", .done(let receipt)): copy(receipt.code)
            case ("cancel", .uploading): cancelUpload()
            case ("close", _): close()
            default: break
            }
        }
    }

    private var noteWritten: Bool { !note.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty }

    private func copy(_ code: String) { NSPasteboard.general.clearContents(); NSPasteboard.general.setString(code, forType: .string); copied = true }

    private func send() {
        phase = .uploading
        work = Task {
            do {
                let receipt = try await model.uploadDiagnostics(gameID: gameID, operations: operations, fallback: fallback, note: note)
                if !Task.isCancelled { phase = .done(receipt) }
            } catch {
                if !Task.isCancelled { phase = .failed(error.localizedDescription) }
            }
        }
    }

    /// 停掉正在进行的打包 / 上传（作业收到停止请求就收尾，临时包随之删掉），给玩家导出这条路
    private func cancelUpload() {
        work?.cancel(); work = nil
        phase = .failed(loc.t("s2arm.diagUpload.cancelled"))
    }

    /// 退回导出：同游戏库「更多」里的导出（文件名、脱敏规则一样）
    private func exportInstead() {
        let panel = NSSavePanel()
        let stamp = DateFormatter(); stamp.locale = Locale(identifier: "en_US_POSIX"); stamp.dateFormat = "MMdd-HHmm"
        panel.nameFieldStringValue = "S2Arm-\(BackendText.launcherText("diag.fileWord", language: loc.lang.sharedCode))-\(stamp.string(from: Date())).zip"
        if LauncherWindowPresenter.current.runPanel(panel) == .OK, let url = panel.url { close(); model.diagnostics(exportTo: url) }
    }
}

/// 剪贴板写入口（12-11）：界面用系统剪贴板；单测注入内存实现——门禁机经 ssh 跑、没有图形会话时连 NSPasteboard.withUniqueName() 都拿不到剪贴板服务，
///   有图形会话的机器上写系统剪贴板又会盖掉使用者自己的剪贴板。被测的「复制的内容完整」只看写进去的文字，不需要真剪贴板
protocol ClipboardWriting {
    @discardableResult func write(_ text: String) -> Bool
}

struct SystemClipboard: ClipboardWriting {
    @discardableResult func write(_ text: String) -> Bool {
        NSPasteboard.general.clearContents()
        return NSPasteboard.general.setString(text, forType: .string)
    }
}

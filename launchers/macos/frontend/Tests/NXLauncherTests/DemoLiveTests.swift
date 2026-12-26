// 本機示範用，不進倉庫：用示例資料開真視窗，跟真的遊戲庫無關。tools/demo.sh 會暫時複製進測試資料夾，跑完就拿掉
import AppKit
import SwiftUI
import XCTest
import LauncherPadBridge
import NXCore
import NXLauncher
import NXModel
import SaveSync
@testable import S2ArmAppleAdapter
@testable import NX2AppleUI

@MainActor final class DemoLiveTests: XCTestCase {
    func testDemo() async throws {
        let env = ProcessInfo.processInfo.environment
        guard let scene = env["S2A_DEMO"], let flag = env["S2A_DEMO_FLAG"] else { throw XCTSkip("demo") }
        LauncherMotion.still = false   // 測試程序裡缺省不放動畫（出圖才穩定），示例視窗要跟真的 App 一樣會動
        // 測試程序固定用簡中（TestLanguage）：示例視窗整個程序改成要看的語言，跟系統語言走的文字、日期才不會是簡中用詞
        let code = env["S2A_DEMO_LANG"] ?? "zh-Hant", d = UserDefaults.standard
        var args = d.volatileDomain(forName: UserDefaults.argumentDomain); args["AppleLanguages"] = [code]; args["appLanguage"] = code
        d.setVolatileDomain(args, forName: UserDefaults.argumentDomain)
        let root = URL(fileURLWithPath: env["S2A_DEMO_ROOT"]!)
        for d in ["Engine/pack/jobs", "library", "Files", "Files/Cloud"] { try FileManager.default.createDirectory(at: root.appendingPathComponent(d), withIntermediateDirectories: true) }
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        // 20 款遊戲檔：一款已在遊戲庫、一款讀不出來、18 款新的。大小是空殼撐出來的，不佔硬碟
        let new = ["星空", "森林", "城堡", "球賽", "拼圖", "料理", "釣魚", "滑雪", "飛行", "列車", "偵探", "音樂", "機器人", "沙漠", "火山", "小鎮", "太空站", "圖書館"].enumerated().map { "示例\($1)." + ($0 % 4 == 3 ? "xci" : "nsp") }
        for (i, f) in (["示例賽車.xci", "示例損壞.nsp"] + new).enumerated() {
            let url = root.appendingPathComponent("Files/" + f); try Data().write(to: url)
            let h = try FileHandle(forWritingTo: url); try h.truncate(atOffset: UInt64(1_400_000_000 + (i * 7 % 20) * 760_000_000)); try h.close()
        }
        try Data(count: 4096).write(to: root.appendingPathComponent("Files/prod.keys"))
        for f in ["示例憑證.p12", "密碼錯誤.p12", "開發.mobileprovision", "發佈.mobileprovision", "單一App.mobileprovision"] { try Data(count: 64).write(to: root.appendingPathComponent("Files/" + f)) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Files/示例冒險"), withIntermediateDirectories: true)
        var data = DemoScene.named(scene)
        for pair in (env["S2A_DEMO_FAIL"] ?? "").split(separator: ",") { let kv = pair.split(separator: "="); if kv.count == 2 { data.fail[String(kv[0])] = String(kv[1]) } }
        let runner = DemoRunner(data), b = runner.base
        let m = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(privateRoot: root, resources: root, library: root.appendingPathComponent("library").path, libraryId: "demo"), runner: runner))
        b.overrides["patchMatch"] = ["build": "ABCD", "exact": ["fps": 1, "res": 1], "others": [], "ownWiden": false]
        b.preflightChecks = [("xcode", "appStoreXcode", ["prepare", "ipa"]), ("metal", "downloadMetal", ["prepare", "ipa"]), ("ios_platform", "downloadIosPlatform", ["ipa"]), ("apple_team", "appleLogin", [])].map {
            ["id": $0.0, "name": ["xcode": "Xcode", "metal": "Metal 工具鏈", "ios_platform": "iOS 平台元件", "apple_team": "簽署帳號"][$0.0]!, "ok": $0.0 == "xcode" || data.environmentReady || $0.0 == "apple_team" && data.account["account"] as? String != "", "action": $0.1, "requiredFor": $0.2] }
        let app = NSApplication.shared; app.setActivationPolicy(.regular)
        m.refresh(); m.checkEnvironment()
        for _ in 0..<200 where m.loading { try await Task.sleep(for: .milliseconds(20)) }
        if scene != "welcome" { await m.loadPhoneOverview(probe: true, android: true); m.refreshUpdateHints(); m.selectedID = data.games.first?["id"] as? String }
        if ["try", "allready"].contains(scene) { m.watchStoreMeta(imported: true, every: .seconds(3600), times: 100) }   // 最後一款沒有圖：背景一直是「封面下載中」的樣子
        if scene == "batch" { m.toggleExport(.android); m.openBatch(["fixture", "fixture-1", "fixture-2"]) }
        if scene == "tv" { m.exportFor = "fixture"; m.appleTVsLoaded = true }
        if scene == "job" {
            m.session = JobSession(kind: .export, gameID: "fixture", name: "示例冒險", phase: .running, log: ["09:41 準備"], progress: LauncherGalleryTests.progress(["一键出包：翻译程序、预编着色器"], count: 1, overall: 0.37), export: ExportRun(platforms: [.ios]), started: Date().addingTimeInterval(-728), ended: nil); m.sessionHidden = false
        }
        m.updateDriver = DemoUpdateDriver(m); m.availableUpdate = DemoUpdateDriver.offer
        let sg = ["zh-Hans": "S 级优化", "zh-Hant": "S 級優化", "en": "S-grade tuning"]
        let feature: [String: Any] = ["kind": "feature", "badge": sg, "pages": [["title": sg, "what": sg, "how": sg, "where": sg]]]
        m.messages = [["kind": "notice", "level": "important", "unread": true, "url": "https://example.com", "text": ["zh": "服务器维护通知。本周六凌晨诊断上传暂停两小时", "zh-Hant": "伺服器維護通知。本週六凌晨診斷上傳暫停兩小時", "zh-Hans": "服务器维护通知。本周六凌晨诊断上传暂停两小时", "en": "Server maintenance. Diagnostic uploads pause for two hours early Saturday", "ja": "サーバー保守のお知らせ。土曜未明に診断のアップロードを 2 時間停止します", "es": "Mantenimiento del servidor. Los envíos se pausan dos horas el sábado de madrugada", "fr": "Maintenance du serveur. Les envois sont suspendus deux heures samedi matin"]],
                      DemoUpdateDriver.offer.merging(["kind": "update"]) { $1 }, feature]
        if scene == "update" { m.updatePopup = DemoUpdateDriver.offer.merging(["kind": "update"]) { $1 } }
        var shown = LauncherWindowPresenter.appKit   // 選檔面板一律開在示例資料夾，不顯示使用者的檔案
        shown.runPanel = { panel in
            // tools/uid.py 的 pick: 步驟：不開面板，當成使用者已經選了這些檔（示例 Files 底下的名字，逗號分隔）
            let pickFile = root.appendingPathComponent("pick.txt")
            if let names = try? String(contentsOf: pickFile, encoding: .utf8) {
                try? FileManager.default.removeItem(at: pickFile)
                let urls = names.split(separator: ",").map { root.appendingPathComponent("Files/" + $0) }, type: AnyClass = object_getClass(panel)!
                let many: @convention(block) (AnyObject) -> NSArray = { _ in urls as NSArray }, one: @convention(block) (AnyObject) -> NSURL? = { _ in urls.first as NSURL? }
                class_replaceMethod(type, NSSelectorFromString("URLs"), imp_implementationWithBlock(many), "@@:")
                class_replaceMethod(type, NSSelectorFromString("URL"), imp_implementationWithBlock(one), "@@:")
                return urls.isEmpty ? .cancel : .OK
            }
            let dirs = (panel as? NSOpenPanel).map { $0.canChooseDirectories && !$0.canChooseFiles } ?? false
            panel.directoryURL = root.appendingPathComponent(dirs ? "Files/Cloud" : "Files"); return panel.runModal()
        }
        LauncherWindowPresenter.current = shown; defer { LauncherWindowPresenter.current = .appKit }
        let lang = Lang.all.first { $0.code == (env["S2A_DEMO_LANG"] ?? "zh-Hant") }!
        m.setUILanguage(lang.sharedCode)   // 後端文案跟介面同一種語言（同 S2ArmAppleRoot）
        let host = NSHostingView(rootView: LauncherView(model: m, brand: "S2Arm Demo").environmentObject(Localizer(lang)).environment(\.colorScheme, .dark))
        let w = NSWindow(contentRect: CGRect(x: 120, y: 90, width: 1200, height: 720), styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView], backing: .buffered, defer: false)
        w.title = "S2Arm Demo"; w.titlebarAppearsTransparent = true; w.titleVisibility = .hidden; w.isReleasedWhenClosed = false
        w.appearance = NSAppearance(named: .darkAqua); w.contentView = host; w.makeKeyAndOrderFront(nil); app.activate(ignoringOtherApps: true)
        if ["phone", "phones", "nophone"].contains(scene) { try await Task.sleep(for: .milliseconds(300)); m.selectedID = S2ArmLauncherModel.consoleID }   // 視窗出來會自己選第一款，之後再切到總控台
        if scene == "keyboard" { try await Task.sleep(for: .milliseconds(800)); m.gamepad.focus("home.search"); m.gamepad.handle(.confirm) }   // 同手把在放大鏡上按 A
        // 用 App 自己的事件迴圈（同真的 App）：自己撈事件的話，系統不會換游標
        await withCheckedContinuation { (done: CheckedContinuation<Void, Never>) in
            let watch = Timer(timeInterval: 0.3, repeats: true) { t in
                MainActor.assumeIsolated {
                    // tools/uid.py 的 key: 步驟：把按鍵送給目前的焦點視窗，跟真的按下去走同一條路
                    let keyFile = root.appendingPathComponent("key.txt")
                    if let code = (try? String(contentsOf: keyFile, encoding: .utf8)).flatMap({ UInt16($0.trimmingCharacters(in: .whitespacesAndNewlines)) }) {
                        try? FileManager.default.removeItem(at: keyFile)
                        let target = NSApp.keyWindow ?? w, chars = [53: "\u{1b}", 36: "\r", 48: "\t", 49: " "][Int(code)] ?? ""
                        FileHandle.standardError.write("[demo] key \(code) → \(type(of: target)) \(target.title)\n".data(using: .utf8)!)
                        for type in [NSEvent.EventType.keyDown, .keyUp] {
                            if let e = NSEvent.keyEvent(with: type, location: .zero, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: target.windowNumber, context: nil, characters: chars, charactersIgnoringModifiers: chars, isARepeat: false, keyCode: code) { NSApp.postEvent(e, atStart: false) }
                        }
                    }
                    // scroll: 步驟：把焦點視窗（有彈窗就是彈窗）裡最長的捲動區捲這麼多點
                    let scrollFile = root.appendingPathComponent("scroll.txt")
                    if let by = (try? String(contentsOf: scrollFile, encoding: .utf8)).flatMap({ Double($0.trimmingCharacters(in: .whitespacesAndNewlines)) }) {
                        try? FileManager.default.removeItem(at: scrollFile)
                        func all(_ v: NSView) -> [NSScrollView] { ((v as? NSScrollView).map { [$0] } ?? []) + v.subviews.flatMap(all) }
                        func extra(_ s: NSScrollView) -> CGFloat { (s.documentView?.bounds.height ?? 0) - s.contentView.bounds.height }
                        var top: NSWindow = w; while let next = top.attachedSheet { top = next }
                        if let sv = top.contentView.map(all)?.filter({ extra($0) > 4 }).max(by: { extra($0) < extra($1) }) {
                            var o = sv.contentView.bounds.origin; o.y = min(max(0, o.y + by), extra(sv))
                            sv.contentView.scroll(to: o); sv.reflectScrolledClipView(sv.contentView)
                        }
                    }
                    // snap.txt 寫「款 背景」：選中那款（console=總控台），game=假裝有一局在跑、live=沒有，1.2 秒後拍視窗存 demo-root/snap.png（兩倍大小）
                    let snapFile = root.appendingPathComponent("snap.txt")
                    if let words = (try? String(contentsOf: snapFile, encoding: .utf8))?.split(whereSeparator: \.isWhitespace).map(String.init), words.count == 2 {
                        try? FileManager.default.removeItem(at: snapFile)
                        let number = UInt32(w.windowNumber)
                        // 背景寫 game / live：假裝有一局在跑、收起來 / 結束
                        m.playSession = words[1] == "game" ? JobSession(kind: .play, gameID: "fixture", name: "示例冒險", phase: .running, started: Date()) : nil; m.playHidden = words[1] == "game"
                        Task { @MainActor in
                            m.selectedID = words[0] == "console" ? S2ArmLauncherModel.consoleID : words[0]
                            try? await Task.sleep(for: .milliseconds(1200)); DemoCamera.snap(number, root.appendingPathComponent("snap.png"))
                        }
                    }
                    // 量切換遊戲順不順：out/demo-root/cycle.txt 寫次數。每 0.8 秒換一款，逐格拍自己的視窗，存 demo-root/frames 和 cycle.log
                    let cycleFile = root.appendingPathComponent("cycle.txt")
                    if let n = (try? String(contentsOf: cycleFile, encoding: .utf8)).flatMap({ Int($0.trimmingCharacters(in: .whitespacesAndNewlines)) }) {
                        try? FileManager.default.removeItem(at: cycleFile)
                        let number = UInt32(w.windowNumber)
                        Task { @MainActor in
                            var gaps: [Double] = [], last = CACurrentMediaTime(), lines: [String] = []
                            let tick = Timer(timeInterval: 0.002, repeats: true) { _ in MainActor.assumeIsolated { let now = CACurrentMediaTime(); gaps.append((now - last) * 1000); last = now } }
                            RunLoop.main.add(tick, forMode: .common)
                            let camera = DemoCamera(number), film = !FileManager.default.fileExists(atPath: root.appendingPathComponent("nofilm").path); if film { camera.start() }   // 有 nofilm 就只量不拍
                            let ids = m.games.map(\.id)
                            for i in 0..<n {
                                last = CACurrentMediaTime(); gaps = []
                                let next = i == n - 1 && m.consoleShown ? S2ArmLauncherModel.consoleID : ids[(i + 1) % ids.count]
                                camera.mark(i)
                                var busy = 0.0
                                if FileManager.default.fileExists(atPath: root.appendingPathComponent("click.txt").path) {   // 真的用滑鼠點那張卡（連手把焦點一起移），量點下去到能再操作要多久
                                    let label = next == S2ArmLauncherModel.consoleID ? "S2Arm" : m.games.first { $0.id == next }!.name
                                    if let card = LauncherPadNavigation.elements(w).first(where: { S2ALauncherAX.role($0) == "AXButton" && S2ALauncherAX.label($0) == label && S2ALauncherAX.frame($0).width > 90 }) {
                                        let f = S2ALauncherAX.frame(card), at = w.convertPoint(fromScreen: NSPoint(x: f.midX, y: f.midY))
                                        try? await Task.sleep(for: .milliseconds(120)); last = CACurrentMediaTime(); gaps = []
                                        for type in [NSEvent.EventType.leftMouseDown, .leftMouseUp] {
                                            let e = NSEvent.mouseEvent(with: type, location: at, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: w.windowNumber, context: nil, eventNumber: i, clickCount: 1, pressure: 1)!
                                            let t0 = CACurrentMediaTime(); w.sendEvent(e); busy += CACurrentMediaTime() - t0
                                        }
                                    }
                                } else { m.selectedID = next }
                                try? await Task.sleep(for: .milliseconds(800))
                                lines.append("cycle \(i) → \(next) 點下去處理 \(Int(busy * 1000))ms，最長停頓 \(Int(gaps.max() ?? 0))ms，超過 17ms：\(gaps.filter { $0 > 17 }.map { Int($0) })")
                            }
                            tick.invalidate(); camera.stop()
                            if film { await Task.detached { camera.save(root.appendingPathComponent("frames")) }.value }
                            try? lines.joined(separator: "\n").write(to: root.appendingPathComponent("cycle.log"), atomically: true, encoding: .utf8)
                        }
                    }
                    guard !FileManager.default.fileExists(atPath: flag) || !w.isVisible else { return }
                    app.stop(nil)
                    app.postEvent(NSEvent.otherEvent(with: .applicationDefined, location: .zero, modifierFlags: [], timestamp: 0, windowNumber: 0, context: nil, subtype: 0, data1: 0, data2: 0)!, atStart: true)
                    t.invalidate()
                }
            }
            RunLoop.main.add(watch, forMode: .common)
            RunLoop.main.perform { MainActor.assumeIsolated { app.run() }; done.resume() }
        }
        w.close()
    }
}


/// 只拍自己這個視窗（不用螢幕錄製權限，被別的視窗擋住也拍得到），連透明度一起留著：看得出會不會透出後面的 App
private final class DemoCamera: @unchecked Sendable {
    private typealias Shot = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
    private let shoot = unsafeBitCast(dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage"), to: Shot.self)
    private let number: UInt32, lock = NSLock()
    private var frames: [(Double, Int, CGImage)] = [], step = 0, on = true
    init(_ number: UInt32) { self.number = number }
    func mark(_ i: Int) { lock.withLock { step = i } }
    func stop() { lock.withLock { on = false } }
    static func snap(_ number: UInt32, _ url: URL) {
        guard let i = DemoCamera(number).shoot(.null, 8, number, 1 | 8)?.takeRetainedValue() else { return }
        let part = url.deletingLastPathComponent().appendingPathComponent("snap.part"); try? NSBitmapImageRep(cgImage: i).representation(using: .png, properties: [:])?.write(to: part); try? FileManager.default.moveItem(at: part, to: url)
    }
    func start() {
        Thread.detachNewThread { [self] in
            while lock.withLock({ on }) {
                let began = CACurrentMediaTime()
                autoreleasepool {
                    if let i = shoot(.null, 8, number, 1 | 16)?.takeRetainedValue(),   // 只這個視窗、不含陰影、一倍大小
                       let c = CGContext(data: nil, width: i.width, height: i.height, bitsPerComponent: 8, bytesPerRow: 0, space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) {
                        c.draw(i, in: CGRect(x: 0, y: 0, width: c.width, height: c.height)); let small = c.makeImage()!
                        lock.withLock { frames.append((began, step, small)) }
                    }
                }
                Thread.sleep(forTimeInterval: max(0.001, 1.0 / 60 - (CACurrentMediaTime() - began)))
            }
        }
    }
    func save(_ folder: URL) {
        try? FileManager.default.removeItem(at: folder); try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        for (k, f) in frames.enumerated() {
            try? NSBitmapImageRep(cgImage: f.2).representation(using: .png, properties: [:])?.write(to: folder.appendingPathComponent(String(format: "%04d-%d-%05d.png", k, f.1, Int((f.0 - frames[0].0) * 1000))))
        }
    }
}

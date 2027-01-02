import XCTest
import TestPixels
import SwiftUI
import AppKit
import Darwin
@testable import S2ArmLauncher

@MainActor final class PlatformBuildTests: XCTestCase {
    func testSourceToolFailureUsesEnglishSummaryAndSuggestion() {
        let previous=Localization.preference;defer {Localization.preference=previous}
        let root=FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-tool-error-"+UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let store=Store(privateRoot:root)
        store.language = .english
        let summary="S2Arm 工具退出，当前阶段未完成。"
        let suggestion="检查环境和输入文件，查看对应日志后重试。"
        store.error=summary
        store.errorDiagnostic = .init(code:"tool_exit",severity:"error",summary:summary,suggestion:suggestion,detail:"")
        XCTAssertEqual(L(summary),"The S2Arm tool exited before completing this stage.")
        XCTAssertTrue(store.failureMessage.contains("Check the environment and input files, review the task log, then retry."))
        XCTAssertFalse(store.failureMessage.contains(summary))
        XCTAssertFalse(store.failureMessage.contains(suggestion))
    }
    func testPlatformSettingsPersist() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let store = Store(privateRoot:root)
        let legacy = try JSONDecoder().decode(Preferences.self,from:Data(#"{"library":"","libraryId":"","developerDir":"","onboardingComplete":true}"#.utf8))
        XCTAssertNil(legacy.platformBuilds)
        XCTAssertTrue(store.platformConfiguration(.mac).enabled)
        XCTAssertEqual(store.buildPlatform,.mac)
        XCTAssertTrue(store.platformConfiguration(.ios).enabled, "iOS 是主产品，缺省启用（审计 P2-8）")
        let config = PlatformBuildConfiguration(enabled:false)
        store.setPlatformConfiguration(config,for:.ios)
        let reopened = Store(privateRoot:root)
        XCTAssertEqual(reopened.platformConfiguration(.ios),config)
        XCTAssertNil(reopened.executionTask)
    }

    func testMacDefaultDoesNotOverwriteExplicitPlatformPreferences() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let store = Store(privateRoot:root)
        store.buildPlatform = .ios
        store.setPlatformConfiguration(.init(enabled:false),for:.mac)
        let reopened = Store(privateRoot:root)
        XCTAssertEqual(reopened.buildPlatform,.ios)
        XCTAssertFalse(reopened.platformConfiguration(.mac).enabled)
        XCTAssertTrue(reopened.platformConfiguration(.ios).enabled, "没显式设过 iOS：取缺省（启用）")
        reopened.preferences.selectedBuildPlatform = "obsolete"
        XCTAssertEqual(reopened.buildPlatform,.mac)
    }

    func testIOSReadinessReusesLibraryKeysEnvironmentAndTargetDevice() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let store = Store(privateRoot:root)
        store.setPlatformConfiguration(.init(enabled:true),for:.ios)
        store.games = [.init(id:"game",name:"Game",display:"Game",packages:[],hidden:false,compatibility:"experimental")]
        store.selectedGame = "game"
        store.environmentReportComplete = true
        store.checks = [.init(name:"Xcode",ok:true,message:"",requiredFor:["prepare"]),
                        .init(name:".NET SDK",ok:false,message:"",action:"installDotnet",requiredFor:["ipa"])]
        store.hasImportedKeys = true
        let target = IPhoneTarget(model:"iPhone",productType:"iPhone17,1",gpuArch:"apple9",os:26)
        store.chooseTarget(target)
        store.targetProbe.osChoices = [26]
        XCTAssertTrue(store.canBuildPlatform(.ios)) // The existing iPhone action installs the SDK on demand.
        XCTAssertFalse(store.dotnetReady)
        XCTAssertEqual(store.currentPlatformChecks(.ios).count,2)
        store.targetProbe.osChoices = [25]
        XCTAssertTrue(store.canBuildPlatform(.ios)) // 一包通用（10-30）：直连包按 iOS 18 下限编，目标系统比 Xcode SDK 新也照出
        store.targetProbe.osChoices = [26]
        store.hasImportedKeys = false
        XCTAssertFalse(store.canBuildPlatform(.ios))
        store.hasImportedKeys = true
        store.selectedGame = nil
        XCTAssertFalse(store.canBuildPlatform(.ios))
        let reopened = Store(privateRoot:root)
        XCTAssertEqual(reopened.preferences.iphoneTarget,target)
        XCTAssertTrue(reopened.platformConfiguration(.ios).enabled)
    }

    // 10-25 维护者：两个选项 iOS / iPad、Mac；Mac 复用游戏库的「准备」（同一套环境检查、要游戏可准备）
    func testMacReusesPrepare() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        XCTAssertEqual(BuildPlatform.allCases.map(\.rawValue),["ios","mac"])
        let store = Store(privateRoot:root)
        XCTAssertEqual(BuildPlatform.ios.name,L("iPhone / iPad"))
        store.setPlatformConfiguration(.init(enabled:true),for:.mac)
        store.games = [.init(id:"game",name:"Game",display:"Game",packages:[],hidden:false,compatibility:"experimental")]
        store.selectedGame = "game"
        store.environmentReportComplete = true
        store.checks = [.init(name:"Xcode",ok:true,message:"",requiredFor:["prepare"]),
                        .init(name:".NET SDK",ok:false,message:"",action:"installDotnet",requiredFor:["ipa"])]
        store.hasImportedKeys = true
        XCTAssertTrue(store.canBuildPlatform(.mac))   // 不要 iPhone 目标设备、不看出包专用的检查项
        XCTAssertEqual(store.currentPlatformChecks(.mac).map(\.name),["Xcode"])
        store.hasImportedKeys = false
        XCTAssertFalse(store.canBuildPlatform(.mac))
        store.hasImportedKeys = true
        store.selectedGame = nil
        XCTAssertFalse(store.canBuildPlatform(.mac))
    }

    func testPlatformViewsRenderInBothLanguages() async throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let previous = Localization.preference
        defer {Localization.preference = previous}
        let store = Store(privateRoot:root)
        for language in [AppLanguage.simplifiedChinese,.english] {
            Localization.preference = language
            for platform in BuildPlatform.allCases {
                store.buildPlatform = platform
                store.setPlatformConfiguration(.init(enabled:true),for:platform)
                let view = NSHostingView(rootView:PlatformBuildView().environmentObject(store).frame(width:870,height:1150).background(LibraryBackdrop()))
                view.frame = NSRect(x:0,y:0,width:870,height:1150)
                view.layoutSubtreeIfNeeded()
                let bitmap = try XCTUnwrap(TestPixels.render(view))
                let png = try XCTUnwrap(bitmap.representation(using:.png,properties:[:]))
                if let directory = ProcessInfo.processInfo.environment["S2ARM_GUI_PREVIEW_DIR"] {
                    let output = URL(fileURLWithPath:directory)
                    try FileManager.default.createDirectory(at:output,withIntermediateDirectories:true)
                    try png.write(to:output.appendingPathComponent("\(platform.rawValue)-\(language.rawValue).png"))
                }
            }
        }
        // The shared iPhone target row starts a read-only device/SDK probe.
        for _ in 0..<400 where !store.processes.isEmpty {try await Task.sleep(for:.milliseconds(50))}
        XCTAssertTrue(store.processes.isEmpty)
    }

    /// 出 iPhone 包进行中的整屏（卡片 + 窗口底部任务条），按 870×1150 内容区出预览图（S2ARM_GUI_PREVIEW_DIR）
    func testRunningIPhonePackPagePreview() async throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let previous = Localization.preference
        defer {Localization.preference = previous}
        let store = Store(privateRoot:root)
        store.games = [Game(id:"hades", name:"Hades", display:"Hades", packages:[], hidden:false)]
        store.selectedGame = "hades"; store.selection = "platforms"
        store.buildPlatform = .ios
        store.setPlatformConfiguration(.init(enabled:true),for:.ios)
        let now = Date().timeIntervalSince1970
        // 与 pack/jobs/milestones.py PLANS["ipa_dual"] 同形；本机没有出包记录（expected = nil、source = none）：页面上不许出现预计时间
        let ids = [("unpack","解包"),("refresh","改写与准备资源"),("direct","直连着色器库"),("ipa","编 App 与签名")]
        let plan = ids.map { Milestone(id:$0.0, label:$0.1, purpose:$0.0 == "direct" ? "按游戏文件出直连着色器库。" : "",
                                       expected:nil, source:"none", samples:0, basis:"本机还没有这一步的记录") }
        let space = Store.decode(SpaceBudget.self, ["gameBytes":6_200_000_000, "volumes":[["role":"library","volume":"系统盘","needBytes":24_000_000_000,
            "freeBytes":300_000_000_000,"enough":true,"basis":"rule","note":"游戏大小 × 2 + 10 GB 经验门槛（10-23 Spare-host 实测，偏保守）","unknown":["shader_cache"]]],
            "unknown":[["id":"shader_cache","role":"library","label":"着色器缓存","note":"着色器缓存另占若干 GB，随游戏与设备而变，未量化，不计入门槛。"]]] as [String:Any])
        store.tasks = [TaskRecord(id:"t", operation:"ipa", state:"running", gameId:"hades", stage:"直连着色器库", message:"直连着色器库",
                                  stageIndex:3, stageCount:4, started:now-300, done:1200, total:48000, unit:"shaders", space:space,
                                  milestones:plan, milestone:"direct",
                                  milestoneStarted:["unpack":now-300,"refresh":now-260,"direct":now-60])]
        // 页面已整卡显示这个任务：窗口底部任务条不出（与 Views.swift 的显示条件同一判据）
        XCTAssertEqual(store.pageTask?.id, "t")
        XCTAssertFalse(store.activeTasks.contains(where:{$0.id != store.pageTask?.id}))
        for language in [AppLanguage.simplifiedChinese,.english] {
            Localization.preference = language
            for (name,height) in [("window",1150.0),("full",2400.0)] {
                let page = VStack(spacing:0) { PlatformBuildView() }.environmentObject(store)
                    .frame(width:870,height:height).background(LibraryBackdrop())
                let view = NSHostingView(rootView:page)
                view.frame = NSRect(x:0,y:0,width:870,height:height)
                view.layoutSubtreeIfNeeded()
                let bitmap = try XCTUnwrap(TestPixels.render(view))
                let png = try XCTUnwrap(bitmap.representation(using:.png,properties:[:]))
                if let directory = ProcessInfo.processInfo.environment["S2ARM_GUI_PREVIEW_DIR"] {
                    let output = URL(fileURLWithPath:directory)
                    try FileManager.default.createDirectory(at:output,withIntermediateDirectories:true)
                    try png.write(to:output.appendingPathComponent("ios-packing-\(name)-\(language.rawValue).png"))
                }
                // 一屏判据：在 2400 高的纯白底上排同一页，从下往上找第一行非白像素 = 页面内容的实际底边（读渲染结果，不是估）
                if name == "full" {
                    let probe = NSHostingView(rootView:PlatformBuildView().environmentObject(store).frame(width:870,height:height).background(Color.white)
                        .environment(\.colorScheme,.light))
                    probe.appearance = NSAppearance(named:.aqua)
                    probe.frame = NSRect(x:0,y:0,width:870,height:height); probe.layoutSubtreeIfNeeded()
                    let rep = try XCTUnwrap(TestPixels.render(probe))
                    let scale = Double(rep.pixelsHigh) / height
                    func inkBottom(_ rep:NSBitmapImageRep)->Int {
                        guard let image = TestPixels(rep) else { return 0 }
                        for y in stride(from:image.height - 1, through:0, by:-1) {
                            for x in stride(from:0, to:image.width, by:2) {
                                if let c=image[x,y], c.red+c.green+c.blue < 2.9 {return y}
                            }
                        }
                        return 0
                    }
                    // Empty-image negative control replaces a minimum page height: compact content may be <600 pt.
                    let blank=NSHostingView(rootView:Color.white.frame(width:870,height:height))
                    blank.frame=probe.frame;blank.layoutSubtreeIfNeeded()
                    let blankRep=try XCTUnwrap(TestPixels.render(blank))
                    XCTAssertEqual(inkBottom(blankRep),0,"空白负控必须被判为空白")
                    let contentHeight=Double(inkBottom(rep))/scale
                    print("ios-packing \(language.rawValue): content bottom at \(contentHeight) pt")
                    XCTAssertGreaterThan(contentHeight, 0, "页面没有绘出内容")
                    XCTAssertLessThanOrEqual(contentHeight, 668, "\(language.rawValue)：出包中的页面超出最小窗口内容区（720 − 52 点标题栏）")
                }
            }
        }
        for _ in 0..<400 where !store.processes.isEmpty {try await Task.sleep(for:.milliseconds(50))}
    }

    // 一包通用（10-30 维护者）：出 iPhone 包不依赖目标设备；有目标才带进请求（只用来提示地址窗口），没有照样能出
    func testIPhonePackDoesNotRequireTargetDevice() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer {try? FileManager.default.removeItem(at:root)}
        let store = Store(privateRoot:root)
        store.setPlatformConfiguration(.init(enabled:true),for:.ios)
        let game = Game(id:"game",name:"Game",display:"Game",packages:[],hidden:false,compatibility:"experimental")
        store.games = [game]; store.selectedGame = "game"
        store.environmentReportComplete = true
        store.checks = [.init(name:"Xcode",ok:true,message:"",requiredFor:["prepare"])]
        store.hasImportedKeys = true
        store.preferences.iphoneTarget = nil; store.targetProbe = TargetProbe()
        XCTAssertNil(store.iphoneTarget)
        XCTAssertTrue(store.canBuildPlatform(.ios))
        XCTAssertNil(store.ipaRequest(game, target:nil)["target"])
        XCTAssertEqual(store.ipaRequest(game, target:nil)["gameId"] as? String, "game")
        let target = IPhoneTarget(model:"iPhone",productType:"iPhone18,2",gpuArch:"applegpu_g18p",os:27)
        let sent = store.ipaRequest(game, target:target)["target"] as? [String:Any]
        XCTAssertEqual(sent?["gpuArch"] as? String, "applegpu_g18p")
        XCTAssertEqual(sent?["os"] as? Int, 27)
        // 「推到 iPhone」照常选设备：选过的机型仍记住、仍是 iphoneTarget
        store.chooseTarget(target)
        XCTAssertEqual(store.iphoneTarget, target)
        XCTAssertEqual(Store(privateRoot:root).preferences.iphoneTarget, target)
    }

    // T76/#740：选中逻辑三条分支（不改 Store 运行时；只钉住 iphoneTarget 计算属性）
    func testIphoneTargetSelectsSoleConnectedDevice() {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-t76-one-"+UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        let store = Store(privateRoot: root)
        let only = IPhoneTarget(model: "fixture-a", productType: "iPhone18,2", gpuArch: "applegpu_g18p", os: 27, connected: true, deviceName: "A")
        store.targetProbe = TargetProbe(connected: [only], models: [], osChoices: [27])
        store.preferences.iphoneTarget = nil
        XCTAssertEqual(store.iphoneTarget, only)
    }

    func testIphoneTargetPicksAnyWhenTwoSameArchAndOs() {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-t76-same-"+UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        let store = Store(privateRoot: root)
        let a = IPhoneTarget(model: "fixture-a", productType: "iPhone18,2", gpuArch: "applegpu_g18p", os: 27, connected: true, deviceName: "A")
        let b = IPhoneTarget(model: "fixture-b", productType: "iPhone18,2", gpuArch: "applegpu_g18p", os: 27, connected: true, deviceName: "B")
        store.targetProbe = TargetProbe(connected: [a, b], models: [], osChoices: [27])
        store.preferences.iphoneTarget = nil
        let picked = store.iphoneTarget
        XCTAssertNotNil(picked)
        XCTAssertTrue(picked == a || picked == b, "同架构同系统应自动选中其中一台，实际 \(String(describing: picked))")
        XCTAssertEqual(picked?.gpuArch, "applegpu_g18p")
        XCTAssertEqual(picked?.os, 27)
    }

    func testIphoneTargetFallsBackToPreferenceWhenTwoDifferentArch() {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-t76-diff-"+UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        let store = Store(privateRoot: root)
        let a = IPhoneTarget(model: "fixture-a", productType: "iPhone18,2", gpuArch: "applegpu_g18p", os: 27, connected: true, deviceName: "A")
        let b = IPhoneTarget(model: "fixture-b", productType: "iPad16,3", gpuArch: "applegpu_g17p", os: 27, connected: true, deviceName: "B")
        store.targetProbe = TargetProbe(connected: [a, b], models: [], osChoices: [27])
        // 无记忆 → nil
        store.preferences.iphoneTarget = nil
        XCTAssertNil(store.iphoneTarget)
        // 有记忆且与其中一台 arch+os 一致 → 用记忆
        let remembered = IPhoneTarget(model: "remembered", productType: "iPad16,3", gpuArch: "applegpu_g17p", os: 27)
        store.preferences.iphoneTarget = remembered
        XCTAssertEqual(store.iphoneTarget, remembered)
    }
}

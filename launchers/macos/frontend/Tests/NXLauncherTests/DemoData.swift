// 本機示範用，不進倉庫：示例視窗的整套假資料與假後端。demo.sh 會和 DemoLiveTests.swift 一起暫時複製進測試資料夾
import Foundation
@testable import S2ArmAppleAdapter
@testable import NX2AppleUI

/// 一個場景＝開場時的資料。之後的操作由 DemoRunner 改這份資料，畫面讀回來就是改過的樣子
struct DemoScene {
    var games = DemoLibrary.games
    var keys = true
    /// iPhone 存檔在這台 Mac 上的備份（遊戲 → 新的在前）。沒有的款回空的；示例冒險給 14 份，看選單捲動
    var phoneSaves: [String: [[String: Any]]] = (DemoLibrary.games.first?["id"] as? String).map { id in
        [id.uppercased(): (0..<14).map { DemoScene.phoneSave(Date().addingTimeInterval(-Double($0) * 47_000 - 900), bytes: 20_480 - $0 * 300) }]
    } ?? [:]
    static func phoneSave(_ at: Date, bytes: Int) -> [String: Any] {
        ["id": "demo-\(Int(at.timeIntervalSince1970 * 1000))", "device": "demo-phone", "deviceName": "示例 iPhone", "at": at.timeIntervalSince1970, "files": 3, "bytes": bytes, "legacy": false]
    }
    mutating func keepPhoneSave(_ game: String) -> String {
        let one = DemoScene.phoneSave(Date(), bytes: 20_992)
        phoneSaves[game.uppercased(), default: []].insert(one, at: 0)
        return one["id"] as! String
    }
    var phones = [DemoLibrary.phone(), DemoLibrary.pad()]           // iPhone、iPad 各一台，都接著線
    var android = true
    /// Android 手機：序號、型號、裝了哪些遊戲（值＝和遊戲庫一不一致）
    var androids: [(serial: String, model: String, games: [String: Bool])] = [("A1", "Pixel 9 Pro", ["fixture": true, "fixture-2": false])]
    var tvs: [[String: Any]] = [["id": "T1", "name": "客廳的 Apple TV", "online": true], ["id": "T2", "name": "臥室", "online": false]]
    var hints: [String: [String]] = ["fixture-1": ["rewriter"], "fixture-2": ["shader"]]
    var environmentReady = false
    // 使用者在介面上選過的，存了要記得
    var cert: String?                                              // 匯入的憑證：dev 開發、dist 發佈、single 只給一個 App 的描述檔
    var signMode = "appleId", layout: String?, layoutGames: [String: String] = [:]
    var account = DemoLibrary.account                              // 缺省已登入 Apple ID、沒有匯入憑證
    var settings: [String: [String: Any]] = [:]                    // 遊戲 → 啟動設定
    var graphics = ["ws": true, "fps": true], cheats: [String: Bool] = ["a.txt/0": true], mods = ["示例材質包": true]
    var inputs: [String: [Int: Any]] = [:], defaultInput: Any?     // 遊戲 → 第幾位玩家 → 按鍵
    /// 動作 → 錯誤碼：這個動作跑到一半失敗。demo.sh 用 S2A_DEMO_FAIL="install=device_locked,export=disk_full" 指定
    var fail: [String: String] = [:]

    static let names = ["home", "empty", "nokeys", "allready", "phone", "phones", "nophone", "tv", "job", "failed", "update", "welcome", "nologin", "try", "android"]
    static func named(_ name: String) -> DemoScene {
        var s = DemoScene()
        switch name {
        case "welcome": s.games = []; s.keys = false; s.account = ["account": "", "enabled": true]; s.phones = []; s.android = false; s.tvs = []; s.hints = [:]
        case "empty": s.games = []; s.hints = [:]
        case "nokeys", "try": s.keys = false   // try：給使用者試用，其他都是缺省（三台裝置、已登入、有 0.8.4 可更新）
        case "nologin": s.account = ["account": "", "enabled": true]
        case "allready": s.environmentReady = true; s.hints = [:]
        case "android":   // 三款各代表首頁 Android 按鈕的一種狀態，示例海洋是匯出設定變了；三支手機各裝了不同的遊戲
            let extra: [String: [String: Any]] = ["fixture": ["update": [String](), "sgrade": true], "fixture-2": ["update": ["game"]], "fixture-4": ["update": [String](), "sgrade": false]]
            s.games = s.games.map { g in extra[g["id"] as! String].map { g.merging(["android": $0]) { $1 } } ?? g }
            s.androids = [("A1", "Pixel 9 Pro", ["fixture": true, "fixture-2": false, "fixture-4": true]), ("A2", "Galaxy S25", [:]), ("A3", "Xperia 1", ["fixture": false])]
            s.hints = [:]
        case "nophone": s.phones = []; s.android = false; s.tvs = []
        case "phones": s.phones = [DemoLibrary.phone(choice: true)]
        case "failed": s.fail = ["export": "disk_full", "build": "disk_full", "ipa": "disk_full", "install": "device_locked", "installUpdate": "device_locked", "pushSelected": "device_not_connected", "updateGame": "update_incomplete", "tvInstall": "device_not_connected"]
        default: break
        }
        return s
    }
}

enum DemoLibrary {
    static func art(_ n: String) -> String { (ProcessInfo.processInfo.environment["S2A_DEMO_COVERS"] ?? "") + "/" + n + ".jpg" }   // tools/covers.py 自畫的封面
    @MainActor static func make(_ id: String, _ name: String, _ extra: [String: Any] = [:]) -> [String: Any] { { var g = LauncherGalleryTests.game(id, name, extra); g["iphoneExportable"] = g["iphoneReady"] as? Bool ?? false; return g }() }
    /// 六款各代表一種狀態
    static var games: [[String: Any]] { MainActor.assumeIsolated { [
        make("fixture", "示例冒險", ["iphoneInstall": ["at": Date().timeIntervalSince1970 - 86400], "iphoneRestorable": true, "appleTvReady": true, "cover": art("adventure"), "banner": art("adventure")]),                          // 全部做好
        make("fixture-1", "示例賽車", ["androidReady": false, "cover": art("race"), "banner": art("race")]),                            // 沒有 Android 版
        make("fixture-2", "示例派對", ["iphoneInstall": ["at": Date().timeIntervalSince1970 - 86400], "cover": art("party"), "banner": art("party")]),                                                  // 建議更新
        make("fixture-3", "示例農場", ["cover": art("farm"), "banner": art("farm"), "ready": false, "needsPreparation": true, "iphoneReady": false, "androidReady": false, "playtime": [:] as [String: Any]]),   // 剛加入，還沒匯出過
        make("fixture-4", "示例海洋：失落群島的漫長旅程與最後的守護者 完全版＋追加內容合集 數位豪華特典 十週年紀念重製版", ["cover": art("ocean"), "banner": art("ocean"), "sgrade": false, "iphoneReady": false]),           // 只有 Mac 和 Android
        make("fixture-5", "示例樂園"),                                                                           // 封面一直在下載
    ] } }
    static var account: [String: Any] { ["account": "demo@example.com", "team": "TEAMFIXA", "teamName": "示例團隊", "enabled": true] }
    /// 第二台：只裝過三款，其他還沒傳
    static func pad() -> [String: Any] {
        let on = [("fixture", "latest"), ("fixture-1", "latest"), ("fixture-2", "suggested"), ("fixture-3", "notPushed"), ("fixture-4", "notPushed"), ("fixture-5", "notPushed")]
        return phone().merging(["previousVersion": NSNull(), "device": "D2", "name": "示例 iPad", "kind": "iPad", "games": on.map { ["gameId": $0.0, "state": $0.1, "reasons": $0.1 == "suggested" ? ["rewriter"] : [], "dataOnComputer": true] as [String: Any] }]) { $1 }
    }
    static func phone(choice: Bool = false) -> [String: Any] {
        let on: [(String, String)] = [("fixture", "latest"), ("fixture-1", "suggested"), ("fixture-2", "suggested"), ("fixture-3", "notPushed"), ("fixture-4", "latest"), ("fixture-5", "needsData")]
        var p: [String: Any] = ["device": "D1", "name": "示例 iPhone", "kind": "iPhone", "installed": true, "shellCurrent": true, "bundleId": "io.s2arm.games.teamfixa", "free": true, "online": "usb", "signMode": "appleId",
                                "installedBy": "launcher", "version": "0.8.6", "previousVersion": "0.8.5", "actions": ["handOverIdentity"], "expiresAtEstimate": Date().addingTimeInterval(5 * 86400 - 60).timeIntervalSince1970,
                                "games": on.map { ["gameId": $0.0, "state": $0.1, "reasons": $0.1 == "suggested" ? ["rewriter"] : [], "dataOnComputer": $0.1 != "needsData"] as [String: Any] }]
        if choice {
            p["needsChoice"] = true
            p["candidates"] = [["bundleId": "io.s2arm.games.teamfixa", "team": "TEAMFIXA", "byThisLauncher": true, "displayName": "S2Arm"], ["bundleId": "io.s2arm.games.teamfixb", "team": "TEAMFIXB", "byThisLauncher": false, "displayName": "S2Arm 2"]]
        }
        return p
    }
}

/// 有狀態的假後端：會改資料的動作真的改 scene，要花時間的動作逐步送進度，可取消、可指定失敗。沒列到的交給測試既有的 SettingsRunner
final class DemoRunner: JobProcessRunner, @unchecked Sendable {
    final class Handle: JobProcessHandle { var stop = false; func terminate() { stop = true } }
    let base = SettingsRunner()
    var scene: DemoScene
    /// 每一步停多久；自動測試時可調小（S2A_DEMO_STEP_MS）
    let tick = Int(ProcessInfo.processInfo.environment["S2A_DEMO_STEP_MS"] ?? "") ?? 120
    init(_ scene: DemoScene) { self.scene = scene }

    /// 要跑一段時間的動作 → 各階段（用後端真的會送的句子，介面才翻得出來）
    static let stages: [String: [String]] = [
        "build": ["提取并核对着色器", "转换并编译 Metal 着色器"], "ipa": ["提取并核对着色器", "转换并编译 Metal 着色器"], "updateGame": ["提取并核对着色器", "转换并编译 Metal 着色器"],
        "install": ["找签名账号与 iPhone", "用你的 Apple ID 签名", "装到 iPhone", "把游戏资源推进 iPhone（只推变了的文件；第一次要几分钟）"],
        "installUpdate": ["找签名账号与 iPhone", "用你的 Apple ID 签名", "装到 iPhone"], "installRestore": ["找签名账号与 iPhone", "装回上一版 S2Arm"],
        "installRemove": ["找 iPhone", "备份这款的存档", "删除手机上这款"], "pushSelected": ["找 iPhone", "把游戏资源推进 iPhone（只推变了的文件；第一次要几分钟）"],
        "tvInstall": ["找签名账号与 Apple TV", "装到 Apple TV", "把游戏资源推进 Apple TV（只推变了的文件；第一次大游戏要几分钟）"], "tvExport": ["组装 Apple TV 版 S2Arm（未签名）", "把游戏资源打进安装包（.ipa）"],
        "moveGame": ["把游戏库拷到新位置"], "delete": [""], "spaceFree": [""], "clean": [""], "appleLogin": [""], "diagnostics": [""], "phoneSaveBackup": ["找 iPhone", "备份这款的存档"], "saveInspect": ["检查备份"], "phoneSaveRestore": ["找 iPhone", "备份这款的存档"], "saveBackup": [""], "saveRestore": [""],
    ]

    func start(executable: URL, arguments: [String], environment: [String: String], onLine: @escaping (Data) -> Void,
               onStderr: @escaping (Data) -> Void, onExit: @escaping (Int32) -> Void) throws -> JobProcessHandle {
        let h = Handle()
        // updater.py / batch.py 是另一種呼叫法（不帶請求檔）：示例沒有資料，直接結束
        guard let last = arguments.last, let raw = try? Data(contentsOf: URL(fileURLWithPath: last)), let r = (try? JSONSerialization.jsonObject(with: raw)) as? [String: Any] else { onExit(1); return h }
        let op = r["operation"] as? String ?? "", id = r["taskId"] ?? "", game = r["gameId"] as? String ?? ""
        FileHandle.standardError.write("[demo] \(op) \(game)\n".data(using: .utf8)!)
        func send(_ d: [String: Any]) { onLine(try! JSONSerialization.data(withJSONObject: ["schema": 1, "taskId": id].merging(d) { $1 })) }
        func end(_ code: String = "", _ result: [String: Any] = [:]) {
            send(["type": "result", "state": code.isEmpty ? "succeeded" : "failed", "result": result, "message": code, "code": code, "diagnostics": code.isEmpty ? [] : [["code": code, "severity": "error"]]])
            onExit(code.isEmpty ? 0 : 1)
        }
        func cancelled() { send(["type": "result", "state": "cancelled", "result": [:]]); onExit(130) }
        /// 逐階段送進度；false＝玩家按了取消。failing：停在大約六成
        @MainActor func run(_ names: [String], failing: Bool, _ emit: ([String: Any]) -> Void) async -> Bool {
            let steps = 20, total = 6_200_000_000
            for (k, name) in names.enumerated() {
                for i in 0...steps {
                    if h.stop { return false }
                    let overall = (Double(k) + Double(i) / Double(steps)) / Double(names.count)
                    if failing, overall >= 0.6 { return true }
                    emit(["type": i == 0 ? "stage" : "progress", "stage": name, "message": name, "stageIndex": k + 1, "stageCount": names.count, "done": total / steps * i, "total": total, "unit": "B", "overall": overall])
                    try? await Task.sleep(for: .milliseconds(tick))
                }
            }
            return true
        }
        let work: (@escaping @MainActor () async -> Void) -> JobProcessHandle = { body in Task { @MainActor in await body() }; return h }

        // 讀資料：一律從目前的 scene 產生
        switch op {
        case "catalog": return work { end("", ["keys": ["ready": self.scene.keys], "games": self.scene.games]) }
        case "phoneOverview": return work { end("", ["phones": self.scene.phones]) }
        case "androidDevices":
            return work { end("", ["enabled": true, "devices": self.scene.android ? self.scene.androids.map { d in
                ["serial": d.serial, "state": "device", "model": d.model, "games": d.games.map { ["gameId": $0.key, "matchesLibrary": $0.value] as [String: Any] }] as [String: Any] } : []]) }
        case "tvDevices": return work { end("", ["devices": self.scene.tvs]) }
        case "targetDevice":
            let on = scene.phones.map { ["id": $0["device"]!, "udid": $0["device"]!, "name": $0["name"]!, "productType": $0["kind"] as? String == "iPad" ? "iPad16,3" : "iPhone18,1", "model": $0["kind"] as? String == "iPad" ? "iPad Pro" : "iPhone 17 Pro", "os": 27, "wired": $0["kind"] as? String != "iPad"] as [String: Any] }
            return work { end("", ["connected": on, "models": [], "osChoices": []]) }
        case "updateHints": return work { end("", ["games": self.scene.hints.map { ["gameId": $0.key, "reasons": $0.value] as [String: Any] }]) }
        case "locations":
            let lib = URL(fileURLWithPath: r["library"] as? String ?? "/Demo/S2Arm").path
            return work { end("", ["last": "L1", "locations": [["id": "L1", "path": lib, "default": true, "connected": true, "freeBytes": 183_000_000_000], ["id": "L2", "path": "/Volumes/示例硬碟/S2Arm", "connected": true, "freeBytes": 920_000_000_000]]]) }
        case "storageOverview":
            let games = scene.games.map { ["gameId": $0["id"]!, "name": $0["name"]!, "state": "ok", "sizes": $0["sizes"] ?? ["measured": false]] as [String: Any] }
            return work { end("", ["locations": [["id": "L1", "path": "/Demo/S2Arm", "connected": true, "default": true, "totalBytes": 494_400_000_000, "freeBytes": 183_000_000_000, "usedBytes": 62_400_000_000]],
                                   "shared": [["id": "hosts", "bytes": 1_200_000_000], ["id": "toolCache", "bytes": 4_800_000_000], ["id": "logs", "bytes": 34_000_000]], "games": games]) }
        case "spaceSurvey":
            let games = scene.games.map { ["gameId": $0["id"]!, "name": $0["name"]!, "parts": [["id": "shaders", "title": "着色器与出包缓存", "rebuild": "下次出包会重新翻译着色器（大游戏要多花较长时间）", "bytes": 840_000_000],
                                                                                          ["id": "mac", "title": "Mac 运行版本", "rebuild": "下次在 Mac 上玩之前会重新准备", "bytes": 5_800_000_000]], "kept": [["id": "saves", "bytes": 12_000_000]]] as [String: Any] }
            return work { end("", ["games": games]) }
        case "installMode": return work { end("", self.installMode()) }
        case "layoutSet":
            return work {
                let pick = r["layout"] as? String
                if game.isEmpty { self.scene.layout = pick } else { self.scene.layoutGames[game.uppercased()] = pick }
                end("", ["freeLimit": ""])
            }
        case "devCert":   // 匯入哪種看描述檔的檔名（示例 Files 裡的那幾個）
            return work {
                switch r["action"] as? String {
                case "import":
                    try? await Task.sleep(for: .milliseconds(self.tick * 8))
                    let p12 = r["p12Path"] as? String ?? "", profile = r["profilePath"] as? String ?? ""
                    if p12.contains("密碼錯誤") {
                        let why = "证书打不开：密码不对，或 .p12 文件坏了。"
                        send(["type": "result", "state": "failed", "result": [:], "message": why, "code": "devcert_password", "diagnostics": [["code": "devcert_password", "severity": "error", "message": why]]]); return onExit(1)
                    }
                    if profile.isEmpty { return end("", ["adopted": true, "message": "已改用这张证书：之后用 Apple ID 签名时，S2Arm 用它签名、用你的 Apple ID 自己申请描述文件，不新建证书，也不会撤销 SideStore / AltStore 正在用的证书。回到装机页再装一次即可。"]) }
                    self.scene.cert = profile.contains("發佈") ? "dist" : profile.contains("單一") ? "single" : "dev"
                case "delete": self.scene.cert = nil
                default: break
                }
                end("", self.certStatus())
            }
        case "signModeSet": return work { self.scene.signMode = r["mode"] as? String ?? "appleId"; end("", ["signMode": self.scene.signMode]) }
        case "installCheck":
            let who = scene.account["account"] as? String ?? ""
            return work { end("", ["ready": true, "items": [["id": "appleId", "title": "Apple ID", "detail": who.isEmpty ? "还没用 Apple ID 登录" : who, "ok": !who.isEmpty, "action": "appleLogin"]]]) }
        case "phoneSaves": return work { end("", ["games": [["gameId": game, "name": "", "backups": self.scene.phoneSaves[game.uppercased()] ?? []]]]) }
        case "appleAccount": return work { end("", self.scene.account) }
        case "community", "communitySave": return work { end("", self.community(game, r)) }
        case "loadInput":
            return work {
                let mine = self.scene.inputs[game.uppercased()] ?? [:]
                end("", ["default": self.scene.defaultInput ?? NSNull(), "defaultProblem": false, "players": (1...4).map { n -> [String: Any] in
                    let own = mine[n], shown = own ?? (n == 1 ? self.scene.defaultInput : mine[1] ?? self.scene.defaultInput)
                    return ["player": n, "config": shown ?? NSNull(), "source": own != nil ? "player\(n)" : n > 1 ? "player1" : shown == nil ? "standard" : "default", "problem": false]
                }])
            }
        case "saveInput": return work { self.scene.inputs[game.uppercased(), default: [:]][r["player"] as? Int ?? 1] = r["config"]; end("", ["followsDefault": false]) }
        case "resetInput": return work { self.scene.inputs[game.uppercased()]?[r["player"] as? Int ?? 1] = nil; end() }
        case "setDefaultInput": return work { self.scene.defaultInput = r["config"]; self.scene.inputs[game.uppercased()]?[1] = nil; end() }
        case "keys": return work { try? await Task.sleep(for: .milliseconds(self.tick * 3)); if let c = self.scene.fail[op] { end(c) } else { self.scene.keys = true; end() } }
        case "setup": return work { try? await Task.sleep(for: .milliseconds(self.tick * 5)); end(self.scene.fail[op] ?? ((r["library"] as? String ?? "").contains("Cloud") ? "library_in_cloud" : "library_folder_not_empty")) }
        case "forgetGame": return work { self.remove(game); end() }
        case "phoneChooseApp": return work { self.editPhone(r) { $0["needsChoice"] = nil; $0["candidates"] = nil; $0["bundleId"] = r["bundleId"] }; end() }
        case "import": if r["expectGameId"] == nil, let paths = r["paths"] as? [String] { return work { await self.importFiles(paths, h, send, end, cancelled) } }
        case "launch":   // 沒有真的遊戲可開：進度跑完停在「執行中」，按停止才結束
            return work {
                guard await run(["检查存档状态", "拉起 App"], failing: self.scene.fail[op] != nil, send) else { return cancelled() }
                if let c = self.scene.fail[op] { return end(c) }
                while !h.stop { try? await Task.sleep(for: .milliseconds(100)) }
                cancelled()
            }
        case "export": return work { await self.exportGames(r, id, h, send, end, cancelled, run) }
        default: break
        }

        // 要花時間的動作：跑進度 → 失敗或改 scene
        if let names = Self.stages[op] {
            return work {
                let code = self.scene.fail[op] ?? (op == "saveInspect" && "\(r)".contains("另一款") ? "save_wrong_game" : nil)
                if op == "pushSelected", let first = (r["gameIds"] as? [String])?.first { send(["type": "log", "message": "", "current": first]) }
                guard await run(names, failing: code != nil, send) else { return cancelled() }
                if let code { return end(code) }
                end("", self.apply(op, game, r))
            }
        }
        return try base.start(executable: executable, arguments: arguments, environment: environment, onLine: onLine, onStderr: onStderr, onExit: onExit)
    }

    private func same(_ a: Any?, _ b: String) -> Bool { (a as? String)?.uppercased() == b.uppercased() }
    private func edit(_ id: String, _ change: [String: Any]) { for i in scene.games.indices where same(scene.games[i]["id"], id) { scene.games[i].merge(change) { $1 } } }
    private func remove(_ id: String) { scene.games.removeAll { same($0["id"], id) }; scene.hints = scene.hints.filter { !same($0.key, id) } }
    /// 這個請求指的那台；沒寫就是第一台
    private func phoneIndex(_ r: [String: Any]) -> Int? { scene.phones.firstIndex { same($0["device"], r["device"] as? String ?? "") } ?? scene.phones.indices.first }
    private func editPhone(_ r: [String: Any], _ change: (inout [String: Any]) -> Void) { if let i = phoneIndex(r) { change(&scene.phones[i]) } }
    /// 那台裝置上這款變成最新
    private func pushed(_ id: String, _ r: [String: Any]) {
        editPhone(r) { p in
            var games = p["games"] as? [[String: Any]] ?? []
            games.removeAll { same($0["gameId"], id) }; games.append(["gameId": id, "state": "latest", "reasons": [], "dataOnComputer": true]); p["games"] = games
        }
    }

    /// 做完之後資料怎麼變，和這個動作回什麼
    private func apply(_ op: String, _ game: String, _ r: [String: Any]) -> [String: Any] {
        let device: [String: Any] = ["deviceKind": phoneIndex(r).flatMap { scene.phones[$0]["kind"] } ?? "iPhone", "deviceName": phoneIndex(r).flatMap { scene.phones[$0]["name"] } ?? "示例 iPhone", "trustName": "Apple Development: demo", "packBytes": 6_200_000_000, "packFiles": 128, "signing": "appleId"]
        switch op {
        case "delete": edit(game, ["ready": false, "needsPreparation": true, "iphoneReady": false, "iphoneExportable": false, "androidReady": false, "appleTvReady": false])   // 真後端也只刪做好的包，原始檔和存檔都留著
        case "build": edit(game, ["ready": true, "needsPreparation": false])
        case "ipa": edit(game, ["ready": true, "needsPreparation": false, "iphoneReady": true, "iphoneExportable": true])
        case "updateGame": scene.hints = scene.hints.filter { !same($0.key, game) }; return ["reasons": []]
        case "install":
            // 沒選裝置：只匯出到資料夾，沒有裝到手機
            if r["mode"] as? String == "export" { return ["exported": true, "outputPath": "/Demo/S2Arm/S2Arm 遊戲包", "games": [game], "exportBytes": 6_296_000_000, "fresh": [game], "reused": 0, "notes": [String]()] }
            pushed(game, r); edit(game, ["iphoneInstall": ["at": Date().timeIntervalSince1970]]); return device
        case "installUpdate": editPhone(r) { $0["shellCurrent"] = true }; return device
        case "installRestore":   // 裝回之後，兩個版本對調
            editPhone(r) { p in let now = p["version"]; p["version"] = p["previousVersion"]; p["previousVersion"] = now }; return device
        case "installRemove":
            editPhone(r) { p in p["games"] = (p["games"] as? [[String: Any]] ?? []).map { same($0["gameId"], game) ? $0.merging(["state": "notPushed", "reasons": []]) { $1 } : $0 } }
            _ = scene.keepPhoneSave(game); edit(game, ["iphoneInstall": NSNull(), "iphoneRestorable": false])
            return ["removed": true, "saveBackup": "/Demo/S2Arm/save-backups"]
        case "saveInspect":   // 檔名含「JKSV」＝其他工具的存檔（只換目前玩家）；含「另一款」＝見 start 裡的失敗
            let other = (r["source"] as? String ?? r["path"] as? String ?? "").contains("JKSV")
            return ["manifest": ["game": ["name": "示例冒險", "version": 1], "createdAt": other ? NSNull() : "2026-12-24T21:05:00+08:00" as Any] as [String: Any], "archiveSha256": "0", "targetFingerprint": "0", "previewLibraryId": "0", "fileCount": 3, "totalBytes": 20_480, "allPlayers": !other]
        case "phoneSaveBackup": return ["gameId": game, "backup": scene.keepPhoneSave(game)]
        case "phoneSaveRestore": _ = scene.keepPhoneSave(game); return ["gameId": game, "restored": r["backup"] ?? "", "indexed": true]
        case "pushSelected": (r["gameIds"] as? [String] ?? []).forEach { pushed($0, r) }; return device
        case "tvInstall": return ["deviceName": "客廳的 Apple TV", "packBytes": 6_200_000_000, "free": true]
        case "tvExport": return ["ipa": "/Demo/S2Arm-tvOS.ipa"]
        case "moveGame": edit(game, ["location": r["location"] ?? "L2"])
        case "spaceFree": return ["freedBytes": 840_000_000]
        case "appleLogin": scene.account = ["account": r["account"] ?? "demo@example.com", "team": "TEAMFIXA", "teamName": "示例團隊", "enabled": true]; base.preflightChecks = base.preflightChecks.map { $0["id"] as? String == "apple_team" ? $0.merging(["ok": true]) { $1 } : $0 }; return scene.account
        default: break
        }
        return [:]
    }

    private func certStatus() -> [String: Any] {
        guard let kind = scene.cert else { return ["imported": false, "active": false] }
        let dist = kind == "dist"
        let cert: [String: Any] = ["entry": "a", "certSha1": "00", "teamName": "示例開發者", "teamId": "ABCDE12345", "certName": "示例憑證", "certExpires": "2027-08-14", "profileName": "示例描述檔", "profileExpires": "2027-08-14",
                                   "bundleId": kind == "single" ? "org.example.s2arm" : "org.example.*", "wildcard": kind != "single", "deviceCount": 3, "deviceListed": true, "distribution": dist,
                                   "warnings": dist ? [["text": "这是分发（发布）证书的描述文件，缺下面的权限：可以照常用它装「独立 App」（一个 App 一款游戏），通用 S2Arm 里的游戏用它签了打不开。"]] : []]
        return ["imported": true, "active": scene.signMode == "devCert", "cert": cert].merging(cert) { a, _ in a }
    }
    /// 推薦哪種、警告哪句跟著簽署方式走，規則同真後端（pack/jobs/install.py 的 layout_recommend、standalone_hint）
    private func installMode() -> [String: Any] {
        let dist = scene.signMode == "devCert" && scene.cert == "dist", signedIn = !(scene.account["account"] as? String ?? "").isEmpty
        let why = scene.signMode == "external" ? "external" : scene.signMode == "devCert" ? (dist ? "distribution" : "devCertDebug") : signedIn ? "appleId" : "unknown"
        var hints = ["appleId": "appleId", "none": "external"]; if let c = scene.cert { hints["devCert"] = c == "single" ? "explicit" : "wildcard" }
        return ["mode": "device", "exportAvailable": true, "signMode": scene.signMode == "devCert" ? "devcert" : "appleId", "signChoice": scene.signMode, "distribution": dist,
                "layout": scene.layout ?? (dist ? "standalone" : "shell"), "layoutChoice": ["default": scene.layout as Any? ?? NSNull(), "games": scene.layoutGames] as [String: Any],
                "recommend": why == "unknown" ? NSNull() : (dist ? "standalone" : "shell") as Any, "recommendWhy": why,
                "standaloneHint": hints[scene.signMode == "external" ? "none" : scene.signMode] as Any? ?? NSNull(), "standaloneHints": hints]
    }
    /// 啟動設定：先把這次改的存起來，再回整份
    private func community(_ game: String, _ r: [String: Any]) -> [String: Any] {
        scene.settings[game, default: [:]].merge(r["settings"] as? [String: Any] ?? [:]) { $1 }
        scene.graphics.merge(r["graphics"] as? [String: Bool] ?? [:]) { $1 }
        scene.cheats.merge(r["cheats"] as? [String: Bool] ?? [:]) { $1 }
        scene.mods.merge(r["modsEnable"] as? [String: Bool] ?? [:]) { $1 }
        for name in r["modsRemove"] as? [String] ?? [] { scene.mods[name] = nil }
        var mac: [String: Any] = [:]
        for item in (try? GameSettingsSpec.macItems()) ?? [] {
            mac[item.id] = ["available": true, "hidden": item.group == "display" && !["widescreen", "fps60"].contains(item.id),
                            "value": scene.settings[game]?[item.id] ?? (item.type == "choice" ? (item.options.first?.value ?? "") : true)]
        }
        let names = ["無限體力", "無限金錢", "道具不減少", "經驗值加倍", "跳躍高度加倍", "移動速度加倍", "全部地圖解鎖", "時間暫停"]
        return ["mac": mac, "graphics": [["id": "ws", "label": "全螢幕", "enabled": scene.graphics["ws"] ?? false], ["id": "fps", "label": "幀率", "enabled": scene.graphics["fps"] ?? false]],
                "cheats": ["items": names.enumerated().map { i, n in
                    ["key": "a.txt/\(i)", "name": n, "enabled": scene.cheats["a.txt/\(i)"] ?? false, "ok": i != 7, "reason": i == 7 ? "这条金手指是给别的游戏版本的" : "", "from": i < 6 ? "library" : "player", "repo": "example/cheats", "author": "Player A", "license": "MIT"] as [String: Any] }],
                "mods": scene.mods.sorted { $0.key < $1.key }.map { ["name": $0.key, "enabled": $0.value, "files": 12, "bytes": 48_000_000] as [String: Any] }]
    }

    @MainActor private func importFiles(_ paths: [String], _ h: Handle, _ send: @escaping ([String: Any]) -> Void, _ end: (String, [String: Any]) -> Void, _ cancelled: () -> Void) async {
        let ready = scene.keys
        var added: [[String: Any]] = []
        var rows: [[String: Any]] = paths.enumerated().map { i, p in
            let n = (p as NSString).lastPathComponent
            return ["id": "s\(i)-" + n, "path": p, "name": n, "fileName": n, "bytes": (try? URL(fileURLWithPath: p).resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 3_100_000_000, "needsKeys": n.hasSuffix(".nsp") || n.hasSuffix(".xci"), "status": "unprocessed", "code": NSNull(), "reason": "", "diagnostic": ""]
        }
        for (k, i) in rows.indices.filter({ ready || rows[$0]["needsKeys"] as? Bool == false }).enumerated() {
            send(["type": "log", "message": "", "importSources": rows, "importAll": k == 0, "importCurrent": rows[i]["id"]!])
            for _ in 0..<15 where !h.stop { try? await Task.sleep(for: .milliseconds(tick)) }
            if h.stop { break }
            let name = ((rows[i]["fileName"] as! String) as NSString).deletingPathExtension, bad = name.contains("損壞")   // 「示例損壞.nsp」固定讀不出來
            rows[i]["status"] = bad ? "failed" : "imported"
            if bad { rows[i]["code"] = "content_truncated"; rows[i]["diagnostic"] = "example diagnostic"; continue }
            if let old = scene.games.first(where: { $0["name"] as? String == name }) { added.append(["id": old["id"]!]); continue }   // 已經在遊戲庫
            let id = "import-\(scene.games.count)-\(i)"
            scene.games.append(DemoLibrary.make(id, name, ["ready": false, "needsPreparation": true, "iphoneReady": false, "androidReady": false, "sgrade": false, "playtime": [:] as [String: Any]]))
            added.append(["id": id])
        }
        if h.stop { return cancelled() }
        let missing = !ready && rows.contains { $0["needsKeys"] as? Bool == true }
        end(missing ? "keys_missing" : "", ["sources": rows, "imports": added])
    }

    /// 匯出：一款一個平台一步，事件形狀同 pack/jobs/export_plan.py（step → child → stepEnded）
    @MainActor private func exportGames(_ r: [String: Any], _ task: Any, _ h: Handle, _ send: @escaping ([String: Any]) -> Void, _ end: (String, [String: Any]) -> Void, _ cancelled: () -> Void,
                                        _ run: ([String], Bool, ([String: Any]) -> Void) async -> Bool) async {
        let items = (r["plan"] as? [String: Any])?["items"] as? [[String: Any]] ?? []
        let steps = items.flatMap { i in (i["platforms"] as? [String] ?? []).map { (i["gameId"] as? String ?? "", $0) } }
        for (k, (id, platform)) in steps.enumerated() {
            let child = "\(task)-\(k + 1)", place: [String: Any] = ["gameId": id, "platform": platform, "task": child, "index": k + 1, "count": steps.count]
            send(["type": "step", "message": "", "step": place])
            let code = scene.fail["export"]
            let inner: ([String: Any]) -> Void = { send(["type": "child", "event": ["schema": 1, "taskId": child].merging($0) { $1 }]) }
            guard await run(["提取并核对着色器", "转换并编译 Metal 着色器"], code != nil, inner) else { return cancelled() }
            if let code {
                inner(["type": "result", "state": "failed", "result": [:], "message": code, "diagnostics": [["code": code, "severity": "error"]]])
                send(["type": "stepEnded", "step": place, "outcome": ["state": "failed", "message": code, "code": code]]); continue
            }
            edit(id, ["ready": true, "needsPreparation": false].merging(platform == "android" ? ["androidReady": true, "android": ["update": [String](), "sgrade": true] as [String: Any]] : platform == "iphone" ? ["iphoneReady": true, "iphoneExportable": true] : [:]) { $1 })
            if platform == "android", let serial = (r["plan"] as? [String: Any])?["androidSerial"] as? String, let i = scene.androids.firstIndex(where: { $0.serial == serial }) { scene.androids[i].games[id] = true }   // 傳過去了
            send(["type": "stepEnded", "step": place, "outcome": ["state": "completed", "message": "", "outputPath": "/Demo/S2Arm/games/" + id, "ipaBytes": 96_000_000, "packBytes": 6_200_000_000]])
        }
        end("", [:])
    }
}


/// 更新：0.8.4 真的更新說明（tools/notes-0.8.4.json），下載是模擬的，「重新啟動」只在視窗裡換成更新後的樣子
@MainActor final class DemoUpdateDriver: LauncherUpdateDriver {
    static let version = "0.8.4"
    static let notes = ProcessInfo.processInfo.environment["S2A_DEMO_NOTES"].flatMap { try? Data(contentsOf: URL(fileURLWithPath: $0)) }.flatMap { (try? JSONSerialization.jsonObject(with: $0)) as? [String: Any] } ?? [:]
    static var offer: [String: Any] { ["available": true, "version": version, "notes": notes] }
    private let sim: SimulatedUpdateDriver, model: S2ArmLauncherModel
    private var installed = false
    init(_ model: S2ArmLauncherModel) { self.model = model; sim = SimulatedUpdateDriver(model: model, defaults: .standard) }
    var downloadBytes: (received: UInt64, expected: UInt64) { sim.downloadBytes }
    var readyToInstall: Bool { sim.readyToInstall }
    func check(current: String, fresh: Bool) async -> [String: Any]? { try? await Task.sleep(for: .seconds(1)); return installed ? ["available": false, "version": Self.version] : Self.offer }
    func startDownload() { sim.startDownload() }
    func installNow() {
        installed = true; sim.reset()
        model.updatePopup = ["kind": "afterUpdate", "version": Self.version, "notes": Self.notes]
    }
}

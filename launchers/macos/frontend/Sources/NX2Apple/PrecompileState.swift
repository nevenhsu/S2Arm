// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 预先编译（开始游戏前把画面要用的管线编好）：读引擎写的 precompile.json，决定游戏库按钮写什么；
//   手动编的走主槽（和出包共用，一次一件），游戏中后台编的由这里每秒读一次，在任务里是同一张卡。
import Foundation
import NXModel
import S2ArmAppleAdapter

/// 引擎记的进度（graphics/nvn nvn_mtl.m pc_state_write）：手动编和游戏中后台编写同一份
struct PrecompileRecord: Equatable {
    let phase: String, done: Int, total: Int, seed: String, seedPath: String, os: String, pid: Int32, functions: Int
    /// 归档还在，编完时有的批文件一个都没少（清过缓存、玩家从文件夹里删了几个，都要重新编）
    let archived: Bool

    init?(folder: URL) {
        guard let data = try? Data(contentsOf: folder.appendingPathComponent("precompile.json")),
              let o = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any], let phase = o["phase"] as? String else { return nil }
        func int(_ key: String) -> Int { (o[key] as? NSNumber)?.intValue ?? 0 }
        self.phase = phase; done = int("done"); total = int("total"); pid = Int32(truncatingIfNeeded: int("pid")); functions = int("fn")
        seed = o["seed"] as? String ?? ""; seedPath = o["seedPath"] as? String ?? ""; os = o["os"] as? String ?? ""
        let pipelines = folder.appendingPathComponent("pipelines")
        archived = FileManager.default.fileExists(atPath: pipelines.appendingPathComponent("identity.json").path)
            && (phase != "done" || Self.batchCount(pipelines) >= int("batches"))
    }

    var fraction: Double? { total > 0 ? min(1, Double(done) / Double(total)) : nil }
    /// 写它的进程还在、正在编
    var running: Bool { phase == "running" && pid > 0 && (kill(pid, 0) == 0 || errno == EPERM) }
    /// 同引擎 PC_FN：编好的归档里连特化函数也有。旧版编的没有，再编一次（管线都在，只补这些）
    static let currentFunctions = 1
    /// 都编好了，而且清单和系统都没换过
    var complete: Bool { phase == "done" && functions == Self.currentFunctions && os == Self.system && seed == Self.fileID(seedPath) && (total == 0 || archived) }

    /// 系统的 build 号：换了系统，编好的全要重来
    static let system: String = {
        var size = 0
        guard sysctlbyname("kern.osversion", nil, &size, nil, 0) == 0, size > 0 else { return "" }
        var text = [CChar](repeating: 0, count: size)
        return sysctlbyname("kern.osversion", &text, &size, nil, 0) == 0 ? String(cString: text) : ""
    }()
    /// 归档里的批文件数，同引擎 pc_batch_count：索引没了一条都取不到，算 0
    static func batchCount(_ pipelines: URL) -> Int {
        let names = (try? FileManager.default.contentsOfDirectory(atPath: pipelines.path)) ?? []
        return names.contains("batches.tsv") ? names.count { $0.hasPrefix("batch-") && $0.hasSuffix(".metalarchive") } : 0
    }
    /// 大小和修改时间（秒），同引擎 pc_file_id
    static func fileID(_ path: String) -> String {
        var s = stat()
        return !path.isEmpty && stat(path, &s) == 0 ? "\(s.st_size):\(s.st_mtimespec.tv_sec)" : ""
    }
}

/// 游戏库那颗按钮
enum PrecompileButton: Hashable { case hidden, idle, queued, running(Double?), paused(Double?), done }

/// 开始游戏前问一句：别的任务还在跑或排着
struct PlayAsk: Identifiable, Equatable {
    let game: GameSummary
    let uiLanguage: String?
    var id: String { game.id }
}

extension S2ArmLauncherModel {
    static func precompileID(_ gameID: String) -> String { LauncherTask.key(.precompile, gameID, nil, "") }

    private func precompileFolder(_ gameID: String) -> URL {
        URL(fileURLWithPath: provider.client.environment.library).appendingPathComponent("temp/\(gameID)/wire/\(gameID)")
    }
    private func holdFile(_ gameID: String) -> URL { precompileFolder(gameID).appendingPathComponent("precompile.hold") }
    func precompileRecord(_ gameID: String) -> PrecompileRecord? { PrecompileRecord(folder: precompileFolder(gameID)) }

    /// 主槽正在编的是这款
    func precompiling(_ gameID: String) -> Bool { mainBusy && session?.kind == .precompile && session?.gameID == gameID }
    private func card(_ gameID: String) -> Int? { pausedTasks.firstIndex { $0.id == Self.precompileID(gameID) } }

    func precompileButton(_ game: GameSummary) -> PrecompileButton {
        guard game.playable, Self.reachable(game) else { return .hidden }
        if let playCompile, playCompile.gameID == game.id { return .running(playCompile.progress.fraction) }
        if precompiling(game.id), session?.phase == .running { return .running(session?.progress.fraction) }
        if precompileQueue.contains(where: { $0.id == game.id }) { return .queued }
        if let i = card(game.id) { return .paused(pausedTasks[i].fraction) }
        if justPrecompiled.contains(game.id) { return .done }
        return precompiled.contains(game.id) ? .hidden : .idle
    }
    /// 遊戲庫那排要不要放「預先編譯」：Mac 有更新（含更新完自動接著編的）就不放，做完更新會自己接著編，先編是白做；玩家自己按下的（在編或排著）照樣顯示
    func heroPrecompile(_ game: GameSummary) -> PrecompileButton {
        let state = precompileButton(game)
        guard pendingPlatforms(game).contains("mac") else { return state }
        switch state {
        case .running, .queued: return updatePrecompile(game) == nil ? state : .hidden
        default: return .hidden
        }
    }
    func pressPrecompile(_ game: GameSummary) {
        switch precompileButton(game) {
        case .idle, .paused: startPrecompile(game)
        case .running, .queued: openTasks(Self.precompileID(game.id))
        case .hidden, .done: break
        }
    }

    /// 开始或接着编。这款正在玩：让游戏自己接着编；有别的重活在做：排队
    func startPrecompile(_ game: GameSummary) {
        guard game.playable, !deleting(game.id), !(precompiling(game.id) && session?.phase == .running), !precompileQueue.contains(where: { $0.id == game.id }) else { return }
        failAction(nil, game: nil)
        updatePrecompiling.remove(game.id.uppercased())
        if playHolds(game.id) {
            try? FileManager.default.removeItem(at: holdFile(game.id))
            return   // 卡片留着，下一次读到它在编就换成进行中（watchPlayCompile）
        }
        pausedTasks.removeAll { $0.id == Self.precompileID(game.id) }
        if mainBusy || sideBusy || batchRunning || hasAnyRunningPlatformUpdate { precompileQueue.append(game); savePersistedTasks() }
        else { runPrecompile(game) }
    }
    func runPrecompile(_ game: GameSummary) {
        start(.precompile, game: game, name: game.name) { [weak self] sink in
            try await self?.provider.precompile(game.id, events: sink)
            return nil
        }
    }
    /// updated：只取 Mac 更新完接著編的那幾款
    func pumpNextPrecompile(updated: Bool = false) -> Bool {
        guard let i = precompileQueue.firstIndex(where: { !updated || updatePrecompiling.contains($0.id.uppercased()) }) else { return false }
        runPrecompile(precompileQueue.remove(at: i))
        return true
    }

    /// 读一遍引擎记的进度：哪几款编好了；暂停着的卡片跟着换成最新的数，编好的收掉
    func syncPrecompile() {
        let now = Set(games.filter { precompileRecord($0.id)?.complete == true }.map(\.id))
        if now != precompiled {
            justPrecompiled.subtract(precompiled.subtracting(now))   // 编好的文件被删了：「已编译」换回能按的按钮
            precompiled = now
        }
        guard pausedTasks.contains(where: { $0.kind == .precompile }) else { return }
        pausedTasks = pausedTasks.compactMap { saved in
            guard saved.kind == .precompile, let id = saved.gameID else { return saved }
            return precompiled.contains(id) ? nil : Self.updated(saved, precompileRecord(id))
        }
        savePersistedTasks()
    }
    private static func updated(_ saved: SavedTask, _ r: PrecompileRecord?) -> SavedTask {
        guard let r, r.total > 0 else { return saved }
        var s = saved; s.fraction = r.fraction; s.done = r.done; s.total = r.total
        return s
    }
    /// 主槽的预先编译结束了（做完、暂停、没成）：结果在任务里，不占着主槽
    func precompileEnded(_ ended: JobSession) {
        if session?.started == ended.started { session = nil }
        if let id = ended.gameID { updatePrecompiling.remove(id.uppercased()) }
        if ended.phase == .finished(.completed), let id = ended.gameID { justPrecompiled.insert(id) }
        syncPrecompile()
    }

    // ---- 游戏中后台编 ----

    /// 开了这款：游戏自己会接着编，手动的先停（后端等它收好尾才起游戏）
    func yieldPrecompile(to gameID: String) {
        precompileQueue.removeAll { $0.id == gameID }
        updatePrecompiling.remove(gameID.uppercased())
        if precompiling(gameID) { pauseTask(Self.precompileID(gameID)) }
    }
    func watchPlayCompile(_ gameID: String) {
        playCompileWatch?.cancel()
        playCompileWatch = Task { [weak self] in
            while !Task.isCancelled, self?.playHolds(gameID) == true {
                try? await Task.sleep(for: .seconds(1))
                if Task.isCancelled { return }
                self?.readPlayCompile(gameID)
            }
        }
    }
    private func readPlayCompile(_ gameID: String) {
        guard playHolds(gameID), !precompiling(gameID), let r = precompileRecord(gameID) else { return }
        if r.complete { playCompileDone(gameID); return }
        guard r.running, r.total > 0, !FileManager.default.fileExists(atPath: holdFile(gameID).path) else { return }
        var s = playCompile ?? JobSession(kind: .precompile, gameID: gameID, name: playSession?.name ?? "")
        if playCompile == nil, let i = card(gameID) { pausedTasks.remove(at: i) }
        s.progress.ingest(EngineEvent(ev: "progress", t: Date().timeIntervalSince(s.started), code: nil, severity: .info, fields: ["done": r.done, "total": r.total]))
        let fresh = playCompile == nil
        playCompile = s
        if fresh { savePersistedTasks() }
    }
    private func playCompileDone(_ gameID: String) {
        pausedTasks.removeAll { $0.id == Self.precompileID(gameID) }
        precompiled.insert(gameID)
        guard var s = playCompile else { return }
        playCompile = nil
        s.phase = .finished(.completed); s.ended = Date(); s.progress.finish(succeeded: true)
        justPrecompiled.insert(gameID)
        recordTask(s); savePersistedTasks()
    }
    /// 游戏中暂停后台编译：游戏照常，场景马上要用的照编
    func holdPlayCompile() {
        guard let id = playCompile?.gameID else { return }
        try? FileManager.default.createDirectory(at: precompileFolder(id), withIntermediateDirectories: true)
        FileManager.default.createFile(atPath: holdFile(id).path, contents: nil)
        playCompile = nil
    }
    /// 游戏关了：没编完的自动暂停，留一张可以继续的卡片
    func playCompileEnded(_ gameID: String) {
        playCompileWatch?.cancel(); playCompileWatch = nil
        try? FileManager.default.removeItem(at: holdFile(gameID))
        let r = precompileRecord(gameID)
        if r?.complete == true { playCompileDone(gameID); return }
        if playCompile != nil, let task = tasks.first(where: { $0.place == .playCompile }) {
            var saved = Self.updated(snapshot(task, now: Date()), r)
            saved.note = "task.precompile.closed"
            playCompile = nil
            pausedTasks.removeAll { $0.id == saved.id }; pausedTasks.append(saved)
        }
        syncPrecompile()
    }

    // ---- 开始游戏前问一句 ----

    /// 开这款时还在跑或排着的别的任务；这款自己的预先编译由游戏接着编，不算
    func tasksBesidePlay(_ gameID: String) -> [LauncherTask] {
        tasks.filter { ($0.state.rank == 0 || $0.state == .queued) && $0.note != "task.batch.paused" && $0.id != Self.precompileID(gameID) }
    }
    /// 停下来之后能接着做的：装到手机、搬家这类停了就是没做
    static func pausable(_ t: LauncherTask) -> Bool { t.action == .pause && [.export, .updateGame, .precompile].contains(t.kind) }

    func answerPlay(_ ask: PlayAsk, pausing: Bool) {
        playAsk = nil
        if pausing {
            // 排着的等游戏关闭；游戏没开成（二十秒还没起来）就照常接着做
            queueHeldUntil = Date().addingTimeInterval(20)
            Task { [weak self] in try? await Task.sleep(for: .seconds(21)); self?.releaseQueue() }
            for t in tasksBesidePlay(ask.game.id) where Self.pausable(t) {
                if batchRunning, t.kind == .export { stop() } else { pauseTask(t.id) }   // 批次整批停，剩下的由「继续」接回
            }
        }
        play(ask.game, uiLanguage: ask.uiLanguage, asks: false)
    }
    var queueHeld: Bool { queueHeldUntil.map { playBusy || $0 > Date() } ?? false }
    func releaseQueue() {
        guard queueHeldUntil != nil, !playBusy else { return }
        queueHeldUntil = nil
        pumpPhone(); pumpQueue()
    }
}

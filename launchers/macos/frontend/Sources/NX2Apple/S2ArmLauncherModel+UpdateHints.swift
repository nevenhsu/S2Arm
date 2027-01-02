// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import Foundation
import S2ArmAppleAdapter

/// 「更新这款」的进度与结果（一款一份）：running 时详情区按钮画进度；做完 incomplete = 作业层 update_incomplete 的玩家句（黄字列在按钮下）、failure = 没做成的原因
struct GameUpdateRun: Equatable {
    var running = true
    var progress = JobProgress()
    var incomplete: [String] = []
    var failure: String?
    /// 黄字带「重新添加原件…」（#1961，作业 facts.action = relinkSource）；relinking = 正在核对选的原件；relinked = 已找回（按钮下给「重新出包」，玩家点了才排整款重出）
    var relinkSource = false
    /// 上一次做完时作业要这款整款重出、原件在（facts.action = repack）：按钮下写建议重新出包 +「重新出包」按钮，不自动排（整款重出要几小时，玩家点了才排）
    var repack = false
    var relinking = false
    var relinked = false
    /// 为什么要整款重出（作业 facts.why：hostAbi / shaderSource）与带 action 的那条黄字原句：建议句按原因出，画了建议句就不再重复列这条黄字
    var why: String?
    var actionLine: String?
}

/// 单一平台（mac / ios）的更新状态
struct PlatformUpdateRun: Equatable {
    enum State: Equatable { case queued, running, failed(String) }
    var state: State
    var session: JobSession
    var progress: JobProgress { session.progress }
    var isRunning: Bool { state == .running }
    var isQueued: Bool { state == .queued }
    var failureMessage: String? {
        if case .failed(let msg) = state { return msg }
        return nil
    }
}

/// 排队等待执行的按平台更新项
struct QueuedPlatformUpdate: Equatable, Identifiable {
    let gameID: String
    let gameName: String
    let platform: String
    var id: String { gameID.uppercased() + "|" + platform }
}

/// 详情区「更新」按钮状态：无待更新平台时隐藏；有待更新 / 更新中 / 失败时显示
enum UpdateButtonState: Equatable { case hidden, upToDate, update([String]) }

/// 按平台拆分的遊戲更新：支援 Mac / iPhone 各自觸發與自動排隊，背景任務進 TaskList。
extension S2ArmLauncherModel {
    static let updatePlatformOrder = ["mac", "ios"]

    static func platformDisplayName(_ platform: String) -> String {
        switch platform {
        case "mac": return "Mac"
        case "ios": return "iPhone"
        default: return platform
        }
    }

    static func platformUpdateTaskID(_ gameID: String, _ platform: String) -> String {
        LauncherTask.key(.updateGame, gameID, nil, gameID) + "|" + platform
    }

    static func platformUpdateTaskName(_ gameName: String, _ platform: String) -> String {
        "\(gameName) · \(platformDisplayName(platform))"
    }

    func refreshUpdateHints() {
        backgroundReads += 1
        Task {
            defer { backgroundReads -= 1 }
            // 读不到不弹框（附带的提示，不是玩家点的操作），但不吞：原因记日志，提示清空、界面照旧
            do {
                let hints = try await provider.updatePlatformHints() ?? [:]
                updatePlatformHints = hints
                updateHints = hints.mapValues(\.reasons)
            } catch {
                updatePlatformHints = [:]
                updateHints = [:]
                NSLog("S2Arm updateHints: %@", String(describing: error))
            }
        }
    }

    /// 这款对不上的原因（空 = 不用提示）
    func updateReasons(_ game: GameSummary) -> [String] { updateHints[game.id.uppercased()] ?? [] }

    /// 單一平台對不上的原因
    func platformUpdateReasons(_ game: GameSummary, platform: String) -> [String] {
        let id = game.id.uppercased()
        if let hint = updatePlatformHints[id], let reasons = hint.platformReasons[platform] {
            return reasons
        }
        return []
    }

    /// 單一平台目前的更新狀態
    func platformUpdateRun(_ game: GameSummary, platform: String) -> PlatformUpdateRun? {
        gamePlatformUpdates[game.id.uppercased()]?[platform]
    }

    /// 這款目前有待更新 / 更新中 / 排隊中 / 失敗的平台清單（依 Mac → iPhone 順序）
    func pendingPlatforms(_ game: GameSummary) -> [String] {
        let id = game.id.uppercased()
        let hint = updatePlatformHints[id]
        let runs = gamePlatformUpdates[id] ?? [:]
        return Self.updatePlatformOrder.filter { p in
            if runs[p] != nil || (p == "mac" && updatePrecompile(game) != nil) { return true }
            if let reasons = hint?.platformReasons[p], !reasons.isEmpty { return true }
            if hint?.platforms.contains(p) == true { return true }
            return false
        }
    }

    /// 這款是否有 Mac 更新正在執行（Mac 更新中不可啟動遊戲；僅 iPhone 更新中仍可遊玩）
    func isUpdatingMac(_ gameID: String) -> Bool {
        gamePlatformUpdates[gameID.uppercased()]?["mac"]?.isRunning == true
    }

    /// 這款目前正在執行的平台更新（若無為 nil）
    func activePlatformUpdate(_ game: GameSummary) -> (platform: String, run: PlatformUpdateRun)? {
        let id = game.id.uppercased()
        guard let runs = gamePlatformUpdates[id] else { return nil }
        for p in Self.updatePlatformOrder {
            if let run = runs[p], run.isRunning { return (p, run) }
        }
        return nil
    }

    /// Mac 更新完自動接著的預先編譯（更新會換掉管線清單，先前編好的不算數）：在跑或排著才有值
    func updatePrecompile(_ game: GameSummary) -> PrecompileButton? {
        guard updatePrecompiling.contains(game.id.uppercased()) else { return nil }
        let state = precompileButton(game)
        switch state { case .running, .queued: return state; default: return nil }
    }

    /// 這款的更新正在做（含接著的預先編譯）：按鈕轉圈
    func isUpdating(_ game: GameSummary) -> Bool {
        if case .running = updatePrecompile(game) { return true }
        return activePlatformUpdate(game) != nil
    }

    /// 這款的更新有排著的
    func updateQueued(_ game: GameSummary) -> Bool {
        updatePrecompile(game) == .queued || gamePlatformUpdates[game.id.uppercased()]?.values.contains(where: \.isQueued) == true
    }

    /// 點「更新遊戲」：還沒開始就全部排進去（Mac → 預先編譯 → iPhone）。已經在做或排著時不動；失敗的留著原因，由玩家按重試
    func startUpdates(_ game: GameSummary) {
        guard !isUpdating(game), !updateQueued(game) else { return }
        for p in pendingPlatforms(game) where platformUpdateRun(game, platform: p) == nil { updateGame(game, platform: p) }
    }

    /// Mac 更新完：接著預先編譯，排在 iPhone 更新前面。清單沒變、之前編好的還算數就不用再編
    private func precompileAfterUpdate(_ gameID: String) {
        syncPrecompile()
        guard let game = games.first(where: { $0.id.uppercased() == gameID }), !precompiled.contains(game.id) else { return }
        startPrecompile(game)
        updatePrecompiling.insert(gameID)
    }

    /// 這款是否有任一平台更新失敗
    func hasFailedPlatformUpdate(_ game: GameSummary) -> Bool {
        let id = game.id.uppercased()
        return gamePlatformUpdates[id]?.values.contains(where: { $0.failureMessage != nil }) == true
    }

    /// 详情区更新按钮：沒有待更新平台且不需整款重出時隱藏
    func updateButton(_ game: GameSummary) -> UpdateButtonState {
        let platforms = pendingPlatforms(game)
        let reasons = updateReasons(game)
        if platforms.isEmpty && !repackNoteNeeded(game) { return .hidden }
        return .update(reasons)
    }

    func gameUpdate(_ game: GameSummary) -> GameUpdateRun? { gameUpdates[game.id.uppercased()] }

    /// 打開任務頁並定位到該平台更新任務
    func openUpdateTask(for game: GameSummary, platform: String) {
        openTasks(Self.platformUpdateTaskID(game.id, platform))
    }

    /// 取消排隊中的平台更新
    func cancelQueuedPlatformUpdate(gameID: String, platform: String) {
        let id = gameID.uppercased()
        platformUpdateQueue.removeAll { $0.gameID.uppercased() == id && $0.platform == platform }
        if gamePlatformUpdates[id]?[platform]?.isQueued == true {
            gamePlatformUpdates[id]?[platform] = nil
            if gamePlatformUpdates[id]?.isEmpty == true { gamePlatformUpdates[id] = nil }
        }
    }

    /// 黄字旁「重新添加原件…」（#1961）：选这款的原件 → import 作业只认这一款（expectGameId）→ 记下新位置；选错了说清楚、不改记录。
    func relinkSource(_ game: GameSummary, source: URL) {
        let id = game.id.uppercased()
        guard var run = gameUpdates[id], !run.running, !run.relinking else { return }
        run.relinking = true; run.failure = nil
        gameUpdates[id] = run
        Task { [weak self] in
            guard let self else { return }
            var run = self.gameUpdates[id] ?? GameUpdateRun(running: false)
            do {
                try await self.provider.relinkSource(gameId: game.id, source: source)
                run.relinked = true; run.relinkSource = false
                self.refresh()
            } catch {
                run.failure = (error as? JobFailure)?.errorDescription ?? error.localizedDescription
            }
            run.relinking = false
            self.gameUpdates[id] = run
        }
    }

    /// 兼容入口：依序更新所有待更新平台
    func updateGame(_ game: GameSummary) {
        updateAllPlatforms(game)
    }

    /// 全部更新：將所有尚未在跑 / 未排隊的待更新平台依序排入（Mac → iPhone）
    func updateAllPlatforms(_ game: GameSummary) {
        for p in pendingPlatforms(game) {
            let cur = platformUpdateRun(game, platform: p)
            if cur?.isRunning == true || cur?.isQueued == true { continue }
            updateGame(game, platform: p)
        }
    }

    /// 目前是否有任一款遊戲正在執行平台更新（與打包 / 匯出共用單重型任務槽）
    var hasAnyRunningPlatformUpdate: Bool {
        gamePlatformUpdates.values.contains { byPlatform in
            byPlatform.values.contains(where: \.isRunning)
        }
    }

    /// 停止正在執行的平台更新
    func stopPlatformUpdate(gameID: String, platform: String) {
        let id = gameID.uppercased()
        guard var run = gamePlatformUpdates[id]?[platform], run.isRunning else { return }
        run.session.phase = .stopping
        gamePlatformUpdates[id]?[platform] = run
        let taskKey = Self.platformUpdateTaskID(gameID, platform)
        platformUpdateTasks[taskKey]?.cancel()
    }

    /// 觸發單一平台更新；與打包 / 匯出 / 其他遊戲更新共用單一重型任務槽，忙時一律自動排隊
    func updateGame(_ game: GameSummary, platform: String) {
        let id = game.id.uppercased()
        if let cur = gamePlatformUpdates[id]?[platform], cur.isRunning || cur.isQueued { return }

        let taskName = Self.platformUpdateTaskName(game.name, platform)
        let session = JobSession(kind: .updateGame, gameID: game.id, name: taskName)
        pausedTasks.removeAll { $0.id == Self.platformUpdateTaskID(game.id, platform) }   // 暫停過的接著做：不留一張同號的「已暫停」蓋住排隊的這一件

        // 正在玩這款：Mac 那份等遊戲關閉再更新（pumpNextPlatformUpdate 跳過它，先做 iPhone）
        let busyNow = mainBusy || sideBusy || batchRunning || hasAnyRunningPlatformUpdate || (platform == "mac" && playHolds(game.id))
        if busyNow {
            var byPlatform = gamePlatformUpdates[id] ?? [:]
            byPlatform[platform] = PlatformUpdateRun(state: .queued, session: session)
            gamePlatformUpdates[id] = byPlatform
            let item = QueuedPlatformUpdate(gameID: game.id, gameName: game.name, platform: platform)
            if !platformUpdateQueue.contains(item) { platformUpdateQueue.append(item) }
            savePersistedTasks()
            // 這款正在預先編譯：更新會換掉清單，編到完也要再編一次。先停（編好的留著），更新先做，做完自動接著編
            if platform == "mac", precompiling(game.id) { pauseTask(Self.precompileID(game.id)) }
            return
        }

        startPlatformUpdate(gameID: game.id, gameName: game.name, platform: platform)
    }

    private func startPlatformUpdate(gameID: String, gameName: String, platform: String) {
        let id = gameID.uppercased()
        let taskKey = Self.platformUpdateTaskID(gameID, platform)
        let taskName = Self.platformUpdateTaskName(gameName, platform)
        let session = JobSession(kind: .updateGame, gameID: gameID, name: taskName)
        var byPlatform = gamePlatformUpdates[id] ?? [:]
        byPlatform[platform] = PlatformUpdateRun(state: .running, session: session)
        gamePlatformUpdates[id] = byPlatform
        gameUpdates[id] = GameUpdateRun()
        savePersistedTasks()

        let sink = EventSink { [weak self] event in
            guard let self else { return }
            if var pRun = self.gamePlatformUpdates[id]?[platform], pRun.isRunning {
                if let tid = event.fields["taskId"] as? String, !tid.isEmpty { pRun.session.taskID = tid }
                pRun.session.progress.ingest(event)
                if let stage = event.stage, !stage.isEmpty { pRun.session.stage = stage }
                if !event.message.isEmpty {
                    pRun.session.message = event.message
                    pRun.session.log.append(event.message)
                    pRun.session.logTimes.append(Date())
                    pRun.session.logTotal += 1
                    if pRun.session.log.count > 200 {
                        pRun.session.log.removeFirst(pRun.session.log.count - 200)
                        pRun.session.logTimes.removeFirst(pRun.session.logTimes.count - 200)
                    }
                }
                self.gamePlatformUpdates[id]?[platform] = pRun
            }
            if var run = self.gameUpdates[id], run.running {
                run.progress.ingest(event)
                self.gameUpdates[id] = run
            }
        }

        let workTask = Task { [weak self] in
            guard let self else { return }
            defer { self.platformUpdateTasks[taskKey] = nil }
            var run = self.gameUpdates[id] ?? GameUpdateRun()
            var finishedSession = self.gamePlatformUpdates[id]?[platform]?.session ?? session
            do {
                let r = try await self.provider.updateGame(gameId: gameID, platform: platform, events: sink)
                run.incomplete = r.incomplete
                run.relinkSource = r.relinkSource
                run.repack = r.repack
                run.why = r.why
                run.actionLine = r.actionLine

                // 更新該款的平台待更新清單
                if r.platforms.isEmpty && r.reasons.isEmpty {
                    self.updatePlatformHints[id] = nil
                    self.updateHints[id] = nil
                } else {
                    self.updatePlatformHints[id] = GameUpdateHint(
                        reasons: r.reasons,
                        platforms: r.platforms,
                        platformReasons: r.platformReasons
                    )
                    self.updateHints[id] = r.reasons
                }

                finishedSession = self.gamePlatformUpdates[id]?[platform]?.session ?? finishedSession
                finishedSession.phase = .finished(.completed)
                finishedSession.ended = Date()
                finishedSession.progress.finish(succeeded: true)
                self.recordTask(finishedSession, idOverride: taskKey)

                // 更新完成後立刻從選單移除該平台
                self.gamePlatformUpdates[id]?[platform] = nil
                if self.gamePlatformUpdates[id]?.isEmpty == true { self.gamePlatformUpdates[id] = nil }
                if platform == "mac" { self.precompileAfterUpdate(id) }
            } catch is CancellationError {
                finishedSession = self.gamePlatformUpdates[id]?[platform]?.session ?? finishedSession
                finishedSession.phase = .finished(.cancelled)
                finishedSession.ended = Date()
                finishedSession.progress.finish()
                if self.pausingTaskIDs.remove(taskKey) == nil {
                    self.recordTask(finishedSession, idOverride: taskKey)
                }

                // 使用者主動暫停／停止：清出進行中狀態（暫停者已保留於 pausedTasks）
                self.gamePlatformUpdates[id]?[platform] = nil
                if self.gamePlatformUpdates[id]?.isEmpty == true { self.gamePlatformUpdates[id] = nil }
            } catch let failure as JobFailure where failure.state == .cancelled {
                finishedSession = self.gamePlatformUpdates[id]?[platform]?.session ?? finishedSession
                finishedSession.phase = .finished(.cancelled)
                finishedSession.ended = Date()
                finishedSession.progress.finish()
                if self.pausingTaskIDs.remove(taskKey) == nil {
                    self.recordTask(finishedSession, idOverride: taskKey)
                }

                self.gamePlatformUpdates[id]?[platform] = nil
                if self.gamePlatformUpdates[id]?.isEmpty == true { self.gamePlatformUpdates[id] = nil }
            } catch {
                finishedSession = self.gamePlatformUpdates[id]?[platform]?.session ?? finishedSession
                if Task.isCancelled || finishedSession.phase == .stopping {
                    finishedSession.phase = .finished(.cancelled)
                    finishedSession.ended = Date()
                    finishedSession.progress.finish()
                    if self.pausingTaskIDs.remove(taskKey) == nil {
                        self.recordTask(finishedSession, idOverride: taskKey)
                    }
                    self.gamePlatformUpdates[id]?[platform] = nil
                    if self.gamePlatformUpdates[id]?.isEmpty == true { self.gamePlatformUpdates[id] = nil }
                } else {
                    let msg = (error as? JobFailure)?.errorDescription ?? error.localizedDescription
                    run.failure = msg
                    finishedSession.phase = .finished(.failed)
                    finishedSession.ended = Date()
                    finishedSession.message = msg
                    finishedSession.progress.finish()
                    self.recordTask(finishedSession, idOverride: taskKey)

                    // 失敗時保留在選單並轉為重試狀態
                    var byPlatform = self.gamePlatformUpdates[id] ?? [:]
                    byPlatform[platform] = PlatformUpdateRun(state: .failed(msg), session: finishedSession)
                    self.gamePlatformUpdates[id] = byPlatform
                }
            }
            run.running = false
            run.progress.finish()
            self.gameUpdates[id] = run

            self.savePersistedTasks()
            self.pumpQueue()
            self.refreshUpdateHints()
        }
        platformUpdateTasks[taskKey] = workTask
    }

    /// 從全域排隊佇列取出下一件可執行的平台更新（若正在玩該款且要更新 Mac 則先略過）
    @discardableResult
    func pumpNextPlatformUpdate() -> Bool {
        guard !mainBusy, !sideBusy, !batchRunning, !hasAnyRunningPlatformUpdate else { return false }
        guard let idx = platformUpdateQueue.firstIndex(where: { !($0.platform == "mac" && playHolds($0.gameID)) }) else { return false }
        let next = platformUpdateQueue.remove(at: idx)
        startPlatformUpdate(gameID: next.gameID, gameName: next.gameName, platform: next.platform)
        return true
    }

    /// 按钮下的建议重新出包 +「重新出包」按钮
    func repackNoteNeeded(_ game: GameSummary) -> Bool {
        let run = gameUpdate(game)
        if run?.relinkSource == true { return false }
        return updateReasons(game).contains("hostAbi") || run?.repack == true || run?.relinked == true
    }

    /// 详情区那颗按钮给「重新出包」还是「更新」
    func rebuildInsteadOfUpdate(_ game: GameSummary) -> Bool {
        guard repackNoteNeeded(game) else { return false }
        let run = gameUpdate(game)
        return run?.repack == true || run?.relinked == true || game.buildable
    }

    /// 按钮下的黄字（作业层 update_incomplete 原句，更新中不列）
    func updateIncompleteLines(_ game: GameSummary) -> [String] {
        guard let run = gameUpdate(game), !run.running else { return [] }
        let note = repackNoteNeeded(game)
        return run.incomplete.filter { !note || $0 != run.actionLine }
    }

    /// 建议句按真实原因出（共享文案键，六种语言）
    func repackNoteKey(_ game: GameSummary) -> String {
        switch gameUpdate(game)?.why ?? (updateReasons(game).contains("hostAbi") ? "hostAbi" : nil) {
        case "hostAbi": return "update.repackNote.hostAbi"
        case "shaderSource": return "update.repackNote.shaderSource"
        default: return "update.repackNote"
        }
    }

    /// 把这款排进从原件整款重出（#1961，只由玩家点「重新出包」触发）
    func repackWholeGame(_ game: GameSummary) {
        Task {
            if let reason = await createBatch([BatchItem(id: game.id, name: game.name, platforms: ["iphone"])]) { failAction(reason, game: game.id) }
        }
    }

    /// 原因 → 共享文案键
    static func updateReasonKey(_ reason: String) -> String? { BackendText.updateReasonKeys[reason] }
}

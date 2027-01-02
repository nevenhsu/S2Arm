// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 任务清单：把各作业槽、各条队列和这次打开以来做完的合成一份，任务页和顶栏入口都从这里读。
//   正在跑的和排着的现算（槽和队列各自的规则不动），做完的在 finish() 那一刻记进 taskHistory。
import Foundation
import S2ArmAppleAdapter

/// 任务做在哪台装置上；没有装置的（出包、删除、导入……）归「出包」那一页
struct TaskDevice: Hashable {
    let id: String
    let name: String
    /// iPhone / iPad / Android / Apple TV；读不到为空
    var kind = ""
    var tv: Bool { kind == "Apple TV" }
    var android: Bool { kind == "Android" }
    /// 会自己上锁、装的时候要保持解锁的：安卓和 Apple TV 还没验证过，不写
    var locks: Bool { !tv && !android }
    /// 清单里各段的先后
    var order: Int { tv ? 3 : android ? 2 : kind == "iPad" ? 1 : 0 }
}

/// 作业停下来等玩家：等解锁、等重新连线。`until` 之前等到就从这一步接着做，过了才失败
struct JobWait: Equatable {
    enum Reason: String { case unlock, reconnect }
    let reason: Reason
    let until: Date
    init(reason: Reason, until: Date) { self.reason = reason; self.until = until }
    /// 作业事件的 waiting；空的 = 等到了
    init?(_ w: [String: Any], now: Date = Date()) {
        guard let reason = (w["reason"] as? String).flatMap(Reason.init) else { return nil }
        self.init(reason: reason, until: now.addingTimeInterval((w["seconds"] as? NSNumber)?.doubleValue ?? 0))
    }
}

/// 更新所选里的一款（一单作业推几款，清单上一款一列）
struct PushItem: Equatable, Identifiable {
    enum State: Equatable { case queued, running, done, failed, cancelled }
    let id: String
    let name: String
    var state: State = .queued
    var code: String?
    var message = ""
    var suggestion = ""
}

extension JobSession {
    /// 做在装置上的作业另外报的几件事：在等什么、是不是正在装进手机、有没有开始写资料、更新所选推到哪款
    mutating func ingestDevice(_ e: EngineEvent, now: Date = Date()) {
        if let w = e.fields["waiting"] as? [String: Any] {
            wait = JobWait(w, now: now)
        }
        if let on = e.fields["installing"] as? Bool { installing = on }
        if let on = e.fields["wrote"] as? Bool { wrote = on }
        if let v = e.fields["phoneVersion"] as? String { phoneVersion = v }
        guard !pushes.isEmpty else { return }
        if let current = (e.fields["current"] as? String)?.uppercased(), let i = pushes.firstIndex(where: { $0.id.uppercased() == current }), pushes[i].state != .running {
            pushes[i].state = .running; wrote = false
        }
        if let r = e.fields["pushed"] as? [String: Any], let id = (r["gameId"] as? String)?.uppercased(), let i = pushes.firstIndex(where: { $0.id.uppercased() == id }) {
            pushes[i].state = r["skipped"] as? Bool == true ? .cancelled : r["ok"] as? Bool == true ? .done : .failed
            pushes[i].code = r["code"] as? String; pushes[i].message = r["message"] as? String ?? ""; pushes[i].suggestion = r["suggestion"] as? String ?? ""
        }
    }
    /// 整单结束：没报过结果的各款跟着整单走，没轮到的算取消
    mutating func endPushes(_ state: JobOutcome.State, code: String?, message: String, suggestion: String) {
        for i in pushes.indices where [.queued, .running].contains(pushes[i].state) {
            if state == .completed { pushes[i].state = .done }
            else if state == .cancelled { pushes[i].state = .cancelled }
            else if pushes.contains(where: { $0.state == .failed }), pushes[i].state == .queued { pushes[i].state = .cancelled }
            else { pushes[i].state = .failed; pushes[i].code = code; pushes[i].message = message; pushes[i].suggestion = suggestion }
        }
    }
}

/// 手机槽排着的一单
struct QueuedPhone: Identifiable {
    let id = UUID()
    /// 它要用的那款（更新手机上的 S2Arm 为 nil）
    let gameID: String?
    let kind: JobSession.Kind
    var name = ""
    var device: TaskDevice?
    /// 更新所选：排着的各款
    var pushes: [PushItem] = []
    /// 没开始就取消：把等它的那一方收尾
    var dropped: () -> Void = {}
    let run: () -> Void
}

/// 持久化保存的已結束任務紀錄（完成 / 失敗 / 已取消，每類各自保留最近 50 筆）
struct SavedHistoryTask: Codable, Equatable, Identifiable {
    let id: String
    let kindRaw: String
    let gameID: String?
    let name: String
    let deviceID: String?
    let deviceName: String?
    let deviceKind: String?
    let stateRaw: String   // completed / failed / cancelled
    let note: String
    let exportPlatforms: [String]
    let rebuild: Bool
    let ended: Date
    let failureMessage: String

    var kind: JobSession.Kind { JobSession.Kind(rawValue: kindRaw) ?? .updateGame }
    var device: TaskDevice? {
        guard let deviceID, !deviceID.isEmpty else { return nil }
        return TaskDevice(id: deviceID, name: deviceName ?? "", kind: deviceKind ?? "")
    }
    var platforms: [ExportPlatform] { exportPlatforms.compactMap(ExportPlatform.init(rawValue:)) }
    var state: LauncherTask.State {
        switch stateRaw {
        case "completed": return .completed
        case "failed": return .failed
        default: return .cancelled
        }
    }
    func toTask() -> LauncherTask {
        var session: JobSession? = nil
        if state == .failed, !failureMessage.isEmpty {
            var s = JobSession(kind: kind, gameID: gameID, name: name)
            s.phase = .finished(.failed)
            s.message = failureMessage
            s.ended = ended
            s.device = device
            session = s
        }
        return LauncherTask(
            id: id, kind: kind, gameID: gameID, name: name, device: device,
            state: state, place: .history, session: session, note: note,
            platforms: platforms, rebuild: rebuild, ended: ended
        )
    }
}

/// 持久化保存的任務快照（手動暫停或 S2Arm 關閉時保留，重開後可接續或取消）
struct SavedTask: Codable, Equatable, Identifiable {
    let id: String
    let kindRaw: String
    let gameID: String?
    let name: String
    let platform: String?
    let exportPlatforms: [String]
    let rebuild: Bool
    let deviceID: String?
    let deviceName: String?
    let deviceKind: String?
    var fraction: Double?
    var elapsed: TimeInterval
    var stage: String
    let addedAt: Date
    var pausedAt: Date
    /// 预先编译：编到第几项、一共几项；为什么停（文案键，玩家自己按的不写）
    var done: Int?
    var total: Int?
    var note: String?

    var kind: JobSession.Kind { JobSession.Kind(rawValue: kindRaw) ?? .updateGame }
    var device: TaskDevice? {
        guard let deviceID, !deviceID.isEmpty else { return nil }
        return TaskDevice(id: deviceID, name: deviceName ?? "", kind: deviceKind ?? "")
    }
    var platforms: [ExportPlatform] { exportPlatforms.compactMap(ExportPlatform.init(rawValue:)) }
}

struct LauncherTask: Identifiable, Equatable {
    enum State: Equatable {
        case running, stopping, waiting(JobWait), paused, queued, completed, failed, cancelled
        /// 还没结束
        var live: Bool { ![.completed, .failed, .cancelled].contains(self) }
        /// 停着等人解锁或接回设备
        var waits: Bool { if case .waiting = self { return true }; return false }
        /// 进行中、已暂停、排队中、已结束
        var rank: Int {
            switch self {
            case .running, .stopping, .waiting: return 0
            case .paused: return 1
            case .queued: return 2
            case .completed, .failed, .cancelled: return 3
            }
        }
    }
    /// 真的在走：排队、已暂停、等人解锁或接线都不算
    var moving: Bool { state == .running || state == .stopping }
    enum Page: String { case pack, device }
    /// 清单上的分区，由上到下
    enum Section: String, CaseIterable { case running, paused, queued, failed, done, cancelled }
    var section: Section {
        switch state {
        case .paused: return .paused
        case .queued: return .queued
        case .completed: return .done
        case .failed: return .failed
        case .cancelled: return .cancelled
        case .running, .stopping, .waiting: return .running
        }
    }
    /// 分区排好的样子：预设按时间 ASC（由早到晚），同一刻加进来的照原来的先后
    static func sections(_ tasks: [LauncherTask]) -> [(section: Section, tasks: [LauncherTask])] {
        Section.allCases.compactMap { section in
            let mine = tasks.enumerated().filter { $0.element.section == section }
                .sorted { ($0.element.time, $0.offset) < ($1.element.time, $1.offset) }.map(\.element)
            return mine.isEmpty ? nil : (section, mine)
        }
    }
    /// 在哪里：暂停、继续、取消时找它
    enum Place: Equatable { case slot(S2ArmLauncherModel.Slot), export, batch, phone(UUID), afterPack, tv, flow, delete, update(String, String), paused(String), precompile, playCompile, history }

    var id: String
    let kind: JobSession.Kind
    let gameID: String?
    let name: String
    let device: TaskDevice?
    var state: State
    let place: Place
    var session: JobSession?
    var push: PushItem?
    /// 已暂停任务的持久化快照
    var paused: SavedTask?
    /// 排着的在等什么、取消是因为什么：界面文案的键
    var note = ""
    /// 出包：要出的平台（还没开始的也列得出来）
    var platforms: [ExportPlatform] = []
    /// 出包：这几个平台都是重做
    var rebuild = false
    /// 按项数走的（删除游戏）：做完几项、一共几项，和删除窗口同一份
    struct Items: Equatable { let done: Int, count: Int }
    var items: Items?
    var ended = Date.distantPast
    /// 排着的：什么时候加进来的
    var added = Date.distantPast
    /// 清单上写的时间：排着的是加入，暂停的是加入时刻，在做的是开始，结束的是结束
    var time: Date { state == .queued || state == .paused ? added : state.live ? session?.started ?? added : ended }

    var page: Page { device == nil ? .pack : .device }
    /// 所有进行中任务皆可暂停；暂停中可继续或取消；排队中可取消；正在装进手机或删除中不可中断
    enum Action { case pause, resume, cancel, none }
    var action: Action {
        switch state {
        case .queued: return .cancel
        case .paused: return .resume
        case .stopping, .completed, .failed, .cancelled: return .none
        case .running, .waiting:
            guard let session, kind != .delete else { return .none }
            if session.installing { return .none }
            return .pause
        }
    }
    /// 这一款的进度；还算不出为 nil
    var fraction: Double? {
        if let paused { return paused.fraction }
        if let items { return state.live ? Double(items.done) / Double(max(1, items.count)) : nil }
        guard let session else { return nil }
        if let push { return push.state == .running ? session.progress.unit == "B" ? session.progress.fraction : nil : nil }
        if let run = session.export, !run.platforms.isEmpty, state.live {   // 几个平台连着出：出完一个算一份
            let done = Double(run.outcomes.count), now = session.progress.overall ?? session.progress.fraction ?? 0
            return min(1, (done + (run.outcomes[run.current] == nil ? now : 0)) / Double(run.platforms.count))
        }
        return session.progress.overall ?? session.progress.fraction
    }

    static func key(_ kind: JobSession.Kind, _ gameID: String?, _ device: TaskDevice?, _ name: String) -> String {
        [kind.rawValue, gameID?.uppercased() ?? name, device?.id ?? ""].joined(separator: "|")
    }
}

extension S2ArmLauncherModel {
    /// 不进清单的：一局有自己的页面；放密钥、诊断一下就好，结果留在原来的弹窗
    static let unlistedKinds: Set<JobSession.Kind> = [.play, .keys, .diagnostics]

    /// 装置号 → 清单上的那台
    func taskDevice(_ id: String?) -> TaskDevice? {
        if let p = phoneOverview?.phones.first(where: { $0.device == id }) ?? exportPhones?.first(where: { $0.device == id }) {
            return TaskDevice(id: p.device, name: p.name, kind: p.kind ?? "")
        }
        guard let d = connectedDevices.first(where: { $0["udid"] as? String == id || $0["id"] as? String == id }) else { return id.map { TaskDevice(id: $0, name: "") } }
        return TaskDevice(id: id ?? "", name: d["name"] as? String ?? "", kind: Self.padLike(d["productType"] as? String) ? "iPad" : "iPhone")
    }
    func androidTaskDevice(_ serial: String) -> TaskDevice {
        TaskDevice(id: serial, name: androidPhones.first { $0["serial"] as? String == serial }.map(Self.androidPhoneName) ?? serial, kind: "Android")
    }
    func pushItems(_ ids: [String]) -> [PushItem] { ids.map { id in PushItem(id: id, name: games.first { $0.id.uppercased() == id.uppercased() }?.name ?? id) } }

    // ---- 清单 ----

    /// 一个会话 → 清单上的一列（更新所选一款一列）
    private func rows(_ s: JobSession, _ place: LauncherTask.Place) -> [LauncherTask] {
        guard !Self.unlistedKinds.contains(s.kind) else { return [] }
        var state: LauncherTask.State
        switch s.phase {
        case .running: state = s.wait.map { .waiting($0) } ?? .running
        case .stopping: state = .stopping
        case .finished(let end): state = end == .completed ? .completed : end == .cancelled ? .cancelled : .failed
        }
        if state == .completed, s.export?.failed.isEmpty == false { state = .failed }   // 有一个平台没出成，整件就算没成
        func row(_ gameID: String?, _ name: String, _ state: LauncherTask.State, _ push: PushItem? = nil) -> LauncherTask {
            LauncherTask(id: LauncherTask.key(s.kind, gameID, s.device, name), kind: s.kind, gameID: gameID, name: name, device: s.device, state: state, place: place,
                         session: s, push: push, platforms: s.export?.platforms ?? [], rebuild: s.export?.rebuild ?? false,
                         items: s.kind == .delete && state.live ? deleteRuns[gameID ?? ""].map { .init(done: min($0.index, $0.count), count: $0.count) } : nil, ended: s.ended ?? .distantPast)
        }
        guard !s.pushes.isEmpty else { return [row(s.gameID, s.name, state)] }
        return s.pushes.map { p in
            let own: LauncherTask.State
            switch p.state {
            case .running: own = state
            case .queued: own = .queued
            case .done: own = .completed
            case .failed: own = .failed
            case .cancelled: own = .cancelled
            }
            return row(p.id, p.name, own, p)
        }
    }

    /// 正在跑的（各槽）
    private var runningTasks: [LauncherTask] {
        var out: [LauncherTask] = []
        if mainBusy, let session { out += rows(session, .slot(.main)) }
        for side in sideJobs { if case .finished = side.session.phase { continue }; out += rows(side.session, .slot(.side(side.id))) }
        if phoneBusy, let phoneSession { out += rows(phoneSession, .slot(.phone)) }
        if let playCompile { out += rows(playCompile, .playCompile) }
        for (gid, byPlatform) in gamePlatformUpdates.sorted(by: { $0.key < $1.key }) {
            for platform in S2ArmLauncherModel.updatePlatformOrder {
                guard let run = byPlatform[platform], run.isRunning else { continue }
                let rowState: LauncherTask.State = run.session.phase == .stopping ? .stopping : .running
                out.append(LauncherTask(
                    id: Self.platformUpdateTaskID(gid, platform),
                    kind: .updateGame,
                    gameID: gid,
                    name: run.session.name,
                    device: nil,
                    state: rowState,
                    place: .update(gid, platform),
                    session: run.session,
                    ended: run.session.ended ?? .distantPast
                ))
            }
        }
        return out
    }

    /// 排着的（各条队列）
    private var queuedTasks: [LauncherTask] {
        func row(_ kind: JobSession.Kind, _ gameID: String?, _ name: String, _ device: TaskDevice?, _ place: LauncherTask.Place, note: String = "", platforms: [ExportPlatform] = [], rebuild: Bool = false) -> LauncherTask {
            LauncherTask(id: LauncherTask.key(kind, gameID, device, name), kind: kind, gameID: gameID, name: name, device: device, state: .queued, place: place, note: note, platforms: platforms, rebuild: rebuild)
        }
        let name = { (id: String) in self.games.first { $0.id.uppercased() == id.uppercased() }?.name ?? id }
        var out = exportQueue.map { row(.export, $0.game.id, $0.game.name, $0.device, .export, platforms: $0.platforms) }
        out += precompileQueue.map { row(.precompile, $0.id, $0.name, nil, .precompile) }
        if batchState != nil {
            let current = batchRunning ? session?.gameID : nil
            for item in batchItems {
                guard let id = item["gameId"] as? String, id != current else { continue }
                let results = item["results"] as? [String: [String: Any]] ?? [:]
                // 没出完 = 还排着的；批次停下来时取消的（「继续」接回）、暂停着失败的（「重试」接回）也算（b239c2c9b3 / dd218810f9，同 batchUnfinished）：
                //   只剩取消或失败的批次照样在任务里有一件，玩家看得到「上次还有没出完的」、有地方点继续 / 重试
                let wait = batchRunning || batchWaiting ? ["pending"] : ["pending", "cancelled"] + (batchPaused != nil ? ["failed"] : [])
                let left = (item["platforms"] as? [String] ?? []).filter { wait.contains(results[$0]?["state"] as? String ?? "") }
                if !left.isEmpty { out.append(row(.export, id, item["name"] as? String ?? id, batchSendDevice(item), .batch, note: batchRunning || batchWaiting ? "" : "task.batch.paused", platforms: left.compactMap(Self.exportPlatform), rebuild: Self.batchRepacks(item, left))) }
            }
        }
        for q in phoneQueue {
            if q.pushes.isEmpty { out.append(row(q.kind, q.gameID, q.name, q.device, .phone(q.id))) }
            else { out += q.pushes.map { row(q.kind, $0.id, $0.name, q.device, .phone(q.id)) } }
        }
        // 出完接着装的：要装到哪几台在计划里；没有计划的是「更新并重新出」那批，装到同一台
        for (id, plan) in exportAfterPack.sorted(by: { $0.key < $1.key }) {
            let waits = installAfterQueue.contains(id) ? "" : "task.after.pack"
            out += plan.devices.map { row(.install, id, name(id), TaskDevice(id: $0.key, name: $0.name, kind: $0.kind ?? ""), .afterPack, note: waits) }
        }
        out += installAfterQueue.filter { exportAfterPack[$0] == nil }.map { row(.install, $0, name($0), taskDevice(installAfterDevice), .afterPack) }
        out += batchInstallAfter.sorted().map { row(.install, $0, name($0), taskDevice(installAfterDevice), .afterPack, note: "task.after.pack") }
        out += tvAfterPack.map { row(.installTV, $0.id, $0.name, $0.device, .tv, note: $0.ready ? "" : "task.after.pack") }
        for flow in exportFlows.values.sorted(by: { $0.started < $1.started }) {
            out += flow.rows.filter { $0.state == .queued && !$0.isFolder }
                .map { row(.install, flow.gameID, name(flow.gameID), TaskDevice(id: $0.device, name: $0.name, kind: $0.kind ?? ""), .flow) }
        }
        out += queuedDeletes.values.sorted { $0.name < $1.name }.map { row(.delete, $0.id, $0.name, nil, .delete, note: "task.delete.after") }
        for item in platformUpdateQueue {
            out.append(LauncherTask(
                id: Self.platformUpdateTaskID(item.gameID, item.platform),
                kind: .updateGame,
                gameID: item.gameID,
                name: Self.platformUpdateTaskName(item.gameName, item.platform),
                device: nil,
                state: .queued,
                place: .update(item.gameID, item.platform),
                note: "task.queued"
            ))
        }
        var seen = Set<String>()
        return out.filter { seen.insert($0.id).inserted }
    }

    /// 排着的各件是什么时候加进来的：队列有七八条，不各记各的，第一次在清单上看到就是加入的时刻
    private func stampQueued(_ tasks: [LauncherTask]) -> [LauncherTask] {
        let waiting = Set(tasks.filter { $0.state == .queued }.map(\.id)), now = Date()
        taskQueuedAt = taskQueuedAt.filter { waiting.contains($0.key) }
        for id in waiting where taskQueuedAt[id] == nil { taskQueuedAt[id] = now }
        return tasks.map { t in var t = t; if t.state == .queued { t.added = taskQueuedAt[t.id] ?? now }; return t }
    }

    /// 全部任务：进行中、已暂停、排队中、已结束
    var tasks: [LauncherTask] {
        var running = runningTasks
        let live = Set(running.filter(\.state.live).map(\.id))
        let paused = pausedTasks.filter { !live.contains($0.id) }.map { s in
            LauncherTask(
                id: s.id,
                kind: s.kind,
                gameID: s.gameID,
                name: s.name,
                device: s.device,
                state: .paused,
                place: .paused(s.id),
                paused: s,
                platforms: s.platforms,
                rebuild: s.rebuild,
                added: s.addedAt
            )
        }
        let pausedIDs = Set(paused.map(\.id))
        let queued = queuedTasks.filter { !live.contains($0.id) && !pausedIDs.contains($0.id) }
        let waiting = Set(queued.map(\.id)).union(pausedIDs)
        running.removeAll { !$0.state.live && waiting.contains($0.id) }
        let shown = waiting.union(running.map(\.id))
        let pushed = running.filter { $0.state == .queued || !$0.state.live }
        return stampQueued(running.filter { $0.state.rank == 0 } + paused + (pushed + queued).filter { $0.state == .queued }
            + (pushed.filter { $0.state != .queued } + taskHistory.reversed().filter { !shown.contains($0.id) }))
    }
    var liveTaskCount: Int { tasks.filter(\.state.live).count }

    /// 会话结束：记进清单。上一次没成的同一件换成这一次；上一次成了的留着、另编一个号。
    ///   顶栏入口（bfb5dabb1e）：有没成的、还没看过亮红点；没成的那件重做成了（清单里再没有没成的）红点收起；
    ///   这一轮都做完了（没有在做、没有排着的）闪 ✓ 两秒，一轮里还有排着的不闪
    func recordTask(_ s: JobSession, idOverride: String? = nil) {
        let fresh = rows(s, .history).map { r -> LauncherTask in
            guard let idOverride else { return r }
            var copy = r; copy.id = idOverride; return copy
        }
        for row in fresh { settle(row.id); taskHistory.append(row) }
        trimTaskHistory()
        savePersistedHistory()
        if fresh.contains(where: { $0.state == .failed }), !tasksOpen { taskAlert = true }
        if !taskHistory.contains(where: { $0.state == .failed }) { taskAlert = false }
        if !fresh.isEmpty, fresh.allSatisfy({ $0.state == .completed }), liveTaskCount == 0 {
            taskDone = true
            Task { [weak self] in try? await Task.sleep(for: .seconds(2)); self?.taskDone = false }
        }
    }
    /// 顶栏入口：亮着红点时直接打开最近那件没成的（原因、重试），否则同 openTasks()
    func openTasksFromTopBar() {
        openTasks(taskAlert ? taskHistory.last(where: { $0.state == .failed })?.id : nil)
    }
    /// 没开始就不做了的那一列
    private func recordCancelled(_ task: LauncherTask, note: String = "") {
        settle(task.id)
        var row = LauncherTask(id: task.id, kind: task.kind, gameID: task.gameID, name: task.name, device: task.device, state: .cancelled, place: .history, session: nil, note: note, platforms: task.platforms, rebuild: task.rebuild)
        row.ended = Date()
        taskHistory.append(row)
        trimTaskHistory()
        savePersistedHistory()
    }
    private func settle(_ id: String) {
        guard let i = taskHistory.firstIndex(where: { $0.id == id }) else { return }
        if taskHistory[i].state == .completed { taskHistory[i].id = id + "#" + UUID().uuidString } else { taskHistory.remove(at: i) }
    }

    // ---- 任务页 ----

    /// 打开任务页。给了号就停在那一件，没给停在第一件进行中的
    func openTasks(_ id: String? = nil) {
        let all = tasks
        exportFor = nil; showEnvironment = false
        let pick = all.first { $0.id == id } ?? all.first { $0.state.rank == 0 } ?? all.first
        taskSelection = pick?.id; taskPage = pick?.page ?? .pack
        tasksOpen = true; taskAlert = false; playHidden = true
    }
    /// 更新所选里还没轮到的一款不推了：写给在跑的作业，它轮到这款时跳过
    private func skipPush(_ id: String) {
        guard let task = phoneSession?.taskID else { return }
        do { try provider.skipPush(id, taskId: task) } catch { reportFailure("task.skip", error); return }
        if let i = phoneSession?.pushes.firstIndex(where: { $0.id == id }) { phoneSession?.pushes[i].state = .cancelled }
    }
    /// 从某一件事的「查看进度」进来：先找还在做的，再找最近做完的
    func openTasks(kind: JobSession.Kind, gameID: String? = nil) {
        let hits = tasks.filter { $0.kind == kind && (gameID == nil || $0.gameID?.uppercased() == gameID?.uppercased()) }
        openTasks((hits.first { $0.state.rank == 0 } ?? hits.first { $0.state == .failed } ?? hits.first)?.id)
    }
    /// 回到打开之前的那一页（游戏库、总控台、批量出包）；做完的作业不再占着槽
    func closeTasks() {
        tasksOpen = false; taskConfirm = nil
        if let s = session, isFinished(s) { session = nil }
        if let s = phoneSession, isFinished(s), dropConfirm == nil { phoneSession = nil; pumpPhone() }
    }

    /// 选中的那一件；它被清掉了就换下一件
    func selectedTask(_ all: [LauncherTask]) -> LauncherTask? { all.first { $0.id == taskSelection } ?? all.first { $0.page == taskPage } ?? all.first }

    /// 换到「出包」或「装置」：右边跟着换成那一边的，先看进行中的
    func showTaskPage(_ page: LauncherTask.Page) {
        guard page != taskPage else { return }
        let mine = tasks.filter { $0.page == page }
        taskPage = page; taskSelection = (mine.first { $0.state.rank == 0 } ?? mine.first)?.id
    }

    /// 这一列没了以后轮到哪一列：照画面上的先后，下一列，没有就上一列
    func taskAfter(_ id: String) -> String? {
        let all = tasks
        guard let page = all.first(where: { $0.id == id })?.page else { return nil }
        let shown = LauncherTask.sections(all.filter { $0.page == page }).flatMap(\.tasks).map(\.id)
        guard let i = shown.firstIndex(of: id) else { return nil }
        return shown.dropFirst(i + 1).first ?? (i > 0 ? shown[i - 1] : nil)
    }

    func clearTask(_ id: String) {
        if taskSelection == id { taskSelection = taskAfter(id) }
        taskHistory.removeAll { $0.id == id }
        savePersistedHistory()
    }
    func clearFinishedTasks() {
        taskHistory = []
        if !tasks.contains(where: { $0.id == taskSelection }) { taskSelection = tasks.first?.id }
        savePersistedHistory()
    }

    /// 确认过了：停下，或不做了。确认期间它自己做完的什么也不做
    func endTask(_ id: String) {
        guard let task = tasks.first(where: { $0.id == id }), task.action != .none else { return }
        switch task.place {
        case .slot(.main):
            if let gid = task.gameID { dropFollowing(gid) }
            if batchRunning, task.kind == .export { batchDrop = task.gameID }
            stop()
        case .slot(.phone):
            if task.state == .queued, let push = task.push { skipPush(push.id) } else { stopPhone() }
        case .slot(.side(let side)): stopSide(side)
        case .slot(.game), .history: return
        case .playCompile: holdPlayCompile()
        case .precompile:
            precompileQueue.removeAll { $0.id == task.gameID }
            recordCancelled(task)
            savePersistedTasks()
        case .export:
            if let gid = task.gameID { cancelQueuedExport(gid); dropFollowing(gid) }
            recordCancelled(task)
        case .batch:
            guard let gid = task.gameID else { return }
            dropFollowing(gid); dropBatchGame(gid)
            recordCancelled(task)
        case .tv:
            tvAfterPack.removeAll { $0.id == task.gameID && $0.device.id == task.device?.id }
            recordCancelled(task)
        case .phone(let queued):
            if let i = phoneQueue.firstIndex(where: { $0.id == queued }) {
                if phoneQueue[i].pushes.count > 1, let gid = task.gameID { phoneQueue[i].pushes.removeAll { $0.id == gid } }
                else { phoneQueue.remove(at: i).dropped() }
            }
            recordCancelled(task)
        case .afterPack:
            if let gid = task.gameID { dropAfterPack(gid, device: task.device?.id) }
            recordCancelled(task)
        case .flow:
            if let gid = task.gameID, let i = exportFlows[gid]?.rows.firstIndex(where: { $0.device == task.device?.id }) { exportFlows[gid]?.rows[i].state = .cancelled }
            recordCancelled(task)
        case .delete:
            if let gid = task.gameID { cancelQueuedDelete(gid) }
            recordCancelled(task)
        case .update(let gid, let platform):
            if task.state == .queued {
                cancelQueuedPlatformUpdate(gameID: gid, platform: platform)
                recordCancelled(task)
                savePersistedTasks()
            } else {
                stopPlatformUpdate(gameID: gid, platform: platform)
            }
        case .paused(let pid):
            pausedTasks.removeAll { $0.id == pid }
            if taskSelection == id { taskSelection = taskAfter(id) }
            savePersistedTasks()
            pumpQueue()
        }
    }

    /// 确认框里的「清除」：框关上、那一列没了之后，手柄停在接着的那一列，不跳回页面默认那颗
    func confirmRemoveTask(_ id: String) {
        let next = taskAfter(id)
        taskConfirm = nil
        removeTask(id)
        if let next { gamepad.place("task." + next) }
    }
    /// 清除任務（已暫停 / 排隊 / 失敗 / 取消 / 完成）：從清單移除，不留殘影
    func removeTask(_ id: String) {
        guard let task = tasks.first(where: { $0.id == id }) else { return }
        switch task.place {
        case .history:
            clearTask(id)
        case .paused(let pid):
            if taskSelection == id { taskSelection = taskAfter(id) }
            pausedTasks.removeAll { $0.id == pid }
            savePersistedTasks()
            pumpQueue()
        case .export:
            if taskSelection == id { taskSelection = taskAfter(id) }
            if let gid = task.gameID { cancelQueuedExport(gid); dropFollowing(gid) }
            savePersistedTasks()
        case .batch:
            if taskSelection == id { taskSelection = taskAfter(id) }
            if let gid = task.gameID { dropFollowing(gid); dropBatchGame(gid) }
            savePersistedTasks()
        case .tv:
            if taskSelection == id { taskSelection = taskAfter(id) }
            tvAfterPack.removeAll { $0.id == task.gameID && $0.device.id == task.device?.id }
            savePersistedTasks()
        case .phone(let queued):
            if taskSelection == id { taskSelection = taskAfter(id) }
            if let i = phoneQueue.firstIndex(where: { $0.id == queued }) {
                if phoneQueue[i].pushes.count > 1, let gid = task.gameID { phoneQueue[i].pushes.removeAll { $0.id == gid } }
                else { phoneQueue.remove(at: i).dropped() }
            }
            savePersistedTasks()
        case .afterPack:
            if taskSelection == id { taskSelection = taskAfter(id) }
            if let gid = task.gameID { dropAfterPack(gid, device: task.device?.id) }
            savePersistedTasks()
        case .flow:
            if taskSelection == id { taskSelection = taskAfter(id) }
            if let gid = task.gameID, let i = exportFlows[gid]?.rows.firstIndex(where: { $0.device == task.device?.id }) { exportFlows[gid]?.rows[i].state = .cancelled }
            savePersistedTasks()
        case .delete:
            if taskSelection == id { taskSelection = taskAfter(id) }
            if let gid = task.gameID { cancelQueuedDelete(gid) }
            savePersistedTasks()
        case .update(let gid, let platform):
            if task.state == .queued {
                if taskSelection == id { taskSelection = taskAfter(id) }
                cancelQueuedPlatformUpdate(gameID: gid, platform: platform)
                savePersistedTasks()
            } else {
                stopPlatformUpdate(gameID: gid, platform: platform)
            }
        case .precompile:
            if taskSelection == id { taskSelection = taskAfter(id) }
            precompileQueue.removeAll { $0.id == task.gameID }
            savePersistedTasks()
        case .slot, .playCompile:
            endTask(id)
        }
    }

    // ---- 任務持久化 / 暫停 / 繼續 ----

    private static let persistedTasksKey = "S2APersistedTasksV1"
    private static let persistedHistoryKey = "S2APersistedTaskHistoryV1"
    private static let maxHistoryPerState = 50

    /// 已結束紀錄按類型（完成 / 失敗 / 已取消）各自保留最近 50 筆
    private func trimTaskHistory() {
        var counts: [String: Int] = [:]
        var kept: [LauncherTask] = []
        for t in taskHistory.reversed() {
            let key: String
            switch t.state {
            case .completed: key = "completed"
            case .failed: key = "failed"
            default: key = "cancelled"
            }
            let c = counts[key, default: 0]
            if c < Self.maxHistoryPerState {
                counts[key] = c + 1
                kept.append(t)
            }
        }
        taskHistory = kept.reversed()
    }

    func savePersistedHistory() {
        trimTaskHistory()
        if taskHistory.isEmpty {
            updateDefaults.removeObject(forKey: Self.persistedHistoryKey)
            return
        }
        let rows: [SavedHistoryTask] = taskHistory.map { t in
            let stateRaw: String
            switch t.state {
            case .completed: stateRaw = "completed"
            case .failed: stateRaw = "failed"
            default: stateRaw = "cancelled"
            }
            return SavedHistoryTask(
                id: t.id, kindRaw: t.kind.rawValue, gameID: t.gameID, name: t.name,
                deviceID: t.device?.id, deviceName: t.device?.name, deviceKind: t.device?.kind,
                stateRaw: stateRaw, note: t.note, exportPlatforms: t.platforms.map(\.rawValue),
                rebuild: t.rebuild, ended: t.ended, failureMessage: t.session?.message ?? ""
            )
        }
        if let data = try? JSONEncoder().encode(rows) {
            updateDefaults.set(data, forKey: Self.persistedHistoryKey)
        }
    }

    /// 將目前執行中、已暫停、排隊中的任務快照寫入偏好設定（重開 S2Arm 後自動恢復至已暫停分區）
    func savePersistedTasks() {
        var items: [SavedTask] = pausedTasks
        var seen = Set(items.map(\.id))
        let now = Date()
        for t in runningTasks where t.state.live && t.kind != .delete {
            guard seen.insert(t.id).inserted else { continue }
            items.append(snapshot(t, now: now))
        }
        for t in queuedTasks where t.kind != .delete {
            guard seen.insert(t.id).inserted else { continue }
            items.append(snapshot(t, now: now))
        }
        if items.isEmpty {
            updateDefaults.removeObject(forKey: Self.persistedTasksKey)
        } else if let data = try? JSONEncoder().encode(items) {
            updateDefaults.set(data, forKey: Self.persistedTasksKey)
        }
    }

    func loadPersistedTasks() {
        if let data = updateDefaults.data(forKey: Self.persistedTasksKey),
           let saved = try? JSONDecoder().decode([SavedTask].self, from: data) {
            pausedTasks = saved
        }
        if let data = updateDefaults.data(forKey: Self.persistedHistoryKey),
           let saved = try? JSONDecoder().decode([SavedHistoryTask].self, from: data) {
            taskHistory = saved.map { $0.toTask() }
            trimTaskHistory()
        }
    }

    func snapshot(_ t: LauncherTask, now: Date) -> SavedTask {
        let platform: String? = t.kind == .updateGame
            ? (t.id.hasSuffix("|mac") ? "mac" : t.id.hasSuffix("|ios") ? "ios" : nil)
            : nil
        let elapsed = t.session.map { max(0, now.timeIntervalSince($0.started)) } ?? (t.paused?.elapsed ?? 0)
        var stageText = t.session?.stage ?? t.paused?.stage ?? ""
        if let p = t.session?.progress, !p.countText.isEmpty, !p.readingFiles {   // 文件数接在「着色器库」后面会被当成着色器数
            let suffix = p.countText + (p.unit == "MB" ? " MB" : "")
            stageText = stageText.isEmpty ? suffix : "\(stageText) · \(suffix)"
        }
        return SavedTask(
            id: t.id,
            kindRaw: t.kind.rawValue,
            gameID: t.gameID,
            name: t.name,
            platform: platform,
            exportPlatforms: t.platforms.map(\.rawValue),
            rebuild: t.rebuild,
            deviceID: t.device?.id,
            deviceName: t.device?.name,
            deviceKind: t.device?.kind,
            fraction: t.fraction,
            elapsed: elapsed,
            stage: stageText,
            addedAt: t.time == .distantPast ? now : t.time,
            pausedAt: now,
            done: t.kind == .precompile ? t.session?.progress.done.map { Int($0) } ?? t.paused?.done : nil,
            total: t.kind == .precompile ? t.session?.progress.total.map { Int($0) } ?? t.paused?.total : nil
        )
    }

    /// 暫停進行中的任務：保留快照到 pausedTasks 並中斷底層作業（不記為取消，不丟失快取）
    func pauseTask(_ id: String) {
        guard let task = tasks.first(where: { $0.id == id }), task.action == .pause else { return }
        let snap = snapshot(task, now: Date())
        pausedTasks.removeAll { $0.id == snap.id }
        pausedTasks.append(snap)
        if task.place == .playCompile { holdPlayCompile(); savePersistedTasks(); return }
        pausingTaskIDs.insert(snap.id)
        savePersistedTasks()
        switch task.place {
        case .slot(.main):
            if batchRunning, task.kind == .export { batchDrop = task.gameID }
            stop()
        case .slot(.phone):
            stopPhone()
        case .slot(.side(let side)):
            stopSide(side)
        case .update(let gid, let platform):
            stopPlatformUpdate(gameID: gid, platform: platform)
        default:
            pausingTaskIDs.remove(snap.id)
        }
    }

    /// 繼續已暫停的任務：移出 pausedTasks 並依任務種類重新啟動（沿用已編好的磁碟快取）
    func resumePausedTask(_ id: String) {
        guard let idx = pausedTasks.firstIndex(where: { $0.id == id }) else { return }
        if pausedTasks[idx].kind == .precompile {
            if let game = games.first(where: { $0.id == pausedTasks[idx].gameID }) { startPrecompile(game) }
            return
        }
        let saved = pausedTasks.remove(at: idx)
        savePersistedTasks()
        let game = games.first { $0.id.uppercased() == saved.gameID?.uppercased() }
        switch saved.kind {
        case .updateGame:
            guard let game else { return }
            if let platform = saved.platform {
                updateGame(game, platform: platform)
            } else {
                updateAllPlatforms(game)
            }
        case .export:
            guard let game else { return }
            let plats = saved.platforms.isEmpty ? [ExportPlatform.mac] : saved.platforms
            export(game, platforms: plats)
        case .install:
            guard let game else { return }
            install(game, device: saved.deviceID)
        case .pushSelected:
            if let gid = saved.gameID { updateSelected(ids: [gid], device: saved.deviceID) }
        case .installUpdate:
            if lastUpdateArgs != nil { retryPhoneUpdate() }
        case .installRestore:
            restorePhone(device: saved.deviceID)
        case .installRemove:
            if let game { removeFromPhone(game, device: saved.deviceID) }
        case .installTV:
            if let game { runAppleTV(game, install: true, export: false, folder: nil, device: saved.deviceID) }
        case .clearCache:
            if let game { clearCache(game) }
        default:
            break
        }
    }

    /// 这款不出了 / 没出成：后面接着装的一起取消，清单上写明原因
    ///   `after`：出完了看哪几个平台没出成，只取消等它们的；包已经好、排着要装的照样装
    func dropFollowing(_ gameID: String, after run: ExportRun? = nil) {
        let lost = { (p: ExportPlatform) in run.map { $0.platforms.contains(p) && $0.outcomes[p]?.state != .completed } ?? true }
        let phone = lost(.ios) && !installAfterQueue.contains(gameID), tv = lost(.tvos)
        for task in queuedTasks where task.gameID == gameID && task.note == "task.after.pack" && (task.kind == .installTV ? tv : phone) { recordCancelled(task, note: "task.cancelled.noPackage") }
        if phone { exportAfterPack[gameID] = nil; batchInstallAfter.remove(gameID) }
        if tv { tvAfterPack.removeAll { $0.id == gameID && !$0.ready } }
    }
    private func dropAfterPack(_ gameID: String, device: String?) {
        guard let plan = exportAfterPack[gameID] else { installAfterQueue.removeAll { $0 == gameID }; batchInstallAfter.remove(gameID); return }
        let left = plan.devices.filter { $0.key != device }
        if left.isEmpty { exportAfterPack[gameID] = nil; installAfterQueue.removeAll { $0 == gameID } }
        else { exportAfterPack[gameID] = ExportPlan(sign: plan.sign, devices: left, layout: plan.layout, alsoFolder: plan.alsoFolder, folder: plan.folder) }
    }
    /// 这款有没有进行中或排着的（删除前问一句用；排着的删除不算）
    ///   停住的批次不会自己往下出，不算
    func gameTasks(_ gameID: String) -> [LauncherTask] { tasks.filter { $0.state.live && $0.kind != .delete && $0.note != "task.batch.paused" && $0.gameID?.uppercased() == gameID.uppercased() } }
    /// 开始删了：停住的批次里这款不再出，暂停着的也不留
    func dropLeftovers(_ gameID: String) {
        for task in gameTasks(gameID) where task.state == .paused { removeTask(task.id) }
        for task in queuedTasks where task.note == "task.batch.paused" && task.gameID?.uppercased() == gameID.uppercased() {
            dropBatchGame(task.gameID ?? gameID); recordCancelled(task, note: "task.cancelled.deleted")
        }
    }

    // ---- 从任务里接着做 ----

    /// 没成的那一件原样再来；没法原样再来的（搬家、换游戏库……）为 nil
    func taskRetry(_ t: LauncherTask) -> (() -> Void)? {
        let game = games.first { $0.id.uppercased() == t.gameID?.uppercased() }
        if let id = t.gameID, deleting(id) { return nil }
        switch t.kind {
        case .export:
            guard let game, let run = t.session?.export else { return nil }
            if run.failed == [.android], let o = run.outcomes[.android], o.code == AndroidResult.pushFailedCode {   // 包已经出好：沿用那份再传到同一台
                return { [weak self] in self?.export(game, platforms: [.android], androidSerial: o.installSerial, androidKeep: true) }
            }
            return { [weak self] in self?.export(game, platforms: run.failed.isEmpty ? run.platforms : run.failed) }
        case .install:
            if let id = t.gameID, let row = exportFlows[id]?.rows.first(where: { $0.device == t.device?.id && $0.state == .failed }) {
                return { [weak self] in self?.retryExportRow(id, device: row.device) }
            }
            return installRetries[t.id]
        case .pushSelected: return t.gameID.map { id in { [weak self] in self?.updateSelected(ids: [id], device: t.device?.id) } }
        case .installUpdate: return lastUpdateArgs == nil ? nil : { [weak self] in self?.retryPhoneUpdate() }
        case .installRestore: return { [weak self] in self?.restorePhone(device: t.device?.id) }
        case .installRemove: return game.map { g in { [weak self] in self?.removeFromPhone(g, device: t.device?.id) } }
        case .phoneIdentity: return { [weak self] in self?.phoneIdentity(device: t.device?.id, bundleId: t.session?.app, account: t.session?.account, force: true) }
        case .installTV, .exportTV:
            guard let game else { return nil }
            guard let run = appleTVRun, run.gameID == game.id else {   // 批量装的几款里，不是最后那一款
                return t.kind == .installTV ? { [weak self] in self?.runAppleTV(game, install: true, export: false, folder: nil, device: t.device?.id) } : nil
            }
            return { [weak self] in self?.runAppleTV(game, install: run.install, export: run.export, folder: run.folder, device: run.device) }
        case .delete:
            if let id = t.gameID, deleteRuns[id]?.failed.isEmpty == false { return { [weak self] in self?.openDelete(id) } }   // 有没移成的：回那个窗口看原因、重试
            return game.map { g in { [weak self] in self?.deleteGame(g, options: self?.deleteRuns[g.id]?.options ?? .init()) } }
        case .clearCache: return game.map { g in { [weak self] in self?.clearCache(g) } }
        case .precompile: return game.map { g in { [weak self] in self?.startPrecompile(g) } }
        case .updateGame:
            guard let game else { return nil }
            let platform: String? = t.id.hasSuffix("|mac") ? "mac" : t.id.hasSuffix("|ios") ? "ios" : nil
            return { [weak self] in
                if let platform { self?.updateGame(game, platform: platform) }
                else { self?.updateAllPlatforms(game) }
            }
        default: return nil
        }
    }

    /// 打开批量出包 / 安装。一批正在出时也能打开，加的排在后面
    func openBatchSetup() { closeTasks(); openBatch() }
}

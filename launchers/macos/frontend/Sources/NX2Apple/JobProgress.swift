// S2Arm（不是上游文件）：作业页的进度（准备运行 / 打 iPhone 包 / 装机 / 导入……）。数据全来自作业事件（pack/jobs/core.py emit）：
// stageIndex / stageCount（第几步）、done / total / unit（本阶段计数：B = 字节，项 = 逐项计数）、elapsed（作业时钟，适配层 EngineEvent.t）。
// 剩余时间按本计数器的实测速率算（从它第一次读数到最新一次的平均速度），不编常数；没有总量的阶段只显示第几步。
// 显示沿用 NXCore BuildProgress（上游原样文件）：Stage.clock 给「本阶段已用 · 还剩」并在两次事件之间倒数，progressDetail 给计数。
import Foundation
import NXCore
import S2ArmAppleAdapter

struct JobProgress: Equatable {
    private(set) var stage = ""
    private(set) var index: Int?
    private(set) var count: Int?
    private(set) var done: Double?
    private(set) var total: Double?
    private(set) var unit = ""
    /// 正在读游戏文件找着色器（计数是文件数，不是着色器数）：画面照实写，不挂着「更新着色器库」
    private(set) var readingFiles = false
    /// 本阶段可能弹钥匙串授权（作业事件 keychainPrompt，pack/jobs/core.py begin(keychain=)）：只在这时挂「请在钥匙串弹框里允许」的提示
    private(set) var keychainPrompt = false
    /// 整单进度（作业层每条事件的 overall，0–1，只增不减、成功才到 1；pack/jobs/overall.py）。作业页大百分比与分段条只显示它，不再按当前计数器自己拼
    ///   （11-11 维护者：「百分比反复到 91% 又跳回 40%」）。没有的作业（导入等）为 nil，照旧
    private(set) var overall: Double?
    /// 本阶段在这里开始的时刻（阶段时钟从它走）。
    private(set) var stageStarted: Date?
    /// 按实测速率算的剩余秒数，截至 etaAt。
    private(set) var eta: Double?
    private(set) var etaAt: Date?
    /// 本计数器实测速率（每秒完成量，单位同 unit：B/s 或项/s）。给「12.3 MB/s」用。
    private(set) var rate: Double?
    /// 本计数器第一次读数：作业时钟与已完成量（速率的起点）。
    private var origin: (t: Double, done: Double)?
    /// 本计数器最近 60 秒的滑动窗口样本：避免前段命中缓存的极快速度拉偏后段实际编译的剩余时间
    private struct Sample: Equatable { let t: Double, done: Double }
    private var recentSamples: [Sample] = []
    /// 上次前进时刻（作业事件 advancedAt，pack/jobs/core.py emit：换了一步或计数变了才更新，心跳不算）。给「上次前进 N 秒前」：
    ///   玩家据此分得清「后台还在走、只是慢」和「卡住了」（#1770 / #1773）
    private(set) var advancedAt: Date?
    /// 出包 / 准备的里程碑（plan 事件 + 每条事件的当前 milestone）：步骤清单、每步实际用时、按本机历史的预计还需（适配层 MilestoneEstimate）。
    private(set) var track = MilestoneTrack()

    static func == (a: JobProgress, b: JobProgress) -> Bool {
        a.stage == b.stage && a.readingFiles == b.readingFiles && a.overall == b.overall && a.keychainPrompt == b.keychainPrompt && a.index == b.index && a.count == b.count && a.done == b.done && a.total == b.total && a.unit == b.unit
            && a.stageStarted == b.stageStarted && a.eta == b.eta && a.etaAt == b.etaAt && a.rate == b.rate
            && a.origin?.t == b.origin?.t && a.origin?.done == b.origin?.done && a.track == b.track && a.advancedAt == b.advancedAt
    }

    /// 速率至少要量这么久（作业时钟秒）才报剩余时间：头一两次读数的速度不稳。
    static let minimumSpan = 2.0
    /// 滑动窗口长度（秒）：兼顾响应速度变化与平滑度
    static let windowSpan = 60.0

    mutating func ingest(_ e: EngineEvent, now: Date = Date()) {
        track.ingest(e, now: now.timeIntervalSince1970)
        if e.ev == "plan" { return }   // 计划不是阶段：不清本阶段计数
        let number = { (key: String) in (e.fields[key] as? NSNumber)?.doubleValue }
        let name = e.stage ?? stage
        let newIndex = number("stageIndex").map { Int($0) }
        if e.ev == "stage" || name != stage || (newIndex != nil && newIndex != index) {
            stage = name; stageStarted = now
            readingFiles = false; done = nil; total = nil; unit = ""; origin = nil; recentSamples = []; eta = nil; etaAt = nil; rate = nil; keychainPrompt = false
        }
        if let newIndex { index = newIndex }
        if let a = number("advancedAt") { advancedAt = Date(timeIntervalSince1970: a) }
        if let k = e.fields["keychainPrompt"] as? Bool { keychainPrompt = k }
        if let c = number("stageCount") { count = Int(c) }
        if let o = number("overall") { overall = max(overall ?? 0, min(1, o)) }
        guard let d = number("done"), let t = number("total"), t > 0 else { return }
        readingFiles = Self.readsFiles(e.message)
        let clockT = e.t > 0 ? e.t : now.timeIntervalSince1970
        let newUnit = e.fields["unit"] as? String ?? ""
        // 换了一个计数器（总量 / 单位变了或从头数起）：速率与窗口从这一次读数重算
        if t != total || newUnit != unit || d < (done ?? 0) || origin == nil {
            origin = (clockT, d); recentSamples = [Sample(t: clockT, done: d)]
            eta = nil; etaAt = nil; rate = nil
        } else if recentSamples.last.map({ clockT - $0.t >= 0.5 || d > $0.done }) ?? true {
            recentSamples.append(Sample(t: clockT, done: d))
            let cutoff = clockT - Self.windowSpan
            while recentSamples.count > 2, recentSamples[1].t < cutoff {
                recentSamples.removeFirst()
            }
        }
        done = min(d, t); total = t; unit = newUnit
        if let origin, clockT - origin.t >= Self.minimumSpan, d > origin.done {
            let cumSpeed = (d - origin.done) / (clockT - origin.t)
            let speed: Double
            if let first = recentSamples.first, clockT - first.t >= 6.0, d > first.done {
                let winSpeed = (d - first.done) / (clockT - first.t)
                speed = winSpeed * 0.7 + cumSpeed * 0.3
            } else {
                speed = cumSpeed
            }
            if speed > 0 {
                rate = speed
                eta = max(0, t - d) / speed; etaAt = now
            }
        }
    }

    /// 计数器的名字写在进度事件的 message 里（pack/jobs/core.py emit_stage_counter）；读游戏文件的是这几个
    private static func readsFiles(_ message: String) -> Bool {
        message.hasPrefix("先核对一遍游戏文件") || message.hasPrefix("再读一遍游戏文件") || message.hasPrefix("抽取") || message.contains("大文件扫描")
    }

    /// 距上次前进的秒数（没有 advancedAt 的旧事件为 nil，不显示）
    func sinceAdvance(at now: Date) -> Double? { advancedAt.map { max(0, now.timeIntervalSince($0)) } }

    /// 作业结束：最后一步的用时到此为止。
    /// 作业结束。succeeded：成功收尾时整单记满（作业层成功结果那条事件带 overall = 1，但它到的时候作业页多半已按出口标成结束、
    ///   ingest 不再收，整单就停在上一条的 0.99；控制口 /state 的 overall 据此验收会判错）。失败 / 取消停在原处（同 pack/jobs/overall.py）
    mutating func finish(at now: Date = Date(), succeeded: Bool = false) {
        track.finish(at: now.timeIntervalSince1970)
        if succeeded, overall != nil { overall = 1 }
    }

    /// 本阶段计数占比（没有总量为 nil）。
    /// 整个作业做到几成（0~1）：作业层给的整体进度，没有就按第几步算
    var whole: Double { overall ?? index.flatMap { i in count.map { Double(max(0, i - 1)) / Double(max(1, $0)) } } ?? 0 }
    var fraction: Double? { guard let done, let total, total > 0 else { return nil }; return min(1, done / total) }

    /// 「1.2 GB / 3.4 GB」「1,203 / 19,592」：字节按文件大小写，逐项计数只写数（单位「项」是作业层的中文，不上屏）。
    var countText: String {
        guard let done else { return "" }
        var e: [String: Any] = ["done": done]
        if let total { e["total"] = total }
        if unit == "B" { e["unit"] = "B" }
        return BuildProgress.progressDetail(e)
    }

    /// 「12.3 MB/s」：本计数器的实测速度（字节按文件大小写，其余写数字 + 单位）。量不够两秒时为空，不编数。
    var rateText: String {
        guard let rate, rate > 0 else { return "" }
        if unit == "B" { return ByteCountFormatter.string(fromByteCount: Int64(rate), countStyle: .file) + "/s" }
        return String(format: "%.1f", rate) + (unit.isEmpty ? "/s" : " \(unit)/s")
    }

    /// 本步还需（实测速率，在两次事件之间倒数）：剩余时间只有这一套（剃刀 M20），作业页「还剩」与出包页「本步还需 / 预计还需」都从这里取
    func stepLeft(at now: Date) -> Double? {
        guard let eta, let etaAt else { return nil }
        return max(0, eta - now.timeIntervalSince(etaAt))
    }

    /// 出包页的时间推算：本步用上面的实测值，整单 = 本步 + 后面各步本机历史（没有实测时本步也按历史兜底）
    func estimate(at now: Date) -> MilestoneEstimate {
        track.estimate(fraction: fraction, measuredStep: stepLeft(at: now), now: now.timeIntervalSince1970)
    }

    /// 「已用 · 还剩」，left 是界面语言的「还剩 %@」。
    func clock(at now: Date, left: String) -> String {
        Stage(id: index ?? 0, name: stage, started: stageStarted, eta: eta, etaAt: etaAt).clock(at: now, left: left)
    }
}

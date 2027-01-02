// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 「更新游戏」按钮：点一下就全部排进去，顺序 Mac 更新 → 预先编译 → iPhone 更新。期望手写
//
import XCTest
import S2ArmAppleAdapter
@testable import NX2AppleUI

@MainActor final class UpdateGameFlowTests: XCTestCase {
    private var fixture: SettingsFixture!
    private var model: S2ArmLauncherModel { fixture.model }
    private var game: GameSummary!

    override func setUp() async throws {
        fixture = try SettingsFixture()
        hints(["mac", "ios"])
        fixture.runner.overrides["precompile"] = ["stayAt": 0.18]
        model.refresh(); model.refreshUpdateHints()
        try await waitForUI { !self.model.games.isEmpty && !self.model.updatePlatformHints.isEmpty }
        game = try XCTUnwrap(model.games.first)
    }
    override func tearDown() async throws { fixture.remove() }

    private func hints(_ platforms: [String]) {
        let reasons = Dictionary(uniqueKeysWithValues: platforms.map { ($0, ["shader"]) })
        fixture.runner.overrides["updateHints"] = ["games": platforms.isEmpty ? [] : [["gameId": "fixture", "reasons": ["shader"], "platforms": platforms, "platformReasons": reasons]]]
    }
    /// 更新作业做完后还剩哪几个平台
    private func updateLeaves(_ platforms: [String]) {
        let reasons = Dictionary(uniqueKeysWithValues: platforms.map { ($0, ["shader"]) })
        fixture.runner.overrides["updateGame"] = ["reasons": platforms.isEmpty ? [] : ["shader"], "platforms": platforms, "platformReasons": reasons]
        hints(platforms)
    }
    private func state(_ platform: String) -> PlatformUpdateRun.State? { model.platformUpdateRun(game, platform: platform)?.state }
    private func updates() -> [String] { fixture.runner.requests.filter { $0["operation"] as? String == "updateGame" }.compactMap { $0["platform"] as? String } }

    func testOnePressStartsMacAndQueuesPhoneAndASecondPressAddsNothing() async throws {
        fixture.runner.overrides["updateGame"] = ["stayAt": 0.01]
        model.startUpdates(game)
        XCTAssertEqual(state("mac"), .running)
        XCTAssertEqual(state("ios"), .queued)
        model.startUpdates(game)
        XCTAssertEqual(model.platformUpdateQueue.map(\.platform), ["ios"])
        try await waitForUI { self.updates() == ["mac"] }
    }

    func testMacUpdateIsFollowedByPrecompileAndThenPhone() async throws {
        updateLeaves(["ios"])
        model.startUpdates(game)
        try await waitForUI { self.model.updatePrecompile(self.game) == .running(0.18) }
        XCTAssertEqual(model.pendingPlatforms(game), ["mac", "ios"], "预先编译中，Mac 那一列还在")
        XCTAssertTrue(model.isUpdating(game))
        XCTAssertEqual(state("ios"), .queued, "iPhone 等预先编译")
        XCTAssertFalse(model.tasksOpen, "自动接着编不跳任务页")
        XCTAssertEqual(updates(), ["mac"])
        fixture.runner.overrides["updateGame"] = ["stayAt": 0.42]
        model.stop()
        try await waitForUI { self.state("ios") == .running }
        XCTAssertEqual(model.pendingPlatforms(game), ["ios"], "Mac 那一列拿掉")
        try await waitForUI { self.updates() == ["mac", "ios"] }
    }

    func testFailedMacKeepsItsReasonAndPhoneGoesOn() async throws {
        fixture.runner.overrides["updateGame"] = ["failCode": "disk_full", "message": "空间不够"]
        model.updateGame(game, platform: "mac")
        try await waitForUI { self.model.platformUpdateRun(self.game, platform: "mac")?.failureMessage != nil }
        fixture.runner.overrides["updateGame"] = ["stayAt": 0.42]
        model.startUpdates(game)
        XCTAssertEqual(state("ios"), .running)
        XCTAssertNotNil(model.platformUpdateRun(game, platform: "mac")?.failureMessage, "没成的不自动重来")
    }

    func testWhilePlayingMacWaitsForTheGameToClose() async throws {
        fixture.runner.overrides["updateGame"] = ["stayAt": 0.3]
        model.playSession = JobSession(kind: .play, gameID: game.id, name: game.name)
        model.startUpdates(game)
        XCTAssertEqual(state("mac"), .queued)
        XCTAssertEqual(state("ios"), .running)
        model.stopPlatformUpdate(gameID: game.id, platform: "ios")
        try await waitForUI { self.state("ios") == nil }
        XCTAssertEqual(state("mac"), .queued, "还在玩")
        model.finish(.completed, message: "", slot: .game)
        model.playSession = nil
        try await waitForUI { self.state("mac") == .running }
    }

    func testBehindAnotherJobBothQueueInOrderAndOpenTheirOwnTask() async throws {
        model.session = JobSession(kind: .export, gameID: "fixture-9", name: "Other")
        model.startUpdates(game)
        XCTAssertEqual(model.platformUpdateQueue.map(\.platform), ["mac", "ios"])
        XCTAssertTrue(model.updateQueued(game)); XCTAssertFalse(model.isUpdating(game))
        for platform in ["mac", "ios"] {
            model.openUpdateTask(for: game, platform: platform)
            let id = S2ArmLauncherModel.platformUpdateTaskID(game.id, platform)
            XCTAssertTrue(model.tasksOpen)
            XCTAssertEqual(model.taskSelection, id, "停在排着的那一件")
            XCTAssertEqual(model.selectedTask(model.tasks)?.id, id)
        }
    }

    func testPausedUpdateQueuedAgainShowsAsQueued() async throws {
        fixture.runner.overrides["updateGame"] = ["stayAt": 0.1]
        model.updateGame(game, platform: "ios")
        let id = S2ArmLauncherModel.platformUpdateTaskID(game.id, "ios")
        model.pauseTask(id)
        try await waitForUI { self.state("ios") == nil }
        XCTAssertEqual(model.tasks.first { $0.id == id }?.state, .paused)
        model.startUpdates(game)
        model.openUpdateTask(for: game, platform: "ios")
        XCTAssertEqual(model.selectedTask(model.tasks)?.id, id)
        XCTAssertEqual(model.selectedTask(model.tasks)?.state, .queued)
    }

    /// 读游戏文件时计数是文件数；真的在编时才是着色器
    func testReadingGameFilesIsToldApartFromCompiling() {
        var p = JobProgress()
        func send(_ message: String) {
            p.ingest(EngineEvent(ev: "progress", t: 0, code: nil, severity: .info, fields: ["message": message, "stage": "更新这款的 Mac 着色器库", "done": 1, "total": 2]))
        }
        for m in ["先核对一遍游戏文件 72078/186584", "再读一遍游戏文件，抽出着色器 1/2", "抽取·S2Arm 1/2", "直连库·大文件扫描 1/2"] { send(m); XCTAssertTrue(p.readingFiles, m) }
        for m in ["编译着色器库 1/2", "直连库·翻译与收尾 27/41984"] { send(m); XCTAssertFalse(p.readingFiles, m) }
    }
}

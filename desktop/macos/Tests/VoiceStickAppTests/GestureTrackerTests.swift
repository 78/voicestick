import Foundation
import XCTest
@testable import VoiceStickApp

final class GestureTrackerTests: XCTestCase {
    func testSlowDriftAndVerticalPitchNeverTriggerHorizontalShake() {
        let tracker = GestureTracker()
        var t = 100.0
        tracker.arm(now: t)
        var devMs: UInt32 = 1000

        // Slow horizontal drift (~25 deg/s)
        for _ in 0..<40 {
            t += 0.02
            devMs &+= 20
            let u = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 25.0, gz: 0, deviceMs: devMs, now: t)
            XCTAssertEqual(u?.phase, .armed)
        }

        // Vigorous vertical up-down nod/lift (gx reversal + vertical ay change only) must NOT open horizontal menu
        for i in 0..<16 {
            t += 0.02
            devMs &+= 20
            let gx = (i % 8 < 4) ? 260.0 : -260.0
            let ay = (i % 8 < 4) ? 1.85 : 0.25
            let u = tracker.pushSample(ax: 0, ay: ay, az: 0, gx: gx, gy: 0, gz: 0, deviceMs: devMs, now: t)
            XCTAssertEqual(u?.phase, .armed, "Pure vertical nod/lift must never trigger horizontal shake")
        }
    }

    func testHorizontalGyroShakeOpensAtCenterAndSweepsCleanly() {
        let tracker = GestureTracker()
        var t = 200.0
        tracker.arm(now: t)
        var devMs: UInt32 = 2000

        // Steady start for 80ms
        for _ in 0..<4 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 0, gz: 0, deviceMs: devMs, now: t)
        }

        // Small 1-2 cm nudge (gentle accel + mild gyro) must NOT open the menu
        for i in 0..<8 {
            t += 0.02
            devMs &+= 20
            let gy = i < 4 ? 175.0 : -130.0
            let ax = i < 4 ? 0.65 : -0.65
            let u = tracker.pushSample(ax: ax, ay: 1, az: 0, gx: 0, gy: gy, gz: 0, deviceMs: devMs, now: t)
            XCTAssertEqual(u?.phase, .armed, "Small 1-2 cm hand nudge must not trigger horizontal shake")
        }

        // Wait past shake window before deliberate shake
        for _ in 0..<25 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 0, gz: 0, deviceMs: devMs, now: t)
        }

        // Crisp left-right horizontal gyro shake opens centered at Cancel
        var entered = false
        for i in 0..<8 {
            t += 0.02
            devMs &+= 20
            let gy = i < 4 ? 310.0 : -220.0
            let u = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: gy, gz: 0, deviceMs: devMs, now: t)
            if u?.enteredRadial == true {
                entered = true
                XCTAssertNil(u?.selectedIndex, "Must open centered on Cancel")
                XCTAssertEqual(u?.pointerNormalized, .zero)
                XCTAssertEqual(u?.triggerReason, "horiz_gyro")
            }
        }
        XCTAssertTrue(entered)
        XCTAssertEqual(tracker.phase, .radial)
        XCTAssertNil(tracker.selectedIndex)

        // Wait past 280ms recoil absorption window
        for _ in 0..<15 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 0, gz: 0, deviceMs: devMs, now: t)
        }

        // Sweep right ~24° (gy = -120 -> -wx > 0) selects +1 (switchApp)
        for _ in 0..<10 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: -120.0, gz: 0, deviceMs: devMs, now: t)
        }
        XCTAssertEqual(tracker.selectedAction, .switchApp)

        // Sweep back left ~48° -> passes Cancel into -1 (restoreLastInput)
        for _ in 0..<20 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 120.0, gz: 0, deviceMs: devMs, now: t)
        }
        XCTAssertEqual(tracker.selectedAction, .restoreLastInput)
    }

    func testHorizontalAccelShakeOpensAtCenter() {
        let tracker = GestureTracker()
        var t = 300.0
        tracker.arm(now: t)
        var devMs: UInt32 = 3000

        for _ in 0..<4 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 0, gz: 0, deviceMs: devMs, now: t)
        }

        var entered = false
        let shakeAx: [Double] = [0.0, 1.15, 1.15, 0.1, -1.10, 0.0]
        for ax in shakeAx {
            t += 0.02
            devMs &+= 20
            let u = tracker.pushSample(ax: ax, ay: 1.0, az: 0, gx: 0, gy: 0, gz: 0, deviceMs: devMs, now: t)
            if u?.enteredRadial == true {
                entered = true
                XCTAssertNil(u?.selectedIndex)
                XCTAssertEqual(u?.triggerReason, "horiz_accel")
            }
        }
        XCTAssertTrue(entered)
        XCTAssertEqual(tracker.phase, .radial)
    }

    func testSpeechLockPreventsShakeTrigger() {
        let tracker = GestureTracker()
        var t = 400.0
        tracker.arm(now: t)
        var devMs: UInt32 = 4000

        for _ in 0..<4 {
            t += 0.02
            devMs &+= 20
            _ = tracker.pushSample(ax: 0, ay: 1, az: 0, gx: 0, gy: 0, gz: 0, deviceMs: devMs, now: t)
        }
        tracker.lockSpeech()

        for i in 0..<16 {
            t += 0.02
            devMs &+= 20
            let gy = (i % 6 < 3) ? 260.0 : -260.0
            let ax = (i % 6 < 3) ? 1.2 : -1.2
            let u = tracker.pushSample(ax: ax, ay: 1, az: 0, gx: 0, gy: gy, gz: 0, deviceMs: devMs, now: t)
            XCTAssertEqual(u?.phase, .armed)
            XCTAssertFalse(u?.enteredRadial ?? true)
        }
    }

    func testLinearSlotHysteresisAndNormalizedAlignment() {
        // Exact visual alignment for centerHalf=13, step=19, halfSlots=3 (6 actions + center Cancel)
        XCTAssertEqual(GestureTracker.normalized1DPosition(degrees: 0, centerHalfDeg: 13, stepDeg: 19, halfSlots: 3), 0.0, accuracy: 1e-4)
        XCTAssertEqual(GestureTracker.normalized1DPosition(degrees: 13, centerHalfDeg: 13, stepDeg: 19, halfSlots: 3), 1.0 / 6.0, accuracy: 1e-4)
        XCTAssertEqual(GestureTracker.normalized1DPosition(degrees: 22.5, centerHalfDeg: 13, stepDeg: 19, halfSlots: 3), 1.0 / 3.0, accuracy: 1e-4)
        XCTAssertEqual(GestureTracker.normalized1DPosition(degrees: 32, centerHalfDeg: 13, stepDeg: 19, halfSlots: 3), 0.5, accuracy: 1e-4)
        XCTAssertEqual(GestureTracker.normalized1DPosition(degrees: 51, centerHalfDeg: 13, stepDeg: 19, halfSlots: 3), 5.0 / 6.0, accuracy: 1e-4)
        XCTAssertEqual(GestureTracker.normalized1DPosition(degrees: -60.5, centerHalfDeg: 13, stepDeg: 19, halfSlots: 3), -1.0, accuracy: 1e-4)

        // Default 6 actions: [0 openGames, 1 openChrome, 2 restoreLastInput, 3 switchApp, 4 toggleRememberApp, 5 toggleTranslate]
        XCTAssertEqual(GestureTracker.defaultActions.count, 6)
        XCTAssertEqual(GestureTracker.defaultActions.first, .openGames)
        XCTAssertEqual(GestureTracker.defaultActions.last, .toggleTranslate)

        // From Cancel, 12.5° stays Cancel; 13.5° enters +1 (index 3: switchApp)
        XCTAssertNil(GestureTracker.linearSlotIndex(degrees: 12.5, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: nil, count: 6))
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: 13.5, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: nil, count: 6), 3)

        // From +1 (index 3), dipping to 10.0° stays on +1; pulling back to 8.8° returns to Cancel
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: 10.0, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 3, count: 6), 3)
        XCTAssertNil(GestureTracker.linearSlotIndex(degrees: 8.8, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 3, count: 6))

        // From +1 (index 3), pushing to 35.0° (< 32 + 3.8) stays +1; pushing to 36.2° steps to +2 (index 4: toggleTranslate)
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: 35.0, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 3, count: 6), 3)
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: 36.2, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 3, count: 6), 4)

        // From +2 (index 4), pushing past 51 + 3.8 = 54.8° enters +3 (index 5: openChrome)
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: 54.0, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 4, count: 6), 4)
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: 55.2, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 4, count: 6), 5)

        // Mirror on left side: -55.2° reaches -3 (index 0: openGames)
        XCTAssertEqual(GestureTracker.linearSlotIndex(degrees: -55.2, centerHalfDeg: 13, stepDeg: 19, hysteresisDeg: 3.8, currentIndex: 1, count: 6), 0)
    }

    func testGestureConfigOptionsSurviveSaveAndLoad() throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let configURL = directory.appendingPathComponent("config.toml")

        var config = AppConfig.defaults
        XCTAssertTrue(config.voiceGestureMenu)
        XCTAssertFalse(config.gestureDebugLog)

        config.voiceGestureMenu = false
        config.gestureDebugLog = true
        try config.save(to: configURL)

        let reloaded = AppConfig.load(from: configURL)
        XCTAssertFalse(reloaded.voiceGestureMenu)
        XCTAssertTrue(reloaded.gestureDebugLog)
    }

    func testGamesURLAppendsRemoteQueryParameter() throws {
        let base = try XCTUnwrap(URL(string: "https://78.github.io/voicestick-games/"))
        XCTAssertEqual(
            MotionWebBridge.urlWithRemoteEnabled(base).absoluteString,
            "https://78.github.io/voicestick-games/?remote=1"
        )

        let withWS = try XCTUnwrap(URL(string: "http://127.0.0.1:8788/?ws=ws://127.0.0.1:47892"))
        let resolvedWithWS = MotionWebBridge.urlWithRemoteEnabled(withWS)
        let items = URLComponents(url: resolvedWithWS, resolvingAgainstBaseURL: false)?.queryItems ?? []
        XCTAssertTrue(items.contains(URLQueryItem(name: "ws", value: "ws://127.0.0.1:47892")))
        XCTAssertTrue(items.contains(URLQueryItem(name: "remote", value: "1")))

        let explicitOff = try XCTUnwrap(URL(string: "https://78.github.io/voicestick-games/?remote=0"))
        XCTAssertEqual(
            MotionWebBridge.urlWithRemoteEnabled(explicitOff).absoluteString,
            "https://78.github.io/voicestick-games/?remote=0"
        )
    }
}

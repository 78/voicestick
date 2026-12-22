import AppKit
import XCTest
@testable import VoiceStickApp

final class RecordingRecoveryTests: XCTestCase {
    private let peripheralID = UUID()
    private var existingWindows: Set<NSWindow> = []
    private var previousConfirmationMode: ConfirmationMode = .oneSecond

    override func setUp() {
        super.setUp()
        _ = NSApplication.shared
        existingWindows = Set(NSApp.windows)
        previousConfirmationMode = ConfirmationMode.preferred
        ConfirmationMode.preferred = .fifteenSeconds
    }

    override func tearDown() {
        for window in NSApp.windows where !existingWindows.contains(window) {
            window.orderOut(nil)
        }
        ConfirmationMode.preferred = previousConfirmationMode
        super.tearDown()
    }

    func testFirmwareResultWindowAllowsIdleDoubleClickButRecordingStaysBusy() {
        let coordinator = makeCoordinator(asr: RecordingASR())
        coordinator.firmwareUpdateWindowState = .updating
        XCTAssertTrue(coordinator.isVoiceBusy())

        coordinator.firmwareUpdateWindowState = .showingResult
        let clicks = SecondaryButtonClicks()
        let eligible = { !coordinator.isVoiceBusy() }
        var toggles = 0
        for timestamp in [UInt64(100), 220] {
            clicks.press(from: peripheralID, at: timestamp, canDoubleClick: eligible())
            clicks.release(from: peripheralID, at: timestamp + 40, heldFor: 40,
                           canDoubleClick: eligible, onSingleClick: { XCTFail("Unexpected single click") },
                           onDoubleClick: { toggles += 1 })
        }
        XCTAssertEqual(toggles, 1)
        sendRecording(to: coordinator)
        XCTAssertTrue(coordinator.isVoiceBusy())
    }

    func testBatchedVoiceAndSubtitleAudioUseDeviceTimeAcrossClockWrap() {
        for target in [OutputTarget.focusedApp, .subtitle] {
            let asr = RecordingASR()
            let coordinator = makeCoordinator(target: target, asr: asr)
            let start = UInt32.max - 250
            sendFrame(to: coordinator, seq: 0, at: start, flags: BleProtocol.audioFlagStart)
            sendFrame(to: coordinator, seq: 1, at: start &+ 60, payload: Data([1]))
            XCTAssertEqual(asr.startCount, 0)
            sendFrame(to: coordinator, seq: 2, at: start &+ 540, payload: Data([2]))
            XCTAssertEqual(asr.startCount, 1)
            XCTAssertEqual(asr.finalChunkCount, 0)

            sendFrame(to: coordinator, seq: 3, at: start &+ 600, flags: BleProtocol.audioFlagEnd)
            XCTAssertEqual(asr.finalChunkCount, 1)
        }
    }

    func testEndFrameUsesDurationOnDeviceInsteadOfTimeBetweenCallbacks() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendFrame(to: coordinator, seq: 0, at: 1_000, flags: BleProtocol.audioFlagStart)
        sendFrame(to: coordinator, seq: 1, at: 1_060, payload: Data([1]))
        sendFrame(to: coordinator, seq: 2, at: 1_500, flags: BleProtocol.audioFlagEnd)
        XCTAssertEqual(asr.startCount, 1)
        XCTAssertEqual(asr.finalChunkCount, 1)

        asr.onFinal?(ASRFinalResult(text: ""))
        sendFrame(to: coordinator, seq: 3, at: 2_000, flags: BleProtocol.audioFlagStart)
        Thread.sleep(forTimeInterval: 0.55)
        sendFrame(to: coordinator, seq: 4, at: 2_060, payload: Data([1]))
        sendFrame(to: coordinator, seq: 5, at: 2_499, flags: BleProtocol.audioFlagEnd)
        XCTAssertEqual(asr.startCount, 1)
        XCTAssertEqual(asr.finalChunkCount, 1)
        XCTAssertEqual(asr.cancelCount, 1)
    }

    func testDisconnectDuringRecordingFinishesBufferedAudioAndRequiresConfirmation() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendRecording(to: coordinator)
        XCTAssertEqual(asr.finalChunkCount, 0)

        coordinator.handleConnectionChange([])
        coordinator.handleConnectionChange([])
        XCTAssertEqual(asr.finalChunkCount, 1)
        XCTAssertEqual(asr.cancelCount, 0)

        asr.onFinal?(ASRFinalResult(text: "Audio kept after disconnect"))
        XCTAssertTrue(hasEditableDraft("Audio kept after disconnect"))
    }

    func testDisconnectWhileAwaitingTranscriptDoesNotResendFinalAudio() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendRecording(to: coordinator)
        sendFrame(to: coordinator, seq: 3, at: 1_700, flags: BleProtocol.audioFlagEnd)

        coordinator.handleConnectionChange([])
        XCTAssertEqual(asr.finalChunkCount, 1)
        XCTAssertEqual(asr.cancelCount, 0)

        asr.onFinal?(ASRFinalResult(text: "Transcript arrived after disconnect"))
        XCTAssertTrue(hasEditableDraft("Transcript arrived after disconnect"))
    }

    func testDisconnectPausesAnExistingConfirmationCountdown() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendRecording(to: coordinator)
        sendFrame(to: coordinator, seq: 3, at: 1_700, flags: BleProtocol.audioFlagEnd)
        asr.onFinal?(ASRFinalResult(text: "Countdown paused"))
        XCTAssertFalse(hasEditableDraft("Countdown paused"))

        coordinator.handleConnectionChange([])
        XCTAssertTrue(hasEditableDraft("Countdown paused"))
    }

    func testCountdownClickOpensConfirmationAndIgnoresAudioFromThatPress() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendRecording(to: coordinator)
        sendFrame(to: coordinator, seq: 3, at: 1_700, flags: BleProtocol.audioFlagEnd)
        asr.onFinal?(ASRFinalResult(text: "Review this draft"))
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 2_000), peripheralID: peripheralID)
        sendFrame(to: coordinator, seq: 4, at: 2_001, flags: BleProtocol.audioFlagStart)
        coordinator.handleButton(.init(id: "primary", action: .up, timestampMs: 2_100), peripheralID: peripheralID)
        XCTAssertTrue(hasEditableDraft("Review this draft"))
        XCTAssertEqual(asr.startCount, 1)
    }

    func testImuStreamClosedDuringRecordingDoesNotInterruptAudioCapture() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendFrame(to: coordinator, seq: 0, at: 1_000, flags: BleProtocol.audioFlagStart)
        sendFrame(to: coordinator, seq: 1, at: 1_060, payload: Data([1]))

        // IMU stream (different stream ID) failing mid-utterance must never stop audio capture.
        coordinator.handleStreamClosed(peripheralID: peripheralID, streamID: 2, kind: .imu, reason: "error")
        coordinator.handleStreamClosed(peripheralID: peripheralID, streamID: 99, kind: .unknown, reason: "error")

        sendFrame(to: coordinator, seq: 2, at: 1_600, payload: Data([2]))
        XCTAssertEqual(asr.startCount, 1)
        XCTAssertEqual(asr.finalChunkCount, 0)
        XCTAssertEqual(asr.cancelCount, 0)

        sendFrame(to: coordinator, seq: 3, at: 1_660, flags: BleProtocol.audioFlagEnd)
        XCTAssertEqual(asr.finalChunkCount, 1)
        XCTAssertEqual(asr.cancelCount, 0)
    }

    func testAudioStreamClosedDuringRecordingStopsCapture() {
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendRecording(to: coordinator)
        XCTAssertEqual(asr.startCount, 1)
        XCTAssertEqual(asr.finalChunkCount, 0)

        coordinator.handleStreamClosed(peripheralID: peripheralID, streamID: 1, kind: .audioIn, reason: "error")
        // Further frames on the dead capture are ignored once closed.
        sendFrame(to: coordinator, seq: 3, at: 1_700, flags: BleProtocol.audioFlagEnd)
        XCTAssertEqual(asr.finalChunkCount, 0)
    }

    func testDismissingEditedConfirmationPreservesEditedDraftForRestore() throws {
        ConfirmationMode.preferred = .manual
        let asr = RecordingASR()
        let coordinator = makeCoordinator(asr: asr)
        sendRecording(to: coordinator)
        sendFrame(to: coordinator, seq: 3, at: 1_700, flags: BleProtocol.audioFlagEnd)
        asr.onFinal?(ASRFinalResult(text: "Original text"))

        let editor = try XCTUnwrap(findEditableDraft(matching: "Original text"))
        editor.string = "Carefully edited text"
        editor.didChangeText()

        let cancelButton = try XCTUnwrap(findButton(titled: "Cancel"))
        cancelButton.performClick(nil)

        XCTAssertTrue(coordinator.restoreLastInputConfirmation())
        XCTAssertTrue(hasEditableDraft("Carefully edited text"))
    }

    private func findButton(titled title: String) -> NSButton? {
        func find(in view: NSView) -> NSButton? {
            if let button = view as? NSButton, button.title.hasPrefix(title) {
                return button
            }
            for subview in view.subviews {
                if let found = find(in: subview) { return found }
            }
            return nil
        }
        for window in NSApp.windows where window.isVisible && !existingWindows.contains(window) {
            if let found = window.contentView.flatMap(find) { return found }
        }
        return nil
    }

    private func findEditableDraft(matching text: String) -> NSTextView? {
        func find(in view: NSView) -> NSTextView? {
            if let editor = view as? NSTextView, editor.isEditable, editor.string == text {
                return editor
            }
            for subview in view.subviews {
                if let found = find(in: subview) { return found }
            }
            return nil
        }
        for window in NSApp.windows where window.isVisible && !existingWindows.contains(window) {
            if let found = window.contentView.flatMap(find) { return found }
        }
        return nil
    }

    private func makeCoordinator(target: OutputTarget = .focusedApp, asr: RecordingASR) -> VoiceStickCoordinator {
        var config = AppConfig.defaults
        config.pairedDeviceIDs = ["AAAA"]
        config.defaultOutputProfile.target = target
        let status = StatusController(
            pairedDeviceIDs: config.pairedDeviceIDs,
            defaultOutputProfile: config.defaultOutputProfile
        )
        return VoiceStickCoordinator(config: config, statusController: status, asrFactory: { _ in asr })
    }

    private func sendRecording(to coordinator: VoiceStickCoordinator) {
        sendFrame(to: coordinator, seq: 0, at: 1_000, flags: BleProtocol.audioFlagStart)
        sendFrame(to: coordinator, seq: 1, at: 1_060, payload: Data([1]))
        sendFrame(to: coordinator, seq: 2, at: 1_600, payload: Data([2]))
    }

    private func sendFrame(
        to coordinator: VoiceStickCoordinator, seq: UInt32, at timestampMs: UInt32,
        flags: UInt8 = 0, payload: Data = Data()
    ) {
        coordinator.handleAudioFrame(
            AudioStreamFrame(streamID: 1, seq: seq, timestampMs: timestampMs, flags: flags, payload: payload),
            peripheralID: peripheralID
        )
    }

    private func hasEditableDraft(_ text: String) -> Bool {
        func containsDraft(in view: NSView) -> Bool {
            if let editor = view as? NSTextView, editor.isEditable, editor.string == text {
                return true
            }
            return view.subviews.contains(where: containsDraft)
        }

        return NSApp.windows.contains { window in
            window.isVisible && !existingWindows.contains(window) &&
                (window.contentView.map(containsDraft) ?? false)
        }
    }

    private final class RecordingASR: ASRClient {
        var onPartial: ((String) -> Void)?
        var onSegment: ((ASRSegment) -> Void)?
        var onFinal: ((ASRFinalResult) -> Void)?
        var onError: ((String, String) -> Void)?
        var onUpgradeURL: ((URL, String) -> Void)?
        var lastStartError: String? { nil }
        private(set) var startCount = 0
        private(set) var finalChunkCount = 0
        private(set) var cancelCount = 0

        func start(options: ASRSessionOptions) -> Bool {
            startCount += 1
            return true
        }

        func sendOggOpusChunk(_ data: Data, isLast: Bool) {
            if isLast { finalChunkCount += 1 }
        }

        func finish() {}

        func cancel() {
            cancelCount += 1
        }
    }
}

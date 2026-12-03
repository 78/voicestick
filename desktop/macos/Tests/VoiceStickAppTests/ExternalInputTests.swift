import AppKit
import AVFoundation
import CoreGraphics
import Foundation
import XCTest
@testable import VoiceStickApp

final class ExternalInputTests: XCTestCase {
    private let peripheralID = UUID()

    override func setUp() {
        super.setUp()
        _ = NSApplication.shared
    }

    func testShortcutSpecParsing() throws {
        let rightOption = try XCTUnwrap(ShortcutSpec.parse("right_option"))
        XCTAssertEqual(rightOption.kind, .standaloneModifier(.rightOption))
        XCTAssertEqual(ModifierKeyDescriptor.rightOption.keyCode, 0x3D)
        XCTAssertEqual(
            ModifierKeyDescriptor.rightOption.combinedFlagRawValue,
            CGEventFlags.maskAlternate.rawValue | 0x0000_0040
        )

        XCTAssertEqual(ShortcutSpec.parse("ralt")?.kind, .standaloneModifier(.rightOption))
        XCTAssertEqual(ShortcutSpec.parse("left_option")?.kind, .standaloneModifier(.leftOption))
        XCTAssertEqual(ShortcutSpec.parse("right_cmd")?.kind, .standaloneModifier(.rightCommand))
        XCTAssertEqual(ShortcutSpec.parse("fn")?.kind, .standaloneModifier(.fn))

        let enter = try XCTUnwrap(ShortcutSpec.parse("return"))
        XCTAssertEqual(enter.kind, .key(keyCode: 0x24, modifiers: []))
        XCTAssertEqual(ShortcutSpec.parse("escape")?.kind, .key(keyCode: 0x35, modifiers: []))
        XCTAssertEqual(ShortcutSpec.parse("f5")?.kind, .key(keyCode: 0x60, modifiers: []))
        XCTAssertEqual(ShortcutSpec.parse("f13")?.kind, .key(keyCode: 0x69, modifiers: []))

        let combo = try XCTUnwrap(ShortcutSpec.parse("ctrl + shift + v"))
        XCTAssertEqual(combo.kind, .key(keyCode: 0x09, modifiers: [.leftControl, .leftShift]))

        let cmdEnter = try XCTUnwrap(ShortcutSpec.parse("cmd+enter"))
        XCTAssertEqual(cmdEnter.kind, .key(keyCode: 0x24, modifiers: [.leftCommand]))

        let rawCode = try XCTUnwrap(ShortcutSpec.parse("keycode:61"))
        XCTAssertEqual(rawCode.kind, .key(keyCode: 61, modifiers: []))

        XCTAssertNil(ShortcutSpec.parse(""))
        XCTAssertNil(ShortcutSpec.parse("none"))
        XCTAssertNil(ShortcutSpec.parse("off"))
        XCTAssertNil(ShortcutSpec.parse("not_a_real_key"))
    }

    func testExternalInputConfigRoundTrip() throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let configURL = directory.appendingPathComponent("config.toml")

        var config = AppConfig.defaults
        config.externalInput = ExternalInputConfig(
            enabled: true,
            primaryShortcut: "right_option",
            interactionMode: .clickToTalk,
            triggerMode: .tap,
            secondarySingleClickShortcut: "cmd+return",
            secondaryDoubleClickShortcut: "escape",
            secondaryDoubleClickMs: 320,
            virtualAudioDevice: "BlackHole 2ch",
            audioGain: 1.5,
            stopDelayMs: 220,
            autoEnter: true,
            autoEnterDelayMs: 1800,
            autoEnterDelayTiers: "5:1000,15:1800,*:3000"
        )
        try config.save(to: configURL)

        let reloaded = AppConfig.load(from: configURL)
        XCTAssertEqual(reloaded.externalInput, config.externalInput)
    }

    func testAudioRingBufferReadWriteGainClampAndOverflow() {
        let buffer = AudioRingBuffer(capacity: 8, maxBufferedFrames: 6)
        let first: [Float] = [0.25, -0.5, 0.75, -0.75]
        first.withUnsafeBufferPointer { buffer.write($0, gain: 2.0) }
        XCTAssertEqual(buffer.availableFrames, 4)

        var out = [Float](repeating: -1, count: 6)
        let readCount = out.withUnsafeMutableBufferPointer { ptr in
            buffer.read(into: ptr.baseAddress!, count: 6)
        }
        XCTAssertEqual(readCount, 4)
        XCTAssertEqual(out, [0.5, -1.0, 1.0, -1.0, 0.0, 0.0])

        // Overrun drops oldest samples so buffered length never exceeds maxBufferedFrames (6).
        let burst: [Float] = [1, 2, 3, 4, 5, 6, 7, 8].map { $0 / 10.0 }
        burst.withUnsafeBufferPointer { buffer.write($0, gain: 1.0) }
        XCTAssertEqual(buffer.availableFrames, 6)

        var tail = [Float](repeating: 0, count: 6)
        _ = tail.withUnsafeMutableBufferPointer { ptr in
            buffer.read(into: ptr.baseAddress!, count: 6)
        }
        XCTAssertEqual(tail[0], 0.3, accuracy: 0.0001)
        XCTAssertEqual(tail[5], 0.8, accuracy: 0.0001)

        burst.withUnsafeBufferPointer { buffer.write($0, gain: 1.0) }
        buffer.clear()
        XCTAssertEqual(buffer.availableFrames, 0)
    }

    func testAudioRingBufferJitterPrebufferAndDrain() {
        let buffer = AudioRingBuffer(capacity: 16, maxBufferedFrames: 12)
        buffer.beginUtterance(prebufferFrames: 4)

        // Write 2 frames (below 4-frame prebuffer): read must output silence and not consume buffered frames.
        let part1: [Float] = [0.25, 0.5]
        part1.withUnsafeBufferPointer { buffer.write($0) }
        var out = [Float](repeating: -1, count: 4)
        let preRead = out.withUnsafeMutableBufferPointer { buffer.read(into: $0.baseAddress!, count: 4) }
        XCTAssertEqual(preRead, 0)
        XCTAssertEqual(out, [0, 0, 0, 0])
        XCTAssertEqual(buffer.availableFrames, 2)
        XCTAssertEqual(buffer.takeUnderrunCount(), 0)

        // Write 2 more frames (reaches 4-frame prebuffer): read delivers all 4 frames smoothly.
        let part2: [Float] = [0.75, 1.0]
        part2.withUnsafeBufferPointer { buffer.write($0) }
        let primedRead = out.withUnsafeMutableBufferPointer { buffer.read(into: $0.baseAddress!, count: 4) }
        XCTAssertEqual(primedRead, 4)
        XCTAssertEqual(out, [0.25, 0.5, 0.75, 1.0])
        XCTAssertEqual(buffer.takeUnderrunCount(), 0)

        // Mid-utterance empty read counts as an underrun.
        _ = out.withUnsafeMutableBufferPointer { buffer.read(into: $0.baseAddress!, count: 2) }
        XCTAssertEqual(buffer.takeUnderrunCount(), 1)

        // Short utterance below prebuffer still drains cleanly once markDraining() is called.
        buffer.beginUtterance(prebufferFrames: 4)
        part1.withUnsafeBufferPointer { buffer.write($0) }
        buffer.markDraining()
        let drained = out.withUnsafeMutableBufferPointer { buffer.read(into: $0.baseAddress!, count: 4) }
        XCTAssertEqual(drained, 2)
        XCTAssertEqual(out, [0.25, 0.5, 0, 0])
        XCTAssertEqual(buffer.takeUnderrunCount(), 0)
    }

    func testRawOpusPCMDecoderDecodesReal16kHz60msOpusPacket() throws {
        // Encode a 16 kHz mono 60 ms (960 frames) sine wave to raw Opus, matching VoiceStick firmware.
        let pcm16Format = try XCTUnwrap(
            AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: 16_000, channels: 1, interleaved: false)
        )
        var opusDesc = AudioStreamBasicDescription(
            mSampleRate: 16_000,
            mFormatID: kAudioFormatOpus,
            mFormatFlags: 0,
            mBytesPerPacket: 0,
            mFramesPerPacket: 960,
            mBytesPerFrame: 0,
            mChannelsPerFrame: 1,
            mBitsPerChannel: 0,
            mReserved: 0
        )
        let opus16Format = try XCTUnwrap(AVAudioFormat(streamDescription: &opusDesc))
        let encoder = try XCTUnwrap(AVAudioConverter(from: pcm16Format, to: opus16Format))

        let pcmBuffer = try XCTUnwrap(AVAudioPCMBuffer(pcmFormat: pcm16Format, frameCapacity: 960))
        pcmBuffer.frameLength = 960
        let pcmPtr = try XCTUnwrap(pcmBuffer.floatChannelData?[0])
        for i in 0..<960 {
            pcmPtr[i] = sin(Float(i) * 2 * .pi * 440.0 / 16_000.0) * 0.5
        }

        let compressed = AVAudioCompressedBuffer(format: opus16Format, packetCapacity: 1, maximumPacketSize: 512)
        var provided = false
        var encodeError: NSError?
        let status = encoder.convert(to: compressed, error: &encodeError) { _, inputStatus in
            if provided {
                inputStatus.pointee = .noDataNow
                return nil
            }
            provided = true
            inputStatus.pointee = .haveData
            return pcmBuffer
        }
        XCTAssertNil(encodeError)
        XCTAssertNotEqual(status, .error)
        XCTAssertGreaterThan(compressed.byteLength, 0)

        let rawPacket = Data(bytes: compressed.data, count: Int(compressed.byteLength))
        let decoder = try RawOpusPCMDecoder()
        let firstDecoded = try decoder.decode(rawPacket)
        // CoreAudio's Opus decoder trims initial codec priming samples on the first packet (e.g. 120 samples at 48 kHz).
        XCTAssertGreaterThanOrEqual(firstDecoded.count, 2_500)
        XCTAssertLessThanOrEqual(firstDecoded.count, RawOpusPCMDecoder.framesPerPacket)

        let secondDecoded = try decoder.decode(rawPacket)
        XCTAssertEqual(secondDecoded.count, RawOpusPCMDecoder.framesPerPacket)

        let peak = secondDecoded.map(abs).max() ?? 0
        XCTAssertGreaterThan(peak, 0.1, "Decoded 48 kHz PCM should contain the 440 Hz sine wave energy")
    }

    func testClickToTalkTapModeRoutesAudioAndDelaysStopShortcut() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        let asr = SpyASR()
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "right_option"
        external.interactionMode = .clickToTalk
        external.triggerMode = .tap
        external.virtualAudioDevice = "BlackHole 2ch"
        external.stopDelayMs = 80

        let coordinator = makeCoordinator(external: external, shortcuts: shortcuts, audio: audio, asr: asr)

        // 1st primary press starts dictation and taps right_option immediately.
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_000), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "primary", action: .up, timestampMs: 1_050), peripheralID: peripheralID)
        XCTAssertEqual(shortcuts.events, [.tap("right_option")])
        XCTAssertEqual(asr.startCount, 0)
        XCTAssertEqual(audio.beginCount, 1)

        // Opus frames flow to virtual audio output instead of built-in ASR.
        let packet1 = Data([0x01, 0x02, 0x03])
        coordinator.handleAudioFrame(
            AudioStreamFrame(streamID: 1, seq: 0, timestampMs: 1_000, flags: BleProtocol.audioFlagStart, payload: Data()),
            peripheralID: peripheralID
        )
        coordinator.handleAudioFrame(
            AudioStreamFrame(streamID: 1, seq: 1, timestampMs: 1_060, flags: 0, payload: packet1),
            peripheralID: peripheralID
        )
        XCTAssertEqual(audio.receivedPackets, [packet1])

        // 2nd primary press ends dictation; trailing BLE packet still routes before delayed stop tap fires.
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 2_000), peripheralID: peripheralID)
        XCTAssertEqual(shortcuts.events, [.tap("right_option")])

        let packet2 = Data([0x04, 0x05])
        coordinator.handleAudioFrame(
            AudioStreamFrame(streamID: 1, seq: 2, timestampMs: 2_010, flags: 0, payload: packet2),
            peripheralID: peripheralID
        )
        XCTAssertEqual(audio.receivedPackets, [packet1, packet2])

        let stopped = expectation(description: "delayed stop shortcut fires")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(150)) {
            stopped.fulfill()
        }
        wait(for: [stopped], timeout: 1.0)
        XCTAssertEqual(shortcuts.events, [.tap("right_option"), .tap("right_option")])
        XCTAssertEqual(asr.startCount, 0)
    }

    func testHoldToTalkHoldModePressesAndReleasesShortcut() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "option+space"
        external.interactionMode = .holdToTalk
        external.triggerMode = .hold
        external.stopDelayMs = 0

        let coordinator = makeCoordinator(external: external, shortcuts: shortcuts, audio: audio, asr: SpyASR())
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 500), peripheralID: peripheralID)
        XCTAssertEqual(shortcuts.events, [.press("option+space")])

        coordinator.handleButton(.init(id: "primary", action: .up, timestampMs: 1_200), peripheralID: peripheralID)
        XCTAssertEqual(shortcuts.events, [.press("option+space"), .release("option+space")])
    }

    func testSecondaryButtonSingleClickSendsAndDoubleClickCancels() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "right_option"
        external.interactionMode = .clickToTalk
        external.triggerMode = .tap
        external.secondarySingleClickShortcut = "return"
        external.secondaryDoubleClickShortcut = "escape"
        external.secondaryDoubleClickMs = 150
        external.stopDelayMs = 0

        let coordinator = makeCoordinator(external: external, shortcuts: shortcuts, audio: audio, asr: SpyASR())

        // Single click sends return after the double-click window elapses.
        coordinator.handleButton(.init(id: "secondary", action: .down, timestampMs: 1_000), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "secondary", action: .up, timestampMs: 1_040), peripheralID: peripheralID)
        let singleSent = expectation(description: "single click fires return")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(220)) {
            singleSent.fulfill()
        }
        wait(for: [singleSent], timeout: 1.0)
        XCTAssertEqual(shortcuts.events, [.tap("return")])

        // Start recording, then double-click secondary to cancel both VoiceStick recording and external IME.
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 2_000), peripheralID: peripheralID)
        XCTAssertEqual(shortcuts.events, [.tap("return"), .tap("right_option")])
        XCTAssertTrue(coordinator.isVoiceBusy())

        coordinator.handleButton(.init(id: "secondary", action: .down, timestampMs: 2_500), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "secondary", action: .up, timestampMs: 2_540), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "secondary", action: .down, timestampMs: 2_620), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "secondary", action: .up, timestampMs: 2_660), peripheralID: peripheralID)

        let doubleSettled = expectation(description: "double click cancels without firing single click")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(220)) {
            doubleSettled.fulfill()
        }
        wait(for: [doubleSettled], timeout: 1.0)

        XCTAssertFalse(coordinator.isVoiceBusy())
        XCTAssertEqual(audio.flushCount, 1)
        XCTAssertEqual(
            shortcuts.events,
            [.tap("return"), .tap("right_option"), .releaseAll, .tap("escape")]
        )
    }

    func testDisconnectReleasesHeldShortcutAndFlushesAudio() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "right_option"
        external.interactionMode = .holdToTalk
        external.triggerMode = .hold
        external.stopDelayMs = 180

        let coordinator = makeCoordinator(external: external, shortcuts: shortcuts, audio: audio, asr: SpyASR())
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_000), peripheralID: peripheralID)
        XCTAssertEqual(shortcuts.events, [.press("right_option")])

        coordinator.handleConnectionChange([])
        XCTAssertFalse(coordinator.isVoiceBusy())
        XCTAssertEqual(shortcuts.events, [.press("right_option"), .release("right_option")])
        XCTAssertEqual(audio.flushCount, 1)
    }

    func testDelayedAutoEnterFiresAfterStopAndRespectsManualCancellation() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "right_option"
        external.interactionMode = .clickToTalk
        external.triggerMode = .tap
        external.secondarySingleClickShortcut = "return"
        external.secondaryDoubleClickShortcut = "escape"
        external.secondaryDoubleClickMs = 120
        external.stopDelayMs = 40
        external.autoEnter = true
        external.autoEnterDelayMs = 160

        let coordinator = makeCoordinator(external: external, shortcuts: shortcuts, audio: audio, asr: SpyASR())

        // 1) Normal dictation: start -> stop -> delayed auto-enter fires Return automatically.
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_000), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_500), peripheralID: peripheralID)

        let autoEnterFired = expectation(description: "delayed auto-enter fires return")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(300)) {
            autoEnterFired.fulfill()
        }
        wait(for: [autoEnterFired], timeout: 1.0)
        XCTAssertEqual(shortcuts.events, [.tap("right_option"), .tap("right_option"), .tap("return")])

        // 2) Starting a second sentence during countdown cancels the pending auto-enter.
        let beforeCount = shortcuts.events.count
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 3_000), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 3_300), peripheralID: peripheralID)
        let restartDuringCountdown = expectation(description: "restart cancels first auto-enter")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(80)) {
            coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 3_400), peripheralID: self.peripheralID)
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(320)) {
            restartDuringCountdown.fulfill()
        }
        wait(for: [restartDuringCountdown], timeout: 1.0)
        let newEvents = Array(shortcuts.events.dropFirst(beforeCount))
        XCTAssertEqual(newEvents, [.tap("right_option"), .tap("right_option"), .tap("right_option")])

        // 3) Double-clicking secondary during countdown cancels auto-enter and sends escape (no return).
        let beforeCancelCount = shortcuts.events.count
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 5_000), peripheralID: peripheralID)
        let cancelCountdown = expectation(description: "double-click secondary cancels pending auto-enter")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(80)) {
            coordinator.handleButton(.init(id: "secondary", action: .down, timestampMs: 5_100), peripheralID: self.peripheralID)
            coordinator.handleButton(.init(id: "secondary", action: .up, timestampMs: 5_120), peripheralID: self.peripheralID)
            coordinator.handleButton(.init(id: "secondary", action: .down, timestampMs: 5_160), peripheralID: self.peripheralID)
            coordinator.handleButton(.init(id: "secondary", action: .up, timestampMs: 5_180), peripheralID: self.peripheralID)
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(320)) {
            cancelCountdown.fulfill()
        }
        wait(for: [cancelCountdown], timeout: 1.0)
        let cancelEvents = Array(shortcuts.events.dropFirst(beforeCancelCount))
        XCTAssertEqual(cancelEvents, [.tap("right_option"), .tap("escape")])
    }

    func testManualSecondarySingleClickDuringAutoEnterDoesNotDoubleSendReturn() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "right_option"
        external.interactionMode = .clickToTalk
        external.triggerMode = .tap
        external.secondarySingleClickShortcut = "return"
        external.secondaryDoubleClickShortcut = ""
        external.stopDelayMs = 0
        external.autoEnter = true
        external.autoEnterDelayMs = 200

        let coordinator = makeCoordinator(external: external, shortcuts: shortcuts, audio: audio, asr: SpyASR())
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_000), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_500), peripheralID: peripheralID)
        // User manually clicks secondary early to send right away.
        coordinator.handleButton(.init(id: "secondary", action: .down, timestampMs: 1_550), peripheralID: peripheralID)
        coordinator.handleButton(.init(id: "secondary", action: .up, timestampMs: 1_580), peripheralID: peripheralID)

        let settled = expectation(description: "auto-enter timer stays cancelled after manual send")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(300)) {
            settled.fulfill()
        }
        wait(for: [settled], timeout: 1.0)
        XCTAssertEqual(shortcuts.events, [.tap("right_option"), .tap("right_option"), .tap("return")])
    }

    func testAutoEnterDelayTierParsingAndResolution() {
        var config = ExternalInputConfig.default
        config.autoEnterDelayMs = 1500
        config.autoEnterDelayTiers = ""
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 2.0), 1500)

        // Out-of-order rules and decimal bounds sort cleanly by ascending upper bound.
        config.autoEnterDelayTiers = "15:1800, 3.5:900, *:3000, 8:1400"
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 0.5), 900)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 3.49), 900)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 3.5), 1400)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 7.9), 1400)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 8.0), 1800)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 14.9), 1800)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 15.0), 3000)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 45.0), 3000)

        // Without catch-all "*", durations beyond the largest bound fall back to autoEnterDelayMs.
        config.autoEnterDelayMs = 2500
        config.autoEnterDelayTiers = "5:1000,10:1800"
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 4.0), 1000)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 9.0), 1800)
        XCTAssertEqual(config.resolvedAutoEnterDelayMs(forUtteranceDuration: 12.0), 2500)
    }

    func testCoordinatorUsesSteppedAutoEnterDelayByUtteranceDuration() {
        let shortcuts = MockShortcutDispatcher()
        let audio = MockVirtualAudioOutput()
        var now: TimeInterval = 100.0
        var external = ExternalInputConfig.default
        external.enabled = true
        external.primaryShortcut = "right_option"
        external.interactionMode = .clickToTalk
        external.triggerMode = .tap
        external.secondarySingleClickShortcut = "return"
        external.stopDelayMs = 0
        external.autoEnter = true
        external.autoEnterDelayMs = 500
        external.autoEnterDelayTiers = "5:130,*:320"

        let coordinator = makeCoordinator(
            external: external,
            shortcuts: shortcuts,
            audio: audio,
            asr: SpyASR(),
            uptimeProvider: { now }
        )

        // Short utterance (2s < 5s) uses fast 130 ms tier.
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 1_000), peripheralID: peripheralID)
        now += 2.0
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 3_000), peripheralID: peripheralID)
        let shortDone = expectation(description: "short utterance fires auto-enter around 130ms")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(210)) {
            shortDone.fulfill()
        }
        wait(for: [shortDone], timeout: 1.0)
        XCTAssertEqual(shortcuts.events, [.tap("right_option"), .tap("right_option"), .tap("return")])

        // Long utterance (10s >= 5s) uses slower 320 ms tier: NOT fired at 200 ms, fired by 400 ms.
        let beforeLong = shortcuts.events.count
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 4_000), peripheralID: peripheralID)
        now += 10.0
        coordinator.handleButton(.init(id: "primary", action: .down, timestampMs: 14_000), peripheralID: peripheralID)

        let midCheck = expectation(description: "long utterance still waiting at 200ms")
        let finalCheck = expectation(description: "long utterance fires by 420ms")
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(200)) {
            XCTAssertEqual(
                Array(shortcuts.events.dropFirst(beforeLong)),
                [.tap("right_option"), .tap("right_option")]
            )
            midCheck.fulfill()
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(420)) {
            finalCheck.fulfill()
        }
        wait(for: [midCheck, finalCheck], timeout: 1.5)
        XCTAssertEqual(
            Array(shortcuts.events.dropFirst(beforeLong)),
            [.tap("right_option"), .tap("right_option"), .tap("return")]
        )
    }

    private func makeCoordinator(
        external: ExternalInputConfig,
        shortcuts: MockShortcutDispatcher,
        audio: MockVirtualAudioOutput,
        asr: SpyASR,
        uptimeProvider: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }
    ) -> VoiceStickCoordinator {
        var config = AppConfig.defaults
        config.pairedDeviceIDs = ["AAAA"]
        config.externalInput = external
        let status = StatusController(pairedDeviceIDs: config.pairedDeviceIDs)
        return VoiceStickCoordinator(
            config: config,
            statusController: status,
            asrFactory: { _ in asr },
            shortcutDispatcher: shortcuts,
            virtualAudio: audio,
            uptimeProvider: uptimeProvider
        )
    }

    private final class MockShortcutDispatcher: ShortcutDispatching {
        enum Event: Equatable {
            case press(String)
            case release(String)
            case tap(String)
            case doubleTap(String)
            case releaseAll
        }

        private(set) var events: [Event] = []

        func pressShortcut(_ shortcut: ShortcutSpec) { events.append(.press(shortcut.rawValue)) }
        func releaseShortcut(_ shortcut: ShortcutSpec) { events.append(.release(shortcut.rawValue)) }
        func tapShortcut(_ shortcut: ShortcutSpec) { events.append(.tap(shortcut.rawValue)) }
        func doubleTapShortcut(_ shortcut: ShortcutSpec) { events.append(.doubleTap(shortcut.rawValue)) }
        func releaseAllHeldShortcuts() { events.append(.releaseAll) }
    }

    private final class MockVirtualAudioOutput: VirtualAudioRouting {
        private(set) var configuredDevice: String?
        private(set) var configuredGain: Double?
        private(set) var beginCount = 0
        private(set) var endCount = 0
        private(set) var flushCount = 0
        private(set) var stopCount = 0
        private(set) var receivedPackets: [Data] = []

        func configure(deviceName: String, gain: Double) {
            configuredDevice = deviceName
            configuredGain = gain
        }

        func prepare() {}
        func beginUtterance() { beginCount += 1 }
        func appendOpusFrame(_ payload: Data) { receivedPackets.append(payload) }
        func endUtterance() { endCount += 1 }
        func flush() { flushCount += 1 }
        func stop() { stopCount += 1 }
    }

    private final class SpyASR: ASRClient {
        var onPartial: ((String) -> Void)?
        var onSegment: ((ASRSegment) -> Void)?
        var onFinal: ((ASRFinalResult) -> Void)?
        var onError: ((String, String) -> Void)?
        var onUpgradeURL: ((URL, String) -> Void)?
        var lastStartError: String? { nil }
        private(set) var startCount = 0

        func start(options: ASRSessionOptions) -> Bool {
            startCount += 1
            return true
        }

        func sendOggOpusChunk(_ data: Data, isLast: Bool) {}
        func finish() {}
        func cancel() {}
    }
}

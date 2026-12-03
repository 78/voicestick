import XCTest
@testable import VoiceStickApp

final class AudioInputStreamTests: XCTestCase {
    private let hold = AudioInputStream.Configuration(mode: .holdToTalk, localFeedback: false)
    private let timeout = RpcError(code: "timeout", message: "timed out")

    private final class Device {
        var methods = [String]()
        var params = [[String: Any]]()
        var pending: ((AudioInputStream.Reply) -> Void)?
        var reconnects = 0
        var received: [AudioStreamFrame] = []
        lazy var stream = AudioInputStream(send: { [unowned self] method, args, reply in
            methods.append(method)
            params.append(args)
            pending = reply
        }, reconnect: { [unowned self] in reconnects += 1 }, deliver: { [unowned self] in received.append($0) })
    }

    func testLostStartReplyRebindsSameStream() {
        let device = Device()
        device.stream.set(hold)
        device.pending?(.failure(timeout))
        XCTAssertEqual(device.methods, ["stream.start", "stream.start"])
        XCTAssertTrue(NSDictionary(dictionary: device.params[0]).isEqual(to: device.params[1]))
        XCTAssertEqual(device.params[1]["reuse_matching"] as? Bool, true)
        device.pending?(.success((["stream_id": 7], Data())))
        XCTAssertEqual(device.stream.streamID, 7)
        XCTAssertEqual(device.reconnects, 0)
    }

    func testStopWhileOpeningAndRestartDuringLostStopReply() {
        let device = Device()
        device.stream.set(hold)
        device.stream.set(nil)
        device.pending?(.success((["stream_id": 7], Data())))
        XCTAssertEqual(device.methods, ["stream.start", "stream.stop"])
        device.stream.set(hold)
        device.pending?(.failure(timeout))
        XCTAssertEqual(device.params.last?["stream_id"] as? Int, 7)
        device.pending?(.failure(RpcError(code: "not_found", message: "stream not found")))
        device.pending?(.success((["stream_id": 8], Data())))
        XCTAssertEqual(device.methods, ["stream.start", "stream.stop", "stream.stop", "stream.start"])
        XCTAssertEqual(device.stream.streamID, 8)
    }

    private func frame(_ id: UInt16, _ seq: UInt32, flags: UInt8 = 0) -> AudioStreamFrame {
        AudioStreamFrame(streamID: id, seq: seq, timestampMs: seq * 60, flags: flags,
                         payload: flags == 0 ? Data([0x78]) : Data())
    }

    func testHeldRecordingAcrossRearmAndLostReply() {
        let device = Device()
        device.stream.set(hold)
        device.pending?(.success((["stream_id": 7], Data())))
        device.stream.set(nil)
        device.stream.set(hold) // User cancels while the previous stop is still in flight.
        device.pending?(.success(([:], Data())))
        XCTAssertEqual(device.params.last?["start_if_held"] as? Bool, true)
        let audio = [frame(8, 0, flags: BleProtocol.audioFlagStart), frame(8, 1),
                     frame(8, 2, flags: BleProtocol.audioFlagEnd)]
        device.stream.receive(frame(7, 99, flags: BleProtocol.audioFlagStart))
        device.stream.receive(audio[0])
        device.pending?(.failure(timeout))
        device.stream.receive(audio[1])
        device.stream.receive(audio[2])
        XCTAssertTrue(device.received.isEmpty)
        device.pending?(.success((["stream_id": 8], Data())))
        XCTAssertEqual(device.received, audio)
    }

    func testFirstPressExpeditesOpeningAndLateReplyCannotRebindAfterStop() throws {
        let device = Device()
        device.stream.set(hold)
        let original = try XCTUnwrap(device.pending)
        device.stream.primaryPressed()
        device.stream.primaryPressed()
        XCTAssertEqual(device.methods, ["stream.start", "stream.start"])
        let firstHold = frame(9, 0, flags: BleProtocol.audioFlagStart)
        device.stream.receive(firstHold)
        device.pending?(.success((["stream_id": 9], Data())))
        XCTAssertEqual(device.received, [firstHold])
        device.stream.set(nil)
        device.pending?(.success(([:], Data())))
        original(.success((["stream_id": 9], Data())))
        XCTAssertNil(device.stream.streamID)
        XCTAssertEqual(device.received, [firstHold])
    }

    func testDuplicateBusyBeforeOriginalReplyStillAcceptsOriginalStream() throws {
        let device = Device()
        device.stream.set(hold)
        let original = try XCTUnwrap(device.pending)
        device.stream.primaryPressed()
        device.pending?(.failure(RpcError(code: "busy", message: "audio_in stream already active")))
        XCTAssertEqual(device.reconnects, 0)
        original(.success((["stream_id": 12], Data())))
        XCTAssertEqual(device.stream.streamID, 12)
    }

    func testConfirmationClickMustBeReleasedBeforeRearmingHold() {
        let device = Device()
        device.stream.set(hold)
        device.pending?(.success((["stream_id": 7], Data())))
        device.stream.set(nil)
        device.stream.consumeConfirmationPress()
        device.stream.set(hold) // Sending the draft returns the UI to ready on button down.
        device.stream.receive(frame(7, 0, flags: BleProtocol.audioFlagStart))
        device.pending?(.success(([:], Data())))
        device.stream.primaryPressed()
        XCTAssertEqual(device.methods, ["stream.start", "stream.stop"])
        XCTAssertTrue(device.received.isEmpty)
        device.stream.primaryReleased()
        XCTAssertEqual(device.methods.last, "stream.start")
        device.pending?(.success((["stream_id": 8], Data())))
        let firstHold = frame(8, 0, flags: BleProtocol.audioFlagStart)
        device.stream.receive(firstHold)
        XCTAssertEqual(device.received, [firstHold])
    }

    func testCancelledOpenDiscardsEarlyAudioAndToggleKeepsItsEdgeTrigger() {
        let device = Device()
        device.stream.set(.init(mode: .clickToTalk, localFeedback: true))
        XCTAssertNil(device.params.last?["start_if_held"])
        device.stream.receive(frame(4, 0, flags: BleProtocol.audioFlagStart))
        device.stream.set(nil)
        device.pending?(.success((["stream_id": 4], Data())))
        XCTAssertTrue(device.received.isEmpty)
        XCTAssertEqual(device.methods.last, "stream.stop")
    }

    func testSF32BusyAfterLostReplyRequestsReconnect() {
        let device = Device()
        device.stream.set(hold)
        device.pending?(.failure(timeout))
        device.pending?(.failure(RpcError(code: "busy", message: "busy")))
        XCTAssertEqual(device.reconnects, 1)
    }

    func testLegacyBusyAfterLostReplyRequestsReconnect() {
        let device = Device()
        device.stream.set(hold)
        device.pending?(.failure(timeout))
        device.pending?(.failure(RpcError(code: "busy", message: "audio_in stream already active")))
        XCTAssertEqual(device.methods.count, 2)
        XCTAssertEqual(device.reconnects, 1)
        XCTAssertNil(device.stream.streamID)
    }
}

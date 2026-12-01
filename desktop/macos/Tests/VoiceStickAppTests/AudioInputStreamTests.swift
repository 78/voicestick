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
        lazy var stream = AudioInputStream(send: { [unowned self] method, args, reply in
            methods.append(method)
            params.append(args)
            pending = reply
        }, reconnect: { [unowned self] in reconnects += 1 })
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

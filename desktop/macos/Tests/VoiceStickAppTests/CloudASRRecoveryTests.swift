import Foundation
import Network
import XCTest
@testable import VoiceStickApp

final class CloudASRRecoveryTests: XCTestCase {
    func testStalledStartAndFinishUseFreshConnectionsForTheNextRecording() throws {
        let server = try Relay()
        defer { server.listener.cancel() }
        let listening = expectation(description: "local ASR relay is listening")
        server.listener.stateUpdateHandler = { state in
            if case .ready = state { listening.fulfill() }
        }
        server.start()
        wait(for: [listening], timeout: 5)

        let port = try XCTUnwrap(server.listener.port)
        var config = AppConfig.defaults
        config.voiceStickAPIKey = "test-key"
        config.voiceStickCloudURL = "ws://127.0.0.1:\(port.rawValue)"
        let client = ASRWebSocketClient(config: config, sessionStartTimeout: 1, sessionFinishTimeout: 1)

        let startTimedOut = expectation(description: "missing connection acknowledgement times out")
        client.onError = { message, partial in
            XCTAssertTrue(message.contains("did not start"))
            XCTAssertEqual(partial, "")
            startTimedOut.fulfill()
        }
        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([1]), isLast: true)
        wait(for: [startTimedOut], timeout: 5)

        let finishTimedOut = expectation(description: "missing final transcript times out with its partial text")
        client.onError = { message, partial in
            XCTAssertTrue(message.contains("did not return a final transcript"))
            XCTAssertEqual(partial, "partial")
            finishTimedOut.fulfill()
        }
        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([2]), isLast: true)
        wait(for: [finishTimedOut], timeout: 5)

        let recovered = expectation(description: "new connection returns a transcript")
        client.onError = { message, _ in XCTFail(message) }
        client.onFinal = { result in
            XCTAssertEqual(result.text, "recovered")
            recovered.fulfill()
        }
        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([3]), isLast: true)
        wait(for: [recovered], timeout: 5)
    }

    private final class Relay {
        let listener: NWListener
        private let queue = DispatchQueue(label: "CloudASRRecoveryTests.relay")
        private var connectionCount = 0

        init() throws {
            let websocket = NWProtocolWebSocket.Options()
            let params = NWParameters.tcp
            params.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
            params.defaultProtocolStack.applicationProtocols.insert(websocket, at: 0)
            listener = try NWListener(using: params)
        }

        func start() {
            listener.newConnectionHandler = { [weak self] connection in
                guard let self else { return }
                self.connectionCount += 1
                connection.start(queue: self.queue)
                self.receive(from: connection, attempt: self.connectionCount)
            }
            listener.start(queue: queue)
        }

        private func receive(from connection: NWConnection, attempt: Int) {
            connection.receiveMessage { [weak self] data, _, _, error in
                guard let self, error == nil, let data, data.count >= 8 else {
                    connection.cancel()
                    return
                }
                let event = Self.readUInt32(data, at: 4)
                if attempt > 1 {
                    switch event {
                    case 1:
                        self.send(50, to: connection)
                    case 100, 102:
                        guard data.count >= 12 else { return }
                        let length = Int(Self.readUInt32(data, at: 8))
                        guard data.count >= 12 + length else { return }
                        let session = data.subdata(in: 12..<(12 + length))
                        if event == 100 {
                            self.send(150, session: session, to: connection)
                        } else if attempt == 2 {
                            self.send(451, session: session, json: #"{"result":{"text":"partial"}}"#, to: connection)
                        } else {
                            self.send(152, session: session, json: #"{"result":{"text":"recovered"}}"#, to: connection)
                        }
                    default:
                        break
                    }
                }
                self.receive(from: connection, attempt: attempt)
            }
        }

        private func send(_ event: UInt32, session: Data = Data(), json: String = "{}", to connection: NWConnection) {
            let payload = Data(json.utf8)
            var response = Data([0x11, 0x94, 0x10, 0x00])
            Self.appendUInt32(event, to: &response)
            Self.appendUInt32(UInt32(session.count), to: &response)
            response.append(session)
            Self.appendUInt32(UInt32(payload.count), to: &response)
            response.append(payload)
            let context = NWConnection.ContentContext(
                identifier: "response",
                metadata: [NWProtocolWebSocket.Metadata(opcode: .binary)]
            )
            connection.send(content: response, contentContext: context, completion: .contentProcessed { _ in })
        }

        private static func readUInt32(_ data: Data, at offset: Int) -> UInt32 {
            data[offset..<(offset + 4)].reduce(0) { ($0 << 8) | UInt32($1) }
        }

        private static func appendUInt32(_ value: UInt32, to data: inout Data) {
            withUnsafeBytes(of: value.bigEndian) { data.append(contentsOf: $0) }
        }
    }
}

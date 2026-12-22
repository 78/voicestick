import CryptoKit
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

    func testTransient502KeepAliveRetriesOnFreshConnectionAndRecovers() throws {
        let server = try HandshakeServer(responsesBeforeUpgrade: [502])
        defer { server.stop() }
        try server.startAndWait()

        var config = AppConfig.defaults
        config.voiceStickAPIKey = "test-key"
        config.voiceStickCloudURL = "ws://127.0.0.1:\(server.port)"
        let client = ASRWebSocketClient(config: config, sessionStartTimeout: 5, sessionFinishTimeout: 5)

        let recovered = expectation(description: "transient 502 recovers automatically on a fresh TCP connection")
        client.onError = { message, _ in XCTFail("Unexpected error: \(message)") }
        client.onFinal = { result in
            XCTAssertEqual(result.text, "recovered-after-502")
            recovered.fulfill()
        }

        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([1, 2, 3]), isLast: true)
        wait(for: [recovered], timeout: 5)

        XCTAssertEqual(server.acceptedTCPConnections, 2)
        XCTAssertEqual(server.requestsPerConnection, [1, 1])
    }

    func testPersistent502ReportsHTTPStatusAndNextRecordingUsesFreshConnection() throws {
        let server = try HandshakeServer(responsesBeforeUpgrade: [502, 502])
        defer { server.stop() }
        try server.startAndWait()

        var config = AppConfig.defaults
        config.voiceStickAPIKey = "test-key"
        config.voiceStickCloudURL = "ws://127.0.0.1:\(server.port)"
        let client = ASRWebSocketClient(config: config, sessionStartTimeout: 5, sessionFinishTimeout: 5)

        let failed = expectation(description: "persistent 502 reports HTTP status code")
        client.onError = { message, _ in
            XCTAssertTrue(message.contains("HTTP 502"), "Expected HTTP 502 in error message, got: \(message)")
            failed.fulfill()
        }
        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([1]), isLast: true)
        wait(for: [failed], timeout: 5)

        let recovered = expectation(description: "next recording opens a fresh TCP connection and succeeds")
        client.onError = { message, _ in XCTFail("Unexpected error: \(message)") }
        client.onFinal = { result in
            XCTAssertEqual(result.text, "recovered-after-502")
            recovered.fulfill()
        }
        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([2]), isLast: true)
        wait(for: [recovered], timeout: 5)

        XCTAssertEqual(server.acceptedTCPConnections, 3)
        XCTAssertEqual(server.requestsPerConnection, [1, 1, 1])
    }

    func testNonRetryable401FailsImmediatelyWithHTTPStatus() throws {
        let server = try HandshakeServer(responsesBeforeUpgrade: [401])
        defer { server.stop() }
        try server.startAndWait()

        var config = AppConfig.defaults
        config.voiceStickAPIKey = "test-key"
        config.voiceStickCloudURL = "ws://127.0.0.1:\(server.port)"
        let client = ASRWebSocketClient(config: config, sessionStartTimeout: 5, sessionFinishTimeout: 5)

        let failed = expectation(description: "401 fails immediately without retrying")
        client.onError = { message, _ in
            XCTAssertTrue(message.contains("HTTP 401"), "Expected HTTP 401 in error message, got: \(message)")
            failed.fulfill()
        }
        XCTAssertTrue(client.start(options: ASRSessionOptions()))
        client.sendOggOpusChunk(Data([1]), isLast: true)
        wait(for: [failed], timeout: 5)

        XCTAssertEqual(server.acceptedTCPConnections, 1)
        XCTAssertEqual(server.requestsPerConnection, [1])
    }

    private final class HandshakeServer {
        private let listener: NWListener
        private let queue = DispatchQueue(label: "CloudASRRecoveryTests.handshake")
        private let lock = NSLock()
        private var pendingStatuses: [Int]
        private var connections: [NWConnection] = []
        private var requestCounts: [Int] = []

        var port: UInt16 { listener.port?.rawValue ?? 0 }

        var acceptedTCPConnections: Int {
            lock.lock()
            defer { lock.unlock() }
            return requestCounts.count
        }

        var requestsPerConnection: [Int] {
            lock.lock()
            defer { lock.unlock() }
            return requestCounts
        }

        init(responsesBeforeUpgrade: [Int]) throws {
            self.pendingStatuses = responsesBeforeUpgrade
            let params = NWParameters.tcp
            params.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
            listener = try NWListener(using: params)
        }

        func startAndWait() throws {
            let ready = DispatchSemaphore(value: 0)
            listener.stateUpdateHandler = { state in
                if case .ready = state { ready.signal() }
            }
            listener.newConnectionHandler = { [weak self] connection in
                self?.accept(connection)
            }
            listener.start(queue: queue)
            guard ready.wait(timeout: .now() + 5) == .success else {
                throw NSError(domain: "HandshakeServer", code: 1)
            }
        }

        func stop() {
            listener.cancel()
            lock.lock()
            let active = connections
            connections.removeAll()
            lock.unlock()
            active.forEach { $0.cancel() }
        }

        private func accept(_ connection: NWConnection) {
            lock.lock()
            let index = requestCounts.count
            requestCounts.append(0)
            connections.append(connection)
            lock.unlock()

            connection.start(queue: queue)
            readHTTPRequest(on: connection, connectionIndex: index, buffer: Data())
        }

        private func readHTTPRequest(on connection: NWConnection, connectionIndex: Int, buffer: Data) {
            connection.receive(minimumIncompleteLength: 1, maximumLength: 8192) { [weak self] data, _, isComplete, error in
                guard let self, error == nil, let data, !data.isEmpty else {
                    if isComplete || error != nil { connection.cancel() }
                    return
                }
                var accumulated = buffer
                accumulated.append(data)
                guard let headerEnd = accumulated.range(of: Data("\r\n\r\n".utf8)) else {
                    self.readHTTPRequest(on: connection, connectionIndex: connectionIndex, buffer: accumulated)
                    return
                }

                let headerData = accumulated.subdata(in: 0..<headerEnd.lowerBound)
                let remainder = accumulated.subdata(in: headerEnd.upperBound..<accumulated.endIndex)
                let headerText = String(decoding: headerData, as: UTF8.self)

                self.lock.lock()
                self.requestCounts[connectionIndex] += 1
                let forcedStatus: Int? = self.pendingStatuses.isEmpty ? nil : self.pendingStatuses.removeFirst()
                self.lock.unlock()

                if let status = forcedStatus {
                    let body = "error \(status)"
                    let response =
                        "HTTP/1.1 \(status) Error\r\n" +
                        "Content-Type: text/plain\r\n" +
                        "Content-Length: \(body.utf8.count)\r\n" +
                        "Connection: keep-alive\r\n\r\n" +
                        body
                    // Keep the TCP connection open to verify clients do not reuse it after a 502/401.
                    connection.send(content: Data(response.utf8), completion: .contentProcessed { [weak self] _ in
                        self?.readHTTPRequest(on: connection, connectionIndex: connectionIndex, buffer: remainder)
                    })
                    return
                }

                let key = Self.headerValue(named: "Sec-WebSocket-Key", in: headerText) ?? ""
                let acceptHash = Insecure.SHA1.hash(data: Data((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").utf8))
                let accept = Data(acceptHash).base64EncodedString()
                let upgrade =
                    "HTTP/1.1 101 Switching Protocols\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Accept: \(accept)\r\n\r\n"
                connection.send(content: Data(upgrade.utf8), completion: .contentProcessed { [weak self] _ in
                    self?.readWebSocketFrames(on: connection, buffer: remainder)
                })
            }
        }

        private func readWebSocketFrames(on connection: NWConnection, buffer: Data) {
            var working = buffer
            while let payload = Self.popClientWebSocketPayload(from: &working) {
                guard payload.count >= 8 else { continue }
                let event = Self.readUInt32(payload, at: 4)
                switch event {
                case 1:
                    sendServerFrame(Self.makeBinaryEvent(50), on: connection)
                case 100, 102:
                    guard payload.count >= 12 else { continue }
                    let length = Int(Self.readUInt32(payload, at: 8))
                    guard payload.count >= 12 + length else { continue }
                    let session = payload.subdata(in: 12..<(12 + length))
                    if event == 100 {
                        sendServerFrame(Self.makeBinaryEvent(150, session: session), on: connection)
                    } else {
                        sendServerFrame(
                            Self.makeBinaryEvent(152, session: session, json: #"{"result":{"text":"recovered-after-502"}}"#),
                            on: connection
                        )
                    }
                default:
                    break
                }
            }
            connection.receive(minimumIncompleteLength: 1, maximumLength: 16384) { [weak self] data, _, isComplete, error in
                guard let self, error == nil, let data, !data.isEmpty else {
                    if isComplete || error != nil { connection.cancel() }
                    return
                }
                var next = working
                next.append(data)
                self.readWebSocketFrames(on: connection, buffer: next)
            }
        }

        private func sendServerFrame(_ payload: Data, on connection: NWConnection) {
            var frame = Data([0x82])
            if payload.count < 126 {
                frame.append(UInt8(payload.count))
            } else {
                frame.append(126)
                frame.append(UInt8((payload.count >> 8) & 0xff))
                frame.append(UInt8(payload.count & 0xff))
            }
            frame.append(payload)
            connection.send(content: frame, completion: .contentProcessed { _ in })
        }

        private static func headerValue(named name: String, in headers: String) -> String? {
            for line in headers.split(separator: "\r\n") {
                let parts = line.split(separator: ":", maxSplits: 1)
                if parts.count == 2, parts[0].trimmingCharacters(in: .whitespaces).caseInsensitiveCompare(name) == .orderedSame {
                    return parts[1].trimmingCharacters(in: .whitespaces)
                }
            }
            return nil
        }

        private static func popClientWebSocketPayload(from buffer: inout Data) -> Data? {
            guard buffer.count >= 2 else { return nil }
            let opcode = buffer[buffer.startIndex] & 0x0f
            let masked = (buffer[buffer.startIndex + 1] & 0x80) != 0
            var length = Int(buffer[buffer.startIndex + 1] & 0x7f)
            var offset = 2
            if length == 126 {
                guard buffer.count >= offset + 2 else { return nil }
                length = (Int(buffer[buffer.startIndex + offset]) << 8) | Int(buffer[buffer.startIndex + offset + 1])
                offset += 2
            } else if length == 127 {
                guard buffer.count >= offset + 8 else { return nil }
                length = 0
                for i in 0..<8 {
                    length = (length << 8) | Int(buffer[buffer.startIndex + offset + i])
                }
                offset += 8
            }
            let maskLength = masked ? 4 : 0
            guard buffer.count >= offset + maskLength + length else { return nil }
            let maskStart = buffer.startIndex + offset
            let payloadStart = maskStart + maskLength
            var payload = Data(buffer[payloadStart..<(payloadStart + length)])
            if masked {
                let mask = Array(buffer[maskStart..<(maskStart + 4)])
                for i in 0..<payload.count {
                    payload[i] ^= mask[i % 4]
                }
            }
            buffer.removeFirst(offset + maskLength + length)
            return opcode == 0x02 ? payload : Data()
        }

        private static func makeBinaryEvent(_ event: UInt32, session: Data = Data(), json: String = "{}") -> Data {
            let payload = Data(json.utf8)
            var response = Data([0x11, 0x94, 0x10, 0x00])
            withUnsafeBytes(of: event.bigEndian) { response.append(contentsOf: $0) }
            withUnsafeBytes(of: UInt32(session.count).bigEndian) { response.append(contentsOf: $0) }
            response.append(session)
            withUnsafeBytes(of: UInt32(payload.count).bigEndian) { response.append(contentsOf: $0) }
            response.append(payload)
            return response
        }

        private static func readUInt32(_ data: Data, at offset: Int) -> UInt32 {
            data[offset..<(offset + 4)].reduce(0) { ($0 << 8) | UInt32($1) }
        }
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

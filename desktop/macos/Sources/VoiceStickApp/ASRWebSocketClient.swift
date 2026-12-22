import Foundation
import CZlib

enum ASRResultType: String {
    case full
    case single
}

struct ASRSessionOptions {
    var hotwords: [String] = []
    var resultType: ASRResultType = .full
    var showUtterances: Bool = false
    var cloudTextProfile: OutputProfile?
}

struct ASRFinalResult {
    let text: String
    var handledByCloud = false
}

struct ASRSegment {
    let text: String
    let definite: Bool
    let startTime: Int?
    let endTime: Int?
}

protocol ASRClient: AnyObject {
    // Session control and callbacks are used on the main queue.
    var onPartial: ((String) -> Void)? { get set }
    var onSegment: ((ASRSegment) -> Void)? { get set }
    var onFinal: ((ASRFinalResult) -> Void)? { get set }
    var onError: ((_ message: String, _ partialText: String) -> Void)? { get set }
    var onUpgradeURL: ((URL, String) -> Void)? { get set }
    var lastStartError: String? { get }

    func start(options: ASRSessionOptions) -> Bool
    func sendOggOpusChunk(_ data: Data, isLast: Bool)
    func finish()
    func cancel()
}

final class ASRWebSocketClient: ASRClient {
    private enum ConnectionState {
        case disconnected
        case connecting
        case ready
        case closing
    }

    private enum SessionState {
        case idle
        case starting
        case streaming
        case finishing
        case transforming
    }

    private enum ASREvent: UInt32 {
        case startConnection = 1
        case finishConnection = 2
        case connectionStarted = 50
        case connectionFailed = 51
        case connectionFinished = 52
        case startSession = 100
        case cancelSession = 101
        case finishSession = 102
        case sessionStarted = 150
        case sessionCanceled = 151
        case sessionFinished = 152
        case usageResponse = 154
        case taskRequest = 200
        case asrInfo = 450
        case asrResponse = 451
        case asrEnd = 459
    }

    private struct QueuedAudioChunk {
        let data: Data
        let isLast: Bool
    }

    private struct EventResponse {
        let event: ASREvent?
        let eventID: UInt32
        let sessionID: String?
        let payloadText: String?
    }

    private let config: AppConfig
    private let cloudHeartbeatInterval: TimeInterval
    private let cloudIdleTimeout: TimeInterval
    private let sessionStartTimeout: TimeInterval
    private let sessionFinishTimeout: TimeInterval
    private let queue = DispatchQueue(label: "VoiceStick.ASRWebSocketClient")
    // The main queue uses this ID to reject callbacks from canceled or superseded sessions.
    private var callbackSessionID: String?
    private var urlSession: URLSession?
    private var webSocket: URLSessionWebSocketTask?
    private var connectionState: ConnectionState = .disconnected
    private var sessionState: SessionState = .idle
    private var currentSessionID: String?
    private var hasRetriedConnection = false
    private var queuedAudioChunks: [QueuedAudioChunk] = []
    private var latestSessionTranscript = ""
    private var emittedDefiniteSegmentKeys: Set<String> = []
    private var sessionOptions = ASRSessionOptions()
    private var cloudSupportsText = false
    private var cloudTextRequested = false
    private var sessionTimeout: DispatchWorkItem?
    private var cloudTextTimeout: DispatchWorkItem?
    private var cloudHeartbeat: DispatchSourceTimer?
    private var cloudPingPending = false
    private var cloudIdleSince: Date?

    var onPartial: ((String) -> Void)?
    var onSegment: ((ASRSegment) -> Void)?
    var onFinal: ((ASRFinalResult) -> Void)?
    var onError: ((_ message: String, _ partialText: String) -> Void)?
    var onUpgradeURL: ((URL, String) -> Void)?
    private(set) var lastStartError: String?

    init(
        config: AppConfig,
        cloudHeartbeatInterval: TimeInterval = 25,
        cloudIdleTimeout: TimeInterval = 10 * 60,
        sessionStartTimeout: TimeInterval = 15,
        sessionFinishTimeout: TimeInterval = 20
    ) {
        self.config = config
        self.cloudHeartbeatInterval = cloudHeartbeatInterval
        self.cloudIdleTimeout = cloudIdleTimeout
        self.sessionStartTimeout = sessionStartTimeout
        self.sessionFinishTimeout = sessionFinishTimeout
    }

    deinit {
        cloudHeartbeat?.cancel()
        webSocket?.cancel(with: .goingAway, reason: nil)
        urlSession?.invalidateAndCancel()
    }

    @discardableResult
    func start(options: ASRSessionOptions) -> Bool {
        startSession(options: options)
    }

    private func startSession(options: ASRSessionOptions) -> Bool {
        lastStartError = nil
        let apiKey = providerAPIKey
        guard !apiKey.isEmpty else {
            lastStartError = "Missing ASR API key"
            return false
        }

        guard providerWebSocketURL != nil else {
            lastStartError = "Invalid ASR URL"
            return false
        }

        let sessionID = UUID().uuidString
        callbackSessionID = sessionID
        queue.async { [weak self] in
            self?.beginSession(options: options, sessionID: sessionID)
        }
        return true
    }

    private var providerAPIKey: String {
        config.voiceStickAPIKey.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private var providerWebSocketURL: URL? {
        URL(string: config.voiceStickCloudURL.trimmingCharacters(in: .whitespacesAndNewlines))
    }

    func sendOggOpusChunk(_ data: Data, isLast: Bool) {
        queue.async { [weak self] in
            self?.sendAudioChunk(data, isLast: isLast)
        }
    }

    func finish() {
        queue.async { [weak self] in
            self?.finishSessionIfNeeded()
        }
    }

    func cancel() {
        callbackSessionID = nil
        queue.async { [weak self] in
            self?.cancelSession()
        }
    }

    private func beginSession(options: ASRSessionOptions, sessionID: String) {
        guard sessionState == .idle else {
            postSessionCallback(for: sessionID) { client in
                client.onError?("ASR session already active", "")
            }
            return
        }

        expireIdleCloudConnection()
        cloudIdleSince = nil
        currentSessionID = sessionID
        hasRetriedConnection = false
        sessionOptions = options
        latestSessionTranscript = ""
        emittedDefiniteSegmentKeys.removeAll(keepingCapacity: true)
        queuedAudioChunks.removeAll(keepingCapacity: true)
        sessionState = .starting
        scheduleSessionTimeout(
            for: .starting,
            after: sessionStartTimeout,
            message: "VoiceStick Cloud did not start speech recognition in time."
        )

        switch connectionState {
        case .ready:
            sendStartSession()
        case .disconnected:
            connectWebSocket()
        case .connecting:
            break
        case .closing:
            closeWebSocket(sendFinishConnection: false)
            connectWebSocket()
        }
    }

    private func connectWebSocket() {
        guard let url = providerWebSocketURL else {
            failSession("Invalid ASR URL")
            return
        }

        var request = URLRequest(url: url)
        let connectID = UUID().uuidString
        request.setValue(providerAPIKey, forHTTPHeaderField: "X-Api-Key")
        request.setValue(config.resourceID, forHTTPHeaderField: "X-Api-Resource-Id")
        if let deviceID = config.pairedDeviceIDs.first {
            request.setValue(deviceID, forHTTPHeaderField: "X-Device-Id")
        }
        request.setValue("1", forHTTPHeaderField: "X-VoiceStick-Text")
        request.setValue(connectID, forHTTPHeaderField: "X-Api-Request-Id")
        request.setValue("-1", forHTTPHeaderField: "X-Api-Sequence")

        connectionState = .connecting
        cloudSupportsText = false
        NSLog("ASR websocket connect provider=\(config.asrProvider.rawValue) request_id=\(connectID)")
        urlSession?.invalidateAndCancel()
        let session = URLSession(configuration: .ephemeral)
        urlSession = session
        let task = session.webSocketTask(with: request)
        webSocket = task
        task.resume()
        receiveLoop()
        sendEvent(.startConnection, sessionID: nil, payload: connectionPayload())
    }

    private func sendStartSession() {
        guard let currentSessionID else {
            failSession("Missing ASR session ID")
            return
        }
        cloudTextRequested = cloudSupportsText && sessionOptions.cloudTextProfile != nil

        NSLog("ASR websocket start_session session_id=\(currentSessionID)")
        sendEvent(.startSession, sessionID: currentSessionID, payload: sessionPayload())
    }

    private func sendAudioChunk(_ data: Data, isLast: Bool) {
        switch sessionState {
        case .starting:
            queuedAudioChunks.append(QueuedAudioChunk(data: data, isLast: isLast))
        case .streaming:
            sendTaskRequest(data)
            if isLast {
                finishSessionIfNeeded()
            }
        case .finishing, .transforming, .idle:
            break
        }
    }

    private func flushQueuedAudioChunks() {
        let chunks = queuedAudioChunks
        queuedAudioChunks.removeAll(keepingCapacity: true)
        for chunk in chunks {
            sendTaskRequest(chunk.data)
            if chunk.isLast {
                finishSessionIfNeeded()
            }
        }
    }

    private func finishSessionIfNeeded() {
        if sessionState == .starting {
            if !queuedAudioChunks.contains(where: \.isLast) {
                queuedAudioChunks.append(QueuedAudioChunk(data: Data(), isLast: true))
            }
            return
        }
        guard sessionState == .streaming else { return }
        guard let currentSessionID else { return }
        sessionState = .finishing
        scheduleSessionTimeout(
            for: .finishing,
            after: sessionFinishTimeout,
            message: "VoiceStick Cloud did not return a final transcript in time."
        )
        NSLog("ASR websocket finish_session session_id=\(currentSessionID)")
        sendEvent(.finishSession, sessionID: currentSessionID, payload: connectionPayload())
    }

    private func scheduleSessionTimeout(for state: SessionState, after interval: TimeInterval, message: String) {
        sessionTimeout?.cancel()
        let sessionID = currentSessionID
        let timeout = DispatchWorkItem { [weak self] in
            guard let self, self.currentSessionID == sessionID, self.sessionState == state else { return }
            self.failSession(message)
        }
        sessionTimeout = timeout
        queue.asyncAfter(deadline: .now() + interval, execute: timeout)
    }

    private func cancelSession() {
        if connectionState == .connecting {
            closeWebSocket(sendFinishConnection: false)
        } else if let currentSessionID {
            sendEvent(.cancelSession, sessionID: currentSessionID, payload: connectionPayload())
        }

        resetSession()
    }

    private func resetSession() {
        if connectionState == .ready, sessionState != .idle {
            cloudIdleSince = Date()
        }
        sessionTimeout?.cancel()
        sessionTimeout = nil
        cloudTextTimeout?.cancel()
        cloudTextTimeout = nil
        cloudTextRequested = false
        queuedAudioChunks.removeAll(keepingCapacity: true)
        latestSessionTranscript = ""
        emittedDefiniteSegmentKeys.removeAll(keepingCapacity: true)
        currentSessionID = nil
        hasRetriedConnection = false
        sessionState = .idle
    }

    private func closeWebSocket(sendFinishConnection: Bool) {
        cloudHeartbeat?.cancel()
        cloudHeartbeat = nil
        cloudPingPending = false
        cloudIdleSince = nil
        guard let task = webSocket else {
            urlSession?.invalidateAndCancel()
            urlSession = nil
            connectionState = .disconnected
            return
        }

        let shouldSendFinishConnection = sendFinishConnection && connectionState == .ready
        connectionState = .closing
        if shouldSendFinishConnection {
            sendEvent(.finishConnection, sessionID: nil, payload: connectionPayload(), closeAfterSend: true)
            return
        }

        task.cancel(with: .goingAway, reason: nil)
        webSocket = nil
        urlSession?.invalidateAndCancel()
        urlSession = nil
        connectionState = .disconnected
    }

    private func startCloudHeartbeat() {
        guard cloudHeartbeat == nil else { return }
        if sessionState == .idle, cloudIdleSince == nil { cloudIdleSince = Date() }
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + cloudHeartbeatInterval, repeating: cloudHeartbeatInterval)
        timer.setEventHandler { [weak self] in self?.sendCloudHeartbeat() }
        cloudHeartbeat = timer
        timer.resume()
    }

    private func expireIdleCloudConnection() {
        guard connectionState == .ready, sessionState == .idle,
              let cloudIdleSince, Date().timeIntervalSince(cloudIdleSince) >= cloudIdleTimeout
        else { return }
        NSLog("VoiceStick Cloud closing idle ASR connection")
        closeWebSocket(sendFinishConnection: false)
    }

    private func sendCloudHeartbeat() {
        expireIdleCloudConnection()
        guard connectionState == .ready, let task = webSocket else { return }
        guard !cloudPingPending else {
            failSession("VoiceStick Cloud did not respond to a WebSocket ping.")
            return
        }
        cloudPingPending = true
        task.sendPing { [weak self, weak task] error in
            guard let self, let task else { return }
            self.queue.async {
                guard self.webSocket === task else { return }
                self.cloudPingPending = false
                if let error {
                    self.handleTransportError(error, from: task, context: "ping")
                }
            }
        }
    }

    private static func httpStatusCode(for task: URLSessionWebSocketTask) -> Int? {
        (task.response as? HTTPURLResponse)?.statusCode
    }

    private static func isRetryableHandshakeStatus(_ statusCode: Int?) -> Bool {
        guard let statusCode else { return false }
        return statusCode == 502 || statusCode == 503 || statusCode == 504
    }

    private static func formattedTransportError(_ error: Error, for task: URLSessionWebSocketTask) -> String {
        if let statusCode = httpStatusCode(for: task) {
            return "\(error.localizedDescription) (HTTP \(statusCode))"
        }
        return error.localizedDescription
    }

    private func handleTransportError(_ error: Error, from task: URLSessionWebSocketTask, context: String) {
        let statusCode = Self.httpStatusCode(for: task)
        let message = Self.formattedTransportError(error, for: task)
        NSLog("ASR \(context) error: \(message)")
        if sessionState == .idle || connectionState == .closing {
            closeWebSocket(sendFinishConnection: false)
            return
        }
        let canRetryHandshake = connectionState == .connecting && Self.isRetryableHandshakeStatus(statusCode)
        let canRetryStaleConnection = connectionState == .ready
        if sessionState == .starting, !hasRetriedConnection, canRetryHandshake || canRetryStaleConnection {
            hasRetriedConnection = true
            NSLog("ASR retrying with fresh connection after \(context) error: \(message)")
            closeWebSocket(sendFinishConnection: false)
            connectWebSocket()
            return
        }
        failSession(message)
    }

    private func failSession(_ message: String, upgradeURL: URL? = nil) {
        if sessionState == .transforming, let currentSessionID {
            closeWebSocket(sendFinishConnection: false)
            finishCloudText(sessionID: currentSessionID, error: message)
            return
        }
        let sessionID = currentSessionID
        let partialText = latestSessionTranscript
        closeWebSocket(sendFinishConnection: false)
        resetSession()
        guard let sessionID else { return }
        postSessionCallback(for: sessionID) { client in
            client.onError?(message, partialText)
            if let upgradeURL {
                client.onUpgradeURL?(upgradeURL, message)
            }
        }
    }

    private func postSessionCallback(for sessionID: String, _ callback: @escaping (ASRWebSocketClient) -> Void) {
        DispatchQueue.main.async { [weak self] in
            guard let self, self.callbackSessionID == sessionID else { return }
            callback(self)
        }
    }

    private func sendEvent(
        _ event: ASREvent,
        sessionID: String?,
        payload: [String: Any],
        closeAfterSend: Bool = false
    ) {
        let requestPayload = event == .startSession ? sessionPayload() : payload
        guard let payloadData = try? JSONSerialization.data(withJSONObject: requestPayload) else {
            failSession("Invalid ASR request JSON")
            return
        }

        sendEventFrame(
            messageType: 0x01,
            event: event,
            sessionID: sessionID,
            serialization: 0x01,
            payload: payloadData,
            closeAfterSend: closeAfterSend
        )
    }

    private func sendTaskRequest(_ data: Data) {
        guard let currentSessionID else { return }
        sendEventFrame(
            messageType: 0x02,
            event: .taskRequest,
            sessionID: currentSessionID,
            serialization: 0x00,
            payload: data
        )
    }

    private func sendEventFrame(
        messageType: UInt8,
        event: ASREvent,
        sessionID: String?,
        serialization: UInt8,
        payload: Data,
        closeAfterSend: Bool = false
    ) {
        guard let sendingTask = webSocket else {
            failSession("ASR WebSocket is not connected")
            return
        }

        do {
            let compressed = try payload.gzipCompressed()
            var frame = Data()
            frame.append(0x11)
            frame.append((messageType << 4) | 0x04)
            frame.append((serialization << 4) | 0x01)
            frame.append(0x00)
            frame.append(contentsOf: event.rawValue.bigEndianBytes)
            if let sessionID {
                let sessionData = Data(sessionID.utf8)
                frame.append(contentsOf: UInt32(sessionData.count).bigEndianBytes)
                frame.append(sessionData)
            }
            frame.append(contentsOf: UInt32(compressed.count).bigEndianBytes)
            frame.append(compressed)
            sendingTask.send(.data(frame)) { [weak self] error in
                if let error {
                    self?.queue.async {
                        guard let self, self.webSocket === sendingTask,
                              sessionID == nil || sessionID == self.currentSessionID
                        else { return }
                        self.handleTransportError(error, from: sendingTask, context: "send event")
                    }
                    return
                }

                guard closeAfterSend else { return }
                self?.queue.async {
                    guard let self, self.webSocket === sendingTask else { return }
                    self.closeWebSocket(sendFinishConnection: false)
                }
            }
        } catch {
            NSLog("ASR gzip error: \(error.localizedDescription)")
            failSession(error.localizedDescription)
        }
    }

    private func receiveLoop() {
        let receivingTask = webSocket
        receivingTask?.receive { [weak self] result in
            guard let self else { return }
            switch result {
            case .success(let message):
                self.queue.async {
                    guard self.webSocket === receivingTask else { return }
                    self.handle(message)
                    self.receiveLoop()
                }
            case .failure(let error):
                self.queue.async {
                    guard let receivingTask, self.webSocket === receivingTask else { return }
                    self.handleTransportError(error, from: receivingTask, context: "receive")
                }
            }
        }
    }

    private func handle(_ message: URLSessionWebSocketTask.Message) {
        switch message {
        case .string(let text):
            handleCloudTextMessage(text)
        case .data(let data):
            handleBinaryResponse(data)
        @unknown default:
            break
        }
    }

    private func handleCloudTextMessage(_ text: String) {
        guard let message = try? JSONSerialization.jsonObject(with: Data(text.utf8)) as? [String: Any],
              let type = message["type"] as? String else { return }
        if type == "voicestick.text.ready", connectionState == .connecting {
            cloudSupportsText = true
        } else if type == "voicestick.text.result",
                  sessionState == .transforming,
                  let sessionID = message["session_id"] as? String, sessionID == currentSessionID {
            finishCloudText(sessionID: sessionID, text: message["text"] as? String, error: message["error"] as? String)
        }
    }

    private func waitForCloudText(sessionID: String, raw: String) {
        sessionTimeout?.cancel()
        sessionTimeout = nil
        latestSessionTranscript = raw
        sessionState = .transforming
        postSessionCallback(for: sessionID) { $0.onPartial?(raw) }
        let timeout = DispatchWorkItem { [weak self] in
            guard let self, self.currentSessionID == sessionID else { return }
            self.finishCloudText(sessionID: sessionID, error: "VoiceStick Cloud text processing timed out.")
        }
        cloudTextTimeout = timeout
        queue.asyncAfter(deadline: .now() + 8, execute: timeout)
    }

    private func finishCloudText(sessionID: String, text: String? = nil, error: String? = nil) {
        let raw = latestSessionTranscript
        let refine = sessionOptions.cloudTextProfile?.transform == .polish
        resetSession()
        if let text, !text.isEmpty || raw.isEmpty {
            postSessionCallback(for: sessionID) { $0.onFinal?(ASRFinalResult(text: text, handledByCloud: true)) }
        } else if refine {
            postSessionCallback(for: sessionID) { $0.onFinal?(ASRFinalResult(text: raw, handledByCloud: true)) }
        } else {
            postSessionCallback(for: sessionID) { $0.onError?(error ?? "VoiceStick Cloud translation failed.", "") }
        }
    }

    private func handleBinaryResponse(_ data: Data) {
        guard data.count >= 4 else {
            failSession("Short ASR response")
            return
        }

        let messageType = data[1] >> 4
        let flags = data[1] & 0x0f
        let compression = data[2] & 0x0f
        var offset = Int(data[0] & 0x0f) * 4

        if messageType == 0x0f {
            handleErrorResponse(data, offset: offset, compression: compression)
            return
        }

        guard messageType == 0x09 || messageType == 0x0b else {
            NSLog("ASR websocket unhandled response type=\(messageType) bytes=\(data.count)")
            return
        }
        guard flags == 0x04 else {
            NSLog("ASR websocket ignored non-event response type=\(messageType) flags=\(flags) bytes=\(data.count)")
            return
        }
        guard let response = parseEventResponse(data, offset: &offset, compression: compression) else {
            return
        }

        switch response.event {
        case .connectionStarted:
            connectionState = .ready
            startCloudHeartbeat()
            NSLog("ASR websocket connection_started connect_id=\(response.sessionID ?? "")")
            if sessionState == .starting {
                sendStartSession()
            }

        case .connectionFinished:
            NSLog("ASR websocket connection_finished")
            failSession("ASR connection closed")

        case .connectionFailed:
            failSession(response.payloadText ?? "ASR connection failed")

        case .sessionStarted:
            guard sessionState == .starting, response.sessionID == currentSessionID else { return }
            sessionTimeout?.cancel()
            sessionTimeout = nil
            sessionState = .streaming
            NSLog("ASR websocket session_started session_id=\(response.sessionID ?? "")")
            flushQueuedAudioChunks()

        case .asrResponse, .asrInfo:
            guard let sessionID = currentSessionID, response.sessionID == sessionID,
                  let text = response.payloadText
            else { return }
            let transcript = extractTranscript(from: text)
            let definiteSegments = extractNewDefiniteSegments(from: text)
            let hasTranscript = !transcript.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            if hasTranscript {
                latestSessionTranscript = transcript
            }
            if hasTranscript || !definiteSegments.isEmpty {
                postSessionCallback(for: sessionID) { client in
                    if hasTranscript {
                        client.onPartial?(transcript)
                    }
                    for segment in definiteSegments {
                        client.onSegment?(segment)
                    }
                }
            }

        case .asrEnd:
            break

        case .sessionFinished:
            guard sessionState != .transforming,
                  let sessionID = currentSessionID, response.sessionID == sessionID else { return }
            let finalText = response.payloadText.flatMap { text in
                let transcript = extractTranscript(from: text)
                return transcript.isEmpty ? nil : transcript
            } ?? latestSessionTranscript
            let definiteSegments = response.payloadText.map {
                extractNewDefiniteSegments(from: $0)
            } ?? []
            NSLog("ASR websocket session_finished session_id=\(response.sessionID ?? "") text_len=\(finalText.count)")
            if cloudTextRequested {
                waitForCloudText(sessionID: sessionID, raw: finalText)
                return
            }
            resetSession()
            postSessionCallback(for: sessionID) { client in
                for segment in definiteSegments {
                    client.onSegment?(segment)
                }
                client.onFinal?(ASRFinalResult(text: finalText))
            }

        case .sessionCanceled:
            if let sessionID = response.sessionID, sessionID == currentSessionID {
                failSession("VoiceStick Cloud canceled speech recognition.")
            }

        case .usageResponse:
            break

        case nil:
            NSLog("ASR websocket unknown event=\(response.eventID) bytes=\(data.count)")

        default:
            NSLog("ASR websocket ignored event=\(response.eventID)")
        }
    }

    private func parseEventResponse(_ data: Data, offset: inout Int, compression: UInt8) -> EventResponse? {
        guard data.count >= offset + 4 else { return nil }
        let eventID = UInt32(bigEndianBytes: data[offset..<(offset + 4)])
        offset += 4

        var sessionID: String?
        if data.count >= offset + 4 {
            let sessionIDSize = Int(UInt32(bigEndianBytes: data[offset..<(offset + 4)]))
            offset += 4
            guard data.count >= offset + sessionIDSize else { return nil }
            sessionID = String(data: data.subdata(in: offset..<(offset + sessionIDSize)), encoding: .utf8)
            offset += sessionIDSize
        }

        guard data.count >= offset + 4 else {
            return EventResponse(event: ASREvent(rawValue: eventID), eventID: eventID, sessionID: sessionID, payloadText: nil)
        }
        let payloadSize = Int(UInt32(bigEndianBytes: data[offset..<(offset + 4)]))
        offset += 4
        guard data.count >= offset + payloadSize else { return nil }
        let payload = data.subdata(in: offset..<(offset + payloadSize))
        let body: Data
        do {
            body = compression == 0x01 ? try payload.gzipDecompressed() : payload
        } catch {
            failSession(error.localizedDescription)
            return nil
        }
        let payloadText = String(data: body, encoding: .utf8)
        return EventResponse(event: ASREvent(rawValue: eventID), eventID: eventID, sessionID: sessionID, payloadText: payloadText)
    }

    private func handleErrorResponse(_ data: Data, offset: Int, compression: UInt8) {
        var offset = offset
        guard data.count >= offset + 8 else {
            failSession("Malformed ASR error response")
            return
        }
        let code = UInt32(bigEndianBytes: data[offset..<(offset + 4)])
        offset += 4
        let messageSize = Int(UInt32(bigEndianBytes: data[offset..<(offset + 4)]))
        offset += 4
        guard data.count >= offset + messageSize else {
            failSession("Malformed ASR error response")
            return
        }
        let payload = data.subdata(in: offset..<(offset + messageSize))
        let body: Data
        do {
            body = compression == 0x01 ? try payload.gzipDecompressed() : payload
        } catch {
            failSession(error.localizedDescription)
            return
        }
        let message = String(data: body, encoding: .utf8) ?? "Unknown ASR error"
        NSLog("ASR server error code=\(code): \(message)")
        let parsedError = parsedErrorMessage(code: code, message: message)
        failSession(parsedError.message, upgradeURL: parsedError.upgradeURL)
    }

    private func connectionPayload() -> [String: Any] {
        [
            "namespace": "BidirectionalASR",
            "event": 0,
            "req_params": sessionPayload()
        ]
    }

    private func sessionPayload() -> [String: Any] {
        var request: [String: Any] = [
            "model_name": "bigmodel",
            "enable_nonstream": true,
            "show_utterances": sessionOptions.showUtterances,
            "result_type": sessionOptions.resultType.rawValue,
            "enable_ddc": true
        ]
        addHotwordsIfNeeded(to: &request)

        var payload: [String: Any] = [
            "user": ["uid": "voice-stick-local"],
            "audio": ["format": "ogg", "codec": "opus", "rate": 16_000, "bits": 16, "channel": 1],
            "request": request
        ]
        if cloudTextRequested, let profile = sessionOptions.cloudTextProfile {
            payload["voicestick_text"] = profile.transform == .translate
                ? ["operation": "translate", "target_language": profile.translationTarget]
                : ["operation": "refine"]
        }
        return payload
    }

    private func addHotwordsIfNeeded(to request: inout [String: Any]) {
        let hotwords = sessionOptions.hotwords
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        guard !hotwords.isEmpty else { return }

        let context: [String: Any] = [
            "hotwords": hotwords.map { ["word": $0] }
        ]
        guard let data = try? JSONSerialization.data(withJSONObject: context),
              let contextString = String(data: data, encoding: .utf8) else {
            NSLog("ASR hotwords context JSON serialization failed")
            return
        }

        request["corpus"] = ["context": contextString]
    }

    private func parsedErrorMessage(code: UInt32, message: String) -> (message: String, upgradeURL: URL?) {
        guard
            let data = message.data(using: .utf8),
            let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any]
        else {
            return ("ASR \(code): \(message)", nil)
        }

        let detail = (object["message"] as? String) ?? (object["error"] as? String) ?? message
        if let upgradeURL = object["upgrade_url"] as? String, !upgradeURL.isEmpty {
            return ("ASR \(code): \(detail)", URL(string: upgradeURL))
        }
        return ("ASR \(code): \(detail)", nil)
    }

    private func extractTranscript(from text: String) -> String {
        guard let object = parseJSONPayload(text) else {
            return text
        }

        return extractTranscript(from: object)
    }

    private func extractTranscript(from object: [String: Any]) -> String {
        if let result = object["result"] as? [String: Any] {
            if let value = result["text"] as? String {
                return value
            }
            if let utterances = result["utterances"] as? [[String: Any]] {
                let parts = utterances.compactMap { $0["text"] as? String }
                if !parts.isEmpty {
                    return parts.joined()
                }
            }
        }

        if let results = object["result"] as? [[String: Any]] {
            let parts = results.compactMap { $0["text"] as? String }
            if !parts.isEmpty {
                return parts.joined()
            }
        }

        return ""
    }

    private func extractNewDefiniteSegments(from text: String) -> [ASRSegment] {
        guard let object = parseJSONPayload(text) else { return [] }
        return extractSegments(from: object)
            .filter(\.definite)
            .filter { segment in
                let key = segmentKey(segment)
                if emittedDefiniteSegmentKeys.contains(key) {
                    return false
                }
                emittedDefiniteSegmentKeys.insert(key)
                return true
            }
    }

    private func extractSegments(from object: [String: Any]) -> [ASRSegment] {
        if let result = object["result"] as? [String: Any],
           let utterances = result["utterances"] as? [[String: Any]] {
            return utterances.compactMap(segment)
        }

        if let results = object["result"] as? [[String: Any]] {
            return results.flatMap { result in
                (result["utterances"] as? [[String: Any]])?.compactMap(segment) ?? []
            }
        }

        return []
    }

    private func segment(from utterance: [String: Any]) -> ASRSegment? {
        guard let text = utterance["text"] as? String, !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
            return nil
        }
        return ASRSegment(
            text: text,
            definite: utterance["definite"] as? Bool ?? false,
            startTime: utterance["start_time"] as? Int,
            endTime: utterance["end_time"] as? Int
        )
    }

    private func segmentKey(_ segment: ASRSegment) -> String {
        "\(segment.startTime ?? -1):\(segment.endTime ?? -1):\(segment.text)"
    }

    private func parseJSONPayload(_ text: String) -> [String: Any]? {
        guard let data = text.data(using: .utf8) else { return nil }
        return try? JSONSerialization.jsonObject(with: data) as? [String: Any]
    }
}

private extension FixedWidthInteger {
    var bigEndianBytes: [UInt8] {
        withUnsafeBytes(of: self.bigEndian) { Array($0) }
    }
}

private extension UInt32 {
    init(bigEndianBytes bytes: Data.SubSequence) {
        self = bytes.reduce(0) { ($0 << 8) | UInt32($1) }
    }
}

private extension Data {
    func gzipCompressed() throws -> Data {
        try withZStream(input: self, operation: Z_DEFLATED, windowBits: MAX_WBITS + 16)
    }

    func gzipDecompressed() throws -> Data {
        try withZStream(input: self, operation: Z_DEFLATED, windowBits: MAX_WBITS + 16, decompress: true)
    }

    private func withZStream(input: Data, operation: Int32, windowBits: Int32, decompress: Bool = false) throws -> Data {
        var stream = z_stream()
        let initResult: Int32
        if decompress {
            initResult = inflateInit2_(&stream, windowBits, ZLIB_VERSION, Int32(MemoryLayout<z_stream>.size))
        } else {
            initResult = deflateInit2_(&stream, Z_DEFAULT_COMPRESSION, operation, windowBits, 8, Z_DEFAULT_STRATEGY, ZLIB_VERSION, Int32(MemoryLayout<z_stream>.size))
        }
        guard initResult == Z_OK else {
            throw ASRCompressionError.initFailed(initResult)
        }
        defer {
            if decompress {
                inflateEnd(&stream)
            } else {
                deflateEnd(&stream)
            }
        }

        let chunkSize = 16 * 1024
        var output = Data()
        var buffer = [UInt8](repeating: 0, count: chunkSize)

        return try input.withUnsafeBytes { rawBuffer in
            stream.next_in = UnsafeMutablePointer<Bytef>(mutating: rawBuffer.bindMemory(to: Bytef.self).baseAddress)
            stream.avail_in = uInt(input.count)

            repeat {
                let result = buffer.withUnsafeMutableBytes { outBuffer -> Int32 in
                    stream.next_out = outBuffer.bindMemory(to: Bytef.self).baseAddress
                    stream.avail_out = uInt(chunkSize)
                    return decompress ? inflate(&stream, Z_NO_FLUSH) : deflate(&stream, Z_FINISH)
                }

                guard result == Z_OK || result == Z_STREAM_END else {
                    throw ASRCompressionError.streamFailed(result)
                }

                output.append(buffer, count: chunkSize - Int(stream.avail_out))

                if result == Z_STREAM_END {
                    break
                }
            } while stream.avail_out == 0 || stream.avail_in > 0

            return output
        }
    }
}

private enum ASRCompressionError: LocalizedError {
    case initFailed(Int32)
    case streamFailed(Int32)

    var errorDescription: String? {
        switch self {
        case .initFailed(let code):
            return "zlib init failed: \(code)"
        case .streamFailed(let code):
            return "zlib stream failed: \(code)"
        }
    }
}

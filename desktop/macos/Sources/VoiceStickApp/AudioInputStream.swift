import Foundation
import OSLog

/// Serializes changes to the button-triggered microphone stream for one BLE connection.
final class AudioInputStream {
    struct Configuration: Equatable {
        let mode: InteractionMode
        let localFeedback: Bool
    }

    typealias Reply = Result<([String: Any], Data), Error>
    typealias Send = (String, [String: Any], @escaping (Reply) -> Void) -> Void

    private static let log = Logger(subsystem: "app.voicestick.mac", category: "audio-stream")
    private let send: Send
    private let reconnect: () -> Void
    private var desired: Configuration?
    private var active: Configuration?
    private var retried = false
    private var inFlight = false
    private(set) var streamID: UInt16?
    var localFeedback: Bool { active?.localFeedback == true }

    init(send: @escaping Send, reconnect: @escaping () -> Void) {
        self.send = send
        self.reconnect = reconnect
    }

    func set(_ configuration: Configuration?) {
        desired = configuration
        reconcile()
    }

    func closed(_ id: UInt16) {
        guard streamID == id else { return }
        active = nil
        streamID = nil
    }

    func retryIfNeeded() { reconcile() }

    private func reconcile() {
        guard !inFlight, desired != active else { return }
        inFlight = true
        if let streamID {
            request("stream.stop", ["stream_id": Int(streamID)]) { [weak self] result in
                guard let self else { return }
                if case .failure(let error) = result, (error as? RpcError)?.code != "not_found" {
                    self.failed(error)
                    return
                }
                self.closed(streamID)
                self.inFlight = false
                self.reconcile()
            }
            return
        }
        guard let desired else { return }
        let params: [String: Any] = [
            "kind": "audio_in",
            "format": ["codec": "opus", "sample_rate": 16000, "channels": 1, "frame_ms": 60],
            "trigger": ["mode": desired.mode == .clickToTalk ? "button_toggle" : "button_hold", "button": "primary"],
            "local_display_feedback": desired.localFeedback,
            "reuse_matching": true
        ]
        request("stream.start", params) { [weak self] result in
            guard let self else { return }
            switch result {
            case .failure(let error):
                self.failed(error)
            case .success(let (dict, _)):
                guard let value = dict["stream_id"] as? Int, let id = UInt16(exactly: value), id > 0 else {
                    self.failed(RpcError(code: "invalid_reply", message: "Missing audio stream ID"))
                    return
                }
                self.streamID = id
                self.active = desired
                self.inFlight = false
                Self.log.info("Audio input ready, stream ID \(id, privacy: .public)")
                self.reconcile()
            }
        }
    }

    private func request(_ method: String, _ params: [String: Any], completion: @escaping (Reply) -> Void) {
        retried = false
        send(method, params) { [weak self] result in
            guard let self else { return }
            if case .failure(let error) = result, (error as? RpcError)?.code == "timeout" {
                Self.log.notice("Retrying timed-out audio RPC \(method, privacy: .public)")
                self.retried = true
                self.send(method, params, completion)
            } else {
                completion(result)
            }
        }
    }

    private func failed(_ error: Error) {
        inFlight = false
        guard let error = error as? RpcError, error.code != "disconnected" else { return }
        Self.log.error("Audio stream RPC failed: \(error.code, privacy: .public)")
        if error.code == "timeout" || error.code == "invalid_reply" ||
            (error.code == "busy" && (retried || error.message == "audio_in stream already active")) {
            reconnect()
        }
    }
}

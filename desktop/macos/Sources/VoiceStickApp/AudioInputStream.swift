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
    private let deliver: (AudioStreamFrame) -> Void
    private var requested: Configuration?
    private var confirmationButtonDown = false
    private var desired: Configuration? {
        confirmationButtonDown && requested?.mode == .holdToTalk ? nil : requested
    }
    private var opening: Configuration?
    // Two 3 s RPC attempts span about 100 audio packets at the negotiated 60 ms cadence.
    private var earlyFrames: [AudioStreamFrame] = []
    private var active: Configuration?
    private var retryOpeningOnPress: (() -> Void)?
    private var retried = false
    private var inFlight = false
    private(set) var streamID: UInt16?
    var localFeedback: Bool { active?.localFeedback == true }

    init(send: @escaping Send, reconnect: @escaping () -> Void, deliver: @escaping (AudioStreamFrame) -> Void) {
        self.deliver = deliver
        self.send = send
        self.reconnect = reconnect
    }

    func set(_ configuration: Configuration?) {
        requested = configuration
        if desired != opening { earlyFrames.removeAll() }
        reconcile()
    }

    func consumeConfirmationPress() {
        confirmationButtonDown = true
        earlyFrames.removeAll()
        reconcile()
    }

    func primaryReleased() {
        guard confirmationButtonDown else { return }
        confirmationButtonDown = false
        reconcile()
    }

    func receive(_ frame: AudioStreamFrame) {
        if let opening, desired == opening {
            // stream_tx may deliver a whole utterance before control_tx supplies its stream ID.
            if earlyFrames.count >= 256 { earlyFrames.removeAll() }
            if frame.isStart || !earlyFrames.isEmpty { earlyFrames.append(frame) }
        } else if frame.streamID == streamID {
            // A late START from a closing stream can belong to the confirmation click.
            if frame.isStart && (inFlight || desired != active) { return }
            deliver(frame)
        } else if frame.isEnd && streamID == nil && opening == nil {
            deliver(frame)
        }
    }

    func closed(_ id: UInt16) {
        guard streamID == id else { return }
        active = nil
        streamID = nil
    }

    func primaryPressed() {
        if let retryOpeningOnPress, let opening, desired == opening, opening.mode == .holdToTalk {
            retryOpeningOnPress()
        } else {
            reconcile()
        }
    }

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
        opening = desired
        var params: [String: Any] = [
            "kind": "audio_in",
            "format": ["codec": "opus", "sample_rate": 16000, "channels": 1, "frame_ms": 60],
            "trigger": ["mode": desired.mode == .clickToTalk ? "button_toggle" : "button_hold", "button": "primary"],
            "reuse_matching": true
        ]
        if desired.localFeedback { params["local_display_feedback"] = true }
        if desired.mode == .holdToTalk {
            params["start_if_held"] = true
        }
        request("stream.start", params) { [weak self] result in
            guard let self else { return }
            self.opening = nil
            let frames = self.earlyFrames
            self.earlyFrames.removeAll()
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
                let matching = frames.filter { $0.streamID == id }.drop(while: { !$0.isStart })
                if !matching.isEmpty && self.desired == desired {
                    Self.log.notice("Recovered early audio, stream ID \(id, privacy: .public), frames \(matching.count, privacy: .public)")
                    for frame in matching {
                        guard self.desired == desired, self.streamID == id else { break }
                        self.deliver(frame)
                    }
                }
                self.reconcile()
            }
        }
    }

    private func request(_ method: String, _ params: [String: Any], completion: @escaping (Reply) -> Void) {
        retried = false
        var outstanding = 0
        var finished = false

        func attempt() {
            outstanding += 1
            send(method, params) { [weak self] result in
                guard let self, !finished else { return }
                outstanding -= 1
                if case .failure(let error) = result {
                    // A reply from the other copy can still bind the stream.
                    guard outstanding == 0 else { return }
                    if (error as? RpcError)?.code == "timeout", !self.retried {
                        Self.log.notice("Retrying timed-out audio RPC \(method, privacy: .public)")
                        self.retried = true
                        self.retryOpeningOnPress = nil
                        attempt()
                        return
                    }
                }
                finished = true
                self.retryOpeningOnPress = nil
                completion(result)
            }
        }

        if method == "stream.start" {
            retryOpeningOnPress = { [weak self] in
                guard let self else { return }
                self.retryOpeningOnPress = nil
                self.retried = true
                Self.log.notice("Retrying unacknowledged audio start on primary press")
                attempt()
            }
        }
        attempt()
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

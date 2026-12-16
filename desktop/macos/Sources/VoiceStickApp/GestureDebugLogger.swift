import AppKit
import Foundation

/// Records per-press 6-axis IMU frames, decoded audio RMS energy, and gesture state transitions
/// to daily JSONL files under `~/Library/Application Support/VoiceStick/GestureDebug/`
/// so false triggers and feel tuning can be analyzed offline.
final class GestureDebugLogger {
    static var defaultDirectory: URL {
        AppConfig.configDirectory.appendingPathComponent("GestureDebug", isDirectory: true)
    }

    var isEnabled: Bool
    private let directory: URL
    private let queue = DispatchQueue(label: "VoiceStickApp.GestureDebugLogger", qos: .utility)
    private var currentSessionID: String?
    private var sessionStartUptime: TimeInterval = 0
    private var fileHandle: FileHandle?
    private var currentFileDate: String?
    private let isoFormatter: ISO8601DateFormatter = {
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        return f
    }()
    private let dateFormatter: DateFormatter = {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd"
        f.locale = Locale(identifier: "en_US_POSIX")
        return f
    }()

    init(enabled: Bool, directory: URL = GestureDebugLogger.defaultDirectory) {
        self.isEnabled = enabled
        self.directory = directory
    }

    deinit {
        closeFileSync()
    }

    static func openLogsDirectory(_ directory: URL = defaultDirectory) {
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        NSWorkspace.shared.open(directory)
    }

    func beginSession(
        deviceID: String?,
        centerHalfDegrees: Double,
        stepDegrees: Double,
        hysteresisDegrees: Double,
        recoilIgnoreMs: Double
    ) {
        guard isEnabled else {
            currentSessionID = nil
            return
        }
        let sid = UUID().uuidString.prefix(8).lowercased()
        currentSessionID = String(sid)
        sessionStartUptime = ProcessInfo.processInfo.systemUptime
        let wallTime = isoFormatter.string(from: Date())
        writeJSON([
            "type": "session_start",
            "sid": currentSessionID!,
            "wall": wallTime,
            "t_ms": 0,
            "device": deviceID ?? "unknown",
            "cfg": [
                "mode": "horizontal_shake_1d",
                "center_half_deg": round1(centerHalfDegrees),
                "step_deg": round1(stepDegrees),
                "hyst_deg": round1(hysteresisDegrees),
                "recoil_ms": Int(recoilIgnoreMs.rounded()),
            ],
        ])
    }

    func logImu(
        deviceMs: UInt32,
        ax: Double, ay: Double, az: Double,
        gx: Double, gy: Double, gz: Double,
        update: GestureTracker.Update
    ) {
        guard isEnabled, let sid = currentSessionID else { return }
        let tMs = Int((ProcessInfo.processInfo.systemUptime - sessionStartUptime) * 1000.0)
        var obj: [String: Any] = [
            "type": "imu",
            "sid": sid,
            "t_ms": tMs,
            "dev_ms": deviceMs,
            "acc": [round3(ax), round3(ay), round3(az)],
            "gyr": [round1(gx), round1(gy), round1(gz)],
            "gmag": round1(update.gyroMagDps),
            "vec": [round1(update.vecDegX), 0.0],
            "phase": phaseName(update.phase),
        ]
        if let idx = update.selectedIndex {
            obj["sel"] = idx
        }
        writeJSON(obj)
    }

    func logAudio(opusBytes: Int, rms: Double, peak: Int, speechFrames: Int) {
        guard isEnabled, let sid = currentSessionID else { return }
        let tMs = Int((ProcessInfo.processInfo.systemUptime - sessionStartUptime) * 1000.0)
        writeJSON([
            "type": "audio",
            "sid": sid,
            "t_ms": tMs,
            "opus_bytes": opusBytes,
            "rms": Int(rms.rounded()),
            "peak": peak,
            "speech_frames": speechFrames,
        ])
    }

    func logEvent(_ name: String, detail: [String: Any] = [:]) {
        guard isEnabled, let sid = currentSessionID else { return }
        let tMs = Int((ProcessInfo.processInfo.systemUptime - sessionStartUptime) * 1000.0)
        var obj: [String: Any] = [
            "type": "event",
            "sid": sid,
            "t_ms": tMs,
            "name": name,
        ]
        for (k, v) in detail {
            obj[k] = v
        }
        writeJSON(obj)
    }

    func endSession(outcome: String, action: RadialGestureAction? = nil, partialCharCount: Int = 0) {
        guard let sid = currentSessionID else { return }
        currentSessionID = nil
        guard isEnabled else { return }
        let tMs = Int((ProcessInfo.processInfo.systemUptime - sessionStartUptime) * 1000.0)
        var obj: [String: Any] = [
            "type": "session_end",
            "sid": sid,
            "t_ms": tMs,
            "wall": isoFormatter.string(from: Date()),
            "outcome": outcome,
            "partial_chars": partialCharCount,
        ]
        if let action {
            obj["action"] = action.rawValue
        }
        writeJSON(obj)
    }

    private func writeJSON(_ dict: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: dict, options: []) else { return }
        var line = data
        line.append(0x0A) // '\n'
        queue.async { [weak self] in
            self?.appendLine(line)
        }
    }

    private func appendLine(_ line: Data) {
        let today = dateFormatter.string(from: Date())
        if currentFileDate != today || fileHandle == nil {
            closeFileSync()
            do {
                try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
                pruneOldLogs(keepDays: 7)
                let url = directory.appendingPathComponent("gesture-\(today).jsonl")
                if !FileManager.default.fileExists(atPath: url.path) {
                    FileManager.default.createFile(atPath: url.path, contents: nil)
                }
                let handle = try FileHandle(forWritingTo: url)
                try handle.seekToEnd()
                fileHandle = handle
                currentFileDate = today
            } catch {
                NSLog("GestureDebugLogger failed to open log: %@", error.localizedDescription)
                return
            }
        }
        do {
            try fileHandle?.write(contentsOf: line)
        } catch {
            NSLog("GestureDebugLogger failed to write line: %@", error.localizedDescription)
            closeFileSync()
        }
    }

    private func pruneOldLogs(keepDays: Int) {
        guard let files = try? FileManager.default.contentsOfDirectory(
            at: directory,
            includingPropertiesForKeys: [.contentModificationDateKey],
            options: [.skipsHiddenFiles]
        ) else { return }
        let cutoff = Date().addingTimeInterval(-Double(keepDays) * 86400.0)
        for url in files where url.pathExtension == "jsonl" {
            if let values = try? url.resourceValues(forKeys: [.contentModificationDateKey]),
               let modified = values.contentModificationDate,
               modified < cutoff {
                try? FileManager.default.removeItem(at: url)
            }
        }
    }

    private func closeFileSync() {
        try? fileHandle?.close()
        fileHandle = nil
        currentFileDate = nil
    }

    private func phaseName(_ phase: GestureTracker.Phase) -> String {
        switch phase {
        case .idle: return "idle"
        case .armed: return "armed"
        case .radial: return "radial"
        }
    }

    private func round1(_ v: Double) -> Double { (v * 10.0).rounded() / 10.0 }
    private func round2(_ v: Double) -> Double { (v * 100.0).rounded() / 100.0 }
    private func round3(_ v: Double) -> Double { (v * 1000.0).rounded() / 1000.0 }
}

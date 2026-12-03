import AVFoundation
import CoreAudio
import Foundation
import OSLog

protocol VirtualAudioRouting: AnyObject {
    func configure(deviceName: String, gain: Double)
    func prepare()
    func beginUtterance()
    func appendOpusFrame(_ payload: Data)
    func endUtterance()
    func flush()
    func stop()
}

/// Real-time-safe single-producer / single-consumer Float32 circular buffer
/// with optional utterance jitter pre-buffering and underrun accounting.
final class AudioRingBuffer {
    private let capacity: Int
    private let maxBufferedFrames: Int
    private var storage: [Float]
    private var readIndex = 0
    private var writeIndex = 0
    private var count = 0
    private var prebufferFrames = 0
    private var primed = true
    private var draining = false
    private var underrunCount = 0
    private var lock = os_unfair_lock()

    init(capacity: Int = 96_000, maxBufferedFrames: Int = 24_000) {
        precondition(capacity > 0)
        self.capacity = capacity
        self.maxBufferedFrames = min(capacity, max(1, maxBufferedFrames))
        self.storage = [Float](repeating: 0, count: capacity)
    }

    var availableFrames: Int {
        os_unfair_lock_lock(&lock)
        defer { os_unfair_lock_unlock(&lock) }
        return count
    }

    func beginUtterance(prebufferFrames: Int) {
        os_unfair_lock_lock(&lock)
        self.prebufferFrames = max(0, min(maxBufferedFrames, prebufferFrames))
        self.draining = false
        self.underrunCount = 0
        self.primed = (self.prebufferFrames == 0) || (count >= self.prebufferFrames)
        os_unfair_lock_unlock(&lock)
    }

    func markDraining() {
        os_unfair_lock_lock(&lock)
        draining = true
        if count > 0 {
            primed = true
        }
        os_unfair_lock_unlock(&lock)
    }

    func takeUnderrunCount() -> Int {
        os_unfair_lock_lock(&lock)
        defer { os_unfair_lock_unlock(&lock) }
        let value = underrunCount
        underrunCount = 0
        return value
    }

    func write(_ samples: UnsafeBufferPointer<Float>, gain: Float = 1.0) {
        guard !samples.isEmpty else { return }
        os_unfair_lock_lock(&lock)
        defer { os_unfair_lock_unlock(&lock) }

        let incoming = samples.count
        let startOffset: Int
        if incoming >= maxBufferedFrames {
            readIndex = 0
            writeIndex = 0
            count = 0
            startOffset = incoming - maxBufferedFrames
        } else {
            let overflow = (count + incoming) - maxBufferedFrames
            if overflow > 0 {
                readIndex = (readIndex + overflow) % capacity
                count -= overflow
            }
            startOffset = 0
        }

        for index in startOffset..<incoming {
            let scaled = samples[index] * gain
            storage[writeIndex] = max(-1.0, min(1.0, scaled))
            writeIndex += 1
            if writeIndex == capacity { writeIndex = 0 }
            count += 1
        }

        if !primed && count >= prebufferFrames {
            primed = true
        }
    }

    @discardableResult
    func read(into destination: UnsafeMutablePointer<Float>, count requested: Int) -> Int {
        guard requested > 0 else { return 0 }
        os_unfair_lock_lock(&lock)
        if !primed {
            os_unfair_lock_unlock(&lock)
            destination.update(repeating: 0, count: requested)
            return 0
        }
        let toRead = min(count, requested)
        if toRead > 0 {
            let firstPart = min(toRead, capacity - readIndex)
            storage.withUnsafeBufferPointer { buffer in
                guard let base = buffer.baseAddress else { return }
                destination.update(from: base.advanced(by: readIndex), count: firstPart)
                let secondPart = toRead - firstPart
                if secondPart > 0 {
                    destination.advanced(by: firstPart).update(from: base, count: secondPart)
                }
            }
            readIndex = (readIndex + toRead) % capacity
            count -= toRead
        }
        if toRead < requested && !draining && prebufferFrames > 0 {
            underrunCount += 1
        }
        os_unfair_lock_unlock(&lock)

        if toRead < requested {
            destination.advanced(by: toRead).update(repeating: 0, count: requested - toRead)
        }
        return toRead
    }

    func clear() {
        os_unfair_lock_lock(&lock)
        readIndex = 0
        writeIndex = 0
        count = 0
        prebufferFrames = 0
        primed = true
        draining = false
        underrunCount = 0
        os_unfair_lock_unlock(&lock)
    }
}

/// Decodes raw 60 ms VoiceStick BLE Opus frames into 48 kHz mono Float32 PCM.
final class RawOpusPCMDecoder {
    static let sampleRate = 48_000
    static let framesPerPacket = 2_880 // 60 ms at 48 kHz

    private let converter: AVAudioConverter
    private let input: AVAudioCompressedBuffer
    private let output: AVAudioPCMBuffer

    init() throws {
        var source = AudioStreamBasicDescription(
            mSampleRate: Double(Self.sampleRate),
            mFormatID: kAudioFormatOpus,
            mFormatFlags: 0,
            mBytesPerPacket: 0,
            mFramesPerPacket: UInt32(Self.framesPerPacket),
            mBytesPerFrame: 0,
            mChannelsPerFrame: 1,
            mBitsPerChannel: 0,
            mReserved: 0
        )
        guard let opus = AVAudioFormat(streamDescription: &source),
              let pcm = AVAudioFormat(
                  commonFormat: .pcmFormatFloat32,
                  sampleRate: Double(Self.sampleRate),
                  channels: 1,
                  interleaved: false
              ),
              let converter = AVAudioConverter(from: opus, to: pcm),
              let output = AVAudioPCMBuffer(pcmFormat: pcm, frameCapacity: UInt32(Self.framesPerPacket * 2))
        else {
            throw DecodeError.unavailable
        }
        self.converter = converter
        self.input = AVAudioCompressedBuffer(format: opus, packetCapacity: 1, maximumPacketSize: 1_024)
        self.output = output
    }

    func reset() {
        converter.reset()
    }

    func decode(_ packet: Data) throws -> [Float] {
        guard !packet.isEmpty, packet.count <= Int(input.maximumPacketSize) else {
            throw DecodeError.invalidPacket
        }
        input.packetCount = 1
        input.byteLength = UInt32(packet.count)
        packet.copyBytes(to: input.data.assumingMemoryBound(to: UInt8.self), count: packet.count)
        input.packetDescriptions?.pointee = AudioStreamPacketDescription(
            mStartOffset: 0,
            mVariableFramesInPacket: 0,
            mDataByteSize: UInt32(packet.count)
        )

        output.frameLength = 0
        var providedInput = false
        var error: NSError?
        let status = converter.convert(to: output, error: &error) { [input] _, inputStatus in
            if providedInput {
                inputStatus.pointee = .noDataNow
                return nil
            }
            providedInput = true
            inputStatus.pointee = .haveData
            return input
        }
        if let error { throw error }
        guard status != .error, let samples = output.floatChannelData?[0] else {
            throw DecodeError.failed
        }
        let frameCount = Int(output.frameLength)
        guard frameCount > 0 else { return [] }
        return Array(UnsafeBufferPointer(start: samples, count: frameCount))
    }

    enum DecodeError: LocalizedError {
        case unavailable
        case invalidPacket
        case failed

        var errorDescription: String? {
            switch self {
            case .unavailable:
                return "Could not initialize CoreAudio Opus decoder."
            case .invalidPacket:
                return "Invalid raw Opus packet size."
            case .failed:
                return "CoreAudio failed to decode Opus packet."
            }
        }
    }
}

enum CoreAudioDeviceDiscovery {
    struct OutputDevice: Equatable {
        let id: AudioDeviceID
        let name: String
        let outputChannels: Int
    }

    static func outputDevices() -> [OutputDevice] {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var dataSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(
            AudioObjectID(kAudioObjectSystemObject),
            &propertyAddress,
            0,
            nil,
            &dataSize
        ) == noErr, dataSize > 0 else {
            return []
        }

        let deviceCount = Int(dataSize) / MemoryLayout<AudioDeviceID>.size
        var deviceIDs = [AudioDeviceID](repeating: 0, count: deviceCount)
        guard AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &propertyAddress,
            0,
            nil,
            &dataSize,
            &deviceIDs
        ) == noErr else {
            return []
        }

        return deviceIDs.compactMap { deviceID in
            let channels = outputChannelCount(for: deviceID)
            guard channels > 0, let name = deviceName(for: deviceID) else { return nil }
            return OutputDevice(id: deviceID, name: name, outputChannels: channels)
        }
    }

    static func findOutputDevice(matching query: String) -> OutputDevice? {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let devices = outputDevices()
        if let exact = devices.first(where: { $0.name.caseInsensitiveCompare(trimmed) == .orderedSame }) {
            return exact
        }
        return devices.first { $0.name.localizedCaseInsensitiveContains(trimmed) }
    }

    private static func outputChannelCount(for deviceID: AudioDeviceID) -> Int {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreamConfiguration,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var dataSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(deviceID, &address, 0, nil, &dataSize) == noErr,
              dataSize > 0 else {
            return 0
        }
        let rawBuffer = UnsafeMutableRawPointer.allocate(
            byteCount: Int(dataSize),
            alignment: MemoryLayout<AudioBufferList>.alignment
        )
        defer { rawBuffer.deallocate() }
        let bufferList = rawBuffer.assumingMemoryBound(to: AudioBufferList.self)
        guard AudioObjectGetPropertyData(deviceID, &address, 0, nil, &dataSize, bufferList) == noErr else {
            return 0
        }
        let buffers = UnsafeMutableAudioBufferListPointer(bufferList)
        return buffers.reduce(0) { $0 + Int($1.mNumberChannels) }
    }

    private static func deviceName(for deviceID: AudioDeviceID) -> String? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioObjectPropertyName,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var name: Unmanaged<CFString>?
        var dataSize = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(deviceID, &address, 0, nil, &dataSize, &name) == noErr else {
            return nil
        }
        return name?.takeRetainedValue() as String?
    }
}

/// Decodes VoiceStick BLE Opus frames and streams them to a chosen macOS virtual audio output device
/// (such as BlackHole 2ch) without changing the system's default output speaker.
/// Starts the CoreAudio engine on demand and stops it after idle timeout so macOS sleep is not blocked.
final class VirtualAudioOutput: VirtualAudioRouting {
    private static let log = Logger(subsystem: "app.voicestick.mac", category: "virtual-audio")
    private static let idleStopDelaySeconds: TimeInterval = 10.0

    private let queue = DispatchQueue(label: "app.voicestick.virtual-audio", qos: .userInteractive)
    private let ringBuffer = AudioRingBuffer()
    private var decoder: RawOpusPCMDecoder?
    private var engine: AVAudioEngine?
    private var activeDeviceID: AudioDeviceID?
    private var targetDeviceName = ""
    private var gain: Float = 1.0
    private var configChangeObserver: NSObjectProtocol?
    private var idleStopWorkItem: DispatchWorkItem?
    private var lastMissingDeviceLogTime: TimeInterval = 0

    // Per-utterance raw PCM diagnostics
    private var utterancePackets = 0
    private var rawPeak: Float = 0
    private var outputPeak: Float = 0
    private var rawSumSquares: Double = 0
    private var rawSampleCount = 0

    deinit {
        idleStopWorkItem?.cancel()
        if let observer = configChangeObserver {
            NotificationCenter.default.removeObserver(observer)
        }
        engine?.stop()
    }

    func configure(deviceName: String, gain: Double) {
        let normalizedName = deviceName.trimmingCharacters(in: .whitespacesAndNewlines)
        let clampedGain = Float(max(0.0, min(8.0, gain)))
        queue.async { [weak self] in
            guard let self else { return }
            let nameChanged = self.targetDeviceName != normalizedName
            self.targetDeviceName = normalizedName
            self.gain = clampedGain
            if normalizedName.isEmpty || nameChanged {
                self.stopEngineLocked()
            }
            if !normalizedName.isEmpty {
                self.logDeviceAvailabilityLocked()
            }
        }
    }

    func prepare() {
        queue.async { [weak self] in
            self?.logDeviceAvailabilityLocked()
        }
    }

    func beginUtterance() {
        queue.async { [weak self] in
            guard let self else { return }
            self.cancelIdleStopLocked()
            self.resetUtteranceStatsLocked()
            self.ringBuffer.beginUtterance(prebufferFrames: RawOpusPCMDecoder.framesPerPacket)
            self.ensureEngineRunningLocked()
            self.decoder?.reset()
        }
    }

    func appendOpusFrame(_ payload: Data) {
        guard !payload.isEmpty else { return }
        queue.async { [weak self] in
            guard let self, !self.targetDeviceName.isEmpty else { return }
            self.cancelIdleStopLocked()
            if self.engine?.isRunning != true {
                self.ensureEngineRunningLocked()
            }
            do {
                if self.decoder == nil {
                    self.decoder = try RawOpusPCMDecoder()
                }
                guard let decoder = self.decoder else { return }
                let samples = try decoder.decode(payload)
                self.recordStatsLocked(samples: samples, gain: self.gain)
                samples.withUnsafeBufferPointer { buffer in
                    self.ringBuffer.write(buffer, gain: self.gain)
                }
            } catch {
                Self.log.error("Failed to decode Opus frame for virtual audio: \(error.localizedDescription, privacy: .public)")
            }
        }
    }

    func endUtterance() {
        queue.async { [weak self] in
            guard let self else { return }
            self.ringBuffer.markDraining()
            self.logUtteranceStatsLocked()
            self.scheduleIdleStopLocked()
        }
    }

    func flush() {
        ringBuffer.clear()
        queue.async { [weak self] in
            guard let self else { return }
            self.resetUtteranceStatsLocked()
            self.decoder?.reset()
            self.scheduleIdleStopLocked(after: 2.0)
        }
    }

    func stop() {
        ringBuffer.clear()
        queue.async { [weak self] in
            guard let self else { return }
            self.resetUtteranceStatsLocked()
            self.stopEngineLocked()
        }
    }

    private func recordStatsLocked(samples: [Float], gain: Float) {
        guard !samples.isEmpty else { return }
        utterancePackets += 1
        var localPeak = rawPeak
        var sumSq = rawSumSquares
        for sample in samples {
            let absSample = abs(sample)
            if absSample > localPeak { localPeak = absSample }
            let d = Double(sample)
            sumSq += d * d
        }
        rawPeak = localPeak
        outputPeak = min(1.0, localPeak * gain)
        rawSumSquares = sumSq
        rawSampleCount += samples.count
    }

    private func resetUtteranceStatsLocked() {
        utterancePackets = 0
        rawPeak = 0
        outputPeak = 0
        rawSumSquares = 0
        rawSampleCount = 0
    }

    private func logUtteranceStatsLocked() {
        guard utterancePackets > 0, rawSampleCount > 0 else { return }
        let rms = sqrt(rawSumSquares / Double(rawSampleCount))
        let rawPeakDb = Self.dbfs(Double(rawPeak))
        let rawRmsDb = Self.dbfs(rms)
        let outPeakDb = Self.dbfs(Double(outputPeak))
        let durationMs = Int(Double(rawSampleCount) * 1_000.0 / Double(RawOpusPCMDecoder.sampleRate))
        let underruns = ringBuffer.takeUnderrunCount()
        Self.log.notice(
            "Virtual audio utterance packets=\(self.utterancePackets, privacy: .public) duration_ms=\(durationMs, privacy: .public) raw_peak_dbfs=\(rawPeakDb, format: .fixed(precision: 1), privacy: .public) raw_rms_dbfs=\(rawRmsDb, format: .fixed(precision: 1), privacy: .public) out_peak_dbfs=\(outPeakDb, format: .fixed(precision: 1), privacy: .public) gain=\(self.gain, format: .fixed(precision: 2), privacy: .public) underruns=\(underruns, privacy: .public)"
        )
        resetUtteranceStatsLocked()
    }

    private static func dbfs(_ linear: Double) -> Double {
        guard linear > 1e-6 else { return -120.0 }
        return 20.0 * log10(linear)
    }

    private func logDeviceAvailabilityLocked() {
        guard !targetDeviceName.isEmpty else { return }
        if let device = CoreAudioDeviceDiscovery.findOutputDevice(matching: targetDeviceName) {
            Self.log.info("Virtual audio device matched '\(device.name, privacy: .public)' (id=\(device.id, privacy: .public), ch=\(device.outputChannels, privacy: .public))")
        } else {
            let now = ProcessInfo.processInfo.systemUptime
            if now - lastMissingDeviceLogTime > 10 {
                lastMissingDeviceLogTime = now
                let available = CoreAudioDeviceDiscovery.outputDevices().map(\.name).joined(separator: ", ")
                Self.log.error("Virtual audio device '\(self.targetDeviceName, privacy: .public)' not found. Available outputs: [\(available, privacy: .public)]")
            }
        }
    }

    private func scheduleIdleStopLocked(after delay: TimeInterval = idleStopDelaySeconds) {
        idleStopWorkItem?.cancel()
        let workItem = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.idleStopWorkItem = nil
            self.stopEngineLocked()
            Self.log.info("Virtual audio engine stopped after idle timeout")
        }
        idleStopWorkItem = workItem
        queue.asyncAfter(deadline: .now() + delay, execute: workItem)
    }

    private func cancelIdleStopLocked() {
        idleStopWorkItem?.cancel()
        idleStopWorkItem = nil
    }

    private func ensureEngineRunningLocked() {
        guard !targetDeviceName.isEmpty else { return }
        guard let device = CoreAudioDeviceDiscovery.findOutputDevice(matching: targetDeviceName) else {
            logDeviceAvailabilityLocked()
            return
        }

        if let engine, engine.isRunning, activeDeviceID == device.id {
            return
        }

        stopEngineLocked()

        let engine = AVAudioEngine()
        guard let outputUnit = engine.outputNode.audioUnit else {
            Self.log.error("Virtual audio: output audio unit unavailable")
            return
        }

        var deviceID = device.id
        let status = AudioUnitSetProperty(
            outputUnit,
            kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global,
            0,
            &deviceID,
            UInt32(MemoryLayout<AudioDeviceID>.size)
        )
        guard status == noErr else {
            Self.log.error("Virtual audio: failed to bind device '\(device.name, privacy: .public)' (OSStatus=\(status, privacy: .public))")
            return
        }

        guard let sourceFormat = AVAudioFormat(
            standardFormatWithSampleRate: Double(RawOpusPCMDecoder.sampleRate),
            channels: 2
        ) else {
            Self.log.error("Virtual audio: failed to create source audio format")
            return
        }

        let buffer = ringBuffer
        let sourceNode = AVAudioSourceNode(format: sourceFormat) { _, _, frameCount, audioBufferList -> OSStatus in
            let requestedFrames = Int(frameCount)
            let abl = UnsafeMutableAudioBufferListPointer(audioBufferList)
            guard let firstBuffer = abl.first,
                  let firstPtr = firstBuffer.mData?.assumingMemoryBound(to: Float.self)
            else {
                return noErr
            }
            let firstCapacity = Int(firstBuffer.mDataByteSize) / MemoryLayout<Float>.size
            let frames = min(requestedFrames, firstCapacity)
            guard frames > 0 else { return noErr }
            buffer.read(into: firstPtr, count: frames)
            for channelIndex in 1..<abl.count {
                let channelBuffer = abl[channelIndex]
                let channelCapacity = Int(channelBuffer.mDataByteSize) / MemoryLayout<Float>.size
                let copyCount = min(frames, channelCapacity)
                if copyCount > 0, let channelPtr = channelBuffer.mData?.assumingMemoryBound(to: Float.self) {
                    channelPtr.update(from: firstPtr, count: copyCount)
                }
            }
            return noErr
        }

        engine.attach(sourceNode)
        engine.connect(sourceNode, to: engine.mainMixerNode, format: sourceFormat)
        engine.connect(engine.mainMixerNode, to: engine.outputNode, format: nil)
        engine.prepare()

        do {
            try engine.start()
            self.engine = engine
            self.activeDeviceID = device.id
            self.configChangeObserver = NotificationCenter.default.addObserver(
                forName: .AVAudioEngineConfigurationChange,
                object: engine,
                queue: nil
            ) { [weak self] _ in
                self?.queue.async { [weak self] in
                    guard let self, self.engine != nil else { return }
                    Self.log.notice("Virtual audio configuration changed; restarting engine")
                    self.stopEngineLocked()
                    self.ensureEngineRunningLocked()
                }
            }
            Self.log.notice(
                "Virtual audio engine started on '\(device.name, privacy: .public)' (id=\(device.id, privacy: .public), ch=\(device.outputChannels, privacy: .public))"
            )
        } catch {
            Self.log.error("Virtual audio failed to start engine on '\(device.name, privacy: .public)': \(error.localizedDescription, privacy: .public)")
        }
    }

    private func stopEngineLocked() {
        cancelIdleStopLocked()
        if let observer = configChangeObserver {
            NotificationCenter.default.removeObserver(observer)
            configChangeObserver = nil
        }
        engine?.stop()
        engine = nil
        activeDeviceID = nil
    }
}

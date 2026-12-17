import AVFoundation
import Foundation

final class OpusPCMDecoder {
    static let sampleRate = 24_000

    private let converter: AVAudioConverter
    private let input: AVAudioCompressedBuffer
    private let output: AVAudioPCMBuffer

    init() throws {
        let framesPerPacket = 1_440
        var source = AudioStreamBasicDescription(
            mSampleRate: Double(Self.sampleRate),
            mFormatID: kAudioFormatOpus,
            mFormatFlags: 0,
            mBytesPerPacket: 0,
            mFramesPerPacket: UInt32(framesPerPacket),
            mBytesPerFrame: 0,
            mChannelsPerFrame: 1,
            mBitsPerChannel: 0,
            mReserved: 0
        )
        guard let opus = AVAudioFormat(streamDescription: &source),
              let pcm = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: Double(Self.sampleRate),
                                      channels: 1, interleaved: true),
              let converter = AVAudioConverter(from: opus, to: pcm),
              let output = AVAudioPCMBuffer(pcmFormat: pcm, frameCapacity: UInt32(framesPerPacket * 2))
        else { throw DecodeError.unavailable }
        self.converter = converter
        self.input = AVAudioCompressedBuffer(format: opus, packetCapacity: 1, maximumPacketSize: 4_096)
        self.output = output
    }

    func decode(_ chunk: Data) throws -> Data {
        var pcm = Data()
        for packet in try Self.extractPackets(from: chunk) {
            if !packet.starts(with: "OpusHead".utf8), !packet.starts(with: "OpusTags".utf8) {
                pcm.append(try decodePacket(packet))
            }
        }
        return pcm
    }

    static func extractPackets(from chunk: Data) throws -> [Data] {
        var packets: [Data] = []
        var pending = Data()
        var index = chunk.startIndex
        while index < chunk.endIndex {
            let tableStart = index + 27
            guard tableStart <= chunk.endIndex, chunk[index..<(index + 4)].elementsEqual("OggS".utf8)
            else { throw DecodeError.invalidPage }
            let headerType = chunk[index + 5]
            let isContinuation = (headerType & 0x01) != 0
            if !isContinuation && !pending.isEmpty {
                pending.removeAll(keepingCapacity: true)
            }
            let segmentCount = Int(chunk[index + 26])
            let tableEnd = tableStart + segmentCount
            guard tableEnd <= chunk.endIndex else { throw DecodeError.invalidPage }
            if segmentCount == 0 {
                index = tableEnd
                continue
            }
            var dataCursor = tableEnd
            for segIdx in tableStart..<tableEnd {
                let segLen = Int(chunk[segIdx])
                let segEnd = dataCursor + segLen
                guard segEnd <= chunk.endIndex else { throw DecodeError.invalidPage }
                pending.append(chunk[dataCursor..<segEnd])
                dataCursor = segEnd
                if segLen < 255 {
                    if !pending.isEmpty {
                        packets.append(pending)
                        pending = Data()
                    }
                }
            }
            index = dataCursor
        }
        return packets
    }

    private func decodePacket(_ packet: Data) throws -> Data {
        guard packet.count <= Int(input.maximumPacketSize) else { throw DecodeError.invalidPage }
        input.packetCount = 1
        input.byteLength = UInt32(packet.count)
        packet.copyBytes(to: input.data.assumingMemoryBound(to: UInt8.self), count: packet.count)
        input.packetDescriptions?.pointee = AudioStreamPacketDescription(
            mStartOffset: 0, mVariableFramesInPacket: 0, mDataByteSize: UInt32(packet.count)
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
        guard status != .error, let samples = output.int16ChannelData?[0] else { throw DecodeError.failed }
        return Data(bytes: samples, count: Int(output.frameLength) * MemoryLayout<Int16>.size)
    }

    private enum DecodeError: LocalizedError {
        case unavailable
        case invalidPage
        case failed

        var errorDescription: String? {
            switch self {
            case .unavailable: return "The Mac could not initialize the Opus decoder."
            case .invalidPage: return "VoiceStick sent an invalid Ogg Opus page."
            case .failed: return "The Mac could not decode VoiceStick audio."
            }
        }
    }
}

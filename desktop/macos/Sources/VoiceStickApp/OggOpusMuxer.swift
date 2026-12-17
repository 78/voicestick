import Foundation

final class OggOpusMuxer {
    private let sampleRate: Int
    private let channels: Int
    private var wroteHeaders = false
    private var sequence: UInt32 = 0
    private var granulePosition: UInt64 = 0
    private let serial: UInt32 = 0x5653544B

    init(sampleRate: Int, channels: Int) {
        self.sampleRate = sampleRate
        self.channels = channels
    }

    func reset() {
        wroteHeaders = false
        sequence = 0
        granulePosition = 0
    }

    func append(opusPayload: Data, isLast: Bool) -> Data {
        if opusPayload.isEmpty {
            return isLast ? finish() : Data()
        }

        var out = Data()
        if !wroteHeaders {
            out.append(makePages(packet: opusHead(), granule: 0, headerType: 0x02))
            out.append(makePages(packet: opusTags(), granule: 0, headerType: 0x00))
            wroteHeaders = true
        }

        granulePosition += UInt64(960 * 48_000 / sampleRate)
        out.append(makePages(packet: opusPayload, granule: granulePosition, headerType: isLast ? 0x04 : 0x00))
        return out
    }

    func finish() -> Data {
        var out = Data()
        if !wroteHeaders {
            out.append(makePages(packet: opusHead(), granule: 0, headerType: 0x02))
            out.append(makePages(packet: opusTags(), granule: 0, headerType: 0x00))
            wroteHeaders = true
        }
        out.append(makeEmptyPage(granule: granulePosition, headerType: 0x04))
        return out
    }

    private func opusHead() -> Data {
        var data = Data("OpusHead".utf8)
        data.append(1)
        data.append(UInt8(channels))
        data.append(contentsOf: UInt16(312).littleEndianBytes)
        data.append(contentsOf: UInt32(sampleRate).littleEndianBytes)
        data.append(contentsOf: UInt16(0).littleEndianBytes)
        data.append(0)
        return data
    }

    private func opusTags() -> Data {
        let vendor = Data("VoiceStick".utf8)
        var data = Data("OpusTags".utf8)
        data.append(contentsOf: UInt32(vendor.count).littleEndianBytes)
        data.append(vendor)
        data.append(contentsOf: UInt32(0).littleEndianBytes)
        return data
    }

    private func makePages(packet: Data, granule: UInt64, headerType: UInt8) -> Data {
        // RFC 3533 §6: each packet is laced into segments of 255 bytes terminated by a
        // segment < 255 (including a trailing 0 when packet.count is a multiple of 255).
        let fullSegments = packet.count / 255
        let trailingSegment = UInt8(packet.count % 255)
        var lacing = [UInt8](repeating: 255, count: fullSegments)
        lacing.append(trailingSegment)

        var out = Data()
        var segOffset = 0
        var byteOffset = packet.startIndex
        let eosBit: UInt8 = headerType & 0x04
        let baseHeaderType: UInt8 = headerType & ~0x04

        while segOffset < lacing.count {
            let chunkCount = min(255, lacing.count - segOffset)
            let isFirstPage = segOffset == 0
            let isFinalPage = (segOffset + chunkCount) == lacing.count
            let pageSegments = lacing[segOffset..<(segOffset + chunkCount)]
            let payloadLength = pageSegments.reduce(0) { $0 + Int($1) }
            let nextByteOffset = byteOffset + payloadLength

            var pageHeaderType: UInt8 = isFirstPage ? baseHeaderType : 0x01
            if isFinalPage {
                pageHeaderType |= eosBit
            }
            let pageGranule: UInt64 = isFinalPage ? granule : ~UInt64(0)

            var page = Data()
            page.reserveCapacity(27 + chunkCount + payloadLength)
            page.append(Data("OggS".utf8))
            page.append(0)
            page.append(pageHeaderType)
            page.append(contentsOf: pageGranule.littleEndianBytes)
            page.append(contentsOf: serial.littleEndianBytes)
            page.append(contentsOf: sequence.littleEndianBytes)
            page.append(contentsOf: UInt32(0).littleEndianBytes)
            page.append(UInt8(chunkCount))
            page.append(contentsOf: pageSegments)
            page.append(packet[byteOffset..<nextByteOffset])

            let crc = OggCRC.checksum(page)
            page.replaceSubrange(22..<26, with: crc.littleEndianBytes)
            sequence += 1
            out.append(page)

            segOffset += chunkCount
            byteOffset = nextByteOffset
        }

        return out
    }

    private func makeEmptyPage(granule: UInt64, headerType: UInt8) -> Data {
        var page = Data()
        page.append(Data("OggS".utf8))
        page.append(0)
        page.append(headerType)
        page.append(contentsOf: granule.littleEndianBytes)
        page.append(contentsOf: serial.littleEndianBytes)
        page.append(contentsOf: sequence.littleEndianBytes)
        page.append(contentsOf: UInt32(0).littleEndianBytes)
        page.append(0)

        let crc = OggCRC.checksum(page)
        page.replaceSubrange(22..<26, with: crc.littleEndianBytes)
        sequence += 1
        return page
    }
}

private extension FixedWidthInteger {
    var littleEndianBytes: [UInt8] {
        withUnsafeBytes(of: self.littleEndian) { Array($0) }
    }
}

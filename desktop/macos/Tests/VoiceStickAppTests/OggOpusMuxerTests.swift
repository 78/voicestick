import Foundation
import XCTest
@testable import VoiceStickApp

final class OggOpusMuxerTests: XCTestCase {
    private struct ParsedPage {
        let headerType: UInt8
        let granule: UInt64
        let sequence: UInt32
        let segments: [UInt8]
        let payload: Data
        let crcValid: Bool
    }

    private func parsePages(_ data: Data) throws -> [ParsedPage] {
        var pages: [ParsedPage] = []
        var idx = data.startIndex
        while idx < data.endIndex {
            XCTAssertGreaterThanOrEqual(data.endIndex - idx, 27)
            XCTAssertEqual(Data(data[idx..<(idx + 4)]), Data("OggS".utf8))
            let headerType = data[idx + 5]
            let granule = data[(idx + 6)..<(idx + 14)].withUnsafeBytes { $0.loadUnaligned(as: UInt64.self) }.littleEndian
            let sequence = data[(idx + 18)..<(idx + 22)].withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }.littleEndian
            let storedCRC = data[(idx + 22)..<(idx + 26)].withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }.littleEndian
            let segCount = Int(data[idx + 26])
            let tableStart = idx + 27
            let tableEnd = tableStart + segCount
            let segments = Array(data[tableStart..<tableEnd])
            let payloadLen = segments.reduce(0) { $0 + Int($1) }
            let pageEnd = tableEnd + payloadLen
            var zeroed = Data(data[idx..<pageEnd])
            zeroed.replaceSubrange(22..<26, with: [0, 0, 0, 0])
            let computedCRC = OggCRC.checksum(zeroed)
            pages.append(ParsedPage(
                headerType: headerType,
                granule: granule,
                sequence: sequence,
                segments: segments,
                payload: Data(data[tableEnd..<pageEnd]),
                crcValid: storedCRC == computedCRC
            ))
            idx = pageEnd
        }
        return pages
    }

    func testMultiSegmentAndExact255BytePacketsRoundTrip() throws {
        let muxer = OggOpusMuxer(sampleRate: 16_000, channels: 1)

        let p255 = Data((0..<255).map { UInt8($0 & 0xFF) })
        let p300 = Data((0..<300).map { UInt8(($0 &* 7) & 0xFF) })
        let p600 = Data((0..<600).map { UInt8(($0 &* 13) & 0xFF) })

        let chunk1 = muxer.append(opusPayload: p255, isLast: false)
        let chunk2 = muxer.append(opusPayload: p300, isLast: false)
        let chunk3 = muxer.append(opusPayload: p600, isLast: true)

        let pages1 = try parsePages(chunk1)
        // OpusHead + OpusTags + p255
        XCTAssertEqual(pages1.count, 3)
        XCTAssertTrue(pages1.allSatisfy(\.crcValid))
        XCTAssertEqual(pages1[2].segments, [255, 0])
        XCTAssertEqual(pages1[2].payload, p255)

        let pages2 = try parsePages(chunk2)
        XCTAssertEqual(pages2.count, 1)
        XCTAssertTrue(pages2[0].crcValid)
        XCTAssertEqual(pages2[0].segments, [255, 45])
        XCTAssertEqual(pages2[0].payload, p300)

        let pages3 = try parsePages(chunk3)
        XCTAssertEqual(pages3.count, 1)
        XCTAssertTrue(pages3[0].crcValid)
        XCTAssertEqual(pages3[0].headerType, 0x04)
        XCTAssertEqual(pages3[0].segments, [255, 255, 90])
        XCTAssertEqual(pages3[0].payload, p600)

        // Verify OpusPCMDecoder extracts all 5 packets (OpusHead, OpusTags, p255, p300, p600) cleanly
        var combined = Data()
        combined.append(chunk1)
        combined.append(chunk2)
        combined.append(chunk3)
        let extracted = try OpusPCMDecoder.extractPackets(from: combined)
        XCTAssertEqual(extracted.count, 5)
        XCTAssertEqual(extracted[2], p255)
        XCTAssertEqual(extracted[3], p300)
        XCTAssertEqual(extracted[4], p600)
    }

    func testOversizedPacketSpansContinuationPagesWithoutCrashing() throws {
        let muxer = OggOpusMuxer(sampleRate: 16_000, channels: 1)
        let huge = Data((0..<70_000).map { UInt8($0 & 0xFF) })

        let chunk = muxer.append(opusPayload: huge, isLast: true)
        let pages = try parsePages(chunk)
        // OpusHead + OpusTags + 2 pages for 70_000 bytes (275 segments = 255 + 20)
        XCTAssertEqual(pages.count, 4)
        XCTAssertTrue(pages.allSatisfy(\.crcValid))
        XCTAssertEqual(pages[2].headerType, 0x00)
        XCTAssertEqual(pages[2].granule, ~UInt64(0))
        XCTAssertEqual(pages[2].segments.count, 255)
        XCTAssertEqual(pages[3].headerType, 0x05) // continuation (0x01) | EOS (0x04)
        XCTAssertEqual(pages[3].granule, 2_880)
        XCTAssertEqual(pages[3].segments.count, 20)

        let extracted = try OpusPCMDecoder.extractPackets(from: chunk)
        XCTAssertEqual(extracted.count, 3)
        XCTAssertEqual(extracted[2], huge)
    }

    func testEmptyPayloadDoesNotCrash() throws {
        let muxer = OggOpusMuxer(sampleRate: 16_000, channels: 1)
        XCTAssertTrue(muxer.append(opusPayload: Data(), isLast: false).isEmpty)
        let eos = muxer.append(opusPayload: Data(), isLast: true)
        let pages = try parsePages(eos)
        XCTAssertEqual(pages.count, 3)
        XCTAssertEqual(pages[2].headerType, 0x04)
        XCTAssertEqual(pages[2].segments, [])
    }
}

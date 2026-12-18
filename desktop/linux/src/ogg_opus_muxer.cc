#include "ogg_opus_muxer.h"
#include "ogg_crc.h"

#include <algorithm>
#include <stdexcept>

namespace voicestick {

OggOpusMuxer::OggOpusMuxer(int sample_rate, int channels)
    : sample_rate_(sample_rate), channels_(channels) {}

void OggOpusMuxer::Reset() {
    wrote_headers_ = false;
    sequence_ = 0;
    granule_position_ = 0;
}

ByteVector OggOpusMuxer::Append(std::span<const std::uint8_t> opus_payload, bool is_last) {
    if (opus_payload.empty()) {
        return is_last ? Finish() : ByteVector{};
    }
    ByteVector out;
    if (!wrote_headers_) {
        auto head = MakePage(OpusHead(), 0, 0x02);
        auto tags = MakePage(OpusTags(), 0, 0x00);
        out.insert(out.end(), head.begin(), head.end());
        out.insert(out.end(), tags.begin(), tags.end());
        wrote_headers_ = true;
    }
    granule_position_ += static_cast<std::uint64_t>(960 * 48000 / sample_rate_);
    auto page = MakePage(opus_payload, granule_position_, is_last ? 0x04 : 0x00);
    out.insert(out.end(), page.begin(), page.end());
    return out;
}

ByteVector OggOpusMuxer::Finish() {
    ByteVector out;
    if (!wrote_headers_) {
        auto head = MakePage(OpusHead(), 0, 0x02);
        auto tags = MakePage(OpusTags(), 0, 0x00);
        out.insert(out.end(), head.begin(), head.end());
        out.insert(out.end(), tags.begin(), tags.end());
        wrote_headers_ = true;
    }
    auto page = MakeEmptyPage(granule_position_, 0x04);
    out.insert(out.end(), page.begin(), page.end());
    return out;
}

ByteVector OggOpusMuxer::OpusHead() const {
    ByteVector data;
    AppendAscii(data, "OpusHead");
    data.push_back(1);
    data.push_back(static_cast<std::uint8_t>(channels_));
    AppendLe16(data, 312);
    AppendLe32(data, static_cast<std::uint32_t>(sample_rate_));
    AppendLe16(data, 0);
    data.push_back(0);
    return data;
}

ByteVector OggOpusMuxer::OpusTags() {
    ByteVector data;
    AppendAscii(data, "OpusTags");
    AppendLe32(data, 10);
    AppendAscii(data, "VoiceStick");
    AppendLe32(data, 0);
    return data;
}

ByteVector OggOpusMuxer::MakePage(std::span<const std::uint8_t> packet, std::uint64_t granule, std::uint8_t header_type) {
    // RFC 3533 section 6: lace into 255-byte segments terminated by a segment < 255
    // (including a trailing 0 when packet.size() is an exact multiple of 255).
    const std::size_t full_segments = packet.size() / 255;
    const auto trailing_segment = static_cast<std::uint8_t>(packet.size() % 255);
    ByteVector lacing(full_segments, 255);
    lacing.push_back(trailing_segment);

    ByteVector out;
    std::size_t seg_offset = 0;
    std::size_t byte_offset = 0;
    const std::uint8_t eos_bit = static_cast<std::uint8_t>(header_type & 0x04);
    const std::uint8_t base_header_type = static_cast<std::uint8_t>(header_type & ~0x04);

    while (seg_offset < lacing.size()) {
        const std::size_t chunk_count = std::min<std::size_t>(255, lacing.size() - seg_offset);
        const bool is_first_page = (seg_offset == 0);
        const bool is_final_page = (seg_offset + chunk_count == lacing.size());
        std::size_t payload_length = 0;
        for (std::size_t i = 0; i < chunk_count; ++i) {
            payload_length += lacing[seg_offset + i];
        }

        std::uint8_t page_header_type = is_first_page ? base_header_type : 0x01;
        if (is_final_page) {
            page_header_type = static_cast<std::uint8_t>(page_header_type | eos_bit);
        }
        const std::uint64_t page_granule = is_final_page ? granule : ~std::uint64_t{0};

        ByteVector page;
        page.reserve(27 + chunk_count + payload_length);
        AppendAscii(page, "OggS");
        page.push_back(0);
        page.push_back(page_header_type);
        AppendLe64(page, page_granule);
        AppendLe32(page, serial_);
        AppendLe32(page, sequence_);
        AppendLe32(page, 0);
        page.push_back(static_cast<std::uint8_t>(chunk_count));
        page.insert(page.end(), lacing.begin() + static_cast<std::ptrdiff_t>(seg_offset),
                    lacing.begin() + static_cast<std::ptrdiff_t>(seg_offset + chunk_count));
        page.insert(page.end(), packet.begin() + static_cast<std::ptrdiff_t>(byte_offset),
                    packet.begin() + static_cast<std::ptrdiff_t>(byte_offset + payload_length));

        const auto crc = OggCRC::Checksum(page);
        page[22] = static_cast<std::uint8_t>(crc & 0xff);
        page[23] = static_cast<std::uint8_t>((crc >> 8) & 0xff);
        page[24] = static_cast<std::uint8_t>((crc >> 16) & 0xff);
        page[25] = static_cast<std::uint8_t>((crc >> 24) & 0xff);
        ++sequence_;
        out.insert(out.end(), page.begin(), page.end());

        seg_offset += chunk_count;
        byte_offset += payload_length;
    }
    return out;
}

ByteVector OggOpusMuxer::MakeEmptyPage(std::uint64_t granule, std::uint8_t header_type) {
    ByteVector page;
    AppendAscii(page, "OggS");
    page.push_back(0);
    page.push_back(header_type);
    AppendLe64(page, granule);
    AppendLe32(page, serial_);
    AppendLe32(page, sequence_);
    AppendLe32(page, 0);
    page.push_back(0);
    const auto crc = OggCRC::Checksum(page);
    page[22] = static_cast<std::uint8_t>(crc & 0xff);
    page[23] = static_cast<std::uint8_t>((crc >> 8) & 0xff);
    page[24] = static_cast<std::uint8_t>((crc >> 16) & 0xff);
    page[25] = static_cast<std::uint8_t>((crc >> 24) & 0xff);
    ++sequence_;
    return page;
}

} // namespace voicestick

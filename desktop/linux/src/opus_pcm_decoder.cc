#include "opus_pcm_decoder.h"

#include <opus/opus.h>

#include <cstring>
#include <vector>

namespace voicestick {

namespace {

bool StartsWithAscii(std::span<const std::uint8_t> data, const char* prefix) {
    const std::size_t len = std::strlen(prefix);
    return data.size() >= len && std::memcmp(data.data(), prefix, len) == 0;
}

} // namespace

OpusPcmDecoder::OpusPcmDecoder() = default;

OpusPcmDecoder::~OpusPcmDecoder() {
    if (decoder_) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
    }
}

bool OpusPcmDecoder::Init(std::string* error_out) {
    if (decoder_) return true;
    int err = OPUS_OK;
    decoder_ = opus_decoder_create(kSampleRate, kChannels, &err);
    if (!decoder_ || err != OPUS_OK) {
        if (error_out) *error_out = "Failed to initialize Opus decoder.";
        decoder_ = nullptr;
        return false;
    }
    return true;
}

bool OpusPcmDecoder::Decode(std::span<const std::uint8_t> ogg_bytes,
                            ByteVector* pcm_out,
                            std::string* error_out) {
    if (!decoder_ && !Init(error_out)) return false;
    if (!pcm_out) return false;
    if (ogg_bytes.empty()) return true;

    ogg_buffer_.insert(ogg_buffer_.end(), ogg_bytes.begin(), ogg_bytes.end());
    std::size_t cursor = 0;

    while (cursor + 27 <= ogg_buffer_.size()) {
        if (std::memcmp(ogg_buffer_.data() + cursor, "OggS", 4) != 0) {
            ++cursor;
            continue;
        }
        const std::uint8_t segment_count = ogg_buffer_[cursor + 26];
        const std::size_t header_size = 27u + segment_count;
        if (cursor + header_size > ogg_buffer_.size()) break;

        std::size_t body_size = 0;
        for (std::size_t i = 0; i < segment_count; ++i) {
            body_size += ogg_buffer_[cursor + 27 + i];
        }
        if (cursor + header_size + body_size > ogg_buffer_.size()) break;

        std::size_t payload_offset = cursor + header_size;
        for (std::size_t i = 0; i < segment_count; ++i) {
            const std::uint8_t seg_len = ogg_buffer_[cursor + 27 + i];
            if (seg_len > 0) {
                packet_buffer_.insert(packet_buffer_.end(),
                                      ogg_buffer_.begin() + payload_offset,
                                      ogg_buffer_.begin() + payload_offset + seg_len);
                payload_offset += seg_len;
            }
            if (seg_len < 255) {
                if (!packet_buffer_.empty()) {
                    if (!StartsWithAscii(packet_buffer_, "OpusHead") &&
                        !StartsWithAscii(packet_buffer_, "OpusTags")) {
                        if (!DecodeOpusPacket(packet_buffer_, pcm_out, error_out)) {
                            return false;
                        }
                    }
                    packet_buffer_.clear();
                }
            }
        }
        cursor += header_size + body_size;
    }

    if (cursor > 0) {
        ogg_buffer_.erase(ogg_buffer_.begin(), ogg_buffer_.begin() + cursor);
    }
    return true;
}

bool OpusPcmDecoder::DecodeOpusPacket(std::span<const std::uint8_t> packet,
                                      ByteVector* pcm_out,
                                      std::string* error_out) {
    // 120 ms max Opus frame at 24 kHz = 2880 samples.
    constexpr int kMaxFrameSamples = 2880;
    std::int16_t samples[kMaxFrameSamples];
    const int decoded = opus_decode(decoder_, packet.data(), static_cast<opus_int32>(packet.size()),
                                    samples, kMaxFrameSamples, 0);
    if (decoded < 0) {
        if (error_out) *error_out = "Failed to decode Opus audio packet.";
        return false;
    }
    const auto* raw = reinterpret_cast<const std::uint8_t*>(samples);
    pcm_out->insert(pcm_out->end(), raw, raw + static_cast<std::size_t>(decoded) * sizeof(std::int16_t));
    return true;
}

} // namespace voicestick

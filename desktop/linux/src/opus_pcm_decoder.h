#pragma once

#include "byte_utils.h"

#include <cstdint>
#include <span>
#include <string>

struct OpusDecoder;

namespace voicestick {

// Decodes streamed Ogg/Opus pages into 24 kHz mono signed 16-bit PCM for
// OpenAI Realtime transcription.
class OpusPcmDecoder {
public:
    static constexpr int kSampleRate = 24000;
    static constexpr int kChannels = 1;

    OpusPcmDecoder();
    ~OpusPcmDecoder();

    OpusPcmDecoder(const OpusPcmDecoder&) = delete;
    OpusPcmDecoder& operator=(const OpusPcmDecoder&) = delete;

    bool Init(std::string* error_out = nullptr);
    bool Decode(std::span<const std::uint8_t> ogg_bytes, ByteVector* pcm_out,
                std::string* error_out = nullptr);

private:
    bool DecodeOpusPacket(std::span<const std::uint8_t> packet, ByteVector* pcm_out,
                          std::string* error_out);

    OpusDecoder* decoder_ = nullptr;
    ByteVector ogg_buffer_;
    ByteVector packet_buffer_;
};

} // namespace voicestick

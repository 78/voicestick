#pragma once

#include "app_config.h"
#include "voice_stick_coordinator.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace voicestick {

class OpenAIRealtimeAsrClientLinux : public AsrClient {
public:
    explicit OpenAIRealtimeAsrClientLinux(AppConfig config);
    ~OpenAIRealtimeAsrClientLinux() override;

    bool Start(AsrSessionOptions options = {}) override;
    void SendOggOpusChunk(std::span<const std::uint8_t> data, bool is_last) override;
    void Cancel() override;
    std::string LastStartError() const override;

private:
    struct QueuedChunk {
        ByteVector data;
        bool is_last = false;
    };

    void RunLoop(std::uint64_t generation, std::vector<std::string> keywords);
    void Fail(const std::string& message, std::uint64_t generation);
    std::string SanitizeError(std::string message) const;
    void SetLastStartError(std::string message);

    AppConfig config_;
    std::string api_key_;
    mutable std::mutex mutex_;
    std::thread worker_;
    std::atomic_bool stop_{false};
    std::shared_ptr<std::atomic_bool> alive_{std::make_shared<std::atomic_bool>(true)};
    std::shared_ptr<std::atomic_uint64_t> active_generation_{std::make_shared<std::atomic_uint64_t>(0)};
    std::string last_start_error_;
    std::string partial_text_;
    std::vector<QueuedChunk> queued_;
    bool session_active_ = false;
};

} // namespace voicestick

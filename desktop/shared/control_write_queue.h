#pragma once

#include "byte_utils.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

namespace voicestick {

enum class ControlUpdate { kOrdered, kDisplay, kWindowStart, kWindowStop, kHaptic };

class ControlWriteQueue {
public:
    struct Frame {
        ByteVector payload;
        std::uint32_t state_rpc_id = 0;
        unsigned timeout_ms = 0;
    };

    // A request can only be replaced before its first fragment leaves the queue.
    std::uint32_t Enqueue(std::vector<ByteVector> frames, ControlUpdate update = ControlUpdate::kOrdered,
                          std::uint32_t rpc_id = 0, unsigned timeout_ms = 0) {
        if (frames.empty()) return 0;
        Message message{std::move(frames), update, rpc_id, timeout_ms};
        std::uint32_t replaced = 0;
        if (update != ControlUpdate::kOrdered) {
            const auto group = [](ControlUpdate update) {
                return update == ControlUpdate::kWindowStop ? ControlUpdate::kWindowStart : update;
            };
            auto old = std::find_if(messages_.begin(), messages_.end(), [&](const Message& item) {
                return item.next == 0 && group(item.update) == group(update);
            });
            if (old != messages_.end()) {
                replaced = old->rpc_id;
                messages_.erase(old);
            }
        }
        messages_.push_back(std::move(message));
        // Keep the desired display inside the window, including renewals and retries.
        if (update == ControlUpdate::kWindowStart || update == ControlUpdate::kDisplay) {
            const auto after = update == ControlUpdate::kWindowStart ? ControlUpdate::kDisplay : ControlUpdate::kWindowStop;
            auto later = std::find_if(messages_.begin(), messages_.end(), [after](const Message& item) {
                return item.next == 0 && item.update == after;
            });
            if (later != messages_.end()) std::rotate(later, std::next(later), messages_.end());
        }
        return replaced;
    }

    std::optional<Frame> TakeFrame() {
        if (messages_.empty()) return std::nullopt;
        auto& message = messages_.front();
        Frame frame;
        if (message.next == 0 && message.update != ControlUpdate::kOrdered && message.update != ControlUpdate::kHaptic) {
            if (awaiting_reply_ != 0) return std::nullopt;
            awaiting_reply_ = frame.state_rpc_id = message.rpc_id;
            frame.timeout_ms = message.timeout_ms;
        }
        frame.payload = std::move(message.frames[message.next++]);
        if (message.next == message.frames.size()) messages_.pop_front();
        return frame;
    }

    void DiscardPartialMessage() {
        if (!messages_.empty() && messages_.front().next != 0) messages_.pop_front();
    }

    bool FinishStateRpc(std::uint32_t id) {
        if (id == 0 || id != awaiting_reply_) return false;
        awaiting_reply_ = 0;
        return true;
    }

private:
    struct Message {
        std::vector<ByteVector> frames;
        ControlUpdate update;
        std::uint32_t rpc_id;
        unsigned timeout_ms;
        std::size_t next = 0;
    };
    std::deque<Message> messages_;
    std::uint32_t awaiting_reply_ = 0;
};

} // namespace voicestick

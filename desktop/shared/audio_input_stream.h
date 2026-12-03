#pragma once

#include "app_config.h"
#include "ble_protocol.h"

namespace voicestick {

// One instance per BLE session. Callers hold their session mutex while changing
// state, then send the returned RPC after releasing it.
class AudioInputStream {
public:
    struct Request {
        enum Kind { Start, Stop, Reconnect } kind;
        InteractionMode mode = InteractionMode::kHoldToTalk;
        std::uint16_t id = 0;

        std::uint64_t generation = 0;

        std::string Json(std::uint32_t rpc_id, bool feedback) const {
            if (kind == Stop) return BleProtocol::RpcStreamStop(rpc_id, id);
            return BleProtocol::RpcStreamStartAudioIn(rpc_id,
                mode == InteractionMode::kHoldToTalk ? "button_hold" : "button_toggle", "primary", feedback);
        }
    };

    std::optional<Request> Set(std::optional<InteractionMode> desired) {
        requested_ = desired;
        if (!OpeningDesired()) early_frames_.clear();
        return Next();
    }

    std::optional<Request> ConsumeConfirmationPress() {
        confirmation_down_ = true;
        early_frames_.clear();
        return Next();
    }

    std::optional<Request> PrimaryButton(bool down) {
        if (!down) {
            if (!confirmation_down_) return {};
            confirmation_down_ = false;
        } else if (OpeningDesired() && pending_->mode == InteractionMode::kHoldToTalk && !retried_) {
            retried_ = true;
            ++outstanding_;
            return pending_;
        }
        return Next();
    }

    bool Receive(const AudioStreamFrame& frame) {
        if (OpeningDesired()) {
            if (early_frames_.size() >= 256) early_frames_.clear();
            if (frame.IsStart() || !early_frames_.empty()) early_frames_.push_back(frame);
            return false;
        }
        if (stream_id_ && frame.stream_id == stream_id_)
            return !frame.IsStart() || (!pending_ && Desired() == active_);
        return frame.IsEnd() && !stream_id_ && (!pending_ || pending_->kind != Request::Start);
    }

    bool CanReplay(const AudioStreamFrame& frame) const {
        return !pending_ && stream_id_ == frame.stream_id && Desired() == active_;
    }

    std::optional<Request> Complete(const Request& request, const std::optional<ControlRpcResponse>& reply,
                                    std::vector<AudioStreamFrame>& recovered) {
        if (!pending_ || pending_->generation != request.generation) return {};
        --outstanding_;
        if ((!reply || reply->is_error) && outstanding_) return {};
        if (!reply && !retried_) {
            retried_ = true;
            ++outstanding_;
            return request;
        }
        pending_.reset();
        auto frames = std::move(early_frames_);
        early_frames_.clear();
        if (request.kind == Request::Stop && reply && (!reply->is_error || reply->error_code == "not_found")) {
            Closed(request.id);
        } else if (request.kind == Request::Start && reply && !reply->is_error && reply->stream_id.value_or(0)) {
            stream_id_ = *reply->stream_id;
            active_ = request.mode;
            if (Desired() == active_) {
                for (auto& frame : frames) {
                    if (frame.stream_id == stream_id_ && (frame.IsStart() || !recovered.empty()))
                        recovered.push_back(std::move(frame));
                }
            }
        } else {
            // Earlier firmware returns busy when it opened the stream but the host lost its reply.
            if (!reply || !reply->is_error || (reply->error_code == "busy" &&
                (retried_ || reply->error_message == "audio_in stream already active"))) {
                return Request{Request::Reconnect};
            }
            return {};
        }
        return Next();
    }

    void Closed(std::uint16_t id) {
        if (id == stream_id_) {
            stream_id_ = 0;
            active_.reset();
        }
    }

    std::uint16_t id() const { return stream_id_; }

private:
    std::optional<InteractionMode> Desired() const {
        if (confirmation_down_ && requested_ == InteractionMode::kHoldToTalk) return {};
        return requested_;
    }

    bool OpeningDesired() const {
        return pending_ && pending_->kind == Request::Start && Desired() == pending_->mode;
    }

    std::optional<Request> Next() {
        auto desired = Desired();
        if (pending_ || desired == active_) return {};
        pending_ = stream_id_ ? Request{Request::Stop, *active_, stream_id_} : Request{Request::Start, *desired};
        pending_->generation = ++generation_;
        outstanding_ = 1;
        retried_ = false;
        return pending_;
    }

    std::optional<InteractionMode> requested_, active_;
    std::vector<AudioStreamFrame> early_frames_;
    std::uint64_t generation_ = 0;
    unsigned outstanding_ = 0;
    bool confirmation_down_ = false;
    std::optional<Request> pending_;
    std::uint16_t stream_id_ = 0;
    bool retried_ = false;
};

} // namespace voicestick

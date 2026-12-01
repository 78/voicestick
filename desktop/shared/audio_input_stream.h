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

        std::string Json(std::uint32_t rpc_id, bool feedback) const {
            if (kind == Stop) return BleProtocol::RpcStreamStop(rpc_id, id);
            return BleProtocol::RpcStreamStartAudioIn(rpc_id,
                mode == InteractionMode::kHoldToTalk ? "button_hold" : "button_toggle", "primary", feedback);
        }
    };

    std::optional<Request> Set(std::optional<InteractionMode> desired) {
        desired_ = desired;
        return Next();
    }

    std::optional<Request> Next() {
        if (pending_ || desired_ == active_) return {};
        pending_ = stream_id_ ? Request{Request::Stop, *active_, stream_id_} : Request{Request::Start, *desired_};
        retried_ = false;
        return pending_;
    }

    std::optional<Request> Complete(const std::optional<ControlRpcResponse>& reply) {
        if (!pending_) return {};
        const auto request = *pending_;
        if (!reply && !retried_) {
            retried_ = true;
            return request;
        }
        pending_.reset();
        if (request.kind == Request::Stop && reply && (!reply->is_error || reply->error_code == "not_found")) {
            Closed(request.id);
        } else if (request.kind == Request::Start && reply && !reply->is_error && reply->stream_id.value_or(0)) {
            stream_id_ = *reply->stream_id;
            active_ = request.mode;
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
    std::optional<InteractionMode> desired_, active_;
    std::optional<Request> pending_;
    std::uint16_t stream_id_ = 0;
    bool retried_ = false;
};

} // namespace voicestick

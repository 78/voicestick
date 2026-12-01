#pragma once

#include "../audio_input_stream.h"
#include <cassert>

namespace voicestick {

inline void TestLostAudioReplies() {
    using Op = AudioInputStream::Request;
    AudioInputStream audio;
    auto open = audio.Set(InteractionMode::kHoldToTalk);
    assert(open && open->kind == Op::Start);
    assert(open->Json(1, false).find("\"reuse_matching\":true") != std::string::npos);
    auto retry = audio.Complete(std::nullopt);
    assert(retry && retry->Json(13, false) == open->Json(13, false));
    ControlRpcResponse ready;
    ready.stream_id = 7;
    auto next = audio.Complete(ready);
    assert(!next && audio.id() == 7);

    auto stop = audio.Set(std::nullopt);
    assert(stop && stop->kind == Op::Stop && stop->id == 7);
    auto wait = audio.Set(InteractionMode::kClickToTalk);
    assert(!wait);
    retry = audio.Complete(std::nullopt);
    assert(retry && retry->kind == Op::Stop && retry->id == 7);
    ControlRpcResponse missing;
    missing.is_error = true;
    missing.error_code = "not_found";
    next = audio.Complete(missing);
    assert(next && next->kind == Op::Start && next->mode == InteractionMode::kClickToTalk);
    wait = audio.Set(std::nullopt);
    assert(!wait);
    ready.stream_id = 8;
    stop = audio.Complete(ready);
    assert(stop && stop->kind == Op::Stop && stop->id == 8);
    next = audio.Complete(ControlRpcResponse{});
    assert(!next && audio.id() == 0);

    open = audio.Set(InteractionMode::kHoldToTalk);
    retry = audio.Complete(std::nullopt);
    ControlRpcResponse busy;
    busy.is_error = true;
    busy.error_code = "busy";
    next = audio.Complete(busy);
    assert(open && retry && next && next->kind == Op::Reconnect);
}

} // namespace voicestick

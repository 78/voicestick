#pragma once

#include "../audio_input_stream.h"
#include <cassert>

namespace voicestick {

inline void TestLostAudioReplies() {
    using Op = AudioInputStream::Request;
    AudioInputStream audio;
    std::vector<AudioStreamFrame> frames;
    auto open = audio.Set(InteractionMode::kHoldToTalk);
    assert(open && open->kind == Op::Start);
    assert(open->Json(1, false).find("\"reuse_matching\":true") != std::string::npos);
    auto retry = audio.Complete(*open, std::nullopt, frames);
    assert(retry && retry->Json(13, false) == open->Json(13, false));
    ControlRpcResponse ready;
    ready.stream_id = 7;
    auto next = audio.Complete(*retry, ready, frames);
    assert(!next && audio.id() == 7);

    auto stop = audio.Set(std::nullopt);
    assert(stop && stop->kind == Op::Stop && stop->id == 7);
    auto wait = audio.Set(InteractionMode::kClickToTalk);
    assert(!wait);
    retry = audio.Complete(*stop, std::nullopt, frames);
    assert(retry && retry->kind == Op::Stop && retry->id == 7);
    ControlRpcResponse missing;
    missing.is_error = true;
    missing.error_code = "not_found";
    next = audio.Complete(*retry, missing, frames);
    assert(next && next->kind == Op::Start && next->mode == InteractionMode::kClickToTalk);
    wait = audio.Set(std::nullopt);
    assert(!wait);
    ready.stream_id = 8;
    stop = audio.Complete(*next, ready, frames);
    assert(stop && stop->kind == Op::Stop && stop->id == 8);
    next = audio.Complete(*stop, ControlRpcResponse{}, frames);
    assert(!next && audio.id() == 0);

    open = audio.Set(InteractionMode::kHoldToTalk);
    retry = audio.Complete(*open, std::nullopt, frames);
    ControlRpcResponse busy;
    busy.is_error = true;
    busy.error_code = "busy";
    next = audio.Complete(*retry, busy, frames);
    assert(open && retry && next && next->kind == Op::Reconnect);

    AudioInputStream held;
    open = held.Set(InteractionMode::kHoldToTalk);
    assert(open && open->Json(1, false).find("\"start_if_held\":true") != std::string::npos);
    retry = held.PrimaryButton(true);
    assert(retry && !held.PrimaryButton(true));
    assert(!held.Receive(AudioStreamFrame{9, 1}));
    assert(!held.Receive(AudioStreamFrame{8, 0}));
    assert(!held.Receive(AudioStreamFrame{8, 1}));
    assert(!held.Receive(AudioStreamFrame{8, 2}));
    assert(!held.Complete(*open, busy, frames));
    assert(!held.Complete(*retry, ready, frames));
    assert(frames.size() == 2 && frames[0].IsStart() && frames[1].IsEnd());
    stop = held.ConsumeConfirmationPress();
    assert(stop && !held.CanReplay(frames[0]) && !held.Receive(frames[0]));
    assert(!held.Complete(*open, ready, frames));
    assert(!held.Complete(*stop, ControlRpcResponse{}, frames));
    assert(!held.Set(InteractionMode::kHoldToTalk));
    open = held.PrimaryButton(false);
    assert(open && open->kind == Op::Start);
    frames.clear();
    assert(!held.Receive(AudioStreamFrame{8, 1}));
    assert(!held.ConsumeConfirmationPress());
    stop = held.Complete(*open, ready, frames);
    assert(stop && frames.empty());
    assert(!held.Complete(*stop, ControlRpcResponse{}, frames));
    auto toggle = held.Set(InteractionMode::kClickToTalk);
    assert(toggle && toggle->Json(1, true).find("start_if_held") == std::string::npos);
    assert(!held.PrimaryButton(true));

}

} // namespace voicestick

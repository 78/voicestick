#include "openai_realtime_asr_client_linux.h"

#include "cJSON.h"
#include "http_client_linux.h"
#include "log.h"
#include "opus_pcm_decoder.h"
#include "ui_dispatch.h"

#include <glib.h>
#include <libsoup/soup.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>

namespace voicestick {

namespace {

constexpr const char* kEndpointHttpUrl = "https://api.openai.com/v1/realtime?intent=transcription";
constexpr const char* kModel = "gpt-live-transcribe";

std::string JsonString(const cJSON* obj, const char* key) {
    if (!cJSON_IsObject(obj)) return {};
    const auto* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(item) && item->valuestring) ? item->valuestring : "";
}

std::string BuildSessionUpdateJson(const std::vector<std::string>& keywords) {
    auto* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "session.update");
    auto* session = cJSON_AddObjectToObject(root, "session");
    cJSON_AddStringToObject(session, "type", "transcription");
    auto* audio = cJSON_AddObjectToObject(session, "audio");
    auto* input = cJSON_AddObjectToObject(audio, "input");
    auto* format = cJSON_AddObjectToObject(input, "format");
    cJSON_AddStringToObject(format, "type", "audio/pcm");
    cJSON_AddNumberToObject(format, "rate", OpusPcmDecoder::kSampleRate);
    auto* transcription = cJSON_AddObjectToObject(input, "transcription");
    cJSON_AddStringToObject(transcription, "model", kModel);
    if (!keywords.empty()) {
        auto* arr = cJSON_AddArrayToObject(transcription, "keywords");
        for (const auto& kw : keywords) {
            if (!kw.empty()) cJSON_AddItemToArray(arr, cJSON_CreateString(kw.c_str()));
        }
    }
    cJSON_AddNullToObject(input, "turn_detection");
    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed ? printed : "";
    if (printed) cJSON_free(printed);
    cJSON_Delete(root);
    return out;
}

std::string BuildAppendAudioJson(const ByteVector& pcm) {
    gchar* b64 = g_base64_encode(pcm.data(), pcm.size());
    std::string out = std::string("{\"type\":\"input_audio_buffer.append\",\"audio\":\"") +
                      (b64 ? b64 : "") + "\"}";
    g_free(b64);
    return out;
}

bool IsRetryableHandshakeStatus(guint status) {
    return status == 502 || status == 503 || status == 504;
}

std::string FormatHandshakeError(const GError* error, SoupMessage* message, const char* fallback) {
    std::string text = (error && error->message) ? error->message : fallback;
    const guint status = message ? soup_message_get_status(message) : 0;
    if (status >= 100 && status != 101) {
        text += " (HTTP " + std::to_string(status) + ")";
    }
    return text;
}

} // namespace

OpenAIRealtimeAsrClientLinux::OpenAIRealtimeAsrClientLinux(AppConfig config)
    : config_(std::move(config)), api_key_(TrimCopy(config_.openai_api_key)) {}

OpenAIRealtimeAsrClientLinux::~OpenAIRealtimeAsrClientLinux() {
    alive_->store(false);
    Cancel();
    stop_ = true;
    if (worker_.joinable()) worker_.join();
}

void OpenAIRealtimeAsrClientLinux::SetLastStartError(std::string message) {
    std::lock_guard lock(mutex_);
    last_start_error_ = std::move(message);
}

std::string OpenAIRealtimeAsrClientLinux::LastStartError() const {
    std::lock_guard lock(mutex_);
    return last_start_error_;
}

std::string OpenAIRealtimeAsrClientLinux::SanitizeError(std::string message) const {
    if (api_key_.empty()) return message;
    std::size_t pos = 0;
    while ((pos = message.find(api_key_, pos)) != std::string::npos) {
        message.replace(pos, api_key_.size(), "[redacted]");
        pos += 10;
    }
    return message;
}

bool OpenAIRealtimeAsrClientLinux::Start(AsrSessionOptions options) {
    SetLastStartError({});
    if (api_key_.empty()) {
        SetLastStartError("Missing OpenAI ASR API key");
        return false;
    }
    std::vector<std::string> keywords = options.hotwords.empty() ? config_.asr_hotwords : options.hotwords;
    std::uint64_t generation = 0;
    {
        std::lock_guard lock(mutex_);
        if (session_active_) {
            last_start_error_ = "ASR session already active";
            return false;
        }
        generation = active_generation_->fetch_add(1) + 1;
        partial_text_.clear();
        queued_.clear();
        session_active_ = true;
        stop_ = false;
    }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this, generation, keywords = std::move(keywords)]() mutable {
        RunLoop(generation, std::move(keywords));
    });
    return true;
}

void OpenAIRealtimeAsrClientLinux::SendOggOpusChunk(std::span<const std::uint8_t> data, bool is_last) {
    std::lock_guard lock(mutex_);
    queued_.push_back(QueuedChunk{ByteVector(data.begin(), data.end()), is_last});
}

void OpenAIRealtimeAsrClientLinux::Cancel() {
    std::lock_guard lock(mutex_);
    active_generation_->fetch_add(1);
    queued_.clear();
    partial_text_.clear();
    session_active_ = false;
    stop_ = true;
}

void OpenAIRealtimeAsrClientLinux::Fail(const std::string& message, std::uint64_t generation) {
    const auto safe = SanitizeError(message);
    SetLastStartError(safe);
    std::string partial;
    {
        std::lock_guard lock(mutex_);
        if (!session_active_ || active_generation_->load() != generation) return;
        partial = partial_text_;
        partial_text_.clear();
        session_active_ = false;
        stop_ = true;
    }
    if (on_error) {
        auto alive = alive_;
        auto active_gen = active_generation_;
        RunOnUiThread([this, alive, active_gen, generation, safe, partial] {
            if (!alive->load() || active_gen->load() != generation) return;
            if (on_error) on_error(safe, partial);
        });
    }
}

void OpenAIRealtimeAsrClientLinux::RunLoop(std::uint64_t generation, std::vector<std::string> keywords) {
    auto* context = g_main_context_new();
    g_main_context_push_thread_default(context);
    auto* loop = g_main_loop_new(context, FALSE);

    OpusPcmDecoder decoder;
    std::string init_error;
    if (!decoder.Init(&init_error)) {
        Fail(init_error, generation);
        g_main_loop_unref(loop);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
        return;
    }

    struct LoopState {
        OpenAIRealtimeAsrClientLinux* self;
        GMainLoop* loop;
        OpusPcmDecoder* decoder;
        std::uint64_t generation;
        std::vector<std::string> keywords;
        GCancellable* connect_request;
        SoupSession* session = nullptr;
        SoupMessage* message = nullptr;
        SoupWebsocketConnection* socket = nullptr;
        bool connecting = false;
        bool retried_handshake = false;
        bool session_configured = false;
        bool finish_requested = false;
        bool committed = false;
        std::size_t pcm_bytes = 0;
        std::vector<ByteVector> queued_pcm;
        std::string item_id;
        GSource* timeout_source = nullptr;
        const char* timeout_message = nullptr;

        void Stop() {
            if (connecting) {
                g_cancellable_cancel(connect_request);
            } else {
                g_main_loop_quit(loop);
            }
        }

        void SetTimeout(guint seconds, const char* msg) {
            ClearTimeout();
            timeout_message = msg;
            timeout_source = g_timeout_source_new_seconds(seconds);
            g_source_set_callback(timeout_source, [](gpointer data) -> gboolean {
                auto* state = static_cast<LoopState*>(data);
                state->self->Fail(state->timeout_message, state->generation);
                state->Stop();
                return G_SOURCE_REMOVE;
            }, this, nullptr);
            g_source_attach(timeout_source, g_main_loop_get_context(loop));
        }

        void ClearTimeout() {
            if (timeout_source) {
                g_source_destroy(timeout_source);
                g_source_unref(timeout_source);
                timeout_source = nullptr;
            }
        }

        void Complete(const std::string& text) {
            ClearTimeout();
            {
                std::lock_guard lock(self->mutex_);
                self->session_active_ = false;
                self->partial_text_.clear();
            }
            if (self->on_final) {
                auto alive = self->alive_;
                auto active_gen = self->active_generation_;
                const auto gen = generation;
                RunOnUiThread([self = self, alive, active_gen, gen, text] {
                    if (!alive->load() || active_gen->load() != gen) return;
                    if (self->on_final) self->on_final(AsrFinalResult{text, false});
                });
            }
            g_main_loop_quit(loop);
        }

        void CommitIfReady() {
            if (!session_configured || !finish_requested || committed || !socket) return;
            constexpr std::size_t kMinPcmBytes = OpusPcmDecoder::kSampleRate * sizeof(std::int16_t) / 10;
            if (pcm_bytes < kMinPcmBytes) {
                Complete("");
                return;
            }
            committed = true;
            SetTimeout(20, "OpenAI did not return a final transcript in time.");
            soup_websocket_connection_send_text(socket, "{\"type\":\"input_audio_buffer.commit\"}");
        }

        bool StartConnect() {
            g_clear_object(&message);
            g_clear_object(&session);
            session = soup_session_new_with_options("timeout", 15, "user-agent", "VoiceStick/Linux", nullptr);
            message = soup_message_new(SOUP_METHOD_GET, kEndpointHttpUrl);
            if (!message) {
                g_clear_object(&session);
                self->Fail("Invalid OpenAI Realtime URL", generation);
                return false;
            }
            auto* headers = soup_message_get_request_headers(message);
            const std::string auth = "Bearer " + self->api_key_;
            soup_message_headers_replace(headers, "Authorization", auth.c_str());
            connecting = true;
            soup_session_websocket_connect_async(
                session, message, nullptr, nullptr, G_PRIORITY_DEFAULT, connect_request,
                &LoopState::OnConnectFinished, this);
            return true;
        }

        static void OnConnectFinished(GObject* source, GAsyncResult* result, gpointer data) {
            auto* state = static_cast<LoopState*>(data);
            GError* error = nullptr;
            state->socket = soup_session_websocket_connect_finish(SOUP_SESSION(source), result, &error);
            state->connecting = false;
            if (state->self->stop_) {
                if (error) g_error_free(error);
                g_main_loop_quit(state->loop);
                return;
            }
            if (!state->socket) {
                const guint status = state->message ? soup_message_get_status(state->message) : 0;
                if (!state->retried_handshake && IsRetryableHandshakeStatus(status)) {
                    if (error) g_error_free(error);
                    state->retried_handshake = true;
                    if (!state->StartConnect()) {
                        g_main_loop_quit(state->loop);
                    }
                    return;
                }
                state->self->Fail(FormatHandshakeError(error, state->message, "OpenAI WebSocket failed"),
                                  state->generation);
                if (error) g_error_free(error);
                g_main_loop_quit(state->loop);
                return;
            }
            soup_websocket_connection_set_keepalive_interval(state->socket, 15);
            g_signal_connect(state->socket, "message",
                             reinterpret_cast<GCallback>(+[](SoupWebsocketConnection*,
                                                             gint type,
                                                             GBytes* bytes,
                                                             gpointer user) {
                auto* state = static_cast<LoopState*>(user);
                if (type != SOUP_WEBSOCKET_DATA_TEXT && type != SOUP_WEBSOCKET_DATA_BINARY) return;
                gsize size = 0;
                const auto* raw = static_cast<const char*>(g_bytes_get_data(bytes, &size));
                if (!raw || size == 0) return;
                auto* root = cJSON_ParseWithLength(raw, size);
                if (!root) return;
                auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);

                const std::string ev_type = JsonString(root, "type");
                const std::string item_id = JsonString(root, "item_id");
                if (!item_id.empty() && !state->item_id.empty() && state->item_id != item_id) {
                    return;
                }
                if (ev_type == "session.updated") {
                    if (state->session_configured) return;
                    state->ClearTimeout();
                    state->session_configured = true;
                    for (const auto& pcm : state->queued_pcm) {
                        const auto json = BuildAppendAudioJson(pcm);
                        soup_websocket_connection_send_text(state->socket, json.c_str());
                    }
                    state->queued_pcm.clear();
                    state->CommitIfReady();
                } else if (ev_type == "input_audio_buffer.committed") {
                    if (state->committed && !item_id.empty()) state->item_id = item_id;
                } else if (ev_type == "conversation.item.input_audio_transcription.delta") {
                    const std::string delta = JsonString(root, "delta");
                    if (delta.empty()) return;
                    if (state->item_id.empty() && !item_id.empty()) state->item_id = item_id;
                    std::string text;
                    {
                        std::lock_guard lock(state->self->mutex_);
                        state->self->partial_text_ += delta;
                        text = state->self->partial_text_;
                    }
                    if (state->self->on_partial) {
                        auto alive = state->self->alive_;
                        auto active_gen = state->self->active_generation_;
                        const auto gen = state->generation;
                        RunOnUiThread([self = state->self, alive, active_gen, gen, text] {
                            if (!alive->load() || active_gen->load() != gen) return;
                            if (self->on_partial) self->on_partial(text);
                        });
                    }
                } else if (ev_type == "conversation.item.input_audio_transcription.completed") {
                    if (!state->committed) return;
                    std::string transcript = TrimCopy(JsonString(root, "transcript"));
                    if (transcript.empty()) {
                        std::lock_guard lock(state->self->mutex_);
                        transcript = TrimCopy(state->self->partial_text_);
                    }
                    state->Complete(transcript);
                } else if (ev_type == "error" || ev_type == "conversation.item.input_audio_transcription.failed") {
                    std::string err_msg;
                    if (const auto* err = cJSON_GetObjectItemCaseSensitive(root, "error")) {
                        err_msg = JsonString(err, "message");
                    }
                    state->self->Fail(err_msg.empty() ? "OpenAI realtime transcription failed." : err_msg,
                                      state->generation);
                    g_main_loop_quit(state->loop);
                }
            }), state);

            g_signal_connect(state->socket, "closed", G_CALLBACK(+[](SoupWebsocketConnection*, gpointer user) {
                auto* state = static_cast<LoopState*>(user);
                state->self->Fail("OpenAI realtime connection closed.", state->generation);
                g_main_loop_quit(state->loop);
            }), state);

            const auto update_json = BuildSessionUpdateJson(state->keywords);
            soup_websocket_connection_send_text(state->socket, update_json.c_str());
        }
    } state{this, loop, &decoder, generation, std::move(keywords), g_cancellable_new()};

    state.SetTimeout(15, "OpenAI realtime session did not start in time.");
    if (!state.StartConnect()) {
        state.ClearTimeout();
        g_object_unref(state.connect_request);
        g_main_loop_unref(loop);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
        return;
    }

    GSource* flush = g_timeout_source_new(20);
    g_source_set_callback(flush, [](gpointer data) -> gboolean {
        auto* state = static_cast<LoopState*>(data);
        if (state->self->stop_) {
            state->Stop();
            return G_SOURCE_REMOVE;
        }
        std::vector<QueuedChunk> chunks;
        {
            std::lock_guard lock(state->self->mutex_);
            chunks.swap(state->self->queued_);
        }
        for (const auto& chunk : chunks) {
            if (state->finish_requested) break;
            ByteVector pcm;
            std::string decode_err;
            if (!state->decoder->Decode(chunk.data, &pcm, &decode_err)) {
                state->self->Fail(decode_err, state->generation);
                state->Stop();
                return G_SOURCE_REMOVE;
            }
            if (!pcm.empty()) {
                state->pcm_bytes += pcm.size();
                if (state->session_configured && state->socket) {
                    const auto json = BuildAppendAudioJson(pcm);
                    soup_websocket_connection_send_text(state->socket, json.c_str());
                } else {
                    state->queued_pcm.push_back(std::move(pcm));
                }
            }
            if (chunk.is_last) {
                state->finish_requested = true;
                state->CommitIfReady();
            }
        }
        return G_SOURCE_CONTINUE;
    }, &state, nullptr);
    g_source_attach(flush, context);

    g_main_loop_run(loop);
    state.ClearTimeout();
    g_source_destroy(flush);
    g_source_unref(flush);
    if (state.socket) {
        g_signal_handlers_disconnect_by_data(state.socket, &state);
        soup_websocket_connection_close(state.socket, SOUP_WEBSOCKET_CLOSE_NORMAL, nullptr);
        g_object_unref(state.socket);
    }
    g_object_unref(state.connect_request);
    g_clear_object(&state.message);
    g_clear_object(&state.session);
    {
        std::lock_guard lock(mutex_);
        session_active_ = false;
    }
    g_main_loop_unref(loop);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
}

} // namespace voicestick

#include "asr_client_linux.h"

#include "asr_protocol.h"
#include "cJSON.h"
#include "http_client_linux.h"
#include "log.h"
#include "ui_dispatch.h"

#include <libsoup/soup.h>

#include <memory>
#include <random>

namespace voicestick {

namespace {

constexpr guint kSessionStartTimeoutSeconds = 15;
constexpr guint kSessionFinishTimeoutSeconds = 20;

std::string WebsocketHttpUrl(std::string url) {
    if (StartsWithScheme(url, "wss://")) return "https://" + url.substr(6);
    if (StartsWithScheme(url, "ws://")) return "http://" + url.substr(5);
    return url;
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

AsrClientLinux::AsrClientLinux(AppConfig config) : config_(std::move(config)) {}

AsrClientLinux::~AsrClientLinux() {
    alive_->store(false);
    Cancel();
    stop_ = true;
    if (worker_.joinable()) worker_.join();
}

std::string AsrClientLinux::GenerateSessionId() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    char buf[17] = {};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(gen()));
    return buf;
}

void AsrClientLinux::SetLastStartError(std::string message) {
    std::lock_guard lock(mutex_);
    last_start_error_ = std::move(message);
}

std::string AsrClientLinux::LastStartError() const {
    std::lock_guard lock(mutex_);
    return last_start_error_;
}

bool AsrClientLinux::Start(AsrSessionOptions options) {
    SetLastStartError({});
    if (config_.ActiveApiKey().empty()) {
        SetLastStartError("Missing ASR API key");
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        if (session_active_) {
            last_start_error_ = "ASR session already active";
            return false;
        }
    }
    // Keep the stop request set until the previous worker has exited.
    if (worker_.joinable()) worker_.join();
    std::uint64_t generation = 0;
    {
        std::lock_guard lock(mutex_);
        session_options_ = std::move(options);
        if (session_options_.hotwords.empty()) session_options_.hotwords = config_.asr_hotwords;
        generation = active_generation_->fetch_add(1) + 1;
        current_session_id_ = GenerateSessionId();
        latest_transcript_.clear();
        emitted_segment_keys_.clear();
        queued_.clear();
        session_active_ = true;
        stop_ = false;
    }
    worker_ = std::thread([this, generation] { RunLoop(generation); });
    return true;
}

void AsrClientLinux::SendOggOpusChunk(std::span<const std::uint8_t> data, bool is_last) {
    std::lock_guard lock(mutex_);
    if (!session_active_) return;
    queued_.push_back(QueuedChunk{ByteVector(data.begin(), data.end()), is_last});
}

void AsrClientLinux::Cancel() {
    std::lock_guard lock(mutex_);
    active_generation_->fetch_add(1);
    queued_.clear();
    latest_transcript_.clear();
    session_active_ = false;
    stop_ = true;
}

void AsrClientLinux::Fail(const std::string& message, std::uint64_t generation) {
    std::string partial;
    {
        std::lock_guard lock(mutex_);
        if (!session_active_ || active_generation_->load() != generation) {
            return;
        }
        last_start_error_ = message;
        partial = latest_transcript_;
        latest_transcript_.clear();
        session_active_ = false;
        stop_ = true;
    }
    if (on_error) {
        auto alive = alive_;
        auto active_gen = active_generation_;
        RunOnUiThread([this, alive, active_gen, generation, message, partial] {
            if (!alive->load() || active_gen->load() != generation) return;
            if (on_error) on_error(message, partial);
        });
    }
}

void AsrClientLinux::RunLoop(std::uint64_t generation) {
    auto* context = g_main_context_new();
    g_main_context_push_thread_default(context);
    auto* loop = g_main_loop_new(context, FALSE);

    const auto url = WebsocketHttpUrl(config_.ActiveWebsocketUrl());

    struct LoopState {
        AsrClientLinux* self;
        GMainLoop* loop;
        std::uint64_t generation;
        std::string url;
        GCancellable* connect_request;
        SoupSession* session = nullptr;
        SoupMessage* message = nullptr;
        SoupWebsocketConnection* socket = nullptr;
        bool connecting = false;
        bool retried_handshake = false;
        bool started = false;
        bool finishing = false;
        bool cloud_supports_text = false;
        bool cloud_text_requested = false;
        bool waiting_for_cloud_text = false;
        std::string cloud_raw_text;
        GSource* timeout = nullptr;
        const char* timeout_message = nullptr;

        void ClearTimeout() {
            if (!timeout) return;
            g_source_destroy(timeout);
            g_source_unref(timeout);
            timeout = nullptr;
        }

        void Stop() {
            // The connect callback owns a pointer to this state. Let it run before leaving the loop.
            if (connecting) {
                g_cancellable_cancel(connect_request);
            } else {
                g_main_loop_quit(loop);
            }
        }

        void SetTimeout(guint seconds, const char* message) {
            ClearTimeout();
            timeout_message = message;
            timeout = g_timeout_source_new_seconds(seconds);
            g_source_set_callback(timeout, [](gpointer data) -> gboolean {
                auto* state = static_cast<LoopState*>(data);
                if (state->waiting_for_cloud_text) {
                    state->FinishCloudText(std::nullopt, state->timeout_message);
                } else {
                    state->self->Fail(state->timeout_message, state->generation);
                    state->Stop();
                }
                return G_SOURCE_REMOVE;
            }, this, nullptr);
            g_source_attach(timeout, g_main_loop_get_context(loop));
        }

        void FinishCloudText(const std::optional<std::string>& text, const std::string& error_msg) {
            if (!waiting_for_cloud_text) return;
            waiting_for_cloud_text = false;
            ClearTimeout();
            const std::string raw = cloud_raw_text;
            const bool is_refine = self->session_options_.cloud_text_profile.has_value() &&
                                   self->session_options_.cloud_text_profile->transform == TextTransform::kPolish;
            {
                std::lock_guard lock(self->mutex_);
                self->latest_transcript_.clear();
                self->session_active_ = false;
            }
            auto alive = self->alive_;
            auto active_gen = self->active_generation_;
            const auto gen = generation;
            if (text.has_value() && (!text->empty() || raw.empty())) {
                if (self->on_final) {
                    RunOnUiThread([self = self, alive, active_gen, gen, val = *text] {
                        if (!alive->load() || active_gen->load() != gen) return;
                        if (self->on_final) self->on_final(AsrFinalResult{val, true});
                    });
                }
            } else if (is_refine) {
                if (self->on_final) {
                    RunOnUiThread([self = self, alive, active_gen, gen, raw] {
                        if (!alive->load() || active_gen->load() != gen) return;
                        if (self->on_final) self->on_final(AsrFinalResult{raw, true});
                    });
                }
            } else {
                const std::string msg = error_msg.empty() ? "VoiceStick Cloud translation failed." : error_msg;
                if (self->on_error) {
                    RunOnUiThread([self = self, alive, active_gen, gen, msg] {
                        if (!alive->load() || active_gen->load() != gen) return;
                        if (self->on_error) self->on_error(msg, "");
                    });
                }
            }
            g_main_loop_quit(loop);
        }

        bool StartConnect() {
            g_clear_object(&message);
            g_clear_object(&session);
            session = soup_session_new_with_options("timeout", 15, "user-agent", "VoiceStick/Linux", nullptr);
            message = soup_message_new(SOUP_METHOD_GET, url.c_str());
            if (!message) {
                g_clear_object(&session);
                self->Fail("Invalid ASR URL", generation);
                return false;
            }
            auto* headers = soup_message_get_request_headers(message);
            soup_message_headers_replace(headers, "X-Api-Key", self->config_.ActiveApiKey().c_str());
            soup_message_headers_replace(headers, "X-Api-Resource-Id", self->config_.resource_id.c_str());
            soup_message_headers_replace(headers, "X-Api-Request-Id", AsrClientLinux::GenerateSessionId().c_str());
            soup_message_headers_replace(headers, "X-Api-Sequence", "-1");
            if (self->config_.asr_provider == AsrProvider::kVoiceStickCloud) {
                soup_message_headers_replace(headers, "X-VoiceStick-Text", "1");
                if (!self->config_.paired_device_ids.empty()) {
                    soup_message_headers_replace(headers, "X-Device-Id", self->config_.paired_device_ids.front().c_str());
                }
            }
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
                state->self->Fail(FormatHandshakeError(error, state->message, "ASR WebSocket failed"),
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
                if (type == SOUP_WEBSOCKET_DATA_TEXT) {
                    gsize size = 0;
                    const auto* raw = static_cast<const char*>(g_bytes_get_data(bytes, &size));
                    if (!raw || size == 0) return;
                    auto* root = cJSON_ParseWithLength(raw, size);
                    if (!root) return;
                    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
                    auto* msg_type = cJSON_GetObjectItemCaseSensitive(root, "type");
                    if (!cJSON_IsString(msg_type) || !msg_type->valuestring) return;
                    const std::string_view kind(msg_type->valuestring);
                    if (kind == "voicestick.text.ready") {
                        state->cloud_supports_text = true;
                    } else if (kind == "voicestick.text.result" && state->waiting_for_cloud_text) {
                        auto* sid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
                        std::string expected_sid;
                        {
                            std::lock_guard lock(state->self->mutex_);
                            expected_sid = state->self->current_session_id_;
                        }
                        if (!cJSON_IsString(sid) || !sid->valuestring || expected_sid != sid->valuestring) {
                            return;
                        }
                        auto* text_item = cJSON_GetObjectItemCaseSensitive(root, "text");
                        auto* err_item = cJSON_GetObjectItemCaseSensitive(root, "error");
                        std::optional<std::string> text_val;
                        if (cJSON_IsString(text_item) && text_item->valuestring) {
                            text_val = text_item->valuestring;
                        }
                        std::string err_val =
                            (cJSON_IsString(err_item) && err_item->valuestring) ? err_item->valuestring : "";
                        state->FinishCloudText(text_val, err_val);
                    }
                    return;
                }
                if (type != SOUP_WEBSOCKET_DATA_BINARY) return;
                gsize size = 0;
                const auto* data = static_cast<const std::uint8_t*>(g_bytes_get_data(bytes, &size));
                if (!data || size < 4) return;
                auto event = AsrProtocol::ParseEventResponse(std::span(data, size));
                if (!event) {
                    auto response = AsrProtocol::ParseResponse(std::span(data, size));
                    if (response && response->is_error) {
                        const auto upgrade_url = response->upgrade_url;
                        const auto error_text = response->text;
                        if (state->waiting_for_cloud_text) {
                            state->FinishCloudText(std::nullopt, error_text);
                            return;
                        }
                        state->self->Fail(error_text, state->generation);
                        if (upgrade_url && state->self->on_upgrade_url) {
                            auto alive = state->self->alive_;
                            auto active_gen = state->self->active_generation_;
                            const auto gen = state->generation;
                            RunOnUiThread([self = state->self, alive, active_gen, gen,
                                           url = *upgrade_url, text = error_text] {
                                if (!alive->load() || active_gen->load() != gen) return;
                                if (self->on_upgrade_url) self->on_upgrade_url(url, text);
                            });
                        }
                        g_main_loop_quit(state->loop);
                    }
                    return;
                }
                switch (event->event.value_or(static_cast<AsrEvent>(0))) {
                case AsrEvent::kConnectionStarted: {
                    std::string session_id;
                    {
                        std::lock_guard lock(state->self->mutex_);
                        session_id = state->self->current_session_id_;
                    }
                    state->cloud_text_requested =
                        state->cloud_supports_text &&
                        state->self->session_options_.cloud_text_profile.has_value() &&
                        state->self->session_options_.cloud_text_profile->transform != TextTransform::kOriginal;
                    auto frame = AsrProtocol::MakeStartSessionFrame(
                        state->self->config_, session_id, state->self->session_options_,
                        state->cloud_text_requested);
                    soup_websocket_connection_send_binary(state->socket, frame.data(), frame.size());
                    break;
                }
                case AsrEvent::kSessionStarted:
                    if (state->started) break;
                    state->started = true;
                    state->ClearTimeout();
                    break;
                case AsrEvent::kAsrResponse:
                case AsrEvent::kAsrInfo: {
                    auto transcript = AsrProtocol::ExtractTranscript(event->payload_text);
                    std::vector<AsrSegment> segments;
                    {
                        std::lock_guard lock(state->self->mutex_);
                        if (!transcript.empty()) state->self->latest_transcript_ = transcript;
                        segments = AsrProtocol::ExtractNewDefiniteSegments(
                            event->payload_text, &state->self->emitted_segment_keys_);
                    }
                    auto alive = state->self->alive_;
                    auto active_gen = state->self->active_generation_;
                    const auto gen = state->generation;
                    if (!transcript.empty() && state->self->on_partial) {
                        RunOnUiThread([self = state->self, alive, active_gen, gen, transcript] {
                            if (!alive->load() || active_gen->load() != gen) return;
                            if (self->on_partial) self->on_partial(transcript);
                        });
                    }
                    for (const auto& segment : segments) {
                        if (state->self->on_segment) {
                            RunOnUiThread([self = state->self, alive, active_gen, gen, segment] {
                                if (!alive->load() || active_gen->load() != gen) return;
                                if (self->on_segment) self->on_segment(segment);
                            });
                        }
                    }
                    break;
                }
                case AsrEvent::kSessionFinished: {
                    if (state->waiting_for_cloud_text) break;
                    std::string final_text;
                    {
                        std::lock_guard lock(state->self->mutex_);
                        final_text = AsrProtocol::ExtractTranscript(event->payload_text);
                        if (final_text.empty()) final_text = state->self->latest_transcript_;
                    }
                    if (state->cloud_text_requested && !TrimCopy(final_text).empty()) {
                        state->waiting_for_cloud_text = true;
                        state->cloud_raw_text = final_text;
                        if (state->self->on_partial) {
                            auto alive = state->self->alive_;
                            auto active_gen = state->self->active_generation_;
                            const auto gen = state->generation;
                            RunOnUiThread([self = state->self, alive, active_gen, gen, final_text] {
                                if (!alive->load() || active_gen->load() != gen) return;
                                if (self->on_partial) self->on_partial(final_text);
                            });
                        }
                        state->SetTimeout(8, "VoiceStick Cloud text processing timed out.");
                        break;
                    }
                    {
                        std::lock_guard lock(state->self->mutex_);
                        state->self->latest_transcript_.clear();
                        state->self->session_active_ = false;
                    }
                    if (state->self->on_final) {
                        auto alive = state->self->alive_;
                        auto active_gen = state->self->active_generation_;
                        const auto gen = state->generation;
                        RunOnUiThread([self = state->self, alive, active_gen, gen, final_text] {
                            if (!alive->load() || active_gen->load() != gen) return;
                            if (self->on_final) self->on_final(AsrFinalResult{final_text, false});
                        });
                    }
                    g_main_loop_quit(state->loop);
                    break;
                }
                case AsrEvent::kConnectionFinished:
                    if (state->waiting_for_cloud_text) {
                        state->FinishCloudText(std::nullopt, "ASR connection closed");
                    } else {
                        state->self->Fail("ASR connection closed", state->generation);
                        g_main_loop_quit(state->loop);
                    }
                    break;
                case AsrEvent::kConnectionFailed:
                case AsrEvent::kSessionCanceled:
                    if (state->waiting_for_cloud_text) {
                        state->FinishCloudText(std::nullopt,
                                               event->payload_text.empty() ? "ASR failed" : event->payload_text);
                    } else {
                        state->self->Fail(event->payload_text.empty() ? "ASR failed" : event->payload_text,
                                          state->generation);
                        g_main_loop_quit(state->loop);
                    }
                    break;
                default:
                    break;
                }
            }), state);
            g_signal_connect(state->socket, "closed", G_CALLBACK(+[](SoupWebsocketConnection*, gpointer user) {
                auto* state = static_cast<LoopState*>(user);
                if (state->waiting_for_cloud_text) {
                    state->FinishCloudText(std::nullopt, "ASR connection closed");
                } else {
                    state->self->Fail("ASR connection closed", state->generation);
                    g_main_loop_quit(state->loop);
                }
            }), state);

            auto start = AsrProtocol::MakeStartConnectionFrame(state->self->config_,
                                                               state->self->session_options_);
            soup_websocket_connection_send_binary(state->socket, start.data(), start.size());
        }
    } state{this, loop, generation, url, g_cancellable_new()};

    state.SetTimeout(kSessionStartTimeoutSeconds, "VoiceStick Cloud did not start speech recognition in time.");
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
        if (!state->started || !state->socket) return G_SOURCE_CONTINUE;
        std::vector<QueuedChunk> chunks;
        std::string session_id;
        {
            std::lock_guard lock(state->self->mutex_);
            chunks.swap(state->self->queued_);
            session_id = state->self->current_session_id_;
        }
        for (const auto& chunk : chunks) {
            auto frame = AsrProtocol::MakeTaskRequestFrame(chunk.data, session_id);
            soup_websocket_connection_send_binary(state->socket, frame.data(), frame.size());
            if (chunk.is_last && !state->finishing) {
                state->finishing = true;
                state->SetTimeout(kSessionFinishTimeoutSeconds,
                                  "VoiceStick Cloud did not return a final transcript in time.");
                auto finish = AsrProtocol::MakeFinishSessionFrame(
                    state->self->config_, session_id, state->self->session_options_);
                soup_websocket_connection_send_binary(state->socket, finish.data(), finish.size());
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

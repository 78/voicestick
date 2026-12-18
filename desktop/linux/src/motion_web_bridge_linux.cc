#include "motion_web_bridge_linux.h"

#include "cJSON.h"
#include "log.h"

#include <gio/gio.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>

namespace voicestick {

namespace {

double MonotonicSeconds() {
    return static_cast<double>(g_get_monotonic_time()) / 1'000'000.0;
}

} // namespace

MotionWebBridgeLinux::MotionWebBridgeLinux(BleCentral* ble, std::uint16_t ws_port)
    : ble_(ble), ws_port_(ws_port) {}

MotionWebBridgeLinux::~MotionWebBridgeLinux() {
    alive_token_->store(false);
    Stop();
}

bool MotionWebBridgeLinux::Start(std::function<std::vector<MotionDevice>()> get_motion_devices,
                                 std::function<bool()> is_voice_busy,
                                 std::string* error_out) {
    get_motion_devices_ = std::move(get_motion_devices);
    is_voice_busy_ = std::move(is_voice_busy);
    if (running_) return true;

    ws_server_ = soup_server_new("server-header", "VoiceStickMotionBridge", nullptr);
    if (!ws_server_) {
        if (error_out) *error_out = "Failed to initialize WebSocket server.";
        return false;
    }
    soup_server_add_websocket_handler(ws_server_, nullptr, nullptr, nullptr,
                                      &MotionWebBridgeLinux::OnWebsocketConnected, this, nullptr);
    GError* error = nullptr;
    if (!soup_server_listen_local(ws_server_, ws_port_, SOUP_SERVER_LISTEN_IPV4_ONLY, &error)) {
        const std::string msg = (error && error->message)
                                    ? std::string(error->message)
                                    : ("Failed to listen on 127.0.0.1:" + std::to_string(ws_port_));
        if (error) g_error_free(error);
        g_object_unref(ws_server_);
        ws_server_ = nullptr;
        if (error_out) *error_out = msg;
        LogApp("MotionWebBridge WS listen failed: " + msg);
        return false;
    }
    running_ = true;
    LogApp("MotionWebBridge listening on ws://127.0.0.1:" + std::to_string(ws_port_));
    return true;
}

void MotionWebBridgeLinux::Stop() {
    DisconnectClient(false);
    if (ws_server_) {
        soup_server_disconnect(ws_server_);
        g_object_unref(ws_server_);
        ws_server_ = nullptr;
    }
    running_ = false;
}

void MotionWebBridgeLinux::RevokeAllAuthorizedOrigins() {
    auto cfg = AppConfig::Load();
    cfg.ClearAuthorizedMotionOrigins();
    try {
        cfg.Save();
    } catch (...) {
    }
    session_authorized_origins_.clear();
    if (active_client_ && !IsLoopbackMotionOrigin(active_client_origin_)) {
        DisconnectClient(false);
    }
    if (on_authorized_origins_changed) on_authorized_origins_changed();
}

void MotionWebBridgeLinux::OpenInBrowser() const {
    const char* env_url = std::getenv("VOICESTICK_GAMES_URL");
    const std::string url = (env_url && env_url[0] != '\0')
                                ? std::string(env_url)
                                : std::string(AppConfig::games_url);
    g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr);
}

bool MotionWebBridgeLinux::OwnsDevice(const std::string& device_id) const {
    if (!active_client_) return false;
    for (const auto& [uuid, id] : uuid_to_device_id_) {
        if (id != device_id) continue;
        if (probing_uuids_.contains(uuid)) return true;
        if (last_frame_by_uuid_.contains(uuid) && bindings_.RoleForUuid(uuid).has_value()) {
            return true;
        }
    }
    return false;
}

void MotionWebBridgeLinux::ReceiveImuFrame(const std::string& device_id, const ImuStreamFrame& frame) {
    if (!active_client_) return;
    auto dev = FindDeviceById(device_id);
    if (!dev || !dev->has_gyro) return;
    const std::string& uuid = dev->uuid.text;
    uuid_to_device_id_[uuid] = device_id;

    const bool busy = !is_voice_busy_ || is_voice_busy_();
    if (probing_uuids_.contains(uuid) && join_.has_value() && !busy &&
        frame.gx.has_value() && frame.gy.has_value() && frame.gz.has_value() &&
        dev->gyro_lsb_per_dps > 0.0) {
        auto& detector = probe_detectors_[uuid];
        const std::int64_t ts_us = static_cast<std::int64_t>(frame.timestamp_ms) * 1000;
        if (detector.Sample(*frame.gx, *frame.gy, *frame.gz, dev->gyro_lsb_per_dps, ts_us)) {
            ProbeSwing(uuid, join_->Token());
        }
    }

    if (!last_frame_by_uuid_.contains(uuid) || !bindings_.RoleForUuid(uuid).has_value()) {
        return;
    }
    auto wire = EncodeMotionWireSample(frame, dev->uuid.bytes);
    if (!wire) return;
    last_frame_by_uuid_[uuid] = MonotonicSeconds();
    if (streaming_uuids_.insert(uuid).second) {
        PublishRoster();
    }
    SendBinary(*wire);
}

bool MotionWebBridgeLinux::ClaimDevice(const std::string& device_id) {
    if (!active_client_ || !claim_role_ || OwnsDevice(device_id)) return false;
    if (is_voice_busy_ && is_voice_busy_()) return false;
    const auto devices = get_motion_devices_ ? get_motion_devices_() : std::vector<MotionDevice>{};
    auto it = std::find_if(devices.begin(), devices.end(),
                           [&](const MotionDevice& d) { return d.device_id == device_id; });
    if (it == devices.end()) return false;
    const MotionDevice device = *it;
    const MotionRole role = *claim_role_;
    const std::string key = MotionRoleName(role);
    std::vector<MotionRole> roles{role};
    std::map<std::string, std::string> assignments{{key, device.uuid.text}};
    if (claim_keep_existing_ && role != MotionRole::kRacket) {
        const auto& existing = bindings_.Assignments();
        const std::string other = (role == MotionRole::kRightHand) ? "leftHand" : "rightHand";
        auto prev = existing.find(other);
        if (prev == existing.end() && role == MotionRole::kRightHand) {
            prev = existing.find("racket");
        }
        if (prev != existing.end() && prev->second != device.uuid.text) {
            roles = {MotionRole::kLeftHand, MotionRole::kRightHand};
            assignments[other] = prev->second;
        }
    }
    MotionInputRequest req;
    req.roles = std::move(roles);
    req.assignments = std::move(assignments);
    MotionBindings next;
    if (!next.Apply(req, devices)) return false;
    bindings_ = std::move(next);
    claim_role_.reset();
    claimed_presses_.insert(device_id);
    UpdateSession();
    if (ble_) ble_->TriggerHaptic(0.65, 16, 170, 1, device_id);
    cJSON* result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "type", "claimed");
    cJSON_AddStringToObject(result, "deviceId", device.uuid.text.c_str());
    cJSON_AddStringToObject(result, "deviceName", device.name.c_str());
    cJSON_AddStringToObject(result, "role", key.c_str());
    if (char* text = cJSON_PrintUnformatted(result)) {
        SendText(text);
        cJSON_free(text);
    }
    cJSON_Delete(result);
    return true;
}

bool MotionWebBridgeLinux::HandleButton(const std::string& device_id,
                                        const std::string& button,
                                        bool is_down,
                                        std::uint32_t timestamp_ms) {
    if (!active_client_) return false;
    if (button == "primary") {
        if (!is_down && claimed_presses_.erase(device_id) > 0) return true;
        if (is_down && ClaimDevice(device_id)) return true;
    }
    auto dev = FindDeviceById(device_id);
    if (!dev) return false;
    const std::string& uuid = dev->uuid.text;
    if (!last_frame_by_uuid_.contains(uuid) || !bindings_.RoleForUuid(uuid).has_value()) {
        return false;
    }
    SendText(SerializeMotionButtonEvent(uuid, button, is_down, timestamp_ms));
    return true;
}

void MotionWebBridgeLinux::Identify(const std::string& device_id) {
    if (!active_client_ || bindings_.Roles().empty()) return;
    auto dev = FindDeviceById(device_id);
    if (!dev) return;
    const std::string& uuid = dev->uuid.text;
    const bool busy = !is_voice_busy_ || is_voice_busy_();
    if (!last_frame_by_uuid_.contains(uuid) && busy) return;
    SendText(SerializeMotionIdentifyEvent(uuid));
}

void MotionWebBridgeLinux::NotifyDevicesChanged() {
    if (active_client_) {
        UpdateSession();
    }
}

void MotionWebBridgeLinux::OnWebsocketConnected(SoupServer*,
                                                SoupServerMessage* msg,
                                                const char*,
                                                SoupWebsocketConnection* conn,
                                                gpointer user_data) {
    auto* self = static_cast<MotionWebBridgeLinux*>(user_data);
    if (self) self->HandleIncomingConnection(msg, conn);
}

void MotionWebBridgeLinux::HandleIncomingConnection(SoupServerMessage* msg, SoupWebsocketConnection* conn) {
    if (!conn) return;
    auto* headers = msg ? soup_server_message_get_request_headers(msg) : nullptr;
    const char* raw_origin = headers ? soup_message_headers_get_one(headers, "Origin") : nullptr;
    const std::string normalized = NormalizeMotionOrigin(raw_origin ? raw_origin : "");
    if (!IsStructurallyValidMotionOrigin(normalized)) {
        LogApp(std::string("MotionWebBridge rejected malformed origin: ") + (raw_origin ? raw_origin : ""));
        soup_websocket_connection_close(conn, SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION, "Malformed origin");
        return;
    }
    soup_websocket_connection_set_keepalive_interval(conn, 15);
    if (IsOriginAuthorized(normalized)) {
        ActivateAuthorizedConnection(conn, normalized);
        return;
    }
    if (is_prompting_authorization_) {
        soup_websocket_connection_close(conn, SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION,
                                        "Authorization prompt already open");
        return;
    }
    RequestAuthorization(conn, normalized);
}

bool MotionWebBridgeLinux::IsOriginAuthorized(const std::string& normalized_origin) const {
    if (IsLoopbackMotionOrigin(normalized_origin)) return true;
    if (!normalized_origin.empty() && session_authorized_origins_.contains(normalized_origin)) {
        return true;
    }
    if (normalized_origin.empty()) return false;
    const auto cfg = AppConfig::Load();
    return std::find(cfg.authorized_motion_origins.begin(),
                     cfg.authorized_motion_origins.end(),
                     normalized_origin) != cfg.authorized_motion_origins.end();
}

void MotionWebBridgeLinux::RequestAuthorization(SoupWebsocketConnection* conn,
                                                const std::string& normalized_origin) {
    const std::string display_origin = normalized_origin.empty() ? "Unknown local client" : normalized_origin;
    if (!on_request_authorization) {
        const auto denied = SerializeMotionAuthMessage("auth_denied", display_origin);
        soup_websocket_connection_send_text(conn, denied.c_str());
        soup_websocket_connection_close(conn, SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION, "Denied");
        return;
    }

    is_prompting_authorization_ = true;
    g_object_ref(conn);

    struct PendingAuthState {
        bool closed = false;
        gulong closed_handler = 0;
    };
    auto state = std::make_shared<PendingAuthState>();
    auto* raw_state = new std::weak_ptr<PendingAuthState>(state);
    state->closed_handler = g_signal_connect_data(
        conn, "closed",
        reinterpret_cast<GCallback>(+[](SoupWebsocketConnection*, gpointer data) {
            auto* weak = static_cast<std::weak_ptr<PendingAuthState>*>(data);
            if (auto locked = weak->lock()) locked->closed = true;
        }),
        raw_state,
        [](gpointer data, GClosure*) { delete static_cast<std::weak_ptr<PendingAuthState>*>(data); },
        static_cast<GConnectFlags>(0));

    const auto auth_req = SerializeMotionAuthMessage("auth_required", display_origin);
    soup_websocket_connection_send_text(conn, auth_req.c_str());

    on_request_authorization(display_origin, [this, conn, normalized_origin, display_origin, state](AuthDecision decision) {
        is_prompting_authorization_ = false;
        if (state->closed_handler && g_signal_handler_is_connected(conn, state->closed_handler)) {
            g_signal_handler_disconnect(conn, state->closed_handler);
        }
        const bool still_open =
            running_ && !state->closed &&
            soup_websocket_connection_get_state(conn) == SOUP_WEBSOCKET_STATE_OPEN;
        if (!still_open) {
            g_object_unref(conn);
            return;
        }
        if (decision == AuthDecision::kAllowAlways) {
            if (!normalized_origin.empty()) {
                auto cfg = AppConfig::Load();
                cfg.AddAuthorizedMotionOrigin(normalized_origin);
                try {
                    cfg.Save();
                } catch (...) {
                }
                if (on_authorized_origins_changed) on_authorized_origins_changed();
            }
            ActivateAuthorizedConnection(conn, normalized_origin);
        } else if (decision == AuthDecision::kAllowOnce) {
            if (!normalized_origin.empty()) {
                session_authorized_origins_.insert(normalized_origin);
            }
            ActivateAuthorizedConnection(conn, normalized_origin);
        } else {
            const auto denied = SerializeMotionAuthMessage("auth_denied", display_origin);
            soup_websocket_connection_send_text(conn, denied.c_str());
            soup_websocket_connection_close(conn, SOUP_WEBSOCKET_CLOSE_NORMAL, "Denied");
        }
        g_object_unref(conn);
    });
}

void MotionWebBridgeLinux::ActivateAuthorizedConnection(SoupWebsocketConnection* conn,
                                                        const std::string& normalized_origin) {
    DisconnectClient(true);
    active_client_ = SOUP_WEBSOCKET_CONNECTION(g_object_ref(conn));
    active_client_origin_ = normalized_origin;

    g_signal_connect(active_client_, "message",
                     reinterpret_cast<GCallback>(+[](SoupWebsocketConnection* source,
                                                     gint type,
                                                     GBytes* bytes,
                                                     gpointer user) {
                         auto* self = static_cast<MotionWebBridgeLinux*>(user);
                         if (!self || self->active_client_ != source) return;
                         if (type != SOUP_WEBSOCKET_DATA_TEXT) return;
                         gsize size = 0;
                         const auto* raw = static_cast<const char*>(g_bytes_get_data(bytes, &size));
                         if (!raw || size == 0) return;
                         self->HandleClientTextMessage(std::string_view(raw, size));
                     }),
                     this);

    g_signal_connect(active_client_, "closed",
                     reinterpret_cast<GCallback>(+[](SoupWebsocketConnection* source, gpointer user) {
                         auto* self = static_cast<MotionWebBridgeLinux*>(user);
                         if (self && self->active_client_ == source) {
                             self->DisconnectClient(false);
                         }
                     }),
                     this);

    StartHeartbeat();
    SendText(SerializeMotionWelcome(active_client_origin_, MonotonicSeconds()));
    UpdateSession();
}

void MotionWebBridgeLinux::HandleClientTextMessage(std::string_view text) {
    auto* root = cJSON_ParseWithLength(text.data(), text.size());
    if (root) {
        auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
        if (const auto* action = cJSON_GetObjectItemCaseSensitive(root, "action");
            cJSON_IsString(action) && action->valuestring) {
            const std::string_view act(action->valuestring);
            if (act == "ping") {
                double client_time = 0.0;
                if (const auto* ct = cJSON_GetObjectItemCaseSensitive(root, "clientTime");
                    cJSON_IsNumber(ct)) {
                    client_time = ct->valuedouble;
                }
                SendText(SerializeMotionPong(client_time, MonotonicSeconds()));
                return;
            }
            if (act == "haptic") {
                double intensity = 0.8;
                if (const auto* v = cJSON_GetObjectItemCaseSensitive(root, "intensity"); cJSON_IsNumber(v)) {
                    intensity = v->valuedouble;
                }
                intensity = std::clamp(intensity, 0.0, 1.0);

                int duration_ms = 12;
                if (const auto* v = cJSON_GetObjectItemCaseSensitive(root, "durationMs"); cJSON_IsNumber(v)) {
                    duration_ms = static_cast<int>(std::lround(v->valuedouble));
                } else if (const auto* v2 = cJSON_GetObjectItemCaseSensitive(root, "duration_ms"); cJSON_IsNumber(v2)) {
                    duration_ms = static_cast<int>(std::lround(v2->valuedouble));
                }
                duration_ms = std::clamp(duration_ms, 1, 2000);

                int freq_hz = 170;
                if (const auto* v = cJSON_GetObjectItemCaseSensitive(root, "freqHz"); cJSON_IsNumber(v)) {
                    freq_hz = static_cast<int>(std::lround(v->valuedouble));
                } else if (const auto* v2 = cJSON_GetObjectItemCaseSensitive(root, "freq_hz"); cJSON_IsNumber(v2)) {
                    freq_hz = static_cast<int>(std::lround(v2->valuedouble));
                }
                freq_hz = std::clamp(freq_hz, 50, 500);

                int brake = 1;
                if (const auto* v = cJSON_GetObjectItemCaseSensitive(root, "brake"); cJSON_IsNumber(v)) {
                    brake = static_cast<int>(std::lround(v->valuedouble));
                }
                brake = std::clamp(brake, 0, 10);

                std::set<std::string> target_uuids;
                if (const auto* raw_id = cJSON_GetObjectItemCaseSensitive(root, "deviceId");
                    cJSON_IsString(raw_id) && raw_id->valuestring) {
                    if (auto parsed = ParseMotionUuid(raw_id->valuestring)) {
                        target_uuids.insert(parsed->text);
                    }
                } else if (const auto* raw_role = cJSON_GetObjectItemCaseSensitive(root, "role");
                           cJSON_IsString(raw_role) && raw_role->valuestring) {
                    const auto& assignments = bindings_.Assignments();
                    if (auto it = assignments.find(raw_role->valuestring); it != assignments.end()) {
                        target_uuids.insert(it->second);
                    }
                } else {
                    for (const auto& [_, uuid] : bindings_.Assignments()) {
                        target_uuids.insert(uuid);
                    }
                }

                if (ble_) {
                    for (const auto& uuid : target_uuids) {
                        if (auto dev_id = DeviceIdForUuid(uuid)) {
                            ble_->TriggerHaptic(intensity, duration_ms, freq_hz, brake, *dev_id);
                        }
                    }
                }
                return;
            }
            if (act == "arm_claim") {
                const auto* keep = cJSON_GetObjectItemCaseSensitive(root, "keepExisting");
                claim_keep_existing_ = cJSON_IsTrue(keep);
                if (!claim_keep_existing_) {
                    MotionInputRequest release_req;
                    release_req.roles = bindings_.Roles().empty()
                                            ? std::vector<MotionRole>{MotionRole::kRacket}
                                            : bindings_.Roles();
                    release_req.assignments = std::map<std::string, std::string>{};
                    const auto devices = get_motion_devices_ ? get_motion_devices_() : std::vector<MotionDevice>{};
                    bindings_.Apply(release_req, devices);
                }
                join_.reset();
                unavailable_uuids_.clear();
                unavailable_since_by_uuid_.clear();
                std::string role_name;
                if (const auto* raw_role = cJSON_GetObjectItemCaseSensitive(root, "role");
                    cJSON_IsString(raw_role) && raw_role->valuestring) {
                    role_name = raw_role->valuestring;
                }
                claim_role_ = MotionRoleFromName(role_name).value_or(MotionRole::kRacket);
                UpdateSession();
                SendText("{\"type\":\"claim_armed\",\"role\":\"" + MotionRoleName(*claim_role_) + "\"}");
                return;
            }
            if (act == "release") {
                claim_role_.reset();
                claimed_presses_.clear();
                MotionInputRequest release_req;
                release_req.roles = bindings_.Roles().empty()
                                        ? std::vector<MotionRole>{MotionRole::kRacket}
                                        : bindings_.Roles();
                release_req.assignments = std::map<std::string, std::string>{};
                const auto devices = get_motion_devices_ ? get_motion_devices_() : std::vector<MotionDevice>{};
                bindings_.Apply(release_req, devices);
                join_.reset();
                unavailable_uuids_.clear();
                unavailable_since_by_uuid_.clear();
                UpdateSession();
                return;
            }
        }
    }

    const auto devices = get_motion_devices_ ? get_motion_devices_() : std::vector<MotionDevice>{};
    if (auto req = ParseMotionInputRequest(text); req && bindings_.Apply(*req, devices)) {
        claim_role_.reset();
        if (req->swing_to_join.value_or(false)) {
            join_.emplace(req->roles);
            unavailable_uuids_.clear();
            unavailable_since_by_uuid_.clear();
        } else if (req->assignments.has_value()) {
            join_.reset();
            unavailable_uuids_.clear();
            unavailable_since_by_uuid_.clear();
        }
        UpdateSession();
    } else {
        PublishRoster();
    }
}

void MotionWebBridgeLinux::StartHeartbeat() {
    StopHeartbeat();
    heartbeat_source_ = g_timeout_add(800, [](gpointer data) -> gboolean {
        auto* self = static_cast<MotionWebBridgeLinux*>(data);
        if (!self || !self->active_client_) return G_SOURCE_REMOVE;
        self->UpdateSession();
        return G_SOURCE_CONTINUE;
    }, this);
}

void MotionWebBridgeLinux::StopHeartbeat() {
    if (heartbeat_source_) {
        g_source_remove(heartbeat_source_);
        heartbeat_source_ = 0;
    }
}

void MotionWebBridgeLinux::ProbeSwing(const std::string& uuid, int token) {
    const bool busy = !is_voice_busy_ || is_voice_busy_();
    if (!active_client_ || busy || !join_.has_value()) return;
    if (!join_->Report(uuid, token, MonotonicSeconds())) return;
    struct SettleCtx {
        MotionWebBridgeLinux* self;
        std::shared_ptr<std::atomic_bool> alive;
        int token;
    };
    auto* ctx = new SettleCtx{this, alive_token_, token};
    g_timeout_add(static_cast<guint>(SwingJoin::kSettleTimeSeconds * 1000.0),
                  [](gpointer data) -> gboolean {
                      std::unique_ptr<SettleCtx> ctx(static_cast<SettleCtx*>(data));
                      if (ctx->alive->load() && ctx->self && ctx->self->active_client_ &&
                          ctx->self->join_.has_value() &&
                          ctx->self->join_->Token() == ctx->token) {
                          ctx->self->UpdateSession();
                      }
                      return G_SOURCE_REMOVE;
                  },
                  ctx);
}

void MotionWebBridgeLinux::UpdateSession() {
    if (!active_client_) return;
    const auto devices = get_motion_devices_ ? get_motion_devices_() : std::vector<MotionDevice>{};
    bindings_.Discover(devices);

    std::set<std::string> connected_uuids;
    std::set<std::string> probe_capable_uuids;
    for (const auto& d : devices) {
        connected_uuids.insert(d.uuid.text);
        uuid_to_device_id_[d.uuid.text] = d.device_id;
        if (d.has_gyro && d.gyro_lsb_per_dps > 0.0) {
            probe_capable_uuids.insert(d.uuid.text);
        }
    }
    std::erase_if(unavailable_uuids_, [&](const std::string& u) { return !connected_uuids.contains(u); });

    const double now = MonotonicSeconds();
    for (auto it = unavailable_since_by_uuid_.begin(); it != unavailable_since_by_uuid_.end();) {
        if (!connected_uuids.contains(it->first) || now - it->second >= 3.0) {
            unavailable_uuids_.erase(it->first);
            it = unavailable_since_by_uuid_.erase(it);
        } else {
            ++it;
        }
    }
    const bool busy = !is_voice_busy_ || is_voice_busy_();
    if (join_.has_value()) {
        join_->Update(probe_capable_uuids, busy, now);
        if (join_->Prompt().phase == SwingPromptPhase::kJoined && bindings_.Assignments().empty()) {
            MotionInputRequest apply_req;
            apply_req.roles = bindings_.Roles();
            apply_req.assignments = join_->Chosen();
            bindings_.Apply(apply_req, devices);
        }
    }

    const std::set<std::string> next_probes = join_.has_value() ? join_->Candidates() : std::set<std::string>{};
    std::set<std::string> wanted_uuids;
    for (const auto& [_, uuid] : bindings_.Assignments()) {
        if (connected_uuids.contains(uuid)) wanted_uuids.insert(uuid);
    }

    for (const auto& uuid : probing_uuids_) {
        if (!next_probes.contains(uuid) && !wanted_uuids.contains(uuid)) {
            if (auto dev_id = DeviceIdForUuid(uuid)) {
                if (ble_) ble_->StopImu(*dev_id);
                if (on_device_released) on_device_released(*dev_id);
            }
            probe_detectors_.erase(uuid);
        }
    }

    std::set<std::string> added_probes;
    for (const auto& uuid : next_probes) {
        if (!probing_uuids_.contains(uuid)) added_probes.insert(uuid);
    }
    probing_uuids_ = next_probes;
    for (const auto& uuid : added_probes) {
        probe_detectors_[uuid].Reset();
        if (auto dev_id = DeviceIdForUuid(uuid); dev_id && ble_) {
            ble_->SetDisplay("idle", "Swing to join", *dev_id);
            ble_->StartImu(*dev_id, true, 50, 3000);
        }
    }
    for (const auto& uuid : probing_uuids_) {
        if (!added_probes.contains(uuid)) {
            if (auto dev_id = DeviceIdForUuid(uuid); dev_id && ble_) {
                ble_->StartImu(*dev_id, true, 50, 3000);
            }
        }
    }

    std::vector<std::string> active_uuids;
    active_uuids.reserve(last_frame_by_uuid_.size());
    for (const auto& [uuid, _] : last_frame_by_uuid_) active_uuids.push_back(uuid);
    for (const auto& uuid : active_uuids) {
        const double seen = last_frame_by_uuid_[uuid];
        const auto current_role = bindings_.RoleForUuid(uuid);
        const double stall_limit = streaming_uuids_.contains(uuid) ? 2.4 : 6.0;
        if (!wanted_uuids.contains(uuid) || active_roles_by_uuid_[uuid] != current_role) {
            ReleaseDeviceByUuid(uuid);
        } else if (now - seen >= stall_limit) {
            ReleaseDeviceByUuid(uuid);
            unavailable_uuids_.insert(uuid);
            unavailable_since_by_uuid_[uuid] = now;
        } else if (streaming_uuids_.contains(uuid)) {
            if (auto dev_id = DeviceIdForUuid(uuid); dev_id && ble_) {
                ble_->RenewImu(*dev_id);
            }
        } else if (!busy) {
            if (auto dev_id = DeviceIdForUuid(uuid); dev_id && ble_) {
                ble_->StartImu(*dev_id, true, 100, 3000);
            }
        }
    }

    if (!busy) {
        for (const auto& uuid : wanted_uuids) {
            if (last_frame_by_uuid_.contains(uuid) || unavailable_uuids_.contains(uuid)) continue;
            const auto role = bindings_.RoleForUuid(uuid);
            active_roles_by_uuid_[uuid] = role;
            last_frame_by_uuid_[uuid] = now;
            probe_detectors_.erase(uuid);
            if (auto dev_id = DeviceIdForUuid(uuid); dev_id && ble_) {
                ble_->StartImu(*dev_id, true, 100, 3000);
                ble_->StopAudioIn(*dev_id);
                ble_->SetDisplay("idle", MotionRoleDisplayLabel(role), *dev_id);
            }
        }
    }

    PublishRoster();
}

void MotionWebBridgeLinux::PublishRoster() {
    if (!active_client_) return;
    MotionInputRoster roster;
    if (join_.has_value()) roster.swing_prompt = join_->Prompt();
    roster.devices = get_motion_devices_ ? get_motion_devices_() : std::vector<MotionDevice>{};
    roster.assignments = bindings_.Assignments();
    roster.streaming = streaming_uuids_;
    roster.unavailable = unavailable_uuids_;
    roster.busy = is_voice_busy_ && is_voice_busy_();
    SendText(SerializeMotionRosterEnvelope(roster, MonotonicSeconds()));
}

void MotionWebBridgeLinux::ReleaseDeviceByUuid(const std::string& uuid) {
    const auto dev_id = DeviceIdForUuid(uuid);
    if (dev_id && ble_) ble_->StopImu(*dev_id);
    active_roles_by_uuid_.erase(uuid);
    streaming_uuids_.erase(uuid);
    last_frame_by_uuid_.erase(uuid);
    if (dev_id && on_device_released) on_device_released(*dev_id);
}

void MotionWebBridgeLinux::DisconnectClient(bool notify_superseded) {
    StopHeartbeat();
    std::set<std::string> released_device_ids;
    for (const auto& [uuid, _] : last_frame_by_uuid_) {
        if (auto dev_id = DeviceIdForUuid(uuid)) {
            if (ble_) ble_->StopImu(*dev_id);
            released_device_ids.insert(*dev_id);
        }
    }
    for (const auto& uuid : probing_uuids_) {
        if (auto dev_id = DeviceIdForUuid(uuid)) {
            if (ble_) ble_->StopImu(*dev_id);
            released_device_ids.insert(*dev_id);
        }
    }
    active_roles_by_uuid_.clear();
    streaming_uuids_.clear();
    last_frame_by_uuid_.clear();
    probing_uuids_.clear();
    probe_detectors_.clear();
    join_.reset();
    claim_role_.reset();
    claimed_presses_.clear();
    bindings_ = MotionBindings{};
    unavailable_uuids_.clear();
    unavailable_since_by_uuid_.clear();

    SoupWebsocketConnection* old = active_client_;
    active_client_ = nullptr;
    active_client_origin_.clear();

    for (const auto& dev_id : released_device_ids) {
        if (on_device_released) on_device_released(dev_id);
    }

    if (old) {
        if (soup_websocket_connection_get_state(old) == SOUP_WEBSOCKET_STATE_OPEN) {
            if (notify_superseded) {
                const auto msg = SerializeMotionSuperseded();
                soup_websocket_connection_send_text(old, msg.c_str());
            }
            soup_websocket_connection_close(old, SOUP_WEBSOCKET_CLOSE_NORMAL, nullptr);
        }
        g_object_unref(old);
    }
}

void MotionWebBridgeLinux::SendText(const std::string& json) {
    if (!active_client_) return;
    if (soup_websocket_connection_get_state(active_client_) != SOUP_WEBSOCKET_STATE_OPEN) return;
    soup_websocket_connection_send_text(active_client_, json.c_str());
}

void MotionWebBridgeLinux::SendBinary(const ByteVector& data) {
    if (!active_client_ || data.empty()) return;
    if (soup_websocket_connection_get_state(active_client_) != SOUP_WEBSOCKET_STATE_OPEN) return;
    soup_websocket_connection_send_binary(active_client_, data.data(), data.size());
}

std::optional<MotionDevice> MotionWebBridgeLinux::FindDeviceById(const std::string& device_id) const {
    if (!get_motion_devices_) return std::nullopt;
    for (const auto& dev : get_motion_devices_()) {
        if (dev.device_id == device_id) return dev;
    }
    return std::nullopt;
}

std::optional<std::string> MotionWebBridgeLinux::DeviceIdForUuid(const std::string& uuid) const {
    if (auto it = uuid_to_device_id_.find(uuid); it != uuid_to_device_id_.end()) {
        return it->second;
    }
    if (get_motion_devices_) {
        for (const auto& dev : get_motion_devices_()) {
            if (dev.uuid.text == uuid) return dev.device_id;
        }
    }
    return std::nullopt;
}

} // namespace voicestick

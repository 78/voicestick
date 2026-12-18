#include "motion_web_bridge_win.h"

#include "cJSON.h"
#include "log.h"
#include "voice_stick_coordinator.h"
#include "../../shared/ble_json.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace voicestick {

namespace {

constexpr double kHeartbeatSeconds = 0.8;
constexpr double kSampleTimeoutSeconds = 2.4;
constexpr double kFirstSampleTimeoutSeconds = 6.0;
constexpr double kStreamRetrySeconds = 3.0;
constexpr int kLeaseMs = 3000;

double MonotonicSeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string BrowserOrigin(std::string_view raw) {
    // Origin is a serialized HTTP(S) origin, without paths, credentials, or a list of values.
    const auto origin = NormalizeMotionOrigin(raw);
    if (origin.empty() || origin.size() != raw.size() || !IsStructurallyValidMotionOrigin(origin) ||
        std::ranges::any_of(origin, [](unsigned char ch) {
            return !std::isalnum(ch) && std::string_view(":/.-[]").find(ch) == std::string_view::npos;
        })) return {};
    return origin;
}

std::optional<double> JsonInteger(const cJSON* message, const char* name) {
    const auto value = ble_json::Double(message, name);
    if (value && std::trunc(*value) == *value) return value;
    return std::nullopt;
}

} // namespace

MotionWebBridgeWin::MotionWebBridgeWin(BleCentral& ble, AppConfig& config,
                                       std::function<std::vector<MotionDevice>()> devices,
                                       std::function<bool()> busy)
    : ble_(ble), config_(config), devices_(std::move(devices)), busy_(std::move(busy)) {
    server_.on_connected = [this](ClientId id, std::string_view origin) { OnConnected(id, origin); };
    server_.on_text = [this](ClientId id, std::string_view text) {
        if (active_ && active_->id == id) HandleMessage(text);
    };
    server_.on_closed = [this](ClientId id) {
        if (active_ && active_->id == id) Disconnect();
    };
}

MotionWebBridgeWin::~MotionWebBridgeWin() { Stop(); }

bool MotionWebBridgeWin::Start(HWND window, UINT message, std::string& error, std::uint16_t port) {
    return server_.Start(window, message, port, error);
}

void MotionWebBridgeWin::Stop() {
    Disconnect();
    pending_.reset();
    session_authorizations_.clear();
    server_.Stop();
}

void MotionWebBridgeWin::HandleSocketMessage(WPARAM socket, LPARAM event) {
    server_.HandleSocketMessage(socket, event);
}

void MotionWebBridgeWin::Tick() {
    server_.Tick();
    if (!active_) return;
    const double now = MonotonicSeconds();
    const bool heartbeat = now >= next_heartbeat_;
    if (heartbeat || (settle_at_ && now >= settle_at_)) {
        if (heartbeat) next_heartbeat_ = now + kHeartbeatSeconds;
        if (now >= settle_at_) settle_at_ = 0;
        UpdateSession(heartbeat);
    }
}

void MotionWebBridgeWin::OnConnected(ClientId id, std::string_view raw_origin) {
    auto origin = BrowserOrigin(raw_origin);
    if (origin.empty()) {
        server_.Close(id, 1008);
        return;
    }
    if (IsLoopbackMotionOrigin(origin) || session_authorizations_.contains(origin) ||
        std::ranges::find(config_.authorized_motion_origins, origin) != config_.authorized_motion_origins.end()) {
        Activate({id, std::move(origin)});
        return;
    }
    if (pending_ || !on_request_authorization) {
        server_.Close(id, 1008);
        return;
    }
    pending_ = Connection{id, std::move(origin)};
    server_.SendText(id, SerializeMotionAuthMessage("auth_required", pending_->origin));
    on_request_authorization(id, pending_->origin);
}

bool MotionWebBridgeWin::IsAwaitingAuthorization(ClientId id) const {
    return pending_ && pending_->id == id && server_.IsOpen(id);
}

void MotionWebBridgeWin::CompleteAuthorization(ClientId id, Authorization decision) {
    if (!pending_ || pending_->id != id) return;
    auto connection = std::move(*pending_);
    pending_.reset();
    if (!server_.IsOpen(id)) return;
    if (decision == Authorization::kDeny) {
        server_.SendText(id, SerializeMotionAuthMessage("auth_denied", connection.origin));
        server_.Close(id, 1008);
        return;
    }
    if (decision == Authorization::kAllowAlways) {
        try {
            auto latest = AppConfig::Load();
            if (std::ranges::find(latest.authorized_motion_origins, connection.origin) ==
                latest.authorized_motion_origins.end()) {
                latest.authorized_motion_origins.push_back(connection.origin);
                std::ranges::sort(latest.authorized_motion_origins);
                latest.Save();
            }
            config_.authorized_motion_origins = std::move(latest.authorized_motion_origins);
        } catch (const std::exception& error) {
            LogApp(std::string("Could not save Games authorization: ") + error.what());
            session_authorizations_.insert(connection.origin);
        }
    } else {
        session_authorizations_.insert(connection.origin);
    }
    Activate(std::move(connection));
}

void MotionWebBridgeWin::RevokeAuthorizations() {
    auto latest = AppConfig::Load();
    latest.authorized_motion_origins.clear();
    latest.Save();
    config_.authorized_motion_origins.clear();
    session_authorizations_.clear();
    if (pending_) CompleteAuthorization(pending_->id, Authorization::kDeny);
    if (active_ && !IsLoopbackMotionOrigin(active_->origin)) Disconnect();
}

void MotionWebBridgeWin::Activate(Connection connection) {
    Disconnect(true);
    active_ = std::move(connection);
    next_heartbeat_ = MonotonicSeconds() + kHeartbeatSeconds;
    SendText(SerializeMotionWelcome(active_->origin, MonotonicSeconds()));
    UpdateSession();
}

void MotionWebBridgeWin::Disconnect(bool superseded) {
    if (!active_) return;
    const auto id = active_->id;
    if (superseded) SendText(SerializeMotionSuperseded());
    active_.reset();
    server_.Close(id);
    ReleaseDevices();
    roster_.clear();
}

void MotionWebBridgeWin::ReleaseDevices() {
    claim_.reset();
    auto streams = std::move(streams_);
    streams_.clear();
    for (const auto& [_, stream] : streams) StopStream(stream);
    bindings_ = MotionBindings{};
    join_.reset();
    unavailable_since_.clear();
    settle_at_ = 0;
    if (active_) UpdateSession();
}

void MotionWebBridgeWin::HandleMessage(std::string_view text) {
    const auto json = ble_json::ParseObject(std::string(text));
    if (!json) return;
    if (const auto* action = cJSON_GetObjectItemCaseSensitive(json.get(), "action");
        cJSON_IsString(action) && action->valuestring) {
        const std::string_view value(action->valuestring);
        if (value == "arm_claim") {
            keep_existing_ = ble_json::Bool(json.get(), "keepExisting").value_or(false);
            if (!keep_existing_) ReleaseDevices();
            join_.reset();
            unavailable_since_.clear();
            claim_ = MotionRoleFromName(ble_json::String(json.get(), "role")).value_or(MotionRole::kRacket);
            SendText("{\"type\":\"claim_armed\",\"role\":\"" + MotionRoleName(*claim_) + "\"}");
        } else if (value == "close_game_window") {
            if (active_ && active_->origin == "https://78.github.io" && on_close_game) on_close_game();
        } else if (value == "release") {
            ReleaseDevices();
        } else if (value == "ping") {
            const auto* time = cJSON_GetObjectItemCaseSensitive(json.get(), "clientTime");
            SendText(SerializeMotionPong(cJSON_IsNumber(time) ? time->valuedouble : 0, MonotonicSeconds()));
        } else if (value == "haptic") {
            HandleHaptic(json.get());
        }
        return;
    }
    if (const auto request = ParseMotionInputRequest(text); request && bindings_.Apply(*request, roster_)) {
        claim_.reset();
        if (request->swing_to_join.value_or(false)) {
            join_.emplace(request->roles);
            unavailable_since_.clear();
            settle_at_ = 0;
        } else if (request->assignments) {
            join_.reset();
            unavailable_since_.clear();
            settle_at_ = 0;
        }
        UpdateSession();
    } else {
        PublishRoster();
    }
}

void MotionWebBridgeWin::HandleHaptic(const cJSON* message) {
    std::optional<MotionUuid> target;
    if (const auto* id = cJSON_GetObjectItemCaseSensitive(message, "deviceId")) {
        const auto* value = cJSON_GetStringValue(id);
        if (!value || !(target = ParseMotionUuid(value))) return;
    }
    std::optional<MotionRole> role;
    if (!target) {
        if (const auto* role_field = cJSON_GetObjectItemCaseSensitive(message, "role")) {
            const auto* value = cJSON_GetStringValue(role_field);
            if (!value || !(role = MotionRoleFromName(value))) return;
        }
    }

    HapticPulse pulse;
    pulse.intensity = std::clamp(ble_json::Double(message, "intensity").value_or(pulse.intensity), 0.0, 1.0);
    const auto duration_ms = JsonInteger(message, "durationMs").value_or(
        JsonInteger(message, "duration_ms").value_or(pulse.duration_ms));
    const auto frequency_hz = JsonInteger(message, "freqHz").value_or(
        JsonInteger(message, "freq_hz").value_or(pulse.frequency_hz));
    pulse.duration_ms = static_cast<int>(std::clamp(duration_ms, 1.0, 2000.0));
    pulse.frequency_hz = static_cast<int>(std::clamp(frequency_hz, 50.0, 500.0));
    pulse.brake = static_cast<int>(std::clamp(JsonInteger(message, "brake").value_or(pulse.brake), 0.0, 10.0));

    for (const auto& [id, stream] : streams_) {
        if (!stream.role || (target && stream.device.uuid.bytes != target->bytes) ||
            (role && stream.role != role)) continue;
        ble_.TriggerHaptic(id, pulse);
    }
}

void MotionWebBridgeWin::UpdateSession(bool renew) {
    if (!active_) return;
    roster_ = devices_();
    bindings_.Discover(roster_);
    const bool busy = busy_();
    const auto now = MonotonicSeconds();
    std::set<std::string> connected;
    for (const auto& device : roster_) connected.insert(device.uuid.text);
    std::erase_if(unavailable_since_, [&](const auto& entry) {
        return !connected.contains(entry.first) || now - entry.second >= kStreamRetrySeconds;
    });

    if (join_) {
        join_->Update(connected, busy, now);
        if (join_->Prompt().phase == SwingPromptPhase::kJoined && bindings_.Assignments().empty()) {
            bindings_.Apply({bindings_.Roles(), std::nullopt, join_->Chosen()}, roster_);
        }
    }

    for (auto it = streams_.begin(); it != streams_.end();) {
        const auto& stream = it->second;
        const auto& uuid = stream.device.uuid.text;
        const auto role = bindings_.RoleForUuid(uuid);
        const bool probing = join_ && join_->Candidates().contains(uuid);
        const auto sample_timeout = stream.receiving ? kSampleTimeoutSeconds : kFirstSampleTimeoutSeconds;
        // Switching from a probe to an assigned role keeps the device in game mode.
        if (connected.contains(uuid) && !stream.role && role && !busy) {
            ++it;
            continue;
        }
        if (!connected.contains(uuid) || (stream.role ? stream.role != role : !probing)) {
            auto released = streams_.extract(it++);
            StopStream(released.mapped());
        } else if (stream.role && now - stream.last_sample >= sample_timeout) {
            unavailable_since_[uuid] = now;
            auto released = streams_.extract(it++);
            StopStream(released.mapped());
        } else {
            ++it;
        }
    }

    for (const auto& device : roster_) {
        const auto& uuid = device.uuid.text;
        const auto role = bindings_.RoleForUuid(uuid);
        const bool probing = join_ && join_->Candidates().contains(uuid);
        if ((!role && !probing) || unavailable_since_.contains(uuid)) continue;
        const auto it = streams_.find(device.device_id);
        if (it != streams_.end() && it->second.role == role) {
            if (renew) ble_.RenewImu(device.device_id, kLeaseMs);
        } else if (!busy) {
            streams_.insert_or_assign(device.device_id, Stream{device, role, now});
            ble_.StartImu(device.device_id, "6axis", role ? 100 : 50, kLeaseMs);
            if (role) ble_.StopAudioIn(device.device_id);
            ble_.SetDisplay("idle", role ? MotionRoleDisplayLabel(role) : "Swing to join", device.device_id);
        }
    }
    PublishRoster();
}

void MotionWebBridgeWin::StopStream(const Stream& stream) {
    ble_.StopImu(stream.device.device_id);
    if (on_device_released) on_device_released(stream.device.device_id);
}

void MotionWebBridgeWin::PublishRoster() {
    MotionInputRoster roster;
    if (join_) roster.swing_prompt = join_->Prompt();
    roster.devices = roster_;
    roster.assignments = bindings_.Assignments();
    for (const auto& [uuid, _] : unavailable_since_) roster.unavailable.insert(uuid);
    roster.busy = busy_();
    for (const auto& [_, stream] : streams_) {
        if (stream.role && stream.receiving) roster.streaming.insert(stream.device.uuid.text);
    }
    SendText(SerializeMotionRosterEnvelope(roster, MonotonicSeconds()));
}

void MotionWebBridgeWin::SendText(std::string_view text) {
    if (active_) server_.SendText(active_->id, text);
}

bool MotionWebBridgeWin::OwnsDevice(const std::string& device_id) const {
    const auto it = streams_.find(device_id);
    return it != streams_.end() && it->second.role.has_value();
}

void MotionWebBridgeWin::ReceiveImuFrame(const std::string& device_id, const ImuStreamFrame& frame) {
    const auto it = streams_.find(device_id);
    if (!active_ || it == streams_.end() || !frame.gx || !frame.gy || !frame.gz) return;
    auto& stream = it->second;
    const auto now = MonotonicSeconds();
    if (!stream.role) {
        if (join_ && !busy_() &&
            stream.detector.Sample(*frame.gx, *frame.gy, *frame.gz, stream.device.gyro_lsb_per_dps,
                                   static_cast<std::int64_t>(frame.timestamp_ms) * 1000) &&
            join_->Report(stream.device.uuid.text, join_->Token(), now)) {
            settle_at_ = now + SwingJoin::kSettleTimeSeconds;
        }
        return;
    }
    const auto bytes = EncodeMotionWireSample(frame, stream.device.uuid.bytes);
    if (!bytes) return;
    stream.last_sample = now;
    if (!stream.receiving) {
        stream.receiving = true;
        PublishRoster();
    }
    server_.SendBinary(active_->id, *bytes);
}

bool MotionWebBridgeWin::Claim(const std::string& id) {
    if (!active_ || !claim_ || busy_() || OwnsDevice(id)) return false;
    auto it = std::ranges::find(roster_, id, &MotionDevice::device_id);
    if (it == roster_.end()) return false;
    const auto device = *it;
    const auto role = *claim_;
    const auto key = MotionRoleName(role);
    std::vector<MotionRole> roles{role};
    std::map<std::string, std::string> assignments{{key, device.uuid.text}};
    if (keep_existing_ && role != MotionRole::kRacket) {
        const auto& existing = bindings_.Assignments();
        const auto other = role == MotionRole::kRightHand ? "leftHand" : "rightHand";
        auto previous = existing.find(other);
        if (previous == existing.end() && role == MotionRole::kRightHand) previous = existing.find("racket");
        if (previous != existing.end() && previous->second != device.uuid.text) {
            roles = {MotionRole::kLeftHand, MotionRole::kRightHand};
            assignments[other] = previous->second;
        }
    }
    MotionBindings next;
    if (!next.Apply({roles, std::nullopt, assignments}, roster_)) return false;
    bindings_ = std::move(next);
    claim_.reset();
    claimed_presses_.insert(id);
    UpdateSession();
    ble_.TriggerHaptic(id, {0.65,16,170,1});
    ble_json::Object result(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddStringToObject(result.get(), "type", "claimed");
    cJSON_AddStringToObject(result.get(), "deviceId", device.uuid.text.c_str());
    cJSON_AddStringToObject(result.get(), "deviceName", device.name.c_str());
    cJSON_AddStringToObject(result.get(), "role", key.c_str());
    if (auto text = cJSON_PrintUnformatted(result.get())) {
        SendText(text);
        cJSON_free(text);
    }
    return true;
}

bool MotionWebBridgeWin::HandleButton(const std::string& device_id, const std::string& button,
                                       bool is_down, std::uint32_t timestamp_ms) {
    if (button == "primary") {
        if (!is_down && claimed_presses_.erase(device_id)) return true;
        if (is_down && Claim(device_id)) return true;
    }
    if (!OwnsDevice(device_id)) return false;
    if (button == "primary" || button == "secondary") {
        SendText(SerializeMotionButtonEvent(streams_.at(device_id).device.uuid.text, button, is_down, timestamp_ms));
    }
    return true;
}

void MotionWebBridgeWin::Identify(const std::string& device_id) {
    if (OwnsDevice(device_id)) SendText(SerializeMotionIdentifyEvent(streams_.at(device_id).device.uuid.text));
}

void MotionWebBridgeWin::NotifyDevicesChanged() { UpdateSession(); }

} // namespace voicestick

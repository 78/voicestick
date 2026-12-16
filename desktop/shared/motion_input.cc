#include "motion_input.h"

#include "cJSON.h"

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/sha.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <limits>
#include <memory>
#include <random>

namespace voicestick {

namespace {

std::string FormatUuidUppercase(const std::array<std::uint8_t, 16>& b) {
    char buf[37] = {};
    std::snprintf(buf, sizeof(buf),
                  "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                  b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return std::string(buf);
}

int HexNibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::string TrimCopy(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
    return std::string(value);
}

std::string LowerCopy(std::string value) {
    for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

std::string PrintJson(cJSON* root) {
    char* raw = cJSON_PrintUnformatted(root);
    std::string out = raw ? raw : "{}";
    if (raw) cJSON_free(raw);
    return out;
}

} // namespace

std::string MotionRoleName(MotionRole role) {
    switch (role) {
    case MotionRole::kRacket: return "racket";
    case MotionRole::kLeftHand: return "leftHand";
    case MotionRole::kRightHand: return "rightHand";
    }
    return "racket";
}

std::string MotionRoleDisplayLabel(std::optional<MotionRole> role) {
    if (!role) return "Motion";
    switch (*role) {
    case MotionRole::kRacket: return "Racket";
    case MotionRole::kLeftHand: return "Left Hand";
    case MotionRole::kRightHand: return "Right Hand";
    }
    return "Motion";
}

std::optional<MotionRole> MotionRoleFromName(std::string_view name) {
    if (name == "racket") return MotionRole::kRacket;
    if (name == "leftHand") return MotionRole::kLeftHand;
    if (name == "rightHand") return MotionRole::kRightHand;
    return std::nullopt;
}

std::optional<MotionUuid> ParseMotionUuid(std::string_view text) {
    std::string hex;
    hex.reserve(32);
    for (char ch : text) {
        if (ch == '-') continue;
        if (HexNibble(ch) < 0) return std::nullopt;
        hex.push_back(ch);
    }
    if (hex.size() != 32) return std::nullopt;
    MotionUuid uuid;
    for (std::size_t i = 0; i < 16; ++i) {
        uuid.bytes[i] = static_cast<std::uint8_t>((HexNibble(hex[i * 2]) << 4) | HexNibble(hex[i * 2 + 1]));
    }
    uuid.text = FormatUuidUppercase(uuid.bytes);
    return uuid;
}

MotionUuid MotionUuidForDevice(const std::string& device_id, const std::string& reported_uuid) {
    if (!reported_uuid.empty()) {
        if (auto parsed = ParseMotionUuid(reported_uuid)) return *parsed;
    }
    std::string seed = "voicestick-motion-device:" + BleProtocol::NormalizeDeviceId(device_id);
    std::array<std::uint8_t, 32> digest{};
#ifdef _WIN32
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
               reinterpret_cast<PUCHAR>(seed.data()),
               static_cast<ULONG>(seed.size()), digest.data(), static_cast<ULONG>(digest.size()));
#else
    SHA256(reinterpret_cast<const unsigned char*>(seed.data()), seed.size(), digest.data());
#endif
    MotionUuid uuid;
    std::copy_n(digest.begin(), uuid.bytes.size(), uuid.bytes.begin());
    uuid.bytes[6] = static_cast<std::uint8_t>((uuid.bytes[6] & 0x0F) | 0x50); // version 5
    uuid.bytes[8] = static_cast<std::uint8_t>((uuid.bytes[8] & 0x3F) | 0x80); // RFC 4122 variant
    uuid.text = FormatUuidUppercase(uuid.bytes);
    return uuid;
}

MotionUuid RandomMotionUuid() {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<int> dist(0, 255);
    MotionUuid uuid;
    for (auto& b : uuid.bytes) b = static_cast<std::uint8_t>(dist(rng));
    uuid.bytes[6] = static_cast<std::uint8_t>((uuid.bytes[6] & 0x0F) | 0x40); // version 4
    uuid.bytes[8] = static_cast<std::uint8_t>((uuid.bytes[8] & 0x3F) | 0x80); // RFC 4122 variant
    uuid.text = FormatUuidUppercase(uuid.bytes);
    return uuid;
}

std::string SwingPromptPhaseName(SwingPromptPhase phase) {
    switch (phase) {
    case SwingPromptPhase::kWaiting: return "waiting";
    case SwingPromptPhase::kListening: return "listening";
    case SwingPromptPhase::kAmbiguous: return "ambiguous";
    case SwingPromptPhase::kTimedOut: return "timedOut";
    case SwingPromptPhase::kJoined: return "joined";
    }
    return "waiting";
}

void SwingProbeDetector::Reset() {
    quiet_since_us_ = 0;
    moving_since_us_ = 0;
    last_sample_us_ = 0;
    armed_ = false;
}

bool SwingProbeDetector::Sample(std::int16_t gx, std::int16_t gy, std::int16_t gz,
                                double gyro_lsb_per_dps, std::int64_t timestamp_us) {
    if (gyro_lsb_per_dps <= 0.0) return false;
    if (last_sample_us_ != 0 && timestamp_us - last_sample_us_ > 100'000) {
        Reset();
    }
    last_sample_us_ = timestamp_us;
    const double vx = static_cast<double>(gx) / gyro_lsb_per_dps;
    const double vy = static_cast<double>(gy) / gyro_lsb_per_dps;
    const double vz = static_cast<double>(gz) / gyro_lsb_per_dps;
    const double speed_sq = vx * vx + vy * vy + vz * vz;

    if (speed_sq < 50.0 * 50.0) {
        if (quiet_since_us_ == 0) quiet_since_us_ = timestamp_us;
        if (timestamp_us - quiet_since_us_ >= 100'000) armed_ = true;
    } else {
        quiet_since_us_ = 0;
    }

    if (!armed_ || speed_sq < 135.0 * 135.0) {
        moving_since_us_ = 0;
        return false;
    }
    if (moving_since_us_ == 0) moving_since_us_ = timestamp_us;
    if (timestamp_us - moving_since_us_ < 30'000) return false;
    Reset();
    return true;
}

SwingJoin::SwingJoin(std::vector<MotionRole> roles) : roles_(std::move(roles)) {
    if (roles_.empty()) roles_.push_back(MotionRole::kRacket);
    prompt_.phase = SwingPromptPhase::kWaiting;
    prompt_.role = roles_.front();
    prompt_.attempt_uuid = RandomMotionUuid().text;
}

void SwingJoin::Update(const std::set<std::string>& available, bool busy, double now) {
    if (prompt_.phase == SwingPromptPhase::kTimedOut || prompt_.phase == SwingPromptPhase::kJoined) {
        return;
    }
    for (const auto& [_, chosen_id] : chosen_) {
        if (!available.contains(chosen_id)) {
            chosen_.clear();
            prompt_.role = roles_.front();
            StopRound(SwingPromptPhase::kWaiting);
            expires_.reset();
            break;
        }
    }
    if (expires_.has_value() && now >= *expires_) {
        StopRound(SwingPromptPhase::kTimedOut);
        return;
    }
    std::set<std::string> eligible;
    for (const auto& id : available) {
        bool already_chosen = false;
        for (const auto& [_, chosen_id] : chosen_) {
            if (chosen_id == id) {
                already_chosen = true;
                break;
            }
        }
        if (!already_chosen) eligible.insert(id);
    }
    if (busy || eligible.empty()) {
        StopRound(SwingPromptPhase::kWaiting);
        return;
    }
    if (prompt_.phase == SwingPromptPhase::kAmbiguous && now < retry_at_) {
        return;
    }
    if (token_ == 0) {
        thread_local std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<int> dist(1, std::numeric_limits<int>::max());
        token_ = dist(rng);
        prompt_.phase = SwingPromptPhase::kListening;
        if (!expires_.has_value()) expires_ = now + kTimeoutSeconds;
    }
    candidates_ = std::move(eligible);
    if (settle_at_.has_value() && now >= *settle_at_) {
        if (moved_.size() == 1 && candidates_.contains(*moved_.begin())) {
            chosen_[MotionRoleName(prompt_.role)] = *moved_.begin();
            if (chosen_.size() == roles_.size()) {
                StopRound(SwingPromptPhase::kJoined);
            } else {
                prompt_.role = roles_[chosen_.size()];
                StopRound(SwingPromptPhase::kWaiting);
                expires_.reset();
                Update(available, busy, now);
            }
        } else {
            StopRound(SwingPromptPhase::kAmbiguous);
            retry_at_ = now + kAmbiguousRetrySeconds;
        }
    }
}

bool SwingJoin::Report(const std::string& uuid, int token, double now) {
    if (token == 0 || token != token_ || !candidates_.contains(uuid) ||
        prompt_.phase != SwingPromptPhase::kListening ||
        !expires_.has_value() || now >= *expires_) {
        return false;
    }
    if (settle_at_.has_value() && now > *settle_at_) return false;
    moved_.insert(uuid);
    if (settle_at_.has_value()) return false;
    settle_at_ = now + kSettleTimeSeconds;
    return true;
}

void SwingJoin::StopRound(SwingPromptPhase phase) {
    token_ = 0;
    candidates_.clear();
    moved_.clear();
    settle_at_.reset();
    prompt_.phase = phase;
}

bool MotionBindings::Apply(const MotionInputRequest& request, const std::vector<MotionDevice>& devices) {
    if (request.roles.empty()) return false;
    std::set<MotionRole> unique_roles(request.roles.begin(), request.roles.end());
    if (unique_roles.size() != request.roles.size()) return false;
    if (!roles_.empty() && request.roles != roles_) return false;

    if (request.swing_to_join.value_or(false)) {
        if (request.assignments.has_value()) return false;
        player_chose_ = true;
        assignments_.clear();
    }
    if (request.assignments.has_value()) {
        const auto& proposed = *request.assignments;
        if (!proposed.empty()) {
            std::set<std::string> expected_keys;
            for (auto role : request.roles) expected_keys.insert(MotionRoleName(role));
            if (proposed.size() != expected_keys.size()) return false;
            std::set<std::string> proposed_values;
            std::set<std::string> known_uuids;
            for (const auto& d : devices) known_uuids.insert(d.uuid.text);
            for (const auto& [role_key, dev_uuid] : proposed) {
                if (!expected_keys.contains(role_key)) return false;
                if (!proposed_values.insert(dev_uuid).second) return false;
                auto cur = assignments_.find(role_key);
                const bool retained = (cur != assignments_.end() && cur->second == dev_uuid);
                if (!known_uuids.contains(dev_uuid) && !retained) return false;
            }
        }
        assignments_ = proposed;
        player_chose_ = true;
    }
    roles_ = request.roles;
    Discover(devices);
    return true;
}

void MotionBindings::Discover(const std::vector<MotionDevice>& devices) {
    if (devices.size() > 1) player_chose_ = true;
    if (!player_chose_ && assignments_.empty() && roles_.size() == 1 && !devices.empty()) {
        assignments_[MotionRoleName(roles_.front())] = devices.front().uuid.text;
    }
}

std::optional<MotionRole> MotionBindings::RoleForUuid(const std::string& uuid) const {
    for (auto role : roles_) {
        auto it = assignments_.find(MotionRoleName(role));
        if (it != assignments_.end() && it->second == uuid) return role;
    }
    return std::nullopt;
}

std::optional<ByteVector> EncodeMotionWireSample(const ImuStreamFrame& frame,
                                                 const std::array<std::uint8_t, 16>& uuid_bytes) {
    if (!frame.gx.has_value() || !frame.gy.has_value() || !frame.gz.has_value()) {
        return std::nullopt;
    }
    ByteVector out;
    out.reserve(36);
    out.push_back(0x01);
    out.push_back(0x11);
    AppendLe16(out, frame.seq);
    AppendLe32(out, frame.timestamp_ms);
    AppendLe16(out, static_cast<std::uint16_t>(frame.ax));
    AppendLe16(out, static_cast<std::uint16_t>(frame.ay));
    AppendLe16(out, static_cast<std::uint16_t>(frame.az));
    AppendLe16(out, static_cast<std::uint16_t>(*frame.gx));
    AppendLe16(out, static_cast<std::uint16_t>(*frame.gy));
    AppendLe16(out, static_cast<std::uint16_t>(*frame.gz));
    out.insert(out.end(), uuid_bytes.begin(), uuid_bytes.end());
    return out;
}

std::string NormalizeMotionOrigin(std::string_view raw) {
    std::string trimmed = TrimCopy(raw);
    if (trimmed.empty() || LowerCopy(trimmed) == "null") return {};
    const auto scheme_pos = trimmed.find("://");
    if (scheme_pos == std::string::npos || scheme_pos == 0) return {};
    std::string scheme = LowerCopy(trimmed.substr(0, scheme_pos));
    for (char ch : scheme) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '+' && ch != '-' && ch != '.') {
            return {};
        }
    }
    std::string rest = trimmed.substr(scheme_pos + 3);
    const auto slash = rest.find_first_of("/?#");
    std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    if (authority.empty() || authority.find('@') != std::string::npos) return {};

    std::string host;
    std::string port;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos || close == 1) return {};
        host = LowerCopy(authority.substr(0, close + 1));
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return {};
            port = authority.substr(close + 2);
        }
    } else {
        const auto colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = LowerCopy(authority.substr(0, colon));
            port = authority.substr(colon + 1);
        } else {
            host = LowerCopy(authority);
        }
    }
    if (host.empty()) return {};
    for (char ch : host) {
        if (std::isspace(static_cast<unsigned char>(ch))) return {};
    }
    if (!port.empty()) {
        for (char ch : port) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) return {};
        }
        return scheme + "://" + host + ":" + port;
    }
    return scheme + "://" + host;
}

bool IsStructurallyValidMotionOrigin(std::string_view normalized) {
    if (normalized.empty()) return true;
    return normalized.starts_with("https://") || normalized.starts_with("http://");
}

bool IsLoopbackMotionOrigin(std::string_view normalized) {
    if (normalized.empty()) return false;
    const auto pos = normalized.find("://");
    if (pos == std::string_view::npos) return false;
    std::string_view authority = normalized.substr(pos + 3);
    std::string_view host = authority;
    if (!authority.empty() && authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return false;
        host = authority.substr(1, close - 1);
    } else if (const auto colon = authority.rfind(':'); colon != std::string_view::npos) {
        host = authority.substr(0, colon);
    }
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

std::optional<MotionInputRequest> ParseMotionInputRequest(std::string_view json) {
    auto* root = cJSON_ParseWithLength(json.data(), json.size());
    if (!root) return std::nullopt;
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    if (!cJSON_IsObject(root)) return std::nullopt;

    const auto* roles_arr = cJSON_GetObjectItemCaseSensitive(root, "roles");
    if (!cJSON_IsArray(roles_arr)) return std::nullopt;
    MotionInputRequest req;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, roles_arr) {
        if (!cJSON_IsString(item) || !item->valuestring) return std::nullopt;
        auto role = MotionRoleFromName(item->valuestring);
        if (!role) return std::nullopt;
        req.roles.push_back(*role);
    }
    if (req.roles.empty()) return std::nullopt;

    if (const auto* swing = cJSON_GetObjectItemCaseSensitive(root, "swingToJoin")) {
        if (cJSON_IsBool(swing)) {
            req.swing_to_join = cJSON_IsTrue(swing);
        } else if (!cJSON_IsNull(swing)) {
            return std::nullopt;
        }
    }

    if (const auto* assign = cJSON_GetObjectItemCaseSensitive(root, "assignments")) {
        if (cJSON_IsObject(assign)) {
            std::map<std::string, std::string> map;
            const cJSON* child = nullptr;
            cJSON_ArrayForEach(child, assign) {
                if (!child->string || !cJSON_IsString(child) || !child->valuestring) return std::nullopt;
                auto parsed_uuid = ParseMotionUuid(child->valuestring);
                if (!parsed_uuid) return std::nullopt;
                map[child->string] = parsed_uuid->text;
            }
            req.assignments = std::move(map);
        } else if (!cJSON_IsNull(assign)) {
            return std::nullopt;
        }
    }

    return req;
}

std::string SerializeMotionWelcome(const std::string& origin, double host_uptime) {
    auto* root = cJSON_CreateObject();
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    cJSON_AddStringToObject(root, "type", "welcome");
    cJSON_AddNumberToObject(root, "protocol", 1);
    cJSON_AddNumberToObject(root, "sampleRateHz", 100);
    cJSON_AddStringToObject(root, "imuCoordinateFrame", "right_up_front");
    cJSON_AddStringToObject(root, "origin", origin.c_str());
    cJSON_AddNumberToObject(root, "hostUptime", host_uptime);
    return PrintJson(root);
}

std::string SerializeMotionRosterEnvelope(const MotionInputRoster& roster, double host_uptime) {
    auto* root = cJSON_CreateObject();
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    cJSON_AddStringToObject(root, "type", "roster");
    cJSON_AddNumberToObject(root, "hostUptime", host_uptime);

    auto* r = cJSON_AddObjectToObject(root, "roster");
    if (roster.swing_prompt.has_value()) {
        auto* sp = cJSON_AddObjectToObject(r, "swingPrompt");
        cJSON_AddStringToObject(sp, "phase", SwingPromptPhaseName(roster.swing_prompt->phase).c_str());
        cJSON_AddStringToObject(sp, "role", MotionRoleName(roster.swing_prompt->role).c_str());
        cJSON_AddStringToObject(sp, "attempt", roster.swing_prompt->attempt_uuid.c_str());
    }

    auto* devices = cJSON_AddArrayToObject(r, "devices");
    for (const auto& d : roster.devices) {
        auto* dev = cJSON_CreateObject();
        cJSON_AddStringToObject(dev, "id", d.uuid.text.c_str());
        cJSON_AddStringToObject(dev, "name", d.name.c_str());
        cJSON_AddItemToArray(devices, dev);
    }

    auto* assignments = cJSON_AddObjectToObject(r, "assignments");
    for (const auto& [role, uuid] : roster.assignments) {
        cJSON_AddStringToObject(assignments, role.c_str(), uuid.c_str());
    }

    auto* streaming = cJSON_AddArrayToObject(r, "streaming");
    for (const auto& uuid : roster.streaming) {
        cJSON_AddItemToArray(streaming, cJSON_CreateString(uuid.c_str()));
    }

    auto* unavailable = cJSON_AddArrayToObject(r, "unavailable");
    for (const auto& uuid : roster.unavailable) {
        cJSON_AddItemToArray(unavailable, cJSON_CreateString(uuid.c_str()));
    }

    cJSON_AddBoolToObject(r, "busy", roster.busy ? 1 : 0);
    return PrintJson(root);
}

std::string SerializeMotionButtonEvent(const std::string& device_uuid,
                                       const std::string& button,
                                       bool is_down,
                                       std::uint32_t timestamp_ms) {
    auto* root = cJSON_CreateObject();
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    cJSON_AddStringToObject(root, "type", "button");
    cJSON_AddStringToObject(root, "deviceId", device_uuid.c_str());
    cJSON_AddStringToObject(root, "button", button.c_str());
    cJSON_AddStringToObject(root, "action", is_down ? "down" : "up");
    cJSON_AddNumberToObject(root, "timestamp_ms", static_cast<double>(timestamp_ms));
    return PrintJson(root);
}

std::string SerializeMotionIdentifyEvent(const std::string& device_uuid) {
    auto* root = cJSON_CreateObject();
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    cJSON_AddStringToObject(root, "type", "identify");
    cJSON_AddStringToObject(root, "deviceId", device_uuid.c_str());
    return PrintJson(root);
}

std::string SerializeMotionAuthMessage(std::string_view type, const std::string& origin) {
    auto* root = cJSON_CreateObject();
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    const std::string type_str(type);
    cJSON_AddStringToObject(root, "type", type_str.c_str());
    cJSON_AddStringToObject(root, "origin", origin.c_str());
    return PrintJson(root);
}

std::string SerializeMotionSuperseded() {
    return "{\"type\":\"superseded\"}";
}

std::string SerializeMotionPong(double client_time, double host_uptime) {
    auto* root = cJSON_CreateObject();
    auto cleanup = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(root, cJSON_Delete);
    cJSON_AddStringToObject(root, "type", "pong");
    cJSON_AddNumberToObject(root, "clientTime", client_time);
    cJSON_AddNumberToObject(root, "hostUptime", host_uptime);
    return PrintJson(root);
}

} // namespace voicestick

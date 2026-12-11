#pragma once

#include "ble_protocol.h"
#include "byte_utils.h"

#include <array>
#include <functional>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace voicestick {

class MotionBridge {
public:
    virtual ~MotionBridge() = default;
    virtual bool OwnsDevice(const std::string& device_id) const = 0;
    virtual void ReceiveImuFrame(const std::string& device_id, const ImuStreamFrame& frame) = 0;
    virtual bool HandleButton(const std::string& device_id, const std::string& button,
                              bool is_down, std::uint32_t timestamp_ms) = 0;
    virtual void Identify(const std::string& device_id) = 0;
    virtual void NotifyDevicesChanged() = 0;

    std::function<void(const std::string&)> on_device_released;
};

enum class MotionRole {
    kRacket,
    kLeftHand,
    kRightHand,
};

std::string MotionRoleName(MotionRole role);
std::string MotionRoleDisplayLabel(std::optional<MotionRole> role);
std::optional<MotionRole> MotionRoleFromName(std::string_view name);

struct MotionUuid {
    std::array<std::uint8_t, 16> bytes{};
    std::string text;

    bool operator==(const MotionUuid& other) const = default;
    bool operator<(const MotionUuid& other) const { return text < other.text; }
};

MotionUuid MotionUuidForDevice(const std::string& device_id, const std::string& reported_uuid = {});
MotionUuid RandomMotionUuid();
std::optional<MotionUuid> ParseMotionUuid(std::string_view text);

struct MotionDevice {
    std::string device_id;  // 4-char normalized VoiceStick ID
    MotionUuid uuid;
    std::string name;
    double gyro_lsb_per_dps = 0.0;
    bool has_gyro = false;
};

struct MotionInputRequest {
    std::vector<MotionRole> roles;
    std::optional<bool> swing_to_join;
    std::optional<std::map<std::string, std::string>> assignments;  // role_name -> canonical UUID string
};

enum class SwingPromptPhase {
    kWaiting,
    kListening,
    kAmbiguous,
    kTimedOut,
    kJoined,
};

std::string SwingPromptPhaseName(SwingPromptPhase phase);

struct SwingPrompt {
    SwingPromptPhase phase = SwingPromptPhase::kWaiting;
    MotionRole role = MotionRole::kRacket;
    std::string attempt_uuid;
};

struct MotionInputRoster {
    std::optional<SwingPrompt> swing_prompt;
    std::vector<MotionDevice> devices;
    std::map<std::string, std::string> assignments;  // role_name -> UUID string
    std::set<std::string> streaming;                 // UUID strings
    std::set<std::string> unavailable;               // UUID strings
    bool busy = false;
};

// Host-side swing-to-join detector (quiet grip followed by sustained rotation).
class SwingProbeDetector {
public:
    void Reset();
    bool Sample(std::int16_t gx, std::int16_t gy, std::int16_t gz,
                double gyro_lsb_per_dps, std::int64_t timestamp_us);

private:
    std::int64_t quiet_since_us_ = 0;
    std::int64_t moving_since_us_ = 0;
    std::int64_t last_sample_us_ = 0;
    bool armed_ = false;
};

// Sequential 1- or 2-hand swing-to-join coordinator.
class SwingJoin {
public:
    static constexpr double kSettleTimeSeconds = 0.35;
    static constexpr double kTimeoutSeconds = 12.0;
    static constexpr double kAmbiguousRetrySeconds = 0.6;

    explicit SwingJoin(std::vector<MotionRole> roles);

    const SwingPrompt& Prompt() const { return prompt_; }
    int Token() const { return token_; }
    const std::set<std::string>& Candidates() const { return candidates_; }
    const std::map<std::string, std::string>& Chosen() const { return chosen_; }

    void Update(const std::set<std::string>& available, bool busy, double now);
    bool Report(const std::string& uuid, int token, double now);

private:
    void StopRound(SwingPromptPhase phase);

    std::vector<MotionRole> roles_;
    SwingPrompt prompt_;
    int token_ = 0;
    std::set<std::string> candidates_;
    std::map<std::string, std::string> chosen_;
    std::optional<double> expires_;
    std::optional<double> settle_at_;
    double retry_at_ = 0.0;
    std::set<std::string> moved_;
};

// One-to-one role -> device UUID mapping.
class MotionBindings {
public:
    const std::vector<MotionRole>& Roles() const { return roles_; }
    const std::map<std::string, std::string>& Assignments() const { return assignments_; }

    bool Apply(const MotionInputRequest& request, const std::vector<MotionDevice>& devices);
    void Discover(const std::vector<MotionDevice>& devices);
    std::optional<MotionRole> RoleForUuid(const std::string& uuid) const;

private:
    std::vector<MotionRole> roles_;
    std::map<std::string, std::string> assignments_;
    bool player_chose_ = false;
};

// 36-byte MotionWire binary sample: 20-byte normalized 6-axis frame + 16-byte UUID.
std::optional<ByteVector> EncodeMotionWireSample(const ImuStreamFrame& frame,
                                                 const std::array<std::uint8_t, 16>& uuid_bytes);

// Origin validation helpers matching macOS MotionWebBridge.
std::string NormalizeMotionOrigin(std::string_view raw);
bool IsStructurallyValidMotionOrigin(std::string_view normalized);
bool IsLoopbackMotionOrigin(std::string_view normalized);

// JSON parsing & serialization for MotionWebBridge WebSocket messages.
std::optional<MotionInputRequest> ParseMotionInputRequest(std::string_view json);
std::string SerializeMotionWelcome(const std::string& origin, double host_uptime);
std::string SerializeMotionRosterEnvelope(const MotionInputRoster& roster, double host_uptime);
std::string SerializeMotionButtonEvent(const std::string& device_uuid,
                                       const std::string& button,
                                       bool is_down,
                                       std::uint32_t timestamp_ms);
std::string SerializeMotionIdentifyEvent(const std::string& device_uuid);
std::string SerializeMotionAuthMessage(std::string_view type, const std::string& origin);
std::string SerializeMotionSuperseded();
std::string SerializeMotionPong(double client_time, double host_uptime);

} // namespace voicestick

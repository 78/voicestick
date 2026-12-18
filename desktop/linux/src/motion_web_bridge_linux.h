#pragma once

#include "app_config.h"
#include "motion_input.h"
#include "voice_stick_coordinator.h"

#include <libsoup/soup.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace voicestick {

class MotionWebBridgeLinux : public MotionBridge {
public:
    static constexpr std::uint16_t kDefaultWsPort = 47892;

    enum class AuthDecision {
        kAllowAlways,
        kAllowOnce,
        kDeny,
    };

    explicit MotionWebBridgeLinux(BleCentral* ble, std::uint16_t ws_port = kDefaultWsPort);
    ~MotionWebBridgeLinux() override;

    bool Start(std::function<std::vector<MotionDevice>()> get_motion_devices,
               std::function<bool()> is_voice_busy,
               std::string* error_out = nullptr);
    void Stop();
    bool IsRunning() const { return running_; }
    std::uint16_t WsPort() const { return ws_port_; }
    bool HasActiveClient() const { return active_client_ != nullptr; }

    void RevokeAllAuthorizedOrigins();
    void OpenInBrowser() const;

    // MotionBridge interface
    bool OwnsDevice(const std::string& device_id) const override;
    void ReceiveImuFrame(const std::string& device_id, const ImuStreamFrame& frame) override;
    bool HandleButton(const std::string& device_id,
                      const std::string& button,
                      bool is_down,
                      std::uint32_t timestamp_ms) override;
    void Identify(const std::string& device_id) override;
    void NotifyDevicesChanged() override;

    // UI hooks (invoked on GLib main thread)
    std::function<void(std::string origin, std::function<void(AuthDecision)> respond)> on_request_authorization;
    std::function<void()> on_authorized_origins_changed;

private:
    static void OnWebsocketConnected(SoupServer* server,
                                     SoupServerMessage* msg,
                                     const char* path,
                                     SoupWebsocketConnection* conn,
                                     gpointer user_data);

    void HandleIncomingConnection(SoupServerMessage* msg, SoupWebsocketConnection* conn);
    bool IsOriginAuthorized(const std::string& normalized_origin) const;
    void RequestAuthorization(SoupWebsocketConnection* conn, const std::string& normalized_origin);
    void ActivateAuthorizedConnection(SoupWebsocketConnection* conn, const std::string& normalized_origin);
    void HandleClientTextMessage(std::string_view text);
    void StartHeartbeat();
    void StopHeartbeat();
    void UpdateSession();
    void PublishRoster();
    void ProbeSwing(const std::string& uuid, int token);
    void ReleaseDeviceByUuid(const std::string& uuid);
    bool ClaimDevice(const std::string& device_id);
    void DisconnectClient(bool notify_superseded);
    void SendText(const std::string& json);
    void SendBinary(const ByteVector& data);
    std::optional<MotionDevice> FindDeviceById(const std::string& device_id) const;
    std::optional<std::string> DeviceIdForUuid(const std::string& uuid) const;

    BleCentral* ble_ = nullptr;
    std::uint16_t ws_port_ = kDefaultWsPort;
    SoupServer* ws_server_ = nullptr;
    bool running_ = false;

    std::function<std::vector<MotionDevice>()> get_motion_devices_;
    std::function<bool()> is_voice_busy_;

    SoupWebsocketConnection* active_client_ = nullptr;
    std::string active_client_origin_;
    std::set<std::string> session_authorized_origins_;
    bool is_prompting_authorization_ = false;
    guint heartbeat_source_ = 0;

    std::optional<SwingJoin> join_;
    std::optional<MotionRole> claim_role_;
    bool claim_keep_existing_ = false;
    std::set<std::string> claimed_presses_;
    std::set<std::string> probing_uuids_;
    std::map<std::string, SwingProbeDetector> probe_detectors_;
    MotionBindings bindings_;
    std::map<std::string, double> last_frame_by_uuid_;
    std::map<std::string, std::string> uuid_to_device_id_;
    std::map<std::string, std::optional<MotionRole>> active_roles_by_uuid_;
    std::set<std::string> streaming_uuids_;
    std::set<std::string> unavailable_uuids_;
    std::map<std::string, double> unavailable_since_by_uuid_;
    std::shared_ptr<std::atomic_bool> alive_token_{std::make_shared<std::atomic_bool>(true)};
};

} // namespace voicestick

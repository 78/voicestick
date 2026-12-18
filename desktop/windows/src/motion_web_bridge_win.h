#pragma once

#include "websocket_server_win.h"

#include "app_config.h"
#include "motion_input.h"

#include <optional>

struct cJSON;

namespace voicestick {

class BleCentral;

class MotionWebBridgeWin final : public MotionBridge {
public:
    static constexpr std::uint16_t kDefaultPort = 47892;

    enum class Authorization { kDeny, kAllowOnce, kAllowAlways };
    using ClientId = WebSocketServerWin::ClientId;

    MotionWebBridgeWin(BleCentral& ble, AppConfig& config,
                       std::function<std::vector<MotionDevice>()> devices, std::function<bool()> busy);
    ~MotionWebBridgeWin() override;
    bool Start(HWND window, UINT message, std::string& error, std::uint16_t port = kDefaultPort);
    std::uint16_t Port() const { return server_.Port(); }
    void Stop();
    void HandleSocketMessage(WPARAM socket, LPARAM event);
    void Tick();
    void ReleaseDevices();
    std::function<void()> on_close_game;
    bool AwaitingClaim() const { return claim_.has_value(); }
    void CloseGameClient() { if (active_ && active_->origin == "https://78.github.io") Disconnect(); }
    void RevokeAuthorizations();
    bool IsAwaitingAuthorization(ClientId id) const;
    void CompleteAuthorization(ClientId id, Authorization decision);

    bool OwnsDevice(const std::string& device_id) const override;
    void ReceiveImuFrame(const std::string& device_id, const ImuStreamFrame& frame) override;
    bool HandleButton(const std::string& device_id, const std::string& button,
                      bool is_down, std::uint32_t timestamp_ms) override;
    void Identify(const std::string& device_id) override;
    void NotifyDevicesChanged() override;

    std::function<void(ClientId, std::string)> on_request_authorization;

private:
    struct Connection {
        ClientId id;
        std::string origin;
    };
    struct Stream {
        MotionDevice device;
        std::optional<MotionRole> role;
        double last_sample;
        bool receiving = false;
        SwingProbeDetector detector;
    };

    void OnConnected(ClientId id, std::string_view raw_origin);
    void Activate(Connection connection);
    void Disconnect(bool superseded = false);
    void HandleMessage(std::string_view text);
    void HandleHaptic(const cJSON* message);
    void UpdateSession(bool renew = false);
    void PublishRoster();
    void SendText(std::string_view text);
    void StopStream(const Stream& stream);

    BleCentral& ble_;
    AppConfig& config_;
    std::function<std::vector<MotionDevice>()> devices_;
    std::function<bool()> busy_;
    WebSocketServerWin server_;
    std::optional<Connection> pending_;
    std::optional<Connection> active_;
    std::set<std::string> session_authorizations_;
    MotionBindings bindings_;
    std::optional<MotionRole> claim_;
    bool keep_existing_ = false;
    std::set<std::string> claimed_presses_;
    bool Claim(const std::string& device_id);
    std::optional<SwingJoin> join_;
    std::map<std::string, Stream> streams_;
    std::map<std::string, double> unavailable_since_;
    std::vector<MotionDevice> roster_;
    double next_heartbeat_ = 0;
    double settle_at_ = 0;
};

} // namespace voicestick

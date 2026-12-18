#pragma once

#include "app_config.h"
#include "gesture_menu.h"
#include "firmware_update_dialog.h"
#include "input_injector_win.h"
#include "motion_web_bridge_win.h"
#include "onboarding_dialog.h"
#include "overlay_window.h"
#include "pair_device_dialog.h"
#include "settings_dialog.h"
#include "subtitle_window.h"
#include "voice_stick_coordinator.h"

#include <Windows.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace voicestick {

class GameWindow;
class Win32App : public VoiceStickUi {
public:
    explicit Win32App(HINSTANCE instance);
    int Run();

    void SetStatus(const std::string& status) override;
    void SetConnectedDevices(const std::vector<ConnectedDevice>& devices) override;
    void SetDeviceInfo(const DeviceInfo& info) override;
    void SetDeviceBatteryStatus(const std::string& device_id, const DeviceBatteryStatus& status) override;
    void SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id,
                         std::uint64_t revision) override;
    void SetPairingError(const std::string& device_id, const std::string& message) override;
    void SetPairedDeviceIds(const std::vector<std::string>& ids) override;
    void SetHasRecoverableInput(bool has_recoverable_input) override;
    void ShowListening(const OutputProfile& profile, const std::optional<std::string>& device_id) override;
    void ShowPartial(const std::string& text, const std::optional<std::string>& device_id) override;
    void ShowFinalCountdown(const std::string& text,
                            const std::optional<std::string>& device_id,
                            int duration_ms, std::function<void()> on_complete) override;
    void ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) override;
    std::optional<std::string> EditedConfirmationText() const override;
    void ConcealConfirmation() override;
    void ShowPasteHere() override;
    void ShowError(const std::string& text,
                   const std::optional<std::string>& device_id,
                   std::function<void()> on_complete) override;
    void ShowCloudUpgrade(const std::string& message,
                          const std::string& url,
                          const std::optional<std::string>& device_id) override;
    void HideOverlay(std::function<void()> on_hidden = {}) override;
    void ShowSubtitle(const std::string& text,
                      const std::string& device_id,
                      OverlayThemeColor color) override;
    void HideSubtitles() override;

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param);
    LRESULT HandleMessage(UINT message, WPARAM w_param, LPARAM l_param);
    bool CreateWindowInternal();
    void AddTrayIcon();
    void RemoveTrayIcon();
    void ShowTrayMenu();
    void ToggleSavedApp(const std::string& device_id);
    void ShowSideButtonNotice(const std::string& device_id, const std::string& text);
    bool SaveSideButtonOptions(AppConfig updated);
    void RebuildTooltip();
    void RegisterTaskbarMessage();
    bool ShowOnboardingIfNeeded();
    bool ShowOnboarding();
    void ShowPairDeviceDialog();
    void ShowSettings();
    bool StartGamesBridge(std::string& error);
    void StopGamesBridge();
    void OpenGames();
    GestureMenu gesture_menu_;
    std::shared_ptr<GameWindow> game_window_;
    void PromptGamesAuthorization(MotionWebBridgeWin::ClientId id, const std::string& origin);
    void SaveInputOptions();
    void SaveDeviceThemeColor(const std::string& device_id, OverlayThemeColor color);
    void SaveDeviceOverlayPosition(const std::string& device_id, OverlayPosition position);
    bool SaveDeviceOutputProfile(const std::string& device_id, OutputProfile profile);
    void PrepareOverlayForDevice(const std::optional<std::string>& device_id);
    void ApplyOverlayStyle(const std::optional<std::string>& device_id);
    void StartFirmwareUpdate(const std::string& device_id, std::string_view expected_version);
    void CheckDeviceFirmwareUpdates(std::string device_id);
    void CheckFirmwareReminders();
    bool RecordFirmwareReminder(const std::string& device_key, const std::string& version);
    const wchar_t* FirmwareUpdateUnavailableReason(const std::string& device_id,
                                                    const DeviceFirmwareInfo& info) const;
    void ShowFirmwareUpdatePrompt(std::string device_id, DeviceFirmwareInfo info);
    void ShowAppUpdateRequiredForFirmware(const std::string& minimum_version);
    void PairDevice(const std::string& device_id, std::uint64_t bluetooth_address,
                    BluetoothAddressKind address_kind, const std::string& name);
    void HandlePairingCompleted(const std::string& device_id, std::optional<DeviceInfo> info);
    void ShowNotification(const std::string& title, const std::string& body);
    std::wstring Utf16(const std::string& text) const;
    void DispatchToUi(std::function<void()> action);
    void PostToUi(std::function<void()> action);
    void ShutdownAndQuit();

    HINSTANCE instance_;
    HWND hwnd_ = nullptr;
    DWORD ui_thread_id_ = 0;
    UINT_PTR next_ui_timer_id_ = 100;
    std::map<UINT_PTR, std::function<void()>> ui_timer_callbacks_;
    UINT taskbar_created_message_ = 0;
    AppConfig config_;
    InputInjectorWin input_injector_;
    std::unique_ptr<VoiceStickCoordinator> coordinator_;
    std::unique_ptr<MotionWebBridgeWin> motion_bridge_;
    std::shared_ptr<PairDeviceDialog> pair_device_dialog_;
    std::unique_ptr<SettingsDialog> settings_dialog_;
    std::unique_ptr<FirmwareUpdateDialog> firmware_update_dialog_;
    std::unique_ptr<OverlayWindow> overlay_;
    std::unique_ptr<SubtitleWindow> subtitles_;
    class BleCentralWin* ble_central_ = nullptr;
    std::string status_ = "Ready";
    std::vector<ConnectedDevice> connected_devices_;
    std::vector<std::string> paired_device_ids_;
    std::set<std::string> reconnecting_devices_;
    std::map<std::string, DeviceInfo> device_info_map_;
    std::map<std::string, DeviceBatteryStatus> battery_status_by_device_id_;
    std::map<std::string, DeviceFirmwareInfo> firmware_info_map_;
    std::uint64_t firmware_info_revision_ = 0;
    std::optional<std::string> manual_firmware_check_device_;
    std::set<std::pair<std::string, std::string>> seen_firmware_reminders_;
    std::set<std::string> shown_firmware_requirements_;
    std::optional<PairedDeviceEntry> pending_pairing_entry_;
    bool has_recoverable_input_ = false;
    bool is_shutting_down_ = false;
    bool firmware_update_in_progress_ = false;
    bool is_tray_menu_open_ = false;
    bool is_showing_firmware_prompt_ = false;
};

} // namespace voicestick

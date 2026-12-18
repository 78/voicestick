#pragma once

#include "app_config.h"
#include "app_update_linux.h"
#include "ble_central_bluez.h"
#include "firmware_requirement_dialog.h"
#include "firmware_update_dialog.h"
#include "gesture_menu.h"
#include "input_injector_linux.h"
#include "motion_web_bridge_linux.h"
#include "onboarding_dialog.h"
#include "overlay_window.h"
#include "pair_device_dialog.h"
#include "preferences_window.h"
#include "status_item_sni.h"
#include "subtitle_window.h"
#include "voice_stick_coordinator.h"

#include <adwaita.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace voicestick {

class Gtk4App : public VoiceStickUi {
public:
    explicit Gtk4App(AdwApplication* application);
    int Run(int argc, char** argv);
    bool RestartRequested() const { return restart_requested_; }

    void SetStatus(const std::string& status) override;
    void SetConnectedDevices(const std::vector<ConnectedDevice>& devices) override;
    void SetDeviceInfo(const DeviceInfo& info) override;
    void SetDeviceBatteryStatus(const std::string& device_id,
                                std::optional<DeviceBatteryStatus> status) override;
    void SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id) override;
    void SetPairingError(const std::string& device_id, const std::string& message) override;
    void ShowFirmwareUpdatePrompt(const std::string& device_id,
                                  const std::string& current_version,
                                  const std::string& latest_version,
                                  bool is_below_minimum) override;
    void ShowFirmwareRequirement(const std::string& device_id,
                                 const DeviceFirmwareInfo& info,
                                 bool supports_ota) override;
    void HideFirmwareRequirement(const std::string& device_id) override;
    void SetPairedDeviceIds(const std::vector<std::string>& ids) override;
    void SetHasRecoverableInput(bool has_recoverable_input) override;
    void ShowListening(const std::optional<std::string>& device_id) override;
    void SetAudioLevel(double level, const std::optional<std::string>& device_id) override;
    void ShowPartial(const std::string& text, const std::optional<std::string>& device_id) override;
    void ShowFinalCountdown(const std::string& text,
                            const std::optional<std::string>& device_id,
                            std::function<void()> on_complete) override;
    void ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) override;
    void ShowPausedConfirmation(std::uint64_t confirmation_id,
                                const std::string& text,
                                const std::optional<std::string>& device_id,
                                const ConfirmationShortcuts& shortcuts) override;
    void SetConfirmationShortcuts(const std::optional<std::string>& device_id,
                                  const ConfirmationShortcuts& shortcuts) override;
    void ShowConfirmationSendFailure(const std::optional<std::string>& device_id) override;
    std::optional<std::string> CurrentConfirmationDraft(const std::optional<std::string>& device_id) override;
    void ShowOutputModeToast(const std::string& text,
                             const std::optional<std::string>& device_id) override;
    void ShowError(const std::string& text,
                   const std::optional<std::string>& device_id,
                   std::function<void()> on_complete) override;
    void ShowCloudUpgrade(const std::string& message,
                          const std::string& url,
                          const std::optional<std::string>& device_id) override;
    void HideShortRecording(const std::string& device_id) override;
    void HideOverlay(std::function<void()> on_hidden = {}) override;
    void ShowSubtitle(const std::string& text,
                      const std::string& device_id,
                      OverlayThemeColor color) override;
    void HideSubtitles() override;

private:
    void RegisterAppUpdateAction();
    void StartAppUpdater();
    void StopAppUpdater();
    void CheckAppUpdates(bool manual);
    void ShowAvailableAppUpdate();
    void InstallAppUpdate();
    void ShowAppUpdateInstalled();

    guint app_update_timer_ = 0;
    GCancellable* app_update_lifetime_ = nullptr;
    std::optional<LinuxAppRelease> available_app_update_;
    std::string notified_app_version_;
    bool checking_app_update_ = false;
    bool show_app_check_result_ = false;
    bool installing_app_update_ = false;
    bool app_update_installed_ = false;
    bool app_update_dialog_open_ = false;
    bool restart_requested_ = false;

    OverlayWindow& OverlayFor(const std::optional<std::string>& device_id);
    void ApplyOverlayStyle(const std::optional<std::string>& device_id);
    std::string OutputModeLabelFor(const std::optional<std::string>& device_id) const;
    std::string OutputModeToastTextFor(const OutputProfile& profile) const;
    void RefreshTrayDevices();
    void OpenFirmwareUpdateDialog(const std::string& device_id);
    void CheckFirmwareUpdatesForDevice(const std::string& device_id);
    void ShowAlert(const std::string& heading, const std::string& body);
    void ShowPair();
    void ShowPreferences();
    void OpenGames();
    void OpenChrome();
    void SwitchSavedApp(const std::string& device_id);
    void ToggleSavedApp(const std::string& device_id);
    void PromptMotionOriginAuthorization(const std::string& origin,
                                         std::function<void(MotionWebBridgeLinux::AuthDecision)> respond);
    bool ShowOnboardingIfNeeded();
    void StartCoordinator();
    void PersistConfig();
    void RefreshTray();
    void Notify(const std::string& title, const std::string& body);

    AdwApplication* application_ = nullptr;
    bool initialized_ = false;
    AppConfig config_;
    StatusItemSni tray_;
    InputInjectorLinux input_injector_;
    std::unique_ptr<BleCentralBluez> ble_;
    BleCentralBluez* ble_ptr_ = nullptr;
    std::unique_ptr<MotionWebBridgeLinux> motion_bridge_;
    std::unique_ptr<VoiceStickCoordinator> coordinator_;
    std::unique_ptr<PairDeviceDialog> pair_dialog_;
    std::unique_ptr<PreferencesWindow> preferences_;
    std::unique_ptr<OnboardingDialog> onboarding_;
    std::unique_ptr<FirmwareUpdateDialog> firmware_dialog_;
    std::map<std::string, std::unique_ptr<FirmwareRequirementDialog>> firmware_requirement_dialogs_;
    std::map<std::string, std::unique_ptr<OverlayWindow>> overlays_;
    GestureMenu gesture_menu_;
    SubtitleWindow subtitles_;
    std::vector<std::string> paired_device_ids_;
    std::vector<ConnectedDevice> connected_devices_;
    std::map<std::string, DeviceBatteryStatus> battery_status_by_device_id_;
    std::map<std::string, DeviceFirmwareInfo> firmware_info_;
    std::map<std::string, DeviceInfo> device_info_;
};

} // namespace voicestick

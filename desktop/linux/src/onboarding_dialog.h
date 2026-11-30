#pragma once

#include "app_config.h"
#include "ble_central_bluez.h"

#include <adwaita.h>
#include <functional>
#include <map>
#include <optional>
#include <string>

namespace voicestick {

class OnboardingDialog {
public:
    OnboardingDialog(GtkWindow* parent, BleCentralBluez* ble, AppConfig config);
    ~OnboardingDialog();

    void Present();
    bool PresentIfPairing();
    std::function<void(AppConfig)> on_finished;
    std::function<void()> on_cancelled;

private:
    void ShowPairPage();
    void ShowAsrPage();
    void ShowReadyPage();
    void ApplyTrial();
    void Finish();
    void UpdateTrialButton();
    void RefreshPairList(const std::vector<ScannedBleDevice>& devices);
    void UpdatePairButton();
    void BeginPairSelectedDevice();
    void ShowPeerRemovedPairingAlert(const ScannedBleDevice& device);

    GtkWindow* window_ = nullptr;
    AdwNavigationView* navigation_ = nullptr;
    BleCentralBluez* ble_ = nullptr;
    AppConfig config_;
    GtkWidget* pair_status_ = nullptr;
    GtkWidget* pair_list_ = nullptr;
    GtkWidget* pair_next_button_ = nullptr;
    GtkWidget* provider_row_ = nullptr;
    GtkWidget* api_key_row_ = nullptr;
    GtkWidget* trial_button_ = nullptr;
    AsrProvider asr_provider_draft_ = AsrProvider::kVoiceStickCloud;
    std::string voicestick_key_draft_;
    std::string openai_key_draft_;
    bool updating_key_ui_ = false;
    std::vector<ScannedBleDevice> scanned_devices_;
    std::map<std::string, GtkWidget*> pair_rows_by_id_;
    std::string selected_pair_device_id_;
    std::optional<ScannedBleDevice> selected_device_;
    bool pairing_in_progress_ = false;
    bool finished_ = false;
};

} // namespace voicestick

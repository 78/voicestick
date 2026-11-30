#pragma once

#include "app_config.h"

#include <adwaita.h>
#include <functional>
#include <string>

namespace voicestick {

class PreferencesWindow {
public:
    PreferencesWindow(GtkWindow* parent, AppConfig config);
    void Present();
    void RefreshAuthorizedOrigins();
    std::function<void(AppConfig)> on_config_changed;
    std::function<void()> on_revoke_motion_origins;

private:
    void Build();
    void Load();
    void Save();
    void OnProviderChanged();
    void UpdateAsrWidgets();

    AppConfig config_;
    AsrProvider active_provider_ = AsrProvider::kVoiceStickCloud;
    std::string voicestick_key_draft_;
    std::string openai_key_draft_;
    bool loading_ = false;
    GtkWindow* window_ = nullptr;
    GtkWidget* provider_row_ = nullptr;
    GtkWidget* api_key_row_ = nullptr;
    GtkWidget* hotwords_row_ = nullptr;
    GtkWidget* trial_button_ = nullptr;
    GtkWidget* authorized_sites_row_ = nullptr;
    GtkWidget* revoke_sites_button_ = nullptr;
    GtkWidget* debug_row_ = nullptr;
    GtkWidget* debug_dir_row_ = nullptr;
};

} // namespace voicestick

#include "preferences_window.h"

#include "voice_stick_cloud_api_linux.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace voicestick {

namespace {

std::string EditableText(GtkWidget* widget) {
    const auto* text = gtk_editable_get_text(GTK_EDITABLE(widget));
    return text ? text : "";
}

std::string StripWhitespace(std::string value) {
    value.erase(std::remove_if(value.begin(), value.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    }), value.end());
    return value;
}

} // namespace

PreferencesWindow::PreferencesWindow(GtkWindow* parent, AppConfig config) : config_(std::move(config)) {
    window_ = GTK_WINDOW(adw_preferences_window_new());
    gtk_window_set_title(window_, "VoiceStick Settings");
    gtk_window_set_default_size(window_, 560, 520);
    if (parent) gtk_window_set_transient_for(window_, parent);
    Build();
}

void PreferencesWindow::Present() {
    config_ = AppConfig::Load();
    Load();
    gtk_window_present(window_);
}

void PreferencesWindow::Build() {
    auto* asr = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(asr), "ASR");

    auto* account_group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(account_group), "Speech Recognition");
    provider_row_ = adw_combo_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(provider_row_), "Provider");
    adw_combo_row_set_model(ADW_COMBO_ROW(provider_row_),
                            G_LIST_MODEL(gtk_string_list_new((const char*[]){"VoiceStick Cloud", "OpenAI Realtime", nullptr})));
    api_key_row_ = adw_password_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(api_key_row_), "API Key");
    trial_button_ = gtk_button_new_with_label("Apply Trial");
    gtk_widget_add_css_class(trial_button_, "suggested-action");
    gtk_widget_set_valign(trial_button_, GTK_ALIGN_CENTER);
    adw_entry_row_add_suffix(ADW_ENTRY_ROW(api_key_row_), trial_button_);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(account_group), provider_row_);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(account_group), api_key_row_);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(asr), ADW_PREFERENCES_GROUP(account_group));

    auto* hotwords_group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(hotwords_group), "Hotwords");
    adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(hotwords_group),
                                          "Comma-separated terms to improve recognition accuracy.");
    hotwords_row_ = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(hotwords_row_), "Custom Terms");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(hotwords_group), hotwords_row_);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(asr), ADW_PREFERENCES_GROUP(hotwords_group));

    adw_preferences_window_add(ADW_PREFERENCES_WINDOW(window_), ADW_PREFERENCES_PAGE(asr));

    auto* games = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(games), "Games");
    auto* games_group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(games_group), "Web Games Bridge");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(games_group),
        "Websites authorized to use VoiceStick motion and buttons over ws://127.0.0.1:47892.");
    authorized_sites_row_ = adw_action_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(authorized_sites_row_), "Authorized Websites");
    revoke_sites_button_ = gtk_button_new_with_label("Revoke All");
    gtk_widget_add_css_class(revoke_sites_button_, "destructive-action");
    gtk_widget_set_valign(revoke_sites_button_, GTK_ALIGN_CENTER);
    adw_action_row_add_suffix(ADW_ACTION_ROW(authorized_sites_row_), revoke_sites_button_);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(games_group), authorized_sites_row_);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(games), ADW_PREFERENCES_GROUP(games_group));
    adw_preferences_window_add(ADW_PREFERENCES_WINDOW(window_), ADW_PREFERENCES_PAGE(games));

    auto* debug = adw_preferences_page_new();
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(debug), "Debug");
    auto* debug_group = adw_preferences_group_new();
    debug_row_ = adw_switch_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(debug_row_), "Save debug audio files");
    debug_dir_row_ = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(debug_dir_row_), "Audio folder");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(debug_group), debug_row_);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(debug_group), debug_dir_row_);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(debug), ADW_PREFERENCES_GROUP(debug_group));
    adw_preferences_window_add(ADW_PREFERENCES_WINDOW(window_), ADW_PREFERENCES_PAGE(debug));

    g_signal_connect(provider_row_, "notify::selected",
                     reinterpret_cast<GCallback>(+[](GObject*, GParamSpec*, gpointer data) {
                         static_cast<PreferencesWindow*>(data)->OnProviderChanged();
                     }), this);
    g_signal_connect(api_key_row_, "notify::text",
                     reinterpret_cast<GCallback>(+[](GObject*, GParamSpec*, gpointer data) {
                         static_cast<PreferencesWindow*>(data)->UpdateAsrWidgets();
                     }), this);
    g_signal_connect(trial_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<PreferencesWindow*>(data);
        if (adw_combo_row_get_selected(ADW_COMBO_ROW(self->provider_row_)) != 0) return;
        auto result = ApplyVoiceStickCloudTrialApiKey(self->config_.voicestick_cloud_url,
                                                      self->config_.paired_device_ids.empty()
                                                          ? ""
                                                          : self->config_.paired_device_ids.front());
        if (!result.ok()) return;
        self->voicestick_key_draft_ = StripWhitespace(result.api_key);
        if (!result.url.empty()) self->config_.voicestick_cloud_url = result.url;
        if (adw_combo_row_get_selected(ADW_COMBO_ROW(self->provider_row_)) == 0) {
            gtk_editable_set_text(GTK_EDITABLE(self->api_key_row_), self->voicestick_key_draft_.c_str());
        }
        self->UpdateAsrWidgets();
    }), this);
    g_signal_connect(revoke_sites_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<PreferencesWindow*>(data);
        if (self->on_revoke_motion_origins) {
            self->on_revoke_motion_origins();
        } else {
            auto latest = AppConfig::Load();
            latest.ClearAuthorizedMotionOrigins();
            try { latest.Save(); } catch (...) {}
        }
        self->RefreshAuthorizedOrigins();
    }), this);
    g_signal_connect(window_, "close-request", reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
        static_cast<PreferencesWindow*>(data)->Save();
        return FALSE;
    }), this);
}

void PreferencesWindow::Load() {
    loading_ = true;
    active_provider_ = config_.asr_provider;
    voicestick_key_draft_ = config_.voicestick_api_key;
    openai_key_draft_ = config_.openai_api_key;
    adw_combo_row_set_selected(ADW_COMBO_ROW(provider_row_),
                               active_provider_ == AsrProvider::kOpenAI ? 1 : 0);
    gtk_editable_set_text(GTK_EDITABLE(api_key_row_),
                          (active_provider_ == AsrProvider::kOpenAI ? openai_key_draft_ : voicestick_key_draft_).c_str());
    std::string hotwords;
    for (std::size_t i = 0; i < config_.asr_hotwords.size(); ++i) {
        if (i) hotwords += ",";
        hotwords += config_.asr_hotwords[i];
    }
    gtk_editable_set_text(GTK_EDITABLE(hotwords_row_), hotwords.c_str());
    adw_switch_row_set_active(ADW_SWITCH_ROW(debug_row_), config_.debug_audio_cache);
    gtk_editable_set_text(GTK_EDITABLE(debug_dir_row_), config_.debug_audio_directory.string().c_str());
    loading_ = false;
    UpdateAsrWidgets();
    RefreshAuthorizedOrigins();
}

void PreferencesWindow::RefreshAuthorizedOrigins() {
    if (!authorized_sites_row_ || !revoke_sites_button_) return;
    const auto latest = AppConfig::Load();
    const auto& sites = latest.authorized_motion_origins;
    if (sites.empty()) {
        adw_action_row_set_subtitle(ADW_ACTION_ROW(authorized_sites_row_), "None");
        gtk_widget_set_sensitive(revoke_sites_button_, FALSE);
    } else if (sites.size() == 1) {
        adw_action_row_set_subtitle(ADW_ACTION_ROW(authorized_sites_row_), sites[0].c_str());
        gtk_widget_set_sensitive(revoke_sites_button_, TRUE);
    } else {
        const std::string label = std::to_string(sites.size()) + " authorized websites";
        adw_action_row_set_subtitle(ADW_ACTION_ROW(authorized_sites_row_), label.c_str());
        gtk_widget_set_sensitive(revoke_sites_button_, TRUE);
    }
}

void PreferencesWindow::OnProviderChanged() {
    if (loading_) return;
    const auto current_key = StripWhitespace(EditableText(api_key_row_));
    if (active_provider_ == AsrProvider::kOpenAI) {
        openai_key_draft_ = current_key;
    } else {
        voicestick_key_draft_ = current_key;
    }
    active_provider_ = adw_combo_row_get_selected(ADW_COMBO_ROW(provider_row_)) == 1
                           ? AsrProvider::kOpenAI
                           : AsrProvider::kVoiceStickCloud;
    loading_ = true;
    gtk_editable_set_text(GTK_EDITABLE(api_key_row_),
                          (active_provider_ == AsrProvider::kOpenAI ? openai_key_draft_ : voicestick_key_draft_).c_str());
    loading_ = false;
    UpdateAsrWidgets();
}

void PreferencesWindow::UpdateAsrWidgets() {
    if (loading_) return;
    const bool is_cloud = adw_combo_row_get_selected(ADW_COMBO_ROW(provider_row_)) == 0;
    const auto raw = EditableText(api_key_row_);
    const auto cleaned = StripWhitespace(raw);
    if (cleaned != raw) {
        loading_ = true;
        gtk_editable_set_text(GTK_EDITABLE(api_key_row_), cleaned.c_str());
        loading_ = false;
    }
    if (is_cloud) {
        voicestick_key_draft_ = cleaned;
    } else {
        openai_key_draft_ = cleaned;
    }
    gtk_widget_set_visible(trial_button_, is_cloud && cleaned.empty());
}

void PreferencesWindow::Save() {
    auto latest = AppConfig::Load();
    const auto current_key = StripWhitespace(EditableText(api_key_row_));
    latest.asr_provider = adw_combo_row_get_selected(ADW_COMBO_ROW(provider_row_)) == 1
                              ? AsrProvider::kOpenAI
                              : AsrProvider::kVoiceStickCloud;
    if (latest.asr_provider == AsrProvider::kOpenAI) {
        openai_key_draft_ = current_key;
    } else {
        voicestick_key_draft_ = current_key;
    }
    latest.voicestick_api_key = voicestick_key_draft_;
    latest.openai_api_key = openai_key_draft_;
    if (!config_.voicestick_cloud_url.empty()) {
        latest.voicestick_cloud_url = config_.voicestick_cloud_url;
    }
    latest.asr_hotwords = ParseHotwordList(EditableText(hotwords_row_).c_str());
    latest.debug_audio_cache = adw_switch_row_get_active(ADW_SWITCH_ROW(debug_row_));
    latest.debug_audio_directory = EditableText(debug_dir_row_);
    latest.Save();
    config_ = std::move(latest);
    if (on_config_changed) on_config_changed(config_);
}

} // namespace voicestick

#include "onboarding_dialog.h"

#include "voice_stick_cloud_api_linux.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>

namespace voicestick {

OnboardingDialog::OnboardingDialog(GtkWindow* parent, BleCentralBluez* ble, AppConfig config)
    : ble_(ble), config_(std::move(config)) {
    window_ = GTK_WINDOW(adw_window_new());
    gtk_window_set_title(window_, "Welcome to VoiceStick");
    gtk_window_set_default_size(window_, 520, 480);
    if (parent) gtk_window_set_transient_for(window_, parent);
    gtk_window_set_modal(window_, TRUE);

    navigation_ = ADW_NAVIGATION_VIEW(adw_navigation_view_new());
    adw_window_set_content(ADW_WINDOW(window_), GTK_WIDGET(navigation_));
    ShowPairPage();

    g_signal_connect(window_, "close-request", reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
        auto* self = static_cast<OnboardingDialog*>(data);
        if (!self->finished_ && self->on_cancelled) self->on_cancelled();
        return FALSE;
    }), this);
}

OnboardingDialog::~OnboardingDialog() {
    if (ble_) ble_->StopPairingScan();
}

void OnboardingDialog::Present() {
    gtk_window_present(window_);
}

bool OnboardingDialog::PresentIfPairing() {
    if (finished_ || selected_device_) return false;
    Present();
    return true;
}

void OnboardingDialog::ShowPairPage() {
    auto* page = adw_navigation_page_new(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), "Pair Device");
    auto* toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
    auto* status = gtk_label_new(
        "Press the main voice button while your VoiceStick is disconnected, then choose it below.");
    gtk_label_set_wrap(GTK_LABEL(status), TRUE);
    gtk_label_set_xalign(GTK_LABEL(status), 0.0f);
    pair_status_ = status;
    auto* list = gtk_list_box_new();
    gtk_widget_add_css_class(list, "boxed-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), FALSE);
    pair_list_ = list;
    auto* scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), list);
    auto* next = gtk_button_new_with_label("Pair & Continue");
    gtk_widget_add_css_class(next, "suggested-action");
    gtk_widget_set_sensitive(next, FALSE);
    pair_next_button_ = next;
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);
    gtk_widget_set_margin_bottom(box, 16);
    gtk_box_append(GTK_BOX(box), status);
    gtk_box_append(GTK_BOX(box), scroller);
    gtk_box_append(GTK_BOX(box), next);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
    adw_navigation_page_set_child(ADW_NAVIGATION_PAGE(page), toolbar);
    adw_navigation_view_push(navigation_, ADW_NAVIGATION_PAGE(page));

    if (ble_) {
        ble_->on_scan_updated = [this](const std::vector<ScannedBleDevice>& devices) {
            if (!pairing_in_progress_) RefreshPairList(devices);
        };
        ble_->StartPairingScan();
        RefreshPairList(ble_->ScannedDevices());
    }

    g_signal_connect(list, "row-selected",
                     reinterpret_cast<GCallback>(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
                         auto* self = static_cast<OnboardingDialog*>(data);
                         if (!row) {
                             self->selected_pair_device_id_.clear();
                         } else {
                             const char* id = static_cast<const char*>(
                                 g_object_get_data(G_OBJECT(row), "voicestick-device-id"));
                             self->selected_pair_device_id_ = id ? id : "";
                         }
                         self->UpdatePairButton();
                     }),
                     this);

    g_signal_connect(list, "row-activated",
                     reinterpret_cast<GCallback>(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
                         auto* self = static_cast<OnboardingDialog*>(data);
                         if (row) gtk_list_box_select_row(GTK_LIST_BOX(self->pair_list_), row);
                         self->BeginPairSelectedDevice();
                     }),
                     this);

    g_signal_connect(next, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        static_cast<OnboardingDialog*>(data)->BeginPairSelectedDevice();
    }), this);
}

void OnboardingDialog::RefreshPairList(const std::vector<ScannedBleDevice>& devices) {
    if (!pair_list_) return;
    scanned_devices_ = devices;
    std::set<std::string> incoming;
    for (const auto& device : scanned_devices_) incoming.insert(device.device_id);

    for (auto it = pair_rows_by_id_.begin(); it != pair_rows_by_id_.end();) {
        if (!incoming.contains(it->first)) {
            if (selected_pair_device_id_ == it->first) selected_pair_device_id_.clear();
            gtk_list_box_remove(GTK_LIST_BOX(pair_list_), it->second);
            it = pair_rows_by_id_.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& device : scanned_devices_) {
        const auto subtitle = device.Subtitle();
        auto it = pair_rows_by_id_.find(device.device_id);
        if (it != pair_rows_by_id_.end()) {
            auto* row = it->second;
            const char* cur_title = adw_preferences_row_get_title(ADW_PREFERENCES_ROW(row));
            if (!cur_title || device.name != cur_title) {
                adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), device.name.c_str());
            }
            const char* cur_sub = adw_action_row_get_subtitle(ADW_ACTION_ROW(row));
            if (!cur_sub || subtitle != cur_sub) {
                adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle.c_str());
            }
        } else {
            auto* row = adw_action_row_new();
            gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), TRUE);
            gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
            adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), device.name.c_str());
            adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle.c_str());
            g_object_set_data_full(G_OBJECT(row), "voicestick-device-id",
                                   g_strdup(device.device_id.c_str()), g_free);
            gtk_list_box_append(GTK_LIST_BOX(pair_list_), row);
            pair_rows_by_id_[device.device_id] = row;
        }
    }

    if (!scanned_devices_.empty() &&
        (selected_pair_device_id_.empty() || !pair_rows_by_id_.contains(selected_pair_device_id_))) {
        selected_pair_device_id_ = scanned_devices_.front().device_id;
        if (auto it = pair_rows_by_id_.find(selected_pair_device_id_); it != pair_rows_by_id_.end()) {
            gtk_list_box_select_row(GTK_LIST_BOX(pair_list_), GTK_LIST_BOX_ROW(it->second));
        }
    }
    UpdatePairButton();
}

void OnboardingDialog::UpdatePairButton() {
    const auto selected = std::find_if(scanned_devices_.begin(), scanned_devices_.end(),
        [this](const auto& device) { return device.device_id == selected_pair_device_id_; });
    const bool restore = selected != scanned_devices_.end() && selected->restore_connection;
    gtk_widget_set_sensitive(pair_next_button_, !pairing_in_progress_ && selected != scanned_devices_.end());
    const char* label = restore ? "Restore & Continue" : "Pair & Continue";
    if (pairing_in_progress_) label = restore ? "Restoring…" : "Pairing…";
    gtk_button_set_label(GTK_BUTTON(pair_next_button_), label);
}

void OnboardingDialog::BeginPairSelectedDevice() {
    if (pairing_in_progress_ || scanned_devices_.empty() || !pair_list_) return;
    auto it = std::find_if(scanned_devices_.begin(), scanned_devices_.end(), [&](const ScannedBleDevice& d) {
        return d.device_id == selected_pair_device_id_;
    });
    if (it == scanned_devices_.end()) return;
    const auto device = *it;
    if (!ble_) {
        selected_device_ = device;
        ShowAsrPage();
        return;
    }
    pairing_in_progress_ = true;
    gtk_widget_set_sensitive(pair_list_, FALSE);
    UpdatePairButton();
    ble_->PairScannedDevice(
        device,
        [this](const std::string& status) {
            if (pair_status_) gtk_label_set_text(GTK_LABEL(pair_status_), status.c_str());
        },
        [this, device](const PairingAttemptResult& result) {
            pairing_in_progress_ = false;
            if (pair_list_) gtk_widget_set_sensitive(pair_list_, TRUE);
            if (result.success) {
                selected_device_ = device;
                if (ble_) ble_->StopPairingScan();
                ShowAsrPage();
                return;
            }
            RefreshPairList(ble_->ScannedDevices());
            if (pair_status_ && !result.error_message.empty()) {
                gtk_label_set_text(GTK_LABEL(pair_status_), result.error_message.c_str());
            }
            if (result.peer_removed_pairing) {
                ShowPeerRemovedPairingAlert(device);
            }
        });
}

void OnboardingDialog::ShowPeerRemovedPairingAlert(const ScannedBleDevice& device) {
    const std::string heading = "Forget " + device.name + " on this computer first";
    const std::string body =
        device.name + " no longer has the pairing key saved on this computer, so Bluetooth will not connect to it. "
        "In Bluetooth settings, forget " + device.name +
        ", then press its main voice button and pair again.";
    auto* dialog = adw_alert_dialog_new(heading.c_str(), body.c_str());
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                   "cancel", "Cancel",
                                   "open", "Open Bluetooth Settings",
                                   nullptr);
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "open");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
    g_signal_connect(dialog, "response",
                     reinterpret_cast<GCallback>(+[](AdwAlertDialog*, const char* response, gpointer) {
                         if (response && std::string_view(response) == "open") {
                             const char* argv[] = {"gnome-control-center", "bluetooth", nullptr};
                             g_spawn_async(nullptr, const_cast<char**>(argv), nullptr, G_SPAWN_SEARCH_PATH,
                                           nullptr, nullptr, nullptr, nullptr);
                         }
                     }),
                     nullptr);
    adw_dialog_present(dialog, GTK_WIDGET(window_));
}

void OnboardingDialog::ShowAsrPage() {
    auto* page = adw_navigation_page_new(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), "ASR Key");
    auto* toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
    auto* group = adw_preferences_group_new();
    provider_row_ = adw_combo_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(provider_row_), "Provider");
    auto* model = gtk_string_list_new((const char*[]){"VoiceStick Cloud", "OpenAI Realtime", nullptr});
    adw_combo_row_set_model(ADW_COMBO_ROW(provider_row_), G_LIST_MODEL(model));
    api_key_row_ = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(api_key_row_), "API Key");
    asr_provider_draft_ = config_.asr_provider;
    voicestick_key_draft_ = config_.voicestick_api_key;
    openai_key_draft_ = config_.openai_api_key;
    updating_key_ui_ = true;
    adw_combo_row_set_selected(ADW_COMBO_ROW(provider_row_),
                               asr_provider_draft_ == AsrProvider::kOpenAI ? 1 : 0);
    gtk_editable_set_text(GTK_EDITABLE(api_key_row_),
                          (asr_provider_draft_ == AsrProvider::kOpenAI ? openai_key_draft_ : voicestick_key_draft_).c_str());
    updating_key_ui_ = false;
    trial_button_ = gtk_button_new_with_label("Apply Trial");
    gtk_widget_add_css_class(trial_button_, "suggested-action");
    gtk_widget_set_valign(trial_button_, GTK_ALIGN_CENTER);
    adw_entry_row_add_suffix(ADW_ENTRY_ROW(api_key_row_), trial_button_);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), provider_row_);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), api_key_row_);
    auto* next = gtk_button_new_with_label("Next");
    gtk_widget_add_css_class(next, "suggested-action");
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);
    gtk_box_append(GTK_BOX(box), group);
    gtk_box_append(GTK_BOX(box), next);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
    adw_navigation_page_set_child(ADW_NAVIGATION_PAGE(page), toolbar);
    adw_navigation_view_push(navigation_, ADW_NAVIGATION_PAGE(page));

    g_signal_connect(trial_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        static_cast<OnboardingDialog*>(data)->ApplyTrial();
    }), this);
    g_signal_connect(provider_row_, "notify::selected",
                     reinterpret_cast<GCallback>(+[](GObject*, GParamSpec*, gpointer data) {
                         auto* self = static_cast<OnboardingDialog*>(data);
                         if (self->updating_key_ui_) return;
                         const auto* raw = gtk_editable_get_text(GTK_EDITABLE(self->api_key_row_));
                         std::string key = raw ? raw : "";
                         key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) {
                             return std::isspace(c) != 0;
                         }), key.end());
                         if (self->asr_provider_draft_ == AsrProvider::kOpenAI) {
                             self->openai_key_draft_ = key;
                         } else {
                             self->voicestick_key_draft_ = key;
                         }
                         self->asr_provider_draft_ =
                             adw_combo_row_get_selected(ADW_COMBO_ROW(self->provider_row_)) == 1
                                 ? AsrProvider::kOpenAI
                                 : AsrProvider::kVoiceStickCloud;
                         self->updating_key_ui_ = true;
                         gtk_editable_set_text(
                             GTK_EDITABLE(self->api_key_row_),
                             (self->asr_provider_draft_ == AsrProvider::kOpenAI
                                  ? self->openai_key_draft_
                                  : self->voicestick_key_draft_).c_str());
                         self->updating_key_ui_ = false;
                         self->UpdateTrialButton();
                     }), this);
    g_signal_connect(api_key_row_, "notify::text",
                     reinterpret_cast<GCallback>(+[](GObject*, GParamSpec*, gpointer data) {
                         static_cast<OnboardingDialog*>(data)->UpdateTrialButton();
                     }), this);
    UpdateTrialButton();
    g_signal_connect(next, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<OnboardingDialog*>(data);
        const auto* raw = gtk_editable_get_text(GTK_EDITABLE(self->api_key_row_));
        std::string key = raw ? raw : "";
        key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) {
            return std::isspace(c) != 0;
        }), key.end());
        if (adw_combo_row_get_selected(ADW_COMBO_ROW(self->provider_row_)) == 0) {
            self->config_.asr_provider = AsrProvider::kVoiceStickCloud;
            self->voicestick_key_draft_ = key;
        } else {
            self->config_.asr_provider = AsrProvider::kOpenAI;
            self->openai_key_draft_ = key;
        }
        self->config_.voicestick_api_key = self->voicestick_key_draft_;
        self->config_.openai_api_key = self->openai_key_draft_;
        self->ShowReadyPage();
    }), this);
}

void OnboardingDialog::ShowReadyPage() {
    auto* page = adw_navigation_page_new(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), "Ready");
    auto* toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
    auto* label = gtk_label_new(
        "Recognized text is copied to the clipboard.\n"
        "VoiceStick will try to insert it into the focused field.\n"
        "If that fails, press Ctrl+V.");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    auto* finish = gtk_button_new_with_label("Finish");
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_set_margin_top(box, 24);
    gtk_widget_set_margin_start(box, 24);
    gtk_widget_set_margin_end(box, 24);
    gtk_box_append(GTK_BOX(box), label);
    gtk_box_append(GTK_BOX(box), finish);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
    adw_navigation_page_set_child(ADW_NAVIGATION_PAGE(page), toolbar);
    adw_navigation_view_push(navigation_, ADW_NAVIGATION_PAGE(page));
    g_signal_connect(finish, "clicked", reinterpret_cast<GCallback>(+[](GtkButton* button, gpointer data) {
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        static_cast<OnboardingDialog*>(data)->Finish();
    }), this);
}

void OnboardingDialog::ApplyTrial() {
    const auto device_id = selected_device_ ? selected_device_->device_id : "";
    auto result = ApplyVoiceStickCloudTrialApiKey(config_.voicestick_cloud_url, device_id);
    if (!result.ok()) {
        gtk_label_set_text(GTK_LABEL(pair_status_), result.error.c_str());
        return;
    }
    voicestick_key_draft_ = result.api_key;
    if (!result.url.empty()) config_.voicestick_cloud_url = result.url;
    if (adw_combo_row_get_selected(ADW_COMBO_ROW(provider_row_)) == 0) {
        gtk_editable_set_text(GTK_EDITABLE(api_key_row_), voicestick_key_draft_.c_str());
    }
    UpdateTrialButton();
}

void OnboardingDialog::UpdateTrialButton() {
    if (updating_key_ui_ || !trial_button_ || !provider_row_ || !api_key_row_) return;
    const bool is_cloud = adw_combo_row_get_selected(ADW_COMBO_ROW(provider_row_)) == 0;
    const auto* key = gtk_editable_get_text(GTK_EDITABLE(api_key_row_));
    std::string raw = key ? key : "";
    std::string cleaned = raw;
    cleaned.erase(std::remove_if(cleaned.begin(), cleaned.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    }), cleaned.end());
    if (cleaned != raw) {
        updating_key_ui_ = true;
        gtk_editable_set_text(GTK_EDITABLE(api_key_row_), cleaned.c_str());
        updating_key_ui_ = false;
    }
    gtk_widget_set_visible(trial_button_, is_cloud && cleaned.empty());
}

void OnboardingDialog::Finish() {
    finished_ = true;
    if (selected_device_) {
        PairedDeviceEntry entry;
        entry.device_id = selected_device_->device_id;
        entry.bluetooth_address = selected_device_->bluetooth_address;
        entry.address_kind = selected_device_->address_kind;
        entry.name = selected_device_->name;
        config_.SavePairedDevice(entry);
    } else {
        config_.Save();
    }
    auto finished = std::move(on_finished);
    gtk_window_close(window_);
    if (finished) finished(config_);
}

} // namespace voicestick

#include "pair_device_dialog.h"

#include <algorithm>
#include <set>

namespace voicestick {

namespace {

void OpenBluetoothSettings() {
    const char* argv[] = {"gnome-control-center", "bluetooth", nullptr};
    g_spawn_async(nullptr, const_cast<char**>(argv), nullptr, G_SPAWN_SEARCH_PATH,
                  nullptr, nullptr, nullptr, nullptr);
}

} // namespace

PairDeviceDialog::PairDeviceDialog(GtkWindow* parent, BleCentralBluez* ble) : ble_(ble) {
    window_ = GTK_WINDOW(adw_window_new());
    gtk_window_set_title(window_, "Pair VoiceStick");
    gtk_window_set_default_size(window_, 440, 360);
    if (parent) gtk_window_set_transient_for(window_, parent);
    gtk_window_set_modal(window_, TRUE);

    auto* toolbar = adw_toolbar_view_new();
    auto* header = adw_header_bar_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);

    status_label_ = gtk_label_new("Press the main voice button when disconnected");
    gtk_label_set_wrap(GTK_LABEL(status_label_), TRUE);
    gtk_label_set_xalign(GTK_LABEL(status_label_), 0.0f);
    gtk_widget_add_css_class(status_label_, "dim-label");

    list_ = GTK_LIST_BOX(gtk_list_box_new());
    gtk_widget_add_css_class(GTK_WIDGET(list_), "boxed-list");
    gtk_list_box_set_selection_mode(list_, GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(list_, FALSE);

    auto* scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(list_));

    cancel_button_ = gtk_button_new_with_label("Cancel");
    pair_button_ = gtk_button_new_with_label("Pair");
    gtk_widget_add_css_class(pair_button_, "suggested-action");
    gtk_widget_set_sensitive(pair_button_, FALSE);

    auto* button_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_halign(button_row, GTK_ALIGN_END);
    gtk_box_append(GTK_BOX(button_row), cancel_button_);
    gtk_box_append(GTK_BOX(button_row), pair_button_);

    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_box_append(GTK_BOX(box), status_label_);
    gtk_box_append(GTK_BOX(box), scroller);
    gtk_box_append(GTK_BOX(box), button_row);

    auto* clamp = adw_clamp_new();
    adw_clamp_set_child(ADW_CLAMP(clamp), box);
    gtk_widget_set_margin_top(clamp, 16);
    gtk_widget_set_margin_bottom(clamp, 16);
    gtk_widget_set_margin_start(clamp, 16);
    gtk_widget_set_margin_end(clamp, 16);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), clamp);
    adw_window_set_content(ADW_WINDOW(window_), toolbar);

    g_signal_connect(list_, "row-selected",
                     reinterpret_cast<GCallback>(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
                         auto* self = static_cast<PairDeviceDialog*>(data);
                         if (!row || GTK_WIDGET(row) == self->empty_row_) {
                             self->selected_device_id_.clear();
                         } else {
                             const char* id = static_cast<const char*>(
                                 g_object_get_data(G_OBJECT(row), "voicestick-device-id"));
                             self->selected_device_id_ = id ? id : "";
                         }
                         self->UpdatePairButtonState();
                     }),
                     this);

    g_signal_connect(list_, "row-activated",
                     reinterpret_cast<GCallback>(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
                         auto* self = static_cast<PairDeviceDialog*>(data);
                         if (!row || GTK_WIDGET(row) == self->empty_row_) return;
                         gtk_list_box_select_row(self->list_, row);
                         self->PairSelectedDevice();
                     }),
                     this);

    g_signal_connect(pair_button_, "clicked",
                     reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
                         static_cast<PairDeviceDialog*>(data)->PairSelectedDevice();
                     }),
                     this);

    g_signal_connect(cancel_button_, "clicked",
                     reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
                         auto* self = static_cast<PairDeviceDialog*>(data);
                         gtk_window_close(self->window_);
                     }),
                     this);

    g_signal_connect(window_, "close-request", reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
        auto* self = static_cast<PairDeviceDialog*>(data);
        if (self->ble_) {
            self->ble_->on_scan_updated = {};
            self->ble_->StopPairingScan();
        }
        self->window_ = nullptr;
        return FALSE;
    }), this);
}

PairDeviceDialog::~PairDeviceDialog() {
    if (window_ && ble_) {
        ble_->on_scan_updated = {};
        ble_->StopPairingScan();
    }
}

bool PairDeviceDialog::PresentIfOpen() {
    if (!window_) return false;
    gtk_window_present(window_);
    return true;
}

void PairDeviceDialog::Present() {
    pairing_in_progress_ = false;
    selected_device_id_.clear();
    if (list_) gtk_widget_set_sensitive(GTK_WIDGET(list_), TRUE);
    if (pair_button_) gtk_button_set_label(GTK_BUTTON(pair_button_), "Pair");
    if (status_label_) {
        gtk_label_set_text(GTK_LABEL(status_label_), "Press the main voice button when disconnected");
    }
    if (ble_) {
        ble_->on_scan_updated = [this](const std::vector<ScannedBleDevice>& devices) {
            if (!pairing_in_progress_) Refresh(devices);
        };
        ble_->StartPairingScan();
        Refresh(ble_->ScannedDevices());
    }
    UpdatePairButtonState();
    gtk_window_present(window_);
}

void PairDeviceDialog::UpdatePairButtonState() {
    if (!pair_button_) return;
    const auto selected = std::find_if(devices_.begin(), devices_.end(),
        [this](const auto& device) { return device.device_id == selected_device_id_; });
    const bool restore = selected != devices_.end() && selected->restore_connection;
    gtk_widget_set_sensitive(pair_button_, !pairing_in_progress_ && selected != devices_.end());
    const char* label = restore ? "Restore" : "Pair";
    if (pairing_in_progress_) label = restore ? "Restoring…" : "Pairing…";
    gtk_button_set_label(GTK_BUTTON(pair_button_), label);
}

void PairDeviceDialog::PairSelectedDevice() {
    if (pairing_in_progress_) return;
    auto it = std::find_if(devices_.begin(), devices_.end(), [&](const ScannedBleDevice& d) {
        return d.device_id == selected_device_id_;
    });
    if (it == devices_.end()) {
        if (status_label_) gtk_label_set_text(GTK_LABEL(status_label_), "Select a device");
        return;
    }
    const auto device = *it;
    if (!ble_) {
        if (on_pair) on_pair(device);
        gtk_window_close(window_);
        return;
    }
    pairing_in_progress_ = true;
    gtk_widget_set_sensitive(GTK_WIDGET(list_), FALSE);
    UpdatePairButtonState();
    ble_->PairScannedDevice(
        device,
        [this](const std::string& status) {
            if (status_label_) gtk_label_set_text(GTK_LABEL(status_label_), status.c_str());
        },
        [this, device](const PairingAttemptResult& result) {
            pairing_in_progress_ = false;
            if (list_) gtk_widget_set_sensitive(GTK_WIDGET(list_), TRUE);
            if (result.success) {
                if (on_pair) on_pair(device);
                gtk_window_close(window_);
                return;
            }
            Refresh(ble_->ScannedDevices());
            if (status_label_ && !result.error_message.empty()) {
                gtk_label_set_text(GTK_LABEL(status_label_), result.error_message.c_str());
            }
            if (result.peer_removed_pairing) {
                ShowPeerRemovedPairingAlert(device);
            }
        });
}

void PairDeviceDialog::Refresh(const std::vector<ScannedBleDevice>& devices) {
    devices_ = devices;
    if (devices_.empty()) {
        for (const auto& [_, row] : rows_by_id_) {
            gtk_list_box_remove(list_, row);
        }
        rows_by_id_.clear();
        selected_device_id_.clear();
        if (!empty_row_) {
            empty_row_ = adw_action_row_new();
            gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(empty_row_), FALSE);
            gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(empty_row_), FALSE);
            adw_preferences_row_set_title(ADW_PREFERENCES_ROW(empty_row_), "Scanning for VS-XXXX…");
            gtk_list_box_append(list_, empty_row_);
        }
        UpdatePairButtonState();
        return;
    }

    if (empty_row_) {
        gtk_list_box_remove(list_, empty_row_);
        empty_row_ = nullptr;
    }

    std::set<std::string> incoming_ids;
    for (const auto& device : devices_) incoming_ids.insert(device.device_id);
    for (auto it = rows_by_id_.begin(); it != rows_by_id_.end();) {
        if (!incoming_ids.contains(it->first)) {
            if (selected_device_id_ == it->first) selected_device_id_.clear();
            gtk_list_box_remove(list_, it->second);
            it = rows_by_id_.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& device : devices_) {
        const auto subtitle = device.Subtitle();
        auto it = rows_by_id_.find(device.device_id);
        if (it != rows_by_id_.end()) {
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
            gtk_list_box_append(list_, row);
            rows_by_id_[device.device_id] = row;
        }
    }

    if (selected_device_id_.empty() || !rows_by_id_.contains(selected_device_id_)) {
        selected_device_id_ = devices_.front().device_id;
        if (auto it = rows_by_id_.find(selected_device_id_); it != rows_by_id_.end()) {
            gtk_list_box_select_row(list_, GTK_LIST_BOX_ROW(it->second));
        }
    }
    UpdatePairButtonState();
}

void PairDeviceDialog::ShowPeerRemovedPairingAlert(const ScannedBleDevice& device) {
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
                             OpenBluetoothSettings();
                         }
                     }),
                     nullptr);
    adw_dialog_present(dialog, GTK_WIDGET(window_));
}

} // namespace voicestick

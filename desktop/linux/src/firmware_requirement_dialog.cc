#include "firmware_requirement_dialog.h"

#include "app_config.h"

namespace voicestick {

namespace {

constexpr const char* kWebFlasherUrl = "https://78.github.io/voicestick/#flash";

} // namespace

FirmwareRequirementDialog::FirmwareRequirementDialog(GtkWindow* parent) {
    window_ = GTK_WINDOW(adw_window_new());
    gtk_window_set_title(window_, "Firmware Update Required");
    gtk_window_set_default_size(window_, 440, 220);
    if (parent) gtk_window_set_transient_for(window_, parent);

    auto* toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());

    title_label_ = gtk_label_new("");
    gtk_label_set_wrap(GTK_LABEL(title_label_), TRUE);
    gtk_label_set_xalign(GTK_LABEL(title_label_), 0.0f);
    gtk_widget_add_css_class(title_label_, "title-4");

    message_label_ = gtk_label_new("");
    gtk_label_set_wrap(GTK_LABEL(message_label_), TRUE);
    gtk_label_set_xalign(GTK_LABEL(message_label_), 0.0f);

    action_button_ = gtk_button_new_with_label("Update Firmware");
    gtk_widget_add_css_class(action_button_, "suggested-action");
    auto* close_button = gtk_button_new_with_label("Close");

    auto* buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    gtk_box_append(GTK_BOX(buttons), close_button);
    gtk_box_append(GTK_BOX(buttons), action_button_);

    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    gtk_box_append(GTK_BOX(box), title_label_);
    gtk_box_append(GTK_BOX(box), message_label_);
    gtk_box_append(GTK_BOX(box), buttons);

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
    adw_window_set_content(ADW_WINDOW(window_), toolbar);

    g_signal_connect(action_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<FirmwareRequirementDialog*>(data);
        if (self->action_opens_flasher_) {
            g_app_info_launch_default_for_uri(kWebFlasherUrl, nullptr, nullptr);
            return;
        }
        auto device_id = self->device_id_;
        auto cb = self->on_update;
        self->Close();
        if (cb) cb(std::move(device_id));
    }), this);

    g_signal_connect(close_button, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        static_cast<FirmwareRequirementDialog*>(data)->Close();
    }), this);

    g_signal_connect(window_, "close-request", reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
        auto* self = static_cast<FirmwareRequirementDialog*>(data);
        gtk_widget_set_visible(GTK_WIDGET(self->window_), FALSE);
        if (self->on_closed) self->on_closed();
        return TRUE;
    }), this);
}

FirmwareRequirementDialog::~FirmwareRequirementDialog() {
    if (window_) {
        gtk_window_destroy(window_);
        window_ = nullptr;
    }
}

void FirmwareRequirementDialog::Present(const std::string& device_id,
                                        const DeviceFirmwareInfo& info,
                                        bool supports_ota) {
    device_id_ = device_id;
    Update(info, supports_ota);
    gtk_window_present(window_);
}

void FirmwareRequirementDialog::Update(const DeviceFirmwareInfo& info, bool supports_ota) {
    info_ = info;
    supports_ota_ = supports_ota;
    RefreshText();
}

void FirmwareRequirementDialog::Close() {
    if (window_) {
        gtk_widget_set_visible(GTK_WIDGET(window_), FALSE);
    }
}

bool FirmwareRequirementDialog::IsVisible() const {
    return window_ && gtk_widget_get_visible(GTK_WIDGET(window_));
}

void FirmwareRequirementDialog::RefreshText() {
    const std::string heading = "VS-" + device_id_ + " needs firmware " +
                                std::string(AppConfig::minimum_compatible_firmware_version) + " or later";
    gtk_label_set_text(GTK_LABEL(title_label_), heading.c_str());

    std::string body;
    if (!info_.current_version.empty()) {
        body = "Current firmware: " + info_.current_version + ". ";
    }
    body += "Voice input is disabled until this device is updated.";

    if (info_.is_checking) {
        body += "\n\nChecking for compatible firmware updates…";
        gtk_widget_set_visible(action_button_, FALSE);
    } else if (!info_.required_app_version.empty()) {
        body += "\n\nUpdate VoiceStick to " + info_.required_app_version + " or later first.";
        gtk_widget_set_visible(action_button_, FALSE);
    } else if (!supports_ota_) {
        body += "\n\nThis firmware does not support wireless updates. Flash it over USB with the Web Flasher.";
        action_opens_flasher_ = true;
        gtk_button_set_label(GTK_BUTTON(action_button_), "Open Web Flasher");
        gtk_widget_set_visible(action_button_, TRUE);
    } else if (info_.update_available && !info_.latest_version.empty()) {
        body += "\n\nFirmware " + info_.latest_version + " is available to install.";
        action_opens_flasher_ = false;
        gtk_button_set_label(GTK_BUTTON(action_button_), "Update Firmware");
        gtk_widget_set_visible(action_button_, TRUE);
    } else if (!info_.error_message.empty()) {
        body += "\n\nCould not check for updates: " + info_.error_message;
        action_opens_flasher_ = true;
        gtk_button_set_label(GTK_BUTTON(action_button_), "Open Web Flasher");
        gtk_widget_set_visible(action_button_, TRUE);
    } else {
        body += "\n\nNo compatible wireless firmware update is currently listed. You can flash over USB on the website.";
        action_opens_flasher_ = true;
        gtk_button_set_label(GTK_BUTTON(action_button_), "Open Web Flasher");
        gtk_widget_set_visible(action_button_, TRUE);
    }

    gtk_label_set_text(GTK_LABEL(message_label_), body.c_str());
}

} // namespace voicestick

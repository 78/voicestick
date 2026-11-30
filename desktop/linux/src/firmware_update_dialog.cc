#include "firmware_update_dialog.h"

namespace voicestick {

FirmwareUpdateDialog::FirmwareUpdateDialog(GtkWindow* parent) {
    window_ = GTK_WINDOW(adw_window_new());
    gtk_window_set_title(window_, "Firmware Update");
    gtk_window_set_default_size(window_, 420, 220);
    if (parent) gtk_window_set_transient_for(window_, parent);
    gtk_window_set_modal(window_, TRUE);

    auto* toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
    status_ = gtk_label_new("");
    gtk_label_set_wrap(GTK_LABEL(status_), TRUE);
    bar_ = GTK_WIDGET(gtk_progress_bar_new());
    start_button_ = gtk_button_new_with_label("Update");
    gtk_widget_add_css_class(start_button_, "suggested-action");
    flasher_button_ = gtk_button_new_with_label("Open Web Flasher");
    gtk_widget_set_visible(flasher_button_, FALSE);
    cancel_button_ = gtk_button_new_with_label("Cancel");
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 16);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);
    gtk_box_append(GTK_BOX(box), status_);
    gtk_box_append(GTK_BOX(box), bar_);
    gtk_box_append(GTK_BOX(box), start_button_);
    gtk_box_append(GTK_BOX(box), flasher_button_);
    gtk_box_append(GTK_BOX(box), cancel_button_);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
    adw_window_set_content(ADW_WINDOW(window_), toolbar);

    g_signal_connect(start_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<FirmwareUpdateDialog*>(data);
        self->in_progress_ = true;
        self->finished_ = false;
        gtk_widget_set_sensitive(self->start_button_, FALSE);
        gtk_widget_set_visible(self->flasher_button_, FALSE);
        if (self->on_start) self->on_start();
    }), this);
    g_signal_connect(flasher_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer) {
        g_app_info_launch_default_for_uri("https://78.github.io/voicestick/#flash", nullptr, nullptr);
    }), this);
    g_signal_connect(cancel_button_, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<FirmwareUpdateDialog*>(data);
        if (self->in_progress_ && !self->finished_ && self->on_cancel) {
            self->on_cancel();
        }
        gtk_window_close(self->window_);
    }), this);
    g_signal_connect(window_, "close-request", reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
        auto* self = static_cast<FirmwareUpdateDialog*>(data);
        if (self->in_progress_ && !self->finished_ && self->on_cancel) {
            self->on_cancel();
        }
        gtk_widget_set_visible(GTK_WIDGET(self->window_), FALSE);
        if (self->on_closed) self->on_closed();
        return TRUE;
    }), this);
}

FirmwareUpdateDialog::~FirmwareUpdateDialog() {
    if (window_) {
        gtk_window_destroy(window_);
        window_ = nullptr;
    }
}

void FirmwareUpdateDialog::Present(const std::string& device_id,
                                   const std::string& current,
                                   const std::string& latest) {
    in_progress_ = false;
    finished_ = false;
    gtk_label_set_text(GTK_LABEL(status_),
                       ("Update VS-" + device_id + " from " + current + " to " + latest).c_str());
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar_), 0);
    if (start_button_) gtk_widget_set_sensitive(start_button_, TRUE);
    if (flasher_button_) gtk_widget_set_visible(flasher_button_, FALSE);
    if (cancel_button_) gtk_button_set_label(GTK_BUTTON(cancel_button_), "Cancel");
    gtk_window_present(window_);
}

void FirmwareUpdateDialog::Focus() {
    if (window_) gtk_window_present(window_);
}

bool FirmwareUpdateDialog::IsVisible() const {
    return window_ && gtk_widget_get_visible(GTK_WIDGET(window_));
}

void FirmwareUpdateDialog::SetProgress(const FirmwareUpdateProgress& progress) {
    if (progress.total_bytes > 0) {
        gtk_progress_bar_set_fraction(
            GTK_PROGRESS_BAR(bar_),
            static_cast<double>(progress.written_bytes) / progress.total_bytes);
    }
}

void FirmwareUpdateDialog::Finish(bool success, const std::string& message) {
    in_progress_ = false;
    finished_ = true;
    if (cancel_button_) gtk_button_set_label(GTK_BUTTON(cancel_button_), "Close");
    if (success) {
        gtk_label_set_text(GTK_LABEL(status_), "Update complete.");
        if (flasher_button_) gtk_widget_set_visible(flasher_button_, FALSE);
        return;
    }
    if (message == "Cancelled") {
        gtk_label_set_text(GTK_LABEL(status_),
                           "Update Cancelled.\nThe device kept its current firmware.");
        if (flasher_button_) gtk_widget_set_visible(flasher_button_, FALSE);
        return;
    }
    std::string text = message.empty() ? "Firmware update failed." : message;
    text += "\nYou can also flash firmware over USB on the VoiceStick website.";
    gtk_label_set_text(GTK_LABEL(status_), text.c_str());
    if (start_button_) gtk_widget_set_sensitive(start_button_, TRUE);
    if (flasher_button_) gtk_widget_set_visible(flasher_button_, TRUE);
}

} // namespace voicestick

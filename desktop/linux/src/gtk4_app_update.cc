#include "gtk4_app.h"

#include "log.h"
#include "version.h"

#include <memory>
#include <string_view>

namespace voicestick {
namespace {

constexpr char kUpdateNotification[] = "app-update";
constexpr char kInstallNotification[] = "app-update-installing";

} // namespace

void Gtk4App::RegisterAppUpdateAction() {
    auto* action = g_simple_action_new("review-app-update", nullptr);
    g_signal_connect(action, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer data) {
        auto* self = static_cast<Gtk4App*>(data);
        if (!self->initialized_) g_application_activate(G_APPLICATION(self->application_));
        if (self->available_app_update_ && !self->checking_app_update_ &&
            !self->installing_app_update_ && !self->app_update_installed_) {
            self->ShowAvailableAppUpdate();
        } else {
            self->CheckAppUpdates(true);
        }
    }), this);
    g_action_map_add_action(G_ACTION_MAP(application_), G_ACTION(action));
    g_object_unref(action);
}

void Gtk4App::StartAppUpdater() {
    app_update_lifetime_ = g_cancellable_new();
    app_update_timer_ = g_timeout_add_seconds(10, +[](gpointer data) -> gboolean {
        auto* self = static_cast<Gtk4App*>(data);
        self->CheckAppUpdates(false);
        self->app_update_timer_ = g_timeout_add_seconds(24 * 60 * 60, +[](gpointer app) -> gboolean {
            static_cast<Gtk4App*>(app)->CheckAppUpdates(false);
            return G_SOURCE_CONTINUE;
        }, self);
        return G_SOURCE_REMOVE;
    }, this);
}

void Gtk4App::StopAppUpdater() {
    if (app_update_timer_) {
        g_source_remove(app_update_timer_);
        app_update_timer_ = 0;
    }
    if (app_update_lifetime_) {
        g_cancellable_cancel(app_update_lifetime_);
        g_clear_object(&app_update_lifetime_);
    }
}

void Gtk4App::CheckAppUpdates(bool manual) {
    if (app_update_dialog_open_ || installing_app_update_ || app_update_installed_) {
        if (manual && installing_app_update_) {
            ShowAlert("Installing VoiceStick", "Wait for the package manager to finish.");
        } else if (manual && app_update_installed_) {
            ShowAppUpdateInstalled();
        }
        return;
    }
    show_app_check_result_ |= manual;
    if (checking_app_update_) return;
    checking_app_update_ = true;

    auto* task = g_task_new(nullptr, app_update_lifetime_,
        +[](GObject*, GAsyncResult* result, gpointer data) {
            auto* task = G_TASK(result);
            if (g_cancellable_is_cancelled(g_task_get_cancellable(task))) return;
            auto* self = static_cast<Gtk4App*>(data);
            std::unique_ptr<LinuxAppUpdate> update(static_cast<LinuxAppUpdate*>(g_task_propagate_pointer(task, nullptr)));
            const bool manual = self->show_app_check_result_;
            self->checking_app_update_ = false;
            self->show_app_check_result_ = false;
            if (!update->error.empty()) {
                LogApp("App update check failed: " + update->error);
                if (manual) self->ShowAlert("Could Not Check for App Updates", update->error);
                return;
            }

            auto* app = G_APPLICATION(self->application_);
            self->available_app_update_ = std::move(update->release);
            if (!self->available_app_update_) {
                g_application_withdraw_notification(app, kUpdateNotification);
                self->notified_app_version_.clear();
                if (manual) self->ShowAlert("VoiceStick Is Up to Date", "Current version: " VOICESTICK_VERSION_STR);
                return;
            }
            const auto& version = self->available_app_update_->version;
            if (manual) {
                self->ShowAvailableAppUpdate();
            } else if (version != self->notified_app_version_) {
                auto* notification = g_notification_new(("VoiceStick " + version + " Is Available").c_str());
                g_notification_set_body(notification, "Open VoiceStick to review the update.");
                g_notification_set_default_action(notification, "app.review-app-update");
                g_notification_add_button(notification, "Review Update", "app.review-app-update");
                g_application_send_notification(app, kUpdateNotification, notification);
                g_object_unref(notification);
            }
            self->notified_app_version_ = version;
        }, this);
    g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer, GCancellable*) {
        g_task_return_pointer(task, new LinuxAppUpdate(CheckLinuxAppUpdate()), +[](gpointer data) {
            delete static_cast<LinuxAppUpdate*>(data);
        });
    });
    g_object_unref(task);
}

void Gtk4App::ShowAvailableAppUpdate() {
    if (app_update_dialog_open_ || !available_app_update_) return;
    auto* app = G_APPLICATION(application_);
    g_application_withdraw_notification(app, kUpdateNotification);
    const bool installable = CanInstallLinuxAppUpdate();
    const auto title = "VoiceStick " + available_app_update_->version + " Is Available";
    const auto body = std::string("You are running VoiceStick " VOICESTICK_VERSION_STR ".\n\n") +
        (installable ? "Installing the update requires administrator authentication."
                     : "Download the Debian package from the release page to update manually.");
    auto* dialog = adw_alert_dialog_new(title.c_str(), body.c_str());
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "later", "Later");
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "release", "Open Release Page");
    if (installable) {
        adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "install", "Install Update");
        adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "install", ADW_RESPONSE_SUGGESTED);
    }
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "later");
    g_signal_connect(dialog, "response", G_CALLBACK(+[](AdwAlertDialog*, const char* response, gpointer data) {
        auto* self = static_cast<Gtk4App*>(data);
        self->app_update_dialog_open_ = false;
        if (std::string_view(response) == "install") {
            self->InstallAppUpdate();
        } else if (std::string_view(response) == "release" && self->available_app_update_) {
            const auto url = self->available_app_update_->PageUrl();
            if (!g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr)) {
                self->ShowAlert("Could Not Open the Release Page", url);
            }
        }
    }), this);
    app_update_dialog_open_ = true;
    adw_dialog_present(dialog, nullptr);
}

void Gtk4App::InstallAppUpdate() {
    if (!available_app_update_ || installing_app_update_) return;
    installing_app_update_ = true;
    auto* notification = g_notification_new("Installing VoiceStick");
    g_notification_set_body(notification, "Downloading and verifying the update.");
    g_application_send_notification(G_APPLICATION(application_), kInstallNotification, notification);
    g_object_unref(notification);

    auto* task = g_task_new(nullptr, app_update_lifetime_,
        +[](GObject*, GAsyncResult* result, gpointer data) {
            auto* task = G_TASK(result);
            if (g_cancellable_is_cancelled(g_task_get_cancellable(task))) return;
            auto* self = static_cast<Gtk4App*>(data);
            std::unique_ptr<LinuxAppInstallResult> installed(
                static_cast<LinuxAppInstallResult*>(g_task_propagate_pointer(task, nullptr)));
            g_application_withdraw_notification(G_APPLICATION(self->application_), kInstallNotification);
            self->installing_app_update_ = false;
            if (installed->status == LinuxAppInstallStatus::kInstalled) {
                self->app_update_installed_ = true;
                self->ShowAppUpdateInstalled();
            } else if (installed->status == LinuxAppInstallStatus::kFailed) {
                self->ShowAlert("Could Not Install App Update", installed->error);
            }
        }, this);
    g_task_set_task_data(task, new LinuxAppRelease(*available_app_update_), +[](gpointer data) {
        delete static_cast<LinuxAppRelease*>(data);
    });
    g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
        auto* release = static_cast<const LinuxAppRelease*>(data);
        g_task_return_pointer(task, new LinuxAppInstallResult(InstallLinuxAppUpdate(*release)), +[](gpointer data) {
            delete static_cast<LinuxAppInstallResult*>(data);
        });
    });
    g_object_unref(task);
}

void Gtk4App::ShowAppUpdateInstalled() {
    if (app_update_dialog_open_) return;
    auto* dialog = adw_alert_dialog_new("VoiceStick Update Installed", "Restart VoiceStick to use the new version.");
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "later", "Later", "restart", "Restart VoiceStick", nullptr);
    adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "restart", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "later");
    g_signal_connect(dialog, "response", G_CALLBACK(+[](AdwAlertDialog*, const char* response, gpointer data) {
        auto* self = static_cast<Gtk4App*>(data);
        self->app_update_dialog_open_ = false;
        if (std::string_view(response) != "restart") return;
        if (self->coordinator_ && self->coordinator_->IsVoiceBusy()) {
            self->ShowAlert("VoiceStick Is Busy",
                            "Finish the current task, then choose Check for App Updates to restart.");
            return;
        }
        self->restart_requested_ = true;
        g_application_quit(G_APPLICATION(self->application_));
    }), this);
    app_update_dialog_open_ = true;
    adw_dialog_present(dialog, nullptr);
}

} // namespace voicestick

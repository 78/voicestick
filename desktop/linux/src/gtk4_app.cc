#include "gtk4_app.h"

#include "asr_client_linux.h"
#include "log.h"
#include "openai_realtime_asr_client_linux.h"
#include "translation_targets.h"
#include "ui_dispatch.h"

#include <gtk/gtk.h>
#include <gdk/x11/gdkx.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cctype>

namespace voicestick {

namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

Display* GetX11Display() {
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return nullptr;
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    if (!GDK_IS_X11_DISPLAY(display)) return nullptr;
    return gdk_x11_display_get_xdisplay(display);
    G_GNUC_END_IGNORE_DEPRECATIONS
}

std::string X11WindowClass(Display* dpy, Window win) {
    if (!dpy || win == None) return {};
    XClassHint hint{};
    if (!XGetClassHint(dpy, win, &hint)) return {};
    std::string cls;
    if (hint.res_class && hint.res_class[0] != '\0') {
        cls = hint.res_class;
    } else if (hint.res_name && hint.res_name[0] != '\0') {
        cls = hint.res_name;
    }
    if (hint.res_name) XFree(hint.res_name);
    if (hint.res_class) XFree(hint.res_class);
    return cls;
}

std::string FrontmostX11AppClass() {
    Display* dpy = GetX11Display();
    if (!dpy) return {};
    const Atom active_atom = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", True);
    if (active_atom == None) return {};
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    unsigned char* prop = nullptr;
    if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), active_atom, 0, 1, False, XA_WINDOW,
                           &actual_type, &actual_format, &nitems, &bytes_after, &prop) != Success ||
        !prop) {
        return {};
    }
    Window active = None;
    if (nitems >= 1 && actual_format == 32) {
        active = *reinterpret_cast<Window*>(prop);
    }
    XFree(prop);
    const std::string cls = X11WindowClass(dpy, active);
    if (EqualsIgnoreCase(cls, "voicestick")) return {};
    return cls;
}

bool ActivateX11WindowByClass(std::string_view target_class) {
    Display* dpy = GetX11Display();
    if (!dpy || target_class.empty()) return false;
    Atom list_atom = XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", True);
    if (list_atom == None) list_atom = XInternAtom(dpy, "_NET_CLIENT_LIST", True);
    const Atom active_atom = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    if (list_atom == None || active_atom == None) return false;

    Atom actual_type = None;
    int actual_format = 0;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    unsigned char* prop = nullptr;
    if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), list_atom, 0, 4096, False, XA_WINDOW,
                           &actual_type, &actual_format, &nitems, &bytes_after, &prop) != Success ||
        !prop) {
        return false;
    }
    auto* windows = reinterpret_cast<Window*>(prop);
    Window match = None;
    // Iterate from top of stack downwards to pick the most recently used matching window.
    for (unsigned long i = nitems; i > 0; --i) {
        const Window w = windows[i - 1];
        const std::string cls = X11WindowClass(dpy, w);
        if (EqualsIgnoreCase(cls, target_class)) {
            match = w;
            break;
        }
    }
    XFree(prop);
    if (match == None) return false;

    XEvent ev{};
    ev.xclient.type = ClientMessage;
    ev.xclient.window = match;
    ev.xclient.message_type = active_atom;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = 2; // pager / app switcher source
    ev.xclient.data.l[1] = CurrentTime;
    ev.xclient.data.l[2] = 0;
    XSendEvent(dpy, DefaultRootWindow(dpy), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XMapRaised(dpy, match);
    XFlush(dpy);
    return true;
}

} // namespace

Gtk4App::Gtk4App(AdwApplication* application)
    : application_(application),
      config_(AppConfig::Load()),
      input_injector_(GTK_APPLICATION(application)),
      gesture_menu_(GTK_APPLICATION(application)) {
    paired_device_ids_ = config_.paired_device_ids;
}

int Gtk4App::Run(int argc, char** argv) {
    RegisterAppUpdateAction();
    g_signal_connect(application_, "activate", reinterpret_cast<GCallback>(+[](GtkApplication*, gpointer data) {
        auto* self = static_cast<Gtk4App*>(data);
        if (self->initialized_) {
            LogApp("Another VoiceStick instance activated; keeping existing session");
            return;
        }
        self->initialized_ = true;
        if (!self->tray_.Start()) {
            self->Notify("VoiceStick",
                         "Install gnome-shell-extension-appindicator to show the top-bar icon.");
        }
        self->tray_.on_restore = [self] { if (self->coordinator_) self->coordinator_->RestoreLastInputConfirmation(); };
        self->tray_.on_pair = [self] { self->ShowPair(); };
        self->tray_.on_preferences = [self] { self->ShowPreferences(); };
        self->tray_.on_open_games = [self] { self->OpenGames(); };
        self->tray_.on_check_app_updates = [self] { self->CheckAppUpdates(true); };
        self->tray_.on_website = [] {
            g_app_info_launch_default_for_uri(kWebsiteUrl, nullptr, nullptr);
        };
        self->tray_.on_quit = [self] {
            if (self->installing_app_update_) {
                self->ShowAlert("Installing VoiceStick", "Wait for the package manager to finish.");
            } else {
                g_application_quit(G_APPLICATION(self->application_));
            }
        };
        self->tray_.on_forget = [self](const std::string& id) {
            self->config_.RemovePairedDevice(id);
            if (self->coordinator_) self->coordinator_->RemovePairedDevice(id);
            self->RefreshTray();
        };
        self->tray_.on_output_target = [self](OutputTarget target) {
            self->config_.default_output_profile.target = target;
            self->PersistConfig();
        };
        self->tray_.on_auto_enter = [self](bool value) {
            self->config_.auto_enter = value;
            self->PersistConfig();
        };
        self->tray_.on_gesture_menu_toggle = [self](bool value) {
            self->config_.voice_gesture_menu = value;
            self->PersistConfig();
        };
        self->tray_.on_interaction = [self](InteractionMode mode) {
            self->config_.interaction_mode = mode;
            self->PersistConfig();
        };
        self->tray_.on_countdown = [self](int ms) {
            self->config_.confirmation_countdown_ms = ms;
            self->PersistConfig();
        };
        self->tray_.on_theme = [self](std::string id, OverlayThemeColor color) {
            self->config_.device_theme_colors[id] = color;
            self->PersistConfig();
        };
        self->tray_.on_position = [self](std::string id, OverlayPosition position) {
            self->config_.device_overlay_positions[id] = position;
            self->PersistConfig();
        };
        self->tray_.on_screen_off = [self](std::string id, bool screen_off) {
            const auto normalized = BleProtocol::NormalizeDeviceId(id);
            if (screen_off) {
                self->config_.device_screen_off_ids.insert(normalized);
            } else {
                self->config_.device_screen_off_ids.erase(normalized);
            }
            self->PersistConfig();
        };
        self->tray_.on_text_transform = [self](std::string id, TextTransform transform) {
            OutputProfile profile = self->config_.OutputProfileForDevice(id);
            profile.transform = transform;
            self->config_.device_output_profiles[id] = profile;
            self->PersistConfig();
        };
        self->tray_.on_translation_language = [self](std::string id, std::string target) {
            OutputProfile profile = self->config_.OutputProfileForDevice(id);
            if (!target.empty()) profile.translation_target = std::move(target);
            self->config_.device_output_profiles[id] = profile;
            self->PersistConfig();
        };
        self->tray_.on_update_firmware = [self](const std::string& id) {
            self->OpenFirmwareUpdateDialog(id);
        };
        self->tray_.on_check_firmware = [self](const std::string& id) {
            self->CheckFirmwareUpdatesForDevice(id);
        };
        self->input_injector_.on_paste_failed = [self](std::string text) {
            if (self->coordinator_) self->coordinator_->HandleAsyncPasteFailure(text);
        };
        self->StartCoordinator();
        self->RefreshTray();
        self->ShowOnboardingIfNeeded();
        self->StartAppUpdater();
        // Tray-only apps have no persistent window. Hold the GApplication so GTK
        // does not quit as soon as the last transient dialog closes.
        g_application_hold(G_APPLICATION(self->application_));
    }), this);

    g_signal_connect(application_, "shutdown", reinterpret_cast<GCallback>(+[](GApplication*, gpointer data) {
        auto* self = static_cast<Gtk4App*>(data);
        self->StopAppUpdater();
        if (self->motion_bridge_) self->motion_bridge_->Stop();
        if (self->coordinator_) self->coordinator_->Shutdown();
        if (self->ble_ptr_) self->ble_ptr_->Shutdown();
        self->tray_.Shutdown();
    }), this);

    return g_application_run(G_APPLICATION(application_), argc, argv);
}

void Gtk4App::StartCoordinator() {
    auto ble = std::make_unique<BleCentralBluez>(config_.paired_device_ids);
    ble_ptr_ = ble.get();
    ble_ = nullptr;
    auto make_asr = [](const AppConfig& cfg) -> std::unique_ptr<AsrClient> {
        if (cfg.asr_provider == AsrProvider::kOpenAI) {
            return std::make_unique<OpenAIRealtimeAsrClientLinux>(cfg);
        }
        return std::make_unique<AsrClientLinux>(cfg);
    };
    coordinator_ = std::make_unique<VoiceStickCoordinator>(
        config_,
        std::move(ble),
        make_asr(config_),
        this,
        &input_injector_,
        make_asr);
    coordinator_->SetUiTimerScheduler([](std::chrono::milliseconds delay, std::function<void()> fn) {
        auto* task = new std::function<void()>(std::move(fn));
        g_timeout_add(static_cast<guint>(std::max<std::int64_t>(1, delay.count())),
                      [](gpointer data) -> gboolean {
                          auto* fn = static_cast<std::function<void()>*>(data);
                          if (*fn) (*fn)();
                          delete fn;
                          return G_SOURCE_REMOVE;
                      },
                      task);
    });
    coordinator_->on_toggle_translation_mode = [this](const std::string& device_id) {
        RunOnUiThread([this, device_id] {
            const auto profile = config_.ToggleDeviceTranslation(device_id);
            PersistConfig();
            ShowOutputModeToast(OutputModeToastTextFor(profile), device_id);
        });
    };
    coordinator_->on_gesture_menu = [this](GestureAction action, double pointer) {
        bool pinned = false;
        if (!gesture_menu_.Visible()) {
            const std::string front = FrontmostX11AppClass();
            pinned = !front.empty() &&
                     std::any_of(config_.saved_apps.begin(), config_.saved_apps.end(),
                                 [&](const std::string& s) { return EqualsIgnoreCase(s, front); });
        }
        gesture_menu_.Show(action, pointer, pinned);
    };
    coordinator_->on_hide_gesture_menu = [this](bool confirmed) {
        RunOnUiThread([this, confirmed] { gesture_menu_.Dismiss(confirmed); });
    };
    coordinator_->on_gesture_action = [this](GestureAction action, const std::string&) {
        RunOnUiThread([this, action] {
            if (action == GestureAction::Games) {
                OpenGames();
            } else if (action == GestureAction::Chrome) {
                OpenChrome();
            }
        });
    };
    coordinator_->on_switch_app = [this](const std::string& device_id) {
        RunOnUiThread([this, device_id] { SwitchSavedApp(device_id); });
    };
    coordinator_->on_toggle_saved_app = [this](const std::string& device_id) {
        RunOnUiThread([this, device_id] { ToggleSavedApp(device_id); });
    };
    motion_bridge_ = std::make_unique<MotionWebBridgeLinux>(ble_ptr_);
    motion_bridge_->on_request_authorization =
        [this](std::string origin, std::function<void(MotionWebBridgeLinux::AuthDecision)> respond) {
            PromptMotionOriginAuthorization(origin, std::move(respond));
        };
    motion_bridge_->on_authorized_origins_changed = [this] {
        config_ = AppConfig::Load();
        if (preferences_) preferences_->RefreshAuthorizedOrigins();
    };
    coordinator_->SetMotionBridge(motion_bridge_.get());
    std::string bridge_err;
    if (!motion_bridge_->Start(
            [this] { return coordinator_ ? coordinator_->ConnectedMotionDevices() : std::vector<MotionDevice>{}; },
            [this] { return !coordinator_ || coordinator_->IsVoiceBusy(); },
            &bridge_err)) {
        LogApp("MotionWebBridge failed to start on launch: " + bridge_err);
    }
    coordinator_->Start();
    for (const auto& entry : config_.paired_devices) {
        if (entry.bluetooth_address != 0) {
            coordinator_->ConnectPairedDevice(entry.device_id, entry.bluetooth_address,
                                              entry.address_kind, entry.name);
        }
    }
}

bool Gtk4App::ShowOnboardingIfNeeded() {
    if (!config_.paired_device_ids.empty() && !config_.ActiveApiKey().empty()) {
        return true;
    }
    onboarding_ = std::make_unique<OnboardingDialog>(nullptr, ble_ptr_, config_);
    onboarding_->on_finished = [this](AppConfig config) {
        config_ = std::move(config);
        if (coordinator_) coordinator_->UpdateConfig(config_);
        for (const auto& entry : config_.paired_devices) {
            coordinator_->ConnectPairedDevice(entry.device_id, entry.bluetooth_address,
                                              entry.address_kind, entry.name);
        }
    };
    onboarding_->on_cancelled = [this] {
        g_application_quit(G_APPLICATION(application_));
    };
    onboarding_->Present();
    return true;
}

void Gtk4App::ShowPair() {
    if (onboarding_ && onboarding_->PresentIfPairing()) return;
    if (pair_dialog_ && pair_dialog_->PresentIfOpen()) return;
    pair_dialog_ = std::make_unique<PairDeviceDialog>(nullptr, ble_ptr_);
    pair_dialog_->on_pair = [this](ScannedBleDevice device) {
        PairedDeviceEntry entry;
        entry.device_id = device.device_id;
        entry.bluetooth_address = device.bluetooth_address;
        entry.address_kind = device.address_kind;
        entry.name = device.name;
        config_.SavePairedDevice(entry);
        if (coordinator_) {
            coordinator_->ConfirmPairedDeviceIds(config_.paired_device_ids);
            coordinator_->ConnectPairedDevice(entry.device_id, entry.bluetooth_address,
                                              entry.address_kind, entry.name);
            coordinator_->CheckFirmwareAfterPairing(entry.device_id);
        }
    };
    pair_dialog_->Present();
}

void Gtk4App::ShowPreferences() {
    preferences_ = std::make_unique<PreferencesWindow>(nullptr, config_);
    preferences_->on_config_changed = [this](AppConfig config) {
        config_ = std::move(config);
        if (coordinator_) coordinator_->UpdateConfig(config_);
        RefreshTray();
    };
    preferences_->on_revoke_motion_origins = [this] {
        if (motion_bridge_) {
            motion_bridge_->RevokeAllAuthorizedOrigins();
        } else {
            config_.ClearAuthorizedMotionOrigins();
            config_.Save();
        }
    };
    preferences_->Present();
}

void Gtk4App::OpenGames() {
    if (!motion_bridge_) return;
    std::string error;
    if (!motion_bridge_->Start(
            [this] { return coordinator_ ? coordinator_->ConnectedMotionDevices() : std::vector<MotionDevice>{}; },
            [this] { return !coordinator_ || coordinator_->IsVoiceBusy(); },
            &error)) {
        ShowAlert("Unable to Start Games Bridge",
                  error.empty() ? "Failed to listen on ws://127.0.0.1:47892." : error);
        return;
    }
    motion_bridge_->OpenInBrowser();
}

void Gtk4App::OpenChrome() {
    for (const char* cls : {"google-chrome", "chromium", "chromium-browser"}) {
        if (ActivateX11WindowByClass(cls)) return;
    }
    for (const char* bin : {"google-chrome", "chromium", "chromium-browser"}) {
        if (gchar* found = g_find_program_in_path(bin)) {
            g_free(found);
            GError* error = nullptr;
            if (g_spawn_command_line_async(bin, &error)) return;
            if (error) g_error_free(error);
        }
    }
    g_app_info_launch_default_for_uri("https://www.google.com", nullptr, nullptr);
}

void Gtk4App::SwitchSavedApp(const std::string& device_id) {
    if (config_.saved_apps.empty()) {
        ShowOutputModeToast("No Pinned Apps", device_id);
        return;
    }
    const std::string front = FrontmostX11AppClass();
    std::size_t start_idx = 0;
    for (std::size_t i = 0; i < config_.saved_apps.size(); ++i) {
        if (EqualsIgnoreCase(config_.saved_apps[i], front)) {
            start_idx = (i + 1) % config_.saved_apps.size();
            break;
        }
    }
    for (std::size_t offset = 0; offset < config_.saved_apps.size(); ++offset) {
        const auto& target = config_.saved_apps[(start_idx + offset) % config_.saved_apps.size()];
        if (ActivateX11WindowByClass(target)) {
            ShowOutputModeToast(target, device_id);
            return;
        }
    }
    ShowOutputModeToast("Pinned App Not Open", device_id);
}

void Gtk4App::ToggleSavedApp(const std::string& device_id) {
    const std::string front = FrontmostX11AppClass();
    if (front.empty()) {
        ShowOutputModeToast("No Active App", device_id);
        return;
    }
    auto it = std::find_if(config_.saved_apps.begin(), config_.saved_apps.end(),
                           [&](const std::string& s) { return EqualsIgnoreCase(s, front); });
    if (it != config_.saved_apps.end()) {
        const std::string removed = *it;
        config_.saved_apps.erase(it);
        PersistConfig();
        ShowOutputModeToast("Unpinned " + removed, device_id);
    } else {
        config_.saved_apps.push_back(front);
        PersistConfig();
        ShowOutputModeToast("Pinned " + front, device_id);
    }
}

void Gtk4App::PromptMotionOriginAuthorization(
    const std::string& origin,
    std::function<void(MotionWebBridgeLinux::AuthDecision)> respond) {
    const std::string heading = "Allow \"" + origin + "\" to use VoiceStick?";
    const std::string body =
        "This website wants to connect to your VoiceStick for 6-axis motion and button input in games. "
        "Microphone audio and firmware settings are never shared.";
    auto* dialog = adw_alert_dialog_new(heading.c_str(), body.c_str());
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                   "deny", "Deny",
                                   "once", "Allow Once",
                                   "always", "Allow Always",
                                   nullptr);
    adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "always", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "always");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "deny");

    struct AuthCtx {
        std::function<void(MotionWebBridgeLinux::AuthDecision)> respond;
        bool replied = false;
    };
    auto* ctx = new AuthCtx{std::move(respond), false};
    g_signal_connect_data(
        dialog, "response",
        reinterpret_cast<GCallback>(+[](AdwAlertDialog*, const char* response, gpointer data) {
            auto* ctx = static_cast<AuthCtx*>(data);
            if (!ctx || ctx->replied) return;
            ctx->replied = true;
            MotionWebBridgeLinux::AuthDecision decision = MotionWebBridgeLinux::AuthDecision::kDeny;
            if (response && std::string_view(response) == "always") {
                decision = MotionWebBridgeLinux::AuthDecision::kAllowAlways;
            } else if (response && std::string_view(response) == "once") {
                decision = MotionWebBridgeLinux::AuthDecision::kAllowOnce;
            }
            if (ctx->respond) ctx->respond(decision);
        }),
        ctx,
        [](gpointer data, GClosure*) {
            auto* ctx = static_cast<AuthCtx*>(data);
            if (ctx && !ctx->replied && ctx->respond) {
                ctx->replied = true;
                ctx->respond(MotionWebBridgeLinux::AuthDecision::kDeny);
            }
            delete ctx;
        },
        static_cast<GConnectFlags>(0));
    adw_dialog_present(dialog, nullptr);
}

void Gtk4App::PersistConfig() {
    config_.Save();
    if (coordinator_) coordinator_->UpdateConfig(config_);
    RefreshTray();
}

void Gtk4App::RefreshTray() {
    tray_.SetInputOptions(config_.interaction_mode, config_.auto_enter,
                          config_.default_output_profile.target,
                          config_.confirmation_countdown_ms,
                          config_.voice_gesture_menu);
    RefreshTrayDevices();
}

OverlayWindow& Gtk4App::OverlayFor(const std::optional<std::string>& device_id) {
    const auto key = device_id.value_or("__default__");
    auto& overlay = overlays_[key];
    if (!overlay) overlay = std::make_unique<OverlayWindow>(GTK_APPLICATION(application_));
    ApplyOverlayStyle(device_id);
    return *overlay;
}

std::string Gtk4App::OutputModeLabelFor(const std::optional<std::string>& device_id) const {
    const auto profile = config_.OutputProfileForDevice(device_id);
    if (profile.transform == TextTransform::kOriginal) return {};
    if (profile.transform == TextTransform::kPolish) return "Refine";
    for (const auto& target : kTranslationTargets) {
        if (target.code == profile.translation_target) {
            return "→ " + std::string(target.name);
        }
    }
    return "→ " + profile.translation_target;
}

std::string Gtk4App::OutputModeToastTextFor(const OutputProfile& profile) const {
    if (profile.transform == TextTransform::kOriginal) return "Original";
    if (profile.transform == TextTransform::kPolish) return "Refine";
    for (const auto& target : kTranslationTargets) {
        if (target.code == profile.translation_target) {
            return "Translate → " + std::string(target.name);
        }
    }
    return "Translate → " + profile.translation_target;
}

void Gtk4App::ApplyOverlayStyle(const std::optional<std::string>& device_id) {
    const auto key = device_id.value_or("__default__");
    auto it = overlays_.find(key);
    if (it == overlays_.end()) return;
    OverlayThemeColor color = OverlayThemeColor::kWhite;
    OverlayPosition position = OverlayPosition::kCenter;
    std::optional<DeviceBatteryStatus> battery_status;
    if (device_id) {
        if (auto color_it = config_.device_theme_colors.find(*device_id);
            color_it != config_.device_theme_colors.end()) {
            color = color_it->second;
        }
        if (auto pos_it = config_.device_overlay_positions.find(*device_id);
            pos_it != config_.device_overlay_positions.end()) {
            position = pos_it->second;
        }
        if (auto bat_it = battery_status_by_device_id_.find(*device_id);
            bat_it != battery_status_by_device_id_.end()) {
            battery_status = bat_it->second;
        }
    }
    it->second->SetThemeColor(color);
    it->second->SetPosition(position);
    it->second->SetDeviceStatus(device_id.value_or(""), battery_status);
    it->second->SetOutputMode(OutputModeLabelFor(device_id));
}

void Gtk4App::OpenFirmwareUpdateDialog(const std::string& device_id) {
    if (firmware_dialog_ && firmware_dialog_->IsVisible()) {
        firmware_dialog_->Focus();
        return;
    }
    auto it = firmware_info_.find(device_id);
    if (it == firmware_info_.end()) return;
    firmware_dialog_ = std::make_unique<FirmwareUpdateDialog>(nullptr);
    firmware_dialog_->on_start = [this, device_id] {
        if (!coordinator_) return;
        coordinator_->UpdateFirmwareFromLatest(
            device_id,
            [this](FirmwareUpdateProgress progress) {
                RunOnUiThread([this, progress] {
                    if (firmware_dialog_) firmware_dialog_->SetProgress(progress);
                });
            },
            [this](bool ok, std::string message) {
                RunOnUiThread([this, ok, message] {
                    if (firmware_dialog_) firmware_dialog_->Finish(ok, message);
                });
            });
    };
    firmware_dialog_->on_cancel = [this] {
        if (coordinator_) coordinator_->CancelFirmwareUpdate();
    };
    firmware_dialog_->on_closed = [this] {
        if (coordinator_) coordinator_->SetFirmwareUpdateWindowOpen(false);
    };
    if (coordinator_) coordinator_->SetFirmwareUpdateWindowOpen(true);
    firmware_dialog_->Present(device_id, it->second.current_version, it->second.latest_version);
}

void Gtk4App::CheckFirmwareUpdatesForDevice(const std::string& device_id) {
    if (!coordinator_) return;
    coordinator_->CheckFirmwareUpdatesNow(device_id, [this, device_id](FirmwareCheckResult result) {
        RunOnUiThread([this, device_id, result] {
            if (!result.ok) {
                ShowAlert("Firmware update check failed", result.error_message);
                return;
            }
            if (!result.required_app_version.empty()) {
                ShowAlert("Update VoiceStick First",
                          "Firmware " + result.latest_version + " requires VoiceStick " +
                              result.required_app_version + " or later.");
                return;
            }
            if (FirmwareVersion::IsOlderThan(result.current_version, result.latest_version)) {
                ShowFirmwareUpdatePrompt(device_id, result.current_version, result.latest_version, false);
                return;
            }
            ShowAlert("No newer firmware available",
                      "VS-" + device_id + " is up to date (current " + result.current_version +
                          ", latest " + result.latest_version + ").");
        });
    });
}

void Gtk4App::ShowAlert(const std::string& heading, const std::string& body) {
    auto* dialog = adw_alert_dialog_new(heading.c_str(), body.c_str());
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "ok", "OK");
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "ok");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "ok");
    adw_dialog_present(dialog, nullptr);
}

void Gtk4App::RefreshTrayDevices() {
    std::vector<StatusItemSni::DeviceRow> rows;
    std::vector<std::string> ids = paired_device_ids_;
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (const auto& id : ids) {
        StatusItemSni::DeviceRow row;
        row.id = id;
        row.name = "VS-" + id;
        for (const auto& device : connected_devices_) {
            if (device.id == id) {
                row.connected = true;
                if (!device.name.empty()) row.name = device.name;
                break;
            }
        }
        if (auto bat_it = battery_status_by_device_id_.find(id);
            bat_it != battery_status_by_device_id_.end()) {
            row.battery = bat_it->second;
        }
        if (auto it = config_.device_theme_colors.find(id); it != config_.device_theme_colors.end()) {
            row.theme = it->second;
        }
        if (auto it = config_.device_overlay_positions.find(id); it != config_.device_overlay_positions.end()) {
            row.position = it->second;
        }
        row.screen_off = config_.IsDeviceScreenOff(id);
        row.output = config_.OutputProfileForDevice(id);
        if (auto it = firmware_info_.find(id); it != firmware_info_.end()) row.firmware = it->second;
        rows.push_back(row);
    }
    tray_.SetDevices(rows);
}

void Gtk4App::Notify(const std::string& title, const std::string& body) {
    auto* notification = g_notification_new(title.c_str());
    g_notification_set_body(notification, body.c_str());
    g_application_send_notification(G_APPLICATION(application_), "voicestick", notification);
    g_object_unref(notification);
}

void Gtk4App::SetStatus(const std::string& status) {
    RunOnUiThread([this, status] { tray_.SetStatus(status); });
}

void Gtk4App::SetConnectedDevices(const std::vector<ConnectedDevice>& devices) {
    RunOnUiThread([this, devices] {
        connected_devices_ = devices;
        RefreshTrayDevices();
    });
}

void Gtk4App::SetDeviceInfo(const DeviceInfo& info) {
    RunOnUiThread([this, info] {
        device_info_[info.device_id] = info;
        config_.SavePairedDeviceInfo(info.device_id, info.hardware, info.firmware_version);
    });
}

void Gtk4App::SetDeviceBatteryStatus(const std::string& device_id,
                                     std::optional<DeviceBatteryStatus> status) {
    RunOnUiThread([this, device_id, status] {
        if (status.has_value()) {
            battery_status_by_device_id_[device_id] = *status;
        } else {
            battery_status_by_device_id_.erase(device_id);
        }
        RefreshTrayDevices();
        if (auto it = overlays_.find(device_id); it != overlays_.end()) {
            it->second->SetDeviceStatus(device_id, status);
        }
    });
}

void Gtk4App::SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id) {
    RunOnUiThread([this, info_by_device_id] {
        firmware_info_ = info_by_device_id;
        RefreshTrayDevices();
    });
}

void Gtk4App::SetPairingError(const std::string& device_id, const std::string& message) {
    RunOnUiThread([this, device_id, message] {
        Notify("VoiceStick", "VS-" + device_id + ": " + message);
    });
}

void Gtk4App::ShowFirmwareUpdatePrompt(const std::string& device_id,
                                       const std::string& current_version,
                                       const std::string& latest_version,
                                       bool is_below_minimum) {
    RunOnUiThread([this, device_id, current_version, latest_version, is_below_minimum] {
        const bool connected = coordinator_ && coordinator_->IsDeviceConnected(device_id);
        std::string heading = is_below_minimum ? "Firmware update required" : "Firmware update available";
        std::string body = "VS-" + device_id + " can update from " + current_version +
                           " to " + latest_version + ".";
        if (is_below_minimum) body += " Update the device to use voice input.";
        if (!connected) body += "\n\nConnect VS-" + device_id + " to install the update.";

        auto* dialog = adw_alert_dialog_new(heading.c_str(), body.c_str());
        if (connected) {
            adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                           "later", "Later",
                                           "update", "Update Firmware",
                                           nullptr);
            adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "update");
            adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "later");
            struct PromptCtx {
                Gtk4App* app;
                std::string device_id;
            };
            auto* ctx = new PromptCtx{this, device_id};
            g_signal_connect_data(
                dialog, "response",
                G_CALLBACK(+[](AdwAlertDialog*, const char* response, gpointer data) {
                    auto* ctx = static_cast<PromptCtx*>(data);
                    if (response && std::string_view(response) == "update") {
                        ctx->app->OpenFirmwareUpdateDialog(ctx->device_id);
                    }
                }),
                ctx,
                [](gpointer data, GClosure*) { delete static_cast<PromptCtx*>(data); },
                static_cast<GConnectFlags>(0));
        } else {
            adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "ok", "OK");
            adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "ok");
            adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "ok");
        }
        adw_dialog_present(dialog, nullptr);
    });
}

void Gtk4App::ShowFirmwareRequirement(const std::string& device_id,
                                      const DeviceFirmwareInfo& info,
                                      bool supports_ota) {
    RunOnUiThread([this, device_id, info, supports_ota] {
        auto& dialog = firmware_requirement_dialogs_[device_id];
        if (!dialog) {
            dialog = std::make_unique<FirmwareRequirementDialog>(nullptr);
            dialog->on_update = [this](std::string id) { OpenFirmwareUpdateDialog(id); };
            dialog->Present(device_id, info, supports_ota);
        } else {
            dialog->Update(info, supports_ota);
        }
    });
}

void Gtk4App::HideFirmwareRequirement(const std::string& device_id) {
    RunOnUiThread([this, device_id] {
        auto it = firmware_requirement_dialogs_.find(device_id);
        if (it != firmware_requirement_dialogs_.end()) {
            it->second->Close();
            firmware_requirement_dialogs_.erase(it);
        }
    });
}

void Gtk4App::SetPairedDeviceIds(const std::vector<std::string>& ids) {
    RunOnUiThread([this, ids] {
        paired_device_ids_ = ids;
        RefreshTrayDevices();
    });
}

void Gtk4App::SetHasRecoverableInput(bool has_recoverable_input) {
    RunOnUiThread([this, has_recoverable_input] { tray_.SetHasRecoverableInput(has_recoverable_input); });
}

void Gtk4App::ShowListening(const std::optional<std::string>& device_id) {
    RunOnUiThread([this, device_id] {
        tray_.SetStatus("Listening");
        OverlayFor(device_id).ShowListening();
    });
}

void Gtk4App::SetAudioLevel(double level, const std::optional<std::string>& device_id) {
    RunOnUiThread([this, level, device_id] { OverlayFor(device_id).SetAudioLevel(level); });
}

void Gtk4App::ShowPartial(const std::string& text, const std::optional<std::string>& device_id) {
    RunOnUiThread([this, text, device_id] { OverlayFor(device_id).ShowPartial(text); });
}

void Gtk4App::ShowFinalCountdown(const std::string& text,
                                 const std::optional<std::string>& device_id,
                                 std::function<void()> on_complete) {
    const int duration_ms = config_.confirmation_countdown_ms;
    RunOnUiThread([this, text, device_id, duration_ms, on_complete = std::move(on_complete)]() mutable {
        tray_.SetStatus(text.empty() ? "No speech" : "Ready");
        OverlayFor(device_id).ShowFinalCountdown(text, duration_ms, std::move(on_complete));
    });
}

void Gtk4App::ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) {
    RunOnUiThread([this, text, device_id] { OverlayFor(device_id).ShowPausedFinal(text); });
}

void Gtk4App::ShowPausedConfirmation(std::uint64_t confirmation_id,
                                     const std::string& text,
                                     const std::optional<std::string>& device_id,
                                     const ConfirmationShortcuts& shortcuts) {
    RunOnUiThread([this, confirmation_id, text, device_id, shortcuts] {
        OverlayFor(device_id).ShowPausedConfirmation(
            confirmation_id,
            text,
            shortcuts,
            [this](std::uint64_t id, std::string edited, bool use_current_field) {
                if (coordinator_) coordinator_->ConfirmPendingPaste(id, edited, use_current_field);
            },
            [this](std::uint64_t id) {
                if (coordinator_) coordinator_->DismissPendingConfirmation(id);
            },
            [this](std::uint64_t id) {
                if (coordinator_) coordinator_->BeginEditingConfirmation(id);
            });
    });
}

void Gtk4App::SetConfirmationShortcuts(const std::optional<std::string>& device_id,
                                       const ConfirmationShortcuts& shortcuts) {
    RunOnUiThread([this, device_id, shortcuts] {
        const auto key = device_id.value_or("__default__");
        auto it = overlays_.find(key);
        if (it != overlays_.end()) {
            it->second->UpdateConfirmationShortcuts(shortcuts);
        }
    });
}

void Gtk4App::ShowConfirmationSendFailure(const std::optional<std::string>& device_id) {
    RunOnUiThread([this, device_id] {
        OverlayFor(device_id).ShowConfirmationSendFailure();
    });
}

std::optional<std::string> Gtk4App::CurrentConfirmationDraft(const std::optional<std::string>& device_id) {
    const auto key = device_id.value_or("__default__");
    auto it = overlays_.find(key);
    if (it == overlays_.end()) return std::nullopt;
    return it->second->CurrentConfirmationDraft();
}

void Gtk4App::ShowOutputModeToast(const std::string& text,
                                  const std::optional<std::string>& device_id) {
    RunOnUiThread([this, text, device_id] {
        OverlayFor(device_id).ShowOutputModeToast(text);
    });
}

void Gtk4App::ShowError(const std::string& text,
                        const std::optional<std::string>& device_id,
                        std::function<void()> on_complete) {
    RunOnUiThread([this, text, device_id, on_complete = std::move(on_complete)]() mutable {
        tray_.SetStatus("Error: " + text);
        OverlayFor(device_id).ShowError(text, std::move(on_complete));
    });
}

void Gtk4App::ShowCloudUpgrade(const std::string& message,
                               const std::string& url,
                               const std::optional<std::string>& device_id) {
    RunOnUiThread([this, message, url, device_id] {
        OverlayFor(device_id).ShowMessage(message);
        if (!url.empty()) g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr);
    });
}

void Gtk4App::HideShortRecording(const std::string& device_id) {
    RunOnUiThread([this, device_id] { OverlayFor(device_id).HideShortRecording(); });
}

void Gtk4App::HideOverlay(std::function<void()> on_hidden) {
    RunOnUiThread([this, on_hidden = std::move(on_hidden)]() mutable {
        for (auto& [_, overlay] : overlays_) overlay->Hide();
        if (on_hidden) on_hidden();
    });
}

void Gtk4App::ShowSubtitle(const std::string& text,
                           const std::string& device_id,
                           OverlayThemeColor color) {
    RunOnUiThread([this, text, device_id, color] { subtitles_.ShowLine(text, device_id, color); });
}

void Gtk4App::HideSubtitles() {
    RunOnUiThread([this] { subtitles_.HideAll(); });
}

} // namespace voicestick

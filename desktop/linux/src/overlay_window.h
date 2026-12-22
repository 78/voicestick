#pragma once

#include "app_config.h"
#include "ble_protocol.h"
#include "confirmation_shortcuts.h"

#include <gtk/gtk.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace voicestick {

class OverlayWindow {
public:
    explicit OverlayWindow(GtkApplication* application = nullptr);
    ~OverlayWindow();

    void SetThemeColor(OverlayThemeColor color);
    void SetPosition(OverlayPosition position);
    void SetDeviceStatus(std::string device_id, std::optional<DeviceBatteryStatus> battery_status);
    void SetOutputMode(std::string mode_text);
    void ShowListening();
    void SetAudioLevel(double level);
    void ShowPartial(const std::string& text);
    void ShowFinalCountdown(const std::string& text, int duration_ms, std::function<void()> on_complete);
    void ShowPausedFinal(const std::string& text);
    void ShowPausedConfirmation(
        std::uint64_t confirmation_id,
        const std::string& text,
        const ConfirmationShortcuts& shortcuts,
        std::function<void(std::uint64_t, std::string, bool)> on_send,
        std::function<void(std::uint64_t)> on_cancel,
        std::function<void(std::uint64_t)> on_begin_editing = {});
    void UpdateConfirmationShortcuts(const ConfirmationShortcuts& shortcuts);
    void ShowConfirmationSendFailure();
    std::optional<std::string> CurrentConfirmationDraft() const;
    void ShowOutputModeToast(const std::string& text);
    void ShowError(const std::string& text, std::function<void()> on_complete);
    void ShowMessage(const std::string& text);
    void HideShortRecording();
    void Hide(std::function<void()> on_hidden = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace voicestick

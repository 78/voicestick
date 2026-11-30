#pragma once

#include "voice_stick_coordinator.h"

#include <adwaita.h>
#include <functional>
#include <string>

namespace voicestick {

class FirmwareUpdateDialog {
public:
    explicit FirmwareUpdateDialog(GtkWindow* parent);
    ~FirmwareUpdateDialog();
    void Present(const std::string& device_id, const std::string& current, const std::string& latest);
    void Focus();
    bool IsVisible() const;
    void SetProgress(const FirmwareUpdateProgress& progress);
    void Finish(bool success, const std::string& message);
    std::function<void()> on_start;
    std::function<void()> on_cancel;
    std::function<void()> on_closed;

private:
    GtkWindow* window_ = nullptr;
    GtkWidget* status_ = nullptr;
    GtkWidget* bar_ = nullptr;
    GtkWidget* start_button_ = nullptr;
    GtkWidget* flasher_button_ = nullptr;
    GtkWidget* cancel_button_ = nullptr;
    bool in_progress_ = false;
    bool finished_ = false;
};

} // namespace voicestick

#pragma once

#include "firmware_manifest.h"

#include <adwaita.h>
#include <functional>
#include <string>

namespace voicestick {

class FirmwareRequirementDialog {
public:
    explicit FirmwareRequirementDialog(GtkWindow* parent);
    ~FirmwareRequirementDialog();

    void Present(const std::string& device_id, const DeviceFirmwareInfo& info, bool supports_ota);
    void Update(const DeviceFirmwareInfo& info, bool supports_ota);
    void Close();
    bool IsVisible() const;

    std::function<void(std::string)> on_update;
    std::function<void()> on_closed;

private:
    void RefreshText();

    GtkWindow* window_ = nullptr;
    GtkWidget* title_label_ = nullptr;
    GtkWidget* message_label_ = nullptr;
    GtkWidget* action_button_ = nullptr;
    std::string device_id_;
    DeviceFirmwareInfo info_;
    bool supports_ota_ = false;
    bool action_opens_flasher_ = false;
};

} // namespace voicestick

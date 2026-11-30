#pragma once

#include "ble_central_bluez.h"

#include <adwaita.h>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace voicestick {

class PairDeviceDialog {
public:
    PairDeviceDialog(GtkWindow* parent, BleCentralBluez* ble);
    ~PairDeviceDialog();

    void Present();
    bool PresentIfOpen();
    std::function<void(ScannedBleDevice)> on_pair;

private:
    void Refresh(const std::vector<ScannedBleDevice>& devices);
    void UpdatePairButtonState();
    void PairSelectedDevice();
    void ShowPeerRemovedPairingAlert(const ScannedBleDevice& device);
    GtkWindow* window_ = nullptr;
    GtkWidget* status_label_ = nullptr;
    GtkListBox* list_ = nullptr;
    GtkWidget* empty_row_ = nullptr;
    GtkWidget* pair_button_ = nullptr;
    GtkWidget* cancel_button_ = nullptr;
    BleCentralBluez* ble_ = nullptr;
    std::vector<ScannedBleDevice> devices_;
    std::map<std::string, GtkWidget*> rows_by_id_;
    std::string selected_device_id_;
    bool pairing_in_progress_ = false;
};

} // namespace voicestick

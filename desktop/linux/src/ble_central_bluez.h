#pragma once

#include "voice_stick_coordinator.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace voicestick {

struct ScannedBleDevice {
    std::string device_id;
    std::string name;
    std::uint64_t bluetooth_address = 0;
    BluetoothAddressKind address_kind = BluetoothAddressKind::kPublic;
    int rssi = 0;
    std::string object_path;
    bool requires_authorization = false;
    bool restore_connection = false;

    std::string Subtitle() const {
        if (restore_connection) return "Connected to this computer · Restore to VoiceStick";
        return "ID " + device_id + "   RSSI " + std::to_string(rssi);
    }
};

struct PairingAttemptResult {
    bool success = false;
    bool peer_removed_pairing = false;
    std::string error_message;
};

class BleCentralBluez : public BleCentral {
public:
    explicit BleCentralBluez(std::vector<std::string> paired_device_ids);
    ~BleCentralBluez() override;

    void Start() override;
    void UpdatePairedDeviceIds(const std::vector<std::string>& ids) override;
    void ConnectPairedDevice(const std::string& device_id,
                             std::uint64_t bluetooth_address,
                             BluetoothAddressKind address_kind,
                             const std::string& name) override;
    void SetVoiceWindow(const std::string& device_id, bool active) override;
    void SetDisplay(const std::string& scene,
                    const std::string& text,
                    const std::optional<std::string>& device_id) override;
    void SetDisplayPower(bool enabled, const std::optional<std::string>& device_id) override;
    void TriggerHaptic(double intensity,
                       int duration_ms,
                       int freq_hz,
                       int brake,
                       const std::optional<std::string>& device_id) override;
    void ConsumeConfirmationPress(const std::string& device_id) override;
    void StartAudioIn(const std::string& device_id, InteractionMode mode) override;
    void StopAudioIn(const std::string& device_id) override;
    void StartImu(const std::string& device_id, bool include_gyro, int rate_hz, int lease_ms,
                  bool hold = false) override;
    void RenewImu(const std::string& device_id) override;
    void StopImu(const std::string& device_id) override;
    std::vector<std::string> ConnectedReadyDeviceIds() const override;
    void UpdateFirmware(ByteVector image,
                        const std::string& device_id,
                        std::function<void(FirmwareUpdateProgress)> progress,
                        std::function<void(bool, std::string)> completion) override;
    void CancelFirmwareUpdate() override;
    bool SupportsFirmwareUpdate(const std::string& device_id) const override;
    bool IsConnected(const std::string& device_id) const override;
    void CancelPendingConnect(const std::string& device_id) override;
    void Shutdown() override;

    void StartPairingScan();
    void StopPairingScan();
    void PairScannedDevice(const ScannedBleDevice& device,
                           std::function<void(std::string)> on_status,
                           std::function<void(PairingAttemptResult)> on_complete);
    void CancelPairingAttempt();
    std::vector<ScannedBleDevice> ScannedDevices() const;

    std::function<void(std::vector<ScannedBleDevice>)> on_scan_updated;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace voicestick

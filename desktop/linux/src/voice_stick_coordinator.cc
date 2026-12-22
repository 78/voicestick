#include "voice_stick_coordinator.h"

#include "log.h"
#include "ui_dispatch.h"
#include "version.h"

#include <opus/opus.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <tuple>
#include <utility>

namespace voicestick {

namespace {

void LogCoordinatorLine(const std::string& message) {
    LogCoordinator(message);
}

bool IsFirmwareManifestCompatible(const DeviceFirmwareInfo& info, const FirmwareManifest& manifest) {
    return IsFirmwareHardwareCompatible(info.hardware, info.current_version, manifest.hardware);
}

std::string TrimWhitespace(std::string_view text) {
    auto begin = text.begin();
    auto end = text.end();
    while (begin != end && std::isspace(static_cast<unsigned char>(*begin))) ++begin;
    while (begin != end && std::isspace(static_cast<unsigned char>(*(end - 1)))) --end;
    return std::string(begin, end);
}

std::string AsrStartFailureMessage(const AsrClient& asr) {
    const auto message = asr.LastStartError();
    return message.empty() ? "Failed to start ASR" : message;
}

} // namespace

VoiceStickCoordinator::VoiceStickCoordinator(AppConfig config,
                                             std::unique_ptr<BleCentral> ble,
                                             std::unique_ptr<AsrClient> asr,
                                             VoiceStickUi* ui,
                                             InputInjector* input_injector,
                                             std::function<std::unique_ptr<AsrClient>(const AppConfig&)> asr_factory)
    : config_(std::move(config)),
      ble_(std::move(ble)),
      asr_(std::move(asr)),
      asr_factory_(std::move(asr_factory)),
      translator_(config_),
      ui_(ui),
      input_injector_(input_injector),
      debug_audio_recorder_(config_.debug_audio_cache, config_.debug_audio_directory),
      paired_device_ids_(config_.paired_device_ids) {
    for (const auto& entry : config_.paired_devices) {
        if (entry.device_id.empty()) continue;
        auto& info = firmware_info_by_device_id_[entry.device_id];
        info.hardware = entry.hardware;
        info.current_version = entry.firmware_version;
    }
}

VoiceStickCoordinator::~VoiceStickCoordinator() {
    alive_->store(false);
    Shutdown();
}

void VoiceStickCoordinator::Start() {
    ble_->on_connection_change = [this](std::vector<ConnectedDevice> devices) {
        if (is_shutdown_) return;
        const auto is_disconnected = [&devices](const auto& entry) {
            return std::none_of(devices.begin(), devices.end(), [&entry](const ConnectedDevice& device) {
                return device.id == entry.first;
            });
        };
        std::vector<std::string> disconnected_ids;
        {
            std::lock_guard lock(firmware_mutex_);
            for (auto& entry : firmware_info_by_device_id_) {
                if (is_disconnected(entry)) {
                    if (entry.second.reported_on_connection) {
                        disconnected_ids.push_back(entry.first);
                    }
                    entry.second.reported_on_connection = false;
                }
            }
            for (auto it = active_firmware_requirement_device_ids_.begin();
                 it != active_firmware_requirement_device_ids_.end();) {
                const bool still_connected = std::any_of(
                    devices.begin(), devices.end(),
                    [&](const ConnectedDevice& d) { return d.id == *it; });
                if (!still_connected) {
                    disconnected_ids.push_back(*it);
                    it = active_firmware_requirement_device_ids_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        std::sort(disconnected_ids.begin(), disconnected_ids.end());
        disconnected_ids.erase(std::unique(disconnected_ids.begin(), disconnected_ids.end()),
                               disconnected_ids.end());
        for (const auto& id : disconnected_ids) {
            secondary_clicks_.RemoveDevice(id);
            ui_->SetDeviceBatteryStatus(id, std::nullopt);
            ui_->HideFirmwareRequirement(id);
            if (shake_device_id_ == id) StopShakeCancellation();
            if (gesture_device_ == id) EndGesture();
            armed_hold_.erase(id);
        }
        std::erase_if(secondary_down_ms_, is_disconnected);
        std::erase_if(active_capture_utterance_, is_disconnected);
        std::erase_if(device_imu_caps_, is_disconnected);
        std::erase_if(device_reported_uuids_, is_disconnected);
        connected_device_names_.clear();
        for (const auto& device : devices) {
            connected_device_names_[device.id] = device.name;
        }
        ui_->SetConnectedDevices(devices);
        CancelActiveCycleIfDeviceDisconnected();
        RefreshConfirmationShortcuts();
        RefreshFirmwareAvailability();
        if (motion_bridge_) motion_bridge_->NotifyDevicesChanged();
        if (session_state_ == SessionState::kPausedConfirmation) {
            ui_->SetStatus("Awaiting confirmation");
        } else {
            ui_->SetStatus(paired_device_ids_.empty() ? "Pair a VoiceStick" : "Ready");
        }
    };
    ble_->on_connection_error = [this](std::string device_id, std::string message) {
        if (is_shutdown_) return;
        ui_->SetPairingError(device_id, message);
    };
    ble_->on_scan_error = [this](std::string message) {
        if (is_shutdown_) return;
        LogCoordinatorLine("BLE scan error: " + message);
        ui_->SetStatus("Turn on Bluetooth");
    };
    ble_->on_device_info = [this](std::string device_id, DeviceInfoResult info) {
        if (is_shutdown_) return;
        HandleDeviceInfo(info, device_id);
    };
    ble_->on_device_ready = [this](std::string device_id, DeviceInfoResult info) {
        if (is_shutdown_) return;
        HandleDeviceReady(info, device_id);
    };
    ble_->on_legacy_device_info = [this](std::string device_id, LegacyDeviceInfo info) {
        if (is_shutdown_) return;
        HandleLegacyDeviceInfo(info, device_id);
    };
    ble_->on_battery_changed = [this](std::string device_id, DeviceBatteryStatus status) {
        if (is_shutdown_) return;
        ui_->SetDeviceBatteryStatus(device_id, status);
    };
    ble_->on_button_event = [this](std::string device_id, std::string button, bool is_down, std::uint32_t timestamp_ms) {
        if (is_shutdown_) return;
        HandleButtonEvent(device_id, button, is_down, timestamp_ms);
    };
    ble_->on_input_gap = [this](std::string device_id) {
        if (is_shutdown_) return;
        secondary_down_ms_.erase(device_id);
        secondary_clicks_.RemoveDevice(device_id);
        if (gesture_device_ == device_id) EndGesture();
    };
    ble_->on_audio_frame = [this](std::string device_id, AudioStreamFrame frame) {
        if (is_shutdown_) return;
        HandleAudioFrame(frame, device_id);
    };
    ble_->on_imu_frame = [this](std::string device_id, ImuStreamFrame frame) {
        if (is_shutdown_) return;
        HandleImuFrame(device_id, frame);
    };
    ble_->on_imu_closed = [this](const std::string& device_id) {
        if (is_shutdown_) return;
        if (gesture_device_ == device_id) EndGesture(false);
        if (shake_device_id_ == device_id) StopShakeCancellation();
        if (armed_hold_.erase(device_id) && ble_->IsConnected(device_id)) {
            SyncGesture(device_id);
        }
    };
    ble_->on_stream_closed = [this](std::string device_id, std::uint16_t stream_id, std::string reason) {
        if (is_shutdown_) return;
        HandleStreamClosed(device_id, stream_id, reason);
    };
    ConfigureAsrCallbacks();
    ble_->Start();
    CheckFirmwareUpdatesIfNeeded(false, false);
    std::thread([this, alive = alive_] {
        while (alive->load()) {
            std::this_thread::sleep_for(std::chrono::hours(1));
            if (!alive->load()) return;
            CheckFirmwareUpdatesIfNeeded(false, false);
        }
    }).detach();
}

void VoiceStickCoordinator::Shutdown() {
    if (is_shutdown_) return;
    is_shutdown_ = true;
    ble_->on_connection_change = nullptr;
    ble_->on_connection_error = nullptr;
    ble_->on_scan_error = nullptr;
    ble_->on_device_info = nullptr;
    ble_->on_device_ready = nullptr;
    ble_->on_legacy_device_info = nullptr;
    ble_->on_battery_changed = nullptr;
    ble_->on_button_event = nullptr;
    ble_->on_input_gap = nullptr;
    ble_->on_audio_frame = nullptr;
    ble_->on_imu_frame = nullptr;
    ble_->on_imu_closed = nullptr;
    ble_->on_stream_closed = nullptr;
    secondary_clicks_.CancelAll();
    StopShakeCancellation();
    EndGesture();
    armed_hold_.clear();
    asr_->Cancel();
    for (auto& [_, cycle] : subtitle_cycles_) {
        if (cycle->asr) cycle->asr->Cancel();
        cycle->debug_audio_recorder.Discard();
    }
    subtitle_cycles_.clear();
    active_subtitle_sessions_.clear();
    active_capture_utterance_.clear();
    ui_->HideSubtitles();
    CancelAudioEndTimeout();
    active_session_id_.reset();
    active_device_id_.reset();
    capture_clock_ = {};
    pending_paste_state_ = {};
    debug_audio_recorder_.Discard();
    ble_->Shutdown();
}

void VoiceStickCoordinator::UpdateConfig(AppConfig config) {
    EndGesture();
    const bool was_recognizing = asr_started_ || active_session_id_.has_value() ||
                                 !pending_paste_state_.IsIdle() || !subtitle_cycles_.empty();
    if (was_recognizing) {
        asr_->Cancel();
        for (auto& [_, cycle] : subtitle_cycles_) {
            if (cycle->asr) cycle->asr->Cancel();
            cycle->debug_audio_recorder.Discard();
        }
        subtitle_cycles_.clear();
        active_subtitle_sessions_.clear();
        active_capture_utterance_.clear();
        ui_->HideSubtitles();
        active_session_id_.reset();
        pending_paste_state_ = {};
        debug_audio_recorder_.Discard();
        FinishRecognitionCycle();
        EnterReady("config_update_cancel");
    }

    const auto previous_screen_off_ids = config_.device_screen_off_ids;
    const bool interaction_changed = config_.interaction_mode != config.interaction_mode;
    const bool gesture_changed = config_.voice_gesture_menu != config.voice_gesture_menu;
    config_ = std::move(config);
    translator_ = LLMTranslationClient(config_);

    std::set<std::string> changed_screen_off_ids;
    std::set<std::string> turned_back_on_ids;
    for (const auto& id : previous_screen_off_ids) {
        if (!config_.device_screen_off_ids.contains(id)) {
            changed_screen_off_ids.insert(id);
            turned_back_on_ids.insert(id);
        }
    }
    for (const auto& id : config_.device_screen_off_ids) {
        if (!previous_screen_off_ids.contains(id)) {
            changed_screen_off_ids.insert(id);
        }
    }
    if (!changed_screen_off_ids.empty()) {
        for (const auto& device_id : ble_->ConnectedReadyDeviceIds()) {
            const auto normalized = BleProtocol::NormalizeDeviceId(device_id);
            if (!changed_screen_off_ids.contains(normalized)) continue;
            ble_->SetDisplayPower(!config_.device_screen_off_ids.contains(normalized), device_id);
        }
    }
    if (interaction_changed || was_recognizing) {
        for (const auto& device_id : ble_->ConnectedReadyDeviceIds()) {
            RestoreVoiceMode(device_id);
        }
    } else if (gesture_changed) {
        for (const auto& device_id : ble_->ConnectedReadyDeviceIds()) {
            SyncGesture(device_id);
        }
    }
    if (!turned_back_on_ids.empty()) {
        for (const auto& device_id : ble_->ConnectedReadyDeviceIds()) {
            const auto normalized = BleProtocol::NormalizeDeviceId(device_id);
            if (!turned_back_on_ids.contains(normalized)) continue;
            RestoreDisplayScene(device_id);
        }
    }
    debug_audio_recorder_ = DebugAudioRecorder(config_.debug_audio_cache, config_.debug_audio_directory);
    if (asr_factory_) {
        asr_ = asr_factory_(config_);
        ConfigureAsrCallbacks();
    }
    if (paired_device_ids_ != config_.paired_device_ids) {
        paired_device_ids_ = config_.paired_device_ids;
        ui_->SetPairedDeviceIds(paired_device_ids_);
        ble_->UpdatePairedDeviceIds(paired_device_ids_);
        CheckFirmwareUpdatesIfNeeded(false, false);
    }
}

void VoiceStickCoordinator::ReconnectPairedDevices() {
    ble_->UpdatePairedDeviceIds(paired_device_ids_);
}

void VoiceStickCoordinator::ConnectPairedDevice(const std::string& device_id,
                                                std::uint64_t bluetooth_address,
                                                BluetoothAddressKind address_kind,
                                                const std::string& name) {
    ble_->ConnectPairedDevice(device_id, bluetooth_address, address_kind, name);
}

void VoiceStickCoordinator::CancelPendingConnect(const std::string& device_id) {
    ble_->CancelPendingConnect(device_id);
}

void VoiceStickCoordinator::ConfirmPairedDeviceIds(const std::vector<std::string>& device_ids) {
    paired_device_ids_ = device_ids;
    config_.paired_device_ids = device_ids;
    ui_->SetPairedDeviceIds(paired_device_ids_);
    ui_->SetStatus(paired_device_ids_.empty() ? "Pair a VoiceStick" : "Ready");
    for (const auto& entry : config_.paired_devices) {
        if (std::find(paired_device_ids_.begin(), paired_device_ids_.end(), entry.device_id) == paired_device_ids_.end()) {
            continue;
        }
        auto& info = firmware_info_by_device_id_[entry.device_id];
        if (info.hardware.empty()) info.hardware = entry.hardware;
        if (info.current_version.empty()) info.current_version = entry.firmware_version;
    }
    CheckFirmwareUpdatesIfNeeded(false, false);
}

void VoiceStickCoordinator::RemovePairedDevice(const std::string& device_id) {
    auto it = std::find(paired_device_ids_.begin(), paired_device_ids_.end(), device_id);
    if (it == paired_device_ids_.end()) return;
    paired_device_ids_.erase(it);
    config_.paired_device_ids = paired_device_ids_;
    config_.device_screen_off_ids.erase(BleProtocol::NormalizeDeviceId(device_id));
    secondary_clicks_.RemoveDevice(device_id);
    device_imu_caps_.erase(device_id);
    if (shake_device_id_ == device_id) StopShakeCancellation();
    {
        std::lock_guard lock(firmware_mutex_);
        firmware_info_by_device_id_.erase(device_id);
        active_firmware_requirement_device_ids_.erase(device_id);
    }
    ui_->SetDeviceBatteryStatus(device_id, std::nullopt);
    ui_->HideFirmwareRequirement(device_id);
    if (active_device_id_.has_value() && *active_device_id_ == device_id) {
        // The active recording cycle was tied to the device we just forgot;
        // reset transient session state so a stale frame can't run the rest
        // of the pipeline against a torn-down session.
        asr_->Cancel();
        debug_audio_recorder_.Discard();
        active_session_id_.reset();
        pending_paste_state_ = {};
        FinishRecognitionCycle();
        EnterReady("forget_active_device");
    }
    LogCoordinatorLine("forget paired device VS-" + device_id);
    ui_->SetPairedDeviceIds(paired_device_ids_);
    ble_->UpdatePairedDeviceIds(paired_device_ids_);
    RefreshFirmwareAvailability();
    ui_->SetStatus(paired_device_ids_.empty() ? "Pair a VoiceStick" : "Ready");
}

bool VoiceStickCoordinator::RestoreLastInputConfirmation() {
    return RestoreLastInputConfirmation(last_recoverable_device_id_);
}

void VoiceStickCoordinator::BeginEditingConfirmation(std::uint64_t confirmation_id) {
    if (pending_paste_state_.kind != PendingPasteKind::kPaused ||
        (confirmation_id != 0 && pending_paste_state_.confirmation_id != confirmation_id) ||
        pending_paste_state_.editing_started) {
        return;
    }
    pending_paste_state_.editing_started = true;
    StopShakeCancellation();
    RefreshConfirmationShortcuts();
}

void VoiceStickCoordinator::ConfirmPendingPaste(std::uint64_t confirmation_id,
                                                const std::string& edited_text,
                                                bool use_current_field) {
    if (pending_paste_state_.kind != PendingPasteKind::kPaused ||
        pending_paste_state_.confirmation_id != confirmation_id) {
        return;
    }
    if (TrimWhitespace(edited_text).empty()) return;
    pending_paste_state_.text = edited_text;
    ui_->HideOverlay([this, edited_text, use_current_field] {
        CommitPendingPaste(edited_text, use_current_field);
    });
}

void VoiceStickCoordinator::DismissPendingConfirmation(std::uint64_t confirmation_id) {
    if (pending_paste_state_.IsIdle() ||
        (confirmation_id != 0 && pending_paste_state_.confirmation_id != confirmation_id)) {
        return;
    }
    if (pending_paste_state_.kind == PendingPasteKind::kPaused) {
        if (const auto edited = ui_->CurrentConfirmationDraft(active_device_id_);
            edited && !TrimWhitespace(*edited).empty()) {
            RememberInput(*edited);
        }
    }
    StopShakeCancellation();
    pending_paste_state_ = {};
    FinishRecognitionCycle();
    EnterReady("dismiss_confirmation");
}

void VoiceStickCoordinator::HandleAsyncPasteFailure(const std::string& text) {
    if (is_shutdown_ || TrimWhitespace(text).empty()) return;
    if (session_state_ != SessionState::kReady || !pending_paste_state_.IsIdle()) return;
    active_device_id_ = last_recoverable_device_id_;
    RememberInput(text);
    EnterPausedConfirmation(text, "async_paste_failed");
    ui_->ShowConfirmationSendFailure(active_device_id_);
}

void VoiceStickCoordinator::CheckFirmwareUpdatesNow() {
    CheckFirmwareUpdatesIfNeeded(true, true);
}

void VoiceStickCoordinator::CheckFirmwareUpdatesNow(
    const std::string& device_id,
    std::function<void(FirmwareCheckResult)> completion) {
    std::string hardware;
    std::string current_version;
    {
        std::lock_guard lock(firmware_mutex_);
        auto it = firmware_info_by_device_id_.find(device_id);
        if (it != firmware_info_by_device_id_.end()) {
            hardware = it->second.hardware;
            current_version = it->second.current_version;
        }
    }
    if (hardware.empty() || current_version.empty()) {
        if (completion) {
            FirmwareCheckResult result;
            result.error_message = "Connect VS-" + device_id + " first to check its firmware version.";
            completion(result);
        }
        return;
    }
    const auto url = FirmwareManifestClient::ManifestUrlForHardware(hardware);
    if (url.empty()) {
        if (completion) {
            FirmwareCheckResult result;
            result.error_message = "Firmware updates are not configured for this device model.";
            completion(result);
        }
        return;
    }
    CheckFirmwareFeedForHardware(hardware, true, true, [this, device_id, url, completion = std::move(completion)]() mutable {
        if (!completion) return;
        FirmwareCheckResult result;
        std::string remind_version;
        {
            std::lock_guard lock(firmware_mutex_);
            auto dev_it = firmware_info_by_device_id_.find(device_id);
            if (dev_it != firmware_info_by_device_id_.end()) {
                result.current_version = dev_it->second.current_version;
                result.required_app_version = dev_it->second.required_app_version;
            }
            auto feed_it = firmware_feeds_by_url_.find(url);
            if (feed_it != firmware_feeds_by_url_.end() && feed_it->second.manifest) {
                result.ok = true;
                result.latest_version = feed_it->second.manifest->version;
                if (dev_it != firmware_info_by_device_id_.end() && dev_it->second.update_available) {
                    remind_version = result.latest_version;
                }
            } else if (feed_it != firmware_feeds_by_url_.end() && !feed_it->second.error_message.empty()) {
                result.error_message = feed_it->second.error_message;
            } else {
                result.error_message = "Failed to check for firmware updates.";
            }
        }
        if (!remind_version.empty()) {
            config_.RecordFirmwareUpdateReminder(device_id, remind_version);
            try { config_.Save(); } catch (...) {}
        }
        completion(result);
    });
}

void VoiceStickCoordinator::CheckFirmwareAfterPairing(const std::string& device_id) {
    (void)device_id;
    CheckFirmwareUpdatesIfNeeded(true, false);
    RefreshFirmwareAvailability();
}

bool VoiceStickCoordinator::IsDeviceConnected(const std::string& device_id) const {
    return ble_ && ble_->IsConnected(device_id);
}

bool VoiceStickCoordinator::SupportsFirmwareUpdate(const std::string& device_id) const {
    return ble_ && ble_->SupportsFirmwareUpdate(device_id);
}

void VoiceStickCoordinator::SetFirmwareUpdateWindowOpen(bool open) {
    firmware_update_window_open_ = open;
    if (!open) {
        ShowFirmwareUpdatePromptIfReady();
    }
}

void VoiceStickCoordinator::SetUiTimerScheduler(SecondaryButtonClicks::Scheduler scheduler) {
    secondary_clicks_.SetScheduler(std::move(scheduler));
}

void VoiceStickCoordinator::SetMotionBridge(MotionBridge* bridge) {
    motion_bridge_ = bridge;
    if (motion_bridge_) {
        motion_bridge_->on_device_released = [this](const std::string& device_id) {
            if (!is_shutdown_) RestoreVoiceMode(device_id);
        };
    }
}

std::vector<MotionDevice> VoiceStickCoordinator::ConnectedMotionDevices() const {
    std::vector<MotionDevice> devices;
    if (!ble_) return devices;
    for (const auto& id : ble_->ConnectedReadyDeviceIds()) {
        auto cap_it = device_imu_caps_.find(id);
        if (cap_it == device_imu_caps_.end() || !cap_it->second.has_gyro || cap_it->second.gyro_lsb_per_dps <= 0.0) {
            continue;
        }
        MotionDevice dev;
        dev.device_id = id;
        auto uuid_it = device_reported_uuids_.find(id);
        dev.uuid = MotionUuidForDevice(id, uuid_it != device_reported_uuids_.end() ? uuid_it->second : "");
        auto name_it = connected_device_names_.find(id);
        dev.name = (name_it != connected_device_names_.end() && !name_it->second.empty())
                       ? name_it->second
                       : ("VS-" + id);
        dev.has_gyro = cap_it->second.has_gyro;
        dev.gyro_lsb_per_dps = cap_it->second.gyro_lsb_per_dps;
        devices.push_back(std::move(dev));
    }
    std::sort(devices.begin(), devices.end(), [](const MotionDevice& a, const MotionDevice& b) {
        return a.device_id < b.device_id;
    });
    return devices;
}

bool VoiceStickCoordinator::IsVoiceBusy() const {
    return session_state_ != SessionState::kReady ||
           gesture_.Visible() ||
           active_session_id_.has_value() ||
           !pending_paste_state_.IsIdle() ||
           !subtitle_cycles_.empty() ||
           firmware_update_window_open_;
}

void VoiceStickCoordinator::UpdateFirmwareFromLatest(
    const std::string& device_id,
    std::function<void(FirmwareUpdateProgress)> progress,
    std::function<void(bool, std::string)> completion) {
    std::optional<FirmwareManifest> manifest;
    std::string manifest_url;
    {
        std::lock_guard lock(firmware_mutex_);
        const auto info = firmware_info_by_device_id_.find(device_id);
        if (info != firmware_info_by_device_id_.end() && info->second.reported_on_connection) {
            const auto& device = info->second;
            manifest_url = FirmwareManifestClient::ManifestUrlForHardware(device.hardware);
            const auto feed = firmware_feeds_by_url_.find(manifest_url);
            if (feed != firmware_feeds_by_url_.end() && feed->second.manifest &&
                IsFirmwareManifestCompatible(device, *feed->second.manifest) &&
                FirmwareVersion::IsOlderThan(device.current_version, feed->second.manifest->version) &&
                (!device.requires_input_firmware || !FirmwareVersion::IsOlderThan(
                    feed->second.manifest->version, AppConfig::minimum_compatible_firmware_version))) {
                manifest = feed->second.manifest;
            }
        }
    }
    if (!manifest) {
        completion(false, "No compatible firmware update is available for the connected device.");
        return;
    }
    if (!manifest->SupportsLinuxAppVersion(VOICESTICK_VERSION_STR)) {
        completion(false, "Update VoiceStick to " + manifest->minimum_linux_app_version +
                          " or later before updating firmware.");
        return;
    }

    FirmwareManifestClient client(std::move(manifest_url));
    std::thread([this, alive = alive_, client = std::move(client), device_id, manifest = std::move(*manifest),
                 progress = std::move(progress), completion = std::move(completion)]() mutable {
        std::string error;
        auto image = client.DownloadOtaSync(manifest, error);
        if (!alive->load()) return;
        if (!image.has_value()) {
            completion(false, error.empty() ? "Failed to download firmware." : error);
            return;
        }
        {
            std::lock_guard lock(firmware_mutex_);
            const auto info = firmware_info_by_device_id_.find(device_id);
            if (info == firmware_info_by_device_id_.end() || !info->second.reported_on_connection ||
                !IsFirmwareManifestCompatible(info->second, manifest)) {
                completion(false, "Connected device no longer matches the downloaded firmware.");
                return;
            }
        }
        ble_->UpdateFirmware(std::move(*image), device_id, std::move(progress), std::move(completion));
    }).detach();
}

void VoiceStickCoordinator::CancelFirmwareUpdate() {
    ble_->CancelFirmwareUpdate();
}

void VoiceStickCoordinator::ConfigureAsrCallbacks() {
    auto lock_gesture_for_text = [this](std::string_view text) {
        if (session_state_ != SessionState::kRecording || !gesture_device_ ||
            gesture_device_ != active_device_id_ ||
            text.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos) {
            return;
        }
        LogCoordinatorLine("gesture lock reason=asr_text");
        EndGesture(false);
    };
    asr_->on_partial = [this, lock_gesture_for_text](std::string text) {
        if (gesture_.Visible()) return;
        if (pasted_final_text_ ||
            (session_state_ != SessionState::kRecording && session_state_ != SessionState::kFinalizing)) {
            return;
        }
        lock_gesture_for_text(text);
        ui_->ShowPartial(text, active_device_id_);
        if (ShouldSendPartialToDevice()) {
            SendUiStateForActiveDevice("thinking", text);
        }
    };
    asr_->on_segment = [this, lock_gesture_for_text](AsrSegment segment) {
        if (!asr_started_ || pasted_final_text_) return;
        lock_gesture_for_text(segment.text);
        HandleDefiniteSegment(segment);
    };
    asr_->on_final = [this, lock_gesture_for_text](AsrFinalResult result) {
        if (gesture_.Visible() || !asr_started_ || pasted_final_text_) return;
        lock_gesture_for_text(result.text);
        FinishWithFinalText(result);
    };
    asr_->on_error = [this](std::string message, std::string partial_text) {
        if (pasted_final_text_ || session_state_ == SessionState::kReady ||
            session_state_ == SessionState::kPausedConfirmation ||
            session_state_ == SessionState::kPendingConfirmation) {
            return;
        }
        FinishWithAsrError(message, partial_text);
    };
    asr_->on_upgrade_url = [this](std::string url, std::string message) {
        if (!is_showing_asr_error_) return;
        const auto device_id = active_device_id_;
        RecoverFromAsrError(false);
        ui_->ShowCloudUpgrade(message, url, device_id);
    };
}

void VoiceStickCoordinator::ConfigureSubtitleAsrCallbacks(SubtitleCycle* cycle) {
    if (!cycle || !cycle->asr) return;
    const auto device_id = cycle->device_id;
    const auto session_id = cycle->session_id;
    cycle->asr->on_partial = [this, device_id, session_id](std::string text) {
        auto* cycle = FindSubtitleCycle(device_id, session_id);
        if (!cycle || !CanUpdateOverlayForSubtitleCycle(device_id, session_id)) return;
        ui_->ShowPartial(text, device_id);
    };
    cycle->asr->on_segment = [this, device_id, session_id](AsrSegment segment) {
        if (!IsActiveSubtitleCycle(device_id, session_id)) return;
        HandleSubtitleDefiniteSegment(segment, device_id);
    };
    cycle->asr->on_final = [this, device_id, session_id](AsrFinalResult result) {
        FinishSubtitleCycleWithFinalText(device_id, session_id, result);
    };
    cycle->asr->on_error = [this, device_id, session_id](std::string message, std::string) {
        FinishSubtitleCycleWithError(device_id, session_id, message);
    };
    cycle->asr->on_upgrade_url = [this, device_id](std::string url, std::string message) {
        SendDisplayState("ready", "", device_id);
        ui_->ShowCloudUpgrade(message, url, device_id);
    };
}

void VoiceStickCoordinator::HandleDeviceInfo(const DeviceInfoResult& info, const std::string& device_id) {
    if (info.imu) {
        device_imu_caps_[device_id] = *info.imu;
    } else {
        device_imu_caps_.erase(device_id);
    }
    if (!info.device_uuid.empty()) {
        device_reported_uuids_[device_id] = info.device_uuid;
    } else {
        device_reported_uuids_.erase(device_id);
    }
    ui_->SetDeviceInfo(DeviceInfo{device_id, info.hardware, info.firmware_version});
    UpdateDeviceFirmwareInfo(info.hardware, info.firmware_version, info.buttons,
                             info.SupportsDisplayPowerControl(),
                             !info.SupportsProtocolV2(), device_id);
    RefreshConfirmationShortcuts();
    if (motion_bridge_) motion_bridge_->NotifyDevicesChanged();
}

void VoiceStickCoordinator::HandleLegacyDeviceInfo(const LegacyDeviceInfo& info, const std::string& device_id) {
    device_imu_caps_.erase(device_id);
    device_reported_uuids_.erase(device_id);
    ui_->SetDeviceInfo(DeviceInfo{device_id, info.hardware, info.firmware_version});
    UpdateDeviceFirmwareInfo(info.hardware, info.firmware_version, {}, false, true, device_id);
    RefreshConfirmationShortcuts();
    if (motion_bridge_) motion_bridge_->NotifyDevicesChanged();
}

void VoiceStickCoordinator::HandleDeviceReady(const DeviceInfoResult&, const std::string& device_id) {
    ApplyDisplayPower(device_id);
    RestoreVoiceMode(device_id);
    RefreshConfirmationShortcuts();
    if (session_state_ == SessionState::kPausedConfirmation && active_device_id_ == device_id) {
        StartShakeCancellationIfSupported(device_id);
    }
    SyncGesture(device_id);
    if (motion_bridge_) motion_bridge_->NotifyDevicesChanged();
}

void VoiceStickCoordinator::ApplyDisplayPower(const std::optional<std::string>& device_id) {
    std::vector<std::string> targets;
    if (device_id.has_value()) {
        targets.push_back(*device_id);
    } else {
        targets = ble_->ConnectedReadyDeviceIds();
    }
    for (const auto& id : targets) {
        const bool screen_off = config_.IsDeviceScreenOff(id);
        ble_->SetDisplayPower(!screen_off, id);
    }
}

void VoiceStickCoordinator::RestoreDisplayScene(const std::string& device_id) {
    if (motion_bridge_ && motion_bridge_->OwnsDevice(device_id)) {
        return;
    }
    if ((session_state_ == SessionState::kPendingConfirmation ||
         session_state_ == SessionState::kPausedConfirmation) &&
        active_device_id_ == device_id) {
        RefreshDeviceUiState(device_id);
    } else {
        SendDisplayState("ready", "", device_id);
    }
}

void VoiceStickCoordinator::RestoreVoiceMode(const std::string& device_id) {
    if (motion_bridge_ && motion_bridge_->OwnsDevice(device_id)) {
        return;
    }
    ApplyDisplayPower(device_id);
    if ((session_state_ == SessionState::kPendingConfirmation ||
         session_state_ == SessionState::kPausedConfirmation) &&
        active_device_id_ == device_id) {
        ble_->StopAudioIn(device_id);
        RefreshDeviceUiState(device_id);
        return;
    }
    ble_->StartAudioIn(device_id, config_.interaction_mode);
    SyncGesture(device_id);
    SendDisplayState("ready", "", device_id);
}

bool VoiceStickCoordinator::CanUseDeviceInput(const std::string& device_id) {
    std::lock_guard lock(firmware_mutex_);
    const auto info = firmware_info_by_device_id_.find(device_id);
    return info != firmware_info_by_device_id_.end() && info->second.reported_on_connection &&
           !info->second.requires_input_firmware;
}

bool VoiceStickCoordinator::CanDoubleClickSecondary(const std::string& device_id) const {
    return session_state_ == SessionState::kReady &&
           !active_session_id_.has_value() &&
           pending_paste_state_.IsIdle() &&
           !HasActiveSubtitleSession(device_id);
}

void VoiceStickCoordinator::HandleButtonEvent(const std::string& device_id,
                                              const std::string& button,
                                              bool is_down,
                                              std::uint32_t timestamp_ms) {
    if (!CanUseDeviceInput(device_id)) return;
    std::optional<std::uint32_t> secondary_held_ms;
    if (button == "secondary") {
        if (is_down) {
            secondary_down_ms_[device_id] = timestamp_ms;
        } else if (const auto press = secondary_down_ms_.extract(device_id); !press.empty()) {
            secondary_held_ms = static_cast<std::uint32_t>(timestamp_ms - press.mapped());
        }
    }

    const bool web_owns_button = motion_bridge_ &&
                                 motion_bridge_->HandleButton(device_id, button, is_down, timestamp_ms);
    if (motion_bridge_ && button == "secondary" && secondary_held_ms.has_value() && *secondary_held_ms < 3000) {
        motion_bridge_->Identify(device_id);
    }
    if (web_owns_button) {
        if (gesture_device_ == device_id) EndGesture(false);
        return;
    }

    if (gesture_device_ == device_id && gesture_.Visible()) {
        if (button == "primary" && !is_down) {
            EndGesture(true);
        } else if (button == "secondary" && is_down) {
            EndGesture(false);
        }
        return;
    }

    if (button == "primary") {
        if (is_down) {
            secondary_clicks_.CancelAll();
            if (HandleFrontButtonDuringPendingPaste(device_id)) return;
            if (session_state_ == SessionState::kReady) {
                ArmGesture(device_id);
            }
            if (session_state_ != SessionState::kReady && !active_capture_utterance_.contains(device_id)) {
                RefreshDeviceUiState(device_id);
            }
        } else if (gesture_device_ == device_id) {
            EndGesture(false);
        }
        const bool stops_capture = config_.interaction_mode == InteractionMode::kHoldToTalk
                                       ? !is_down : is_down;
        if (const auto capture = active_capture_utterance_.find(device_id);
            stops_capture && capture != active_capture_utterance_.end()) {
            HandleCaptureStop(capture->second, device_id, is_down ? "button_toggle" : "button_up", timestamp_ms);
        }
    } else if (button == "secondary") {
        if (is_down) {
            secondary_clicks_.Press(device_id, timestamp_ms, CanDoubleClickSecondary(device_id));
        } else if (secondary_held_ms.has_value()) {
            secondary_clicks_.Release(
                device_id,
                timestamp_ms,
                *secondary_held_ms,
                [this, device_id] { return CanDoubleClickSecondary(device_id); },
                [this, device_id] { HandleSecondaryButtonClick(device_id); },
                [this, device_id] {
                    if (on_toggle_translation_mode) on_toggle_translation_mode(device_id);
                });
        }
    }
}

void VoiceStickCoordinator::HandleSecondaryButtonClick(const std::string& device_id) {
    if (HasActiveSubtitleSession(device_id)) {
        CancelSubtitleCycle(device_id, "secondary_cancel");
        return;
    }
    if (std::any_of(subtitle_cycles_.begin(), subtitle_cycles_.end(),
                    [&](const auto& entry) { return entry.first.first == device_id; })) {
        CancelSubtitleCyclesForDevice(device_id, "secondary_cancel");
        return;
    }
    CancelPendingPaste(device_id);
}

void VoiceStickCoordinator::HandlePrimaryButtonDown(std::optional<std::uint32_t> session_id,
                                                       const std::string& device_id, std::uint32_t start_ms) {
    secondary_clicks_.CancelAll();
    if (config_.default_output_profile.target == OutputTarget::kSubtitle) {
        HandleSubtitlePrimaryButtonDown(session_id, device_id, start_ms);
        return;
    }
    if (is_showing_asr_error_) RecoverFromAsrError();
    if (session_state_ == SessionState::kRecording && active_device_id_ == device_id) {
        // The device can only send a new START after ending its previous capture.
        CancelRecognitionInProgress();
    }
    if (session_state_ != SessionState::kReady || active_device_id_.has_value()) {
        RefreshDeviceUiState(device_id);
        return;
    }
    if (!session_id.has_value() || *session_id == 0) {
        SendDisplayState("ready", "", device_id);
        return;
    }

    {
        std::lock_guard lock(audio_mutex_);
        active_session_id_ = session_id;
        active_device_id_ = device_id;
        capture_clock_ = {start_ms, 0};
        received_audio_frames_ = 0;
        last_audio_seq_.reset();
        buffered_ogg_chunks_.clear();
        asr_started_ = false;
        sent_final_audio_chunk_ = false;
        pasted_final_text_ = false;
        pending_paste_state_ = {};
        is_showing_asr_error_ = false;
        ogg_muxer_.Reset();
        meter_.reset(opus_decoder_create(16000, 1, nullptr), opus_decoder_destroy);
        debug_audio_recorder_.Start(device_id, session_id);
        SetSessionState(SessionState::kRecording, "primary_down");
    }
    ArmGesture(device_id);
    ui_->ShowListening(active_device_id_);
    SendUiStateForActiveDevice("recording");
}

void VoiceStickCoordinator::HandleCaptureStop(std::uint32_t session_id, const std::string& device_id,
                                               std::string_view reason,
                                               std::optional<std::uint32_t> timestamp_ms) {
    if (auto* cycle = FindSubtitleCycle(device_id, session_id)) {
        if (cycle->waiting_for_audio_end || cycle->sent_final_audio_chunk) return;
        if (timestamp_ms) cycle->capture_clock.Observe(*timestamp_ms);
        if (cycle->capture_clock.SecondsWithoutEnd() < kMinimumRecordingDurationSeconds) {
            CancelSubtitleCycle(device_id, "short_recording");
        } else {
            BeginWaitingForSubtitleAudioEnd(cycle, reason);
            FinishSubtitleAudioInput(cycle);
        }
        return;
    }
    std::lock_guard lock(audio_mutex_);
    if (session_state_ != SessionState::kRecording ||
        active_session_id_ != session_id || active_device_id_ != device_id) return;
    if (timestamp_ms) capture_clock_.Observe(*timestamp_ms);
    const double duration = capture_clock_.SecondsWithoutEnd();
    if (duration < kMinimumRecordingDurationSeconds) {
        CancelShortRecording();
    } else {
        BeginWaitingForAudioEnd(reason);
    }
}

void VoiceStickCoordinator::MeterAudio(const AudioStreamFrame& frame, const std::string& device_id) {
    if (!meter_ || !ui_) return;
    opus_int16 pcm[1920];
    const int count = opus_decode(
        meter_.get(),
        frame.payload.data(),
        static_cast<opus_int32>(frame.payload.size()),
        pcm,
        1920,
        0);
    if (count <= 0 || received_audio_frames_ <= 3) return;
    double energy = 0.0;
    for (int i = 0; i < count; ++i) {
        const double sample = static_cast<double>(pcm[i]);
        energy += sample * sample;
    }
    const double rms = std::sqrt(energy / static_cast<double>(count));
    ui_->SetAudioLevel(std::clamp((rms - 620.0) / 2600.0, 0.0, 1.0), device_id);
}

bool VoiceStickCoordinator::CanArmGesture(const std::string& device_id) const {
    const auto it = device_imu_caps_.find(device_id);
    return config_.voice_gesture_menu &&
           on_gesture_menu &&
           config_.interaction_mode == InteractionMode::kHoldToTalk &&
           config_.default_output_profile.target != OutputTarget::kSubtitle &&
           it != device_imu_caps_.end() &&
           it->second.has_gyro &&
           it->second.accel_lsb_per_g != 0 &&
           it->second.gyro_lsb_per_dps > 0.0 &&
           it->second.UsesStandardCoordinateFrame() &&
           (!motion_bridge_ || !motion_bridge_->OwnsDevice(device_id));
}

void VoiceStickCoordinator::SyncGesture(const std::string& device_id) {
    if (CanArmGesture(device_id) && device_imu_caps_.at(device_id).button_hold) {
        ble_->StartImu(device_id, true, 50, 0, true);
        armed_hold_.insert(device_id);
    } else if (armed_hold_.erase(device_id) &&
               (!motion_bridge_ || !motion_bridge_->OwnsDevice(device_id))) {
        ble_->StopImu(device_id);
    }
}

void VoiceStickCoordinator::ArmGesture(const std::string& device_id) {
    if (gesture_device_ || !CanArmGesture(device_id)) return;
    gesture_device_ = device_id;
    gesture_ = {};
    gesture_renew_ms_ = 0;
    if (!armed_hold_.contains(device_id)) {
        ble_->StartImu(device_id, true, 50, 5000);
    }
}

void VoiceStickCoordinator::EndGesture(bool execute) {
    if (!gesture_device_) return;
    const std::string id = *gesture_device_;
    gesture_device_.reset();
    const GestureAction action = gesture_.Selected();
    const bool visible = gesture_.Visible();
    LogCoordinatorLine("gesture end dev=VS-" + id + (visible ? " opened" : " unopened") +
                       (visible ? (gesture_.SingleSwing() ? " trigger=flick" : " trigger=reversal") : "") +
                       " horizontal_mg=" + std::to_string(static_cast<int>(gesture_.MaxAcceleration() * 1000.0)) +
                       " min_dps=" + std::to_string(static_cast<int>(gesture_.MinRate())) +
                       " max_dps=" + std::to_string(static_cast<int>(gesture_.MaxRate())));
    gesture_ = {};
    if (!armed_hold_.contains(id) &&
        (!motion_bridge_ || !motion_bridge_->OwnsDevice(id))) {
        ble_->StopImu(id);
    }
    if (!visible) return;
    const bool connected = !is_shutdown_ && ble_->IsConnected(id);
    if (on_hide_gesture_menu) {
        on_hide_gesture_menu(connected && execute && action != GestureAction::Cancel);
    }
    if (!connected) return;
    ui_->SetStatus("Ready");
    SendDisplayState("ready", "", id);
    if (!execute) return;
    switch (action) {
    case GestureAction::Cancel:
        break;
    case GestureAction::Restore:
        RestoreLastInputConfirmation(id);
        break;
    case GestureAction::Switch:
        if (on_switch_app) on_switch_app(id);
        break;
    case GestureAction::Pin:
        if (on_toggle_saved_app) on_toggle_saved_app(id);
        break;
    case GestureAction::Translate:
        if (on_toggle_translation_mode) on_toggle_translation_mode(id);
        break;
    default:
        if (on_gesture_action) on_gesture_action(action, id);
        break;
    }
}

void VoiceStickCoordinator::HandleAudioFrame(const AudioStreamFrame& frame, const std::string& device_id) {
    if (!CanUseDeviceInput(device_id)) return;
    if (gesture_.Visible() || (motion_bridge_ && motion_bridge_->OwnsDevice(device_id))) return;
    if (frame.IsEnd() && gesture_device_ == device_id) EndGesture(false);
    const auto t0 = std::chrono::steady_clock::now();

    if (frame.IsStart()) {
        // Only the input stream controls confirmation. An audio START from the
        // same press can arrive while the device is processing stream.stop.
        if (!pending_paste_state_.IsIdle()) return;
        std::uint32_t utterance_id = next_utterance_id_++;
        if (next_utterance_id_ == 0) next_utterance_id_ = 1;
        active_capture_utterance_[device_id] = utterance_id;
        HandlePrimaryButtonDown(utterance_id, device_id, frame.timestamp_ms);
        if (frame.payload.empty() && !frame.IsEnd()) return;
    }

    const auto it = active_capture_utterance_.find(device_id);
    if (it == active_capture_utterance_.end()) return;
    const std::uint32_t utterance_id = it->second;
    if (frame.IsEnd()) {
        active_capture_utterance_.erase(it);
    }

    if (FindSubtitleCycle(device_id, utterance_id)) {
        HandleSubtitleAudioFrame(frame, utterance_id, device_id);
        return;
    }
    std::lock_guard lock(audio_mutex_);
    if (!active_session_id_.has_value() || utterance_id != *active_session_id_ || active_device_id_ != device_id) {
        return;
    }
    capture_clock_.Observe(frame.timestamp_ms);
    if (frame.IsEnd() && frame.payload.empty()) {
        CancelAudioEndTimeout();
        SendFinalOggChunkIfNeeded(capture_clock_.Seconds());
        return;
    }
    if (frame.payload.empty()) return;
    if (last_audio_seq_.has_value() && frame.seq != *last_audio_seq_ + 1) {
        LogCoordinatorLine("audio seq gap dev=VS-" + device_id +
                           " session=" + std::to_string(*active_session_id_) +
                           " expected=" + std::to_string(*last_audio_seq_ + 1) +
                           " got=" + std::to_string(frame.seq));
    }
    last_audio_seq_ = frame.seq;
    ++received_audio_frames_;
    MeterAudio(frame, device_id);
    auto ogg_chunk = ogg_muxer_.Append(frame.payload, frame.IsEnd());
    debug_audio_recorder_.Append(ogg_chunk);
    const double duration = capture_clock_.Seconds();
    SendOrBufferOggChunk(
        ogg_chunk,
        frame.IsEnd(),
        duration >= kMinimumRecordingDurationSeconds &&
            (!waiting_for_audio_end_.load() || frame.IsEnd()));
    if (!active_session_id_.has_value() || *active_session_id_ != utterance_id) {
        return;
    }
    if (frame.IsEnd()) {
        CancelAudioEndTimeout();
        sent_final_audio_chunk_ = true;
        if (!asr_started_ && duration < kMinimumRecordingDurationSeconds) {
            CancelShortRecording();
            return;
        }
        active_session_id_.reset();
        debug_audio_recorder_.Finish();
        if (!asr_started_) return;
        EnterFinalizing("audio_end");
    }
    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (elapsed_us > 1000) {
        LogCoordinatorLine("audio frame slow dev=VS-" + device_id +
                           " seq=" + std::to_string(frame.seq) +
                           " elapsed_us=" + std::to_string(elapsed_us));
    }
}

void VoiceStickCoordinator::HandleImuFrame(const std::string& device_id, const ImuStreamFrame& frame) {
    if (motion_bridge_) {
        motion_bridge_->ReceiveImuFrame(device_id, frame);
    }
    if (gesture_device_ == device_id && !CanArmGesture(device_id)) {
        EndGesture(false);
    }
    if (gesture_device_ == device_id && frame.gx && frame.gy && frame.gz) {
        const auto& cap = device_imu_caps_.at(device_id);
        const double a = static_cast<double>(cap.accel_lsb_per_g);
        const double g = cap.gyro_lsb_per_dps;
        if (!armed_hold_.contains(device_id) && frame.timestamp_ms - gesture_renew_ms_ >= 2000) {
            ble_->RenewImu(device_id);
            gesture_renew_ms_ = frame.timestamp_ms;
        }
        const auto previous = gesture_.Selected();
        const bool was_visible = gesture_.Visible();
        gesture_.Push(frame.timestamp_ms,
                      frame.ax / a, frame.ay / a, frame.az / a,
                      *frame.gx / g, *frame.gy / g, *frame.gz / g);
        if (gesture_.Visible()) {
            if (!was_visible) {
                active_capture_utterance_.erase(device_id);
                if (active_device_id_ == device_id) {
                    {
                        std::lock_guard lock(audio_mutex_);
                        active_session_id_.reset();
                        asr_started_ = false;
                        buffered_ogg_chunks_.clear();
                    }
                    CancelAudioEndTimeout();
                    asr_->Cancel();
                    debug_audio_recorder_.Discard();
                    FinishRecognitionCycle();
                    active_device_id_.reset();
                    SetSessionState(SessionState::kReady, "gesture_menu");
                    ui_->HideOverlay();
                }
                ui_->SetStatus("Gesture Menu");
            }
            if (!was_visible || previous != gesture_.Selected()) {
                ble_->TriggerHaptic(0.5, 18, 170, 1, device_id);
            }
            if (on_gesture_menu) {
                on_gesture_menu(gesture_.Selected(), gesture_.Pointer());
            }
            return;
        }
    }
    if (session_state_ == SessionState::kPausedConfirmation &&
        !pending_paste_state_.editing_started &&
        shake_device_id_.has_value() && *shake_device_id_ == device_id &&
        pending_paste_state_.kind == PendingPasteKind::kPaused) {
        auto it = device_imu_caps_.find(device_id);
        if (it != device_imu_caps_.end() && it->second.accel_lsb_per_g != 0) {
            const std::int64_t ts_us = static_cast<std::int64_t>(frame.timestamp_ms) * 1000;
            if (shake_detector_.Sample(frame.ax, frame.ay, frame.az, it->second.accel_lsb_per_g, ts_us)) {
                LogCoordinatorLine("shake cancel detected on VS-" + device_id);
                DismissPendingConfirmation(pending_paste_state_.confirmation_id);
                return;
            }
        }
    }
}

void VoiceStickCoordinator::StartShakeCancellationIfSupported(const std::string& device_id) {
    if (pending_paste_state_.editing_started) return;
    if (shake_device_id_ == device_id) return;
    auto it = device_imu_caps_.find(device_id);
    if (it == device_imu_caps_.end() || !it->second.has_accel || it->second.accel_lsb_per_g == 0) {
        return;
    }
    if (!ble_->IsConnected(device_id)) return;
    StopShakeCancellation();
    armed_hold_.erase(device_id);
    shake_device_id_ = device_id;
    shake_detector_.Reset();
    const auto generation = shake_generation_.fetch_add(1) + 1;
    ble_->StartImu(device_id, false, kShakeImuRateHz, kShakeImuLeaseMs);
    std::thread([this, alive = alive_, device_id, generation] {
        while (alive->load() && shake_generation_.load() == generation) {
            std::this_thread::sleep_for(kShakeImuRenewInterval);
            if (!alive->load() || shake_generation_.load() != generation) return;
            RunOnUiThread([this, alive, device_id, generation] {
                if (!alive->load() || shake_generation_.load() != generation) return;
                // StartImu renews a matching stream and retries a failed start.
                ble_->StartImu(device_id, false, kShakeImuRateHz, kShakeImuLeaseMs);
            });
        }
    }).detach();
}

void VoiceStickCoordinator::StopShakeCancellation() {
    shake_generation_.fetch_add(1);
    shake_detector_.Reset();
    if (shake_device_id_.has_value()) {
        const auto id = *shake_device_id_;
        shake_device_id_.reset();
        armed_hold_.erase(id);
        ble_->StopImu(id);
    }
}

void VoiceStickCoordinator::HandleStreamClosed(const std::string& device_id,
                                               std::uint16_t stream_id,
                                               const std::string& reason) {
    LogCoordinatorLine("stream closed dev=VS-" + device_id +
                       " stream_id=" + std::to_string(stream_id) +
                       " reason=" + reason);
    if (shake_device_id_ == device_id && reason == "lease_expired") {
        StopShakeCancellation();
    }
    if (const auto it = active_capture_utterance_.find(device_id); it != active_capture_utterance_.end()) {
        const auto utterance_id = it->second;
        active_capture_utterance_.erase(it);
        HandleCaptureStop(utterance_id, device_id, "stream_closed");
    }
}

void VoiceStickCoordinator::HandleSubtitlePrimaryButtonDown(std::optional<std::uint32_t> session_id,
                                                            const std::string& device_id, std::uint32_t start_ms) {
    if (!session_id.has_value() || *session_id == 0) {
        SendDisplayState("ready", "", device_id);
        return;
    }
    if (auto active = active_subtitle_sessions_.find(device_id);
        (active != active_subtitle_sessions_.end() && active->second == *session_id) ||
        subtitle_cycles_.contains({device_id, *session_id})) {
        return;
    }
    if (auto* previous = FindActiveSubtitleCycle(device_id)) {
        if (!previous->waiting_for_audio_end && !previous->sent_final_audio_chunk) {
            CancelSubtitleCycle(device_id, "superseded_capture");
        }
    }
    if (!asr_factory_) {
        ui_->ShowError("Subtitle ASR is not available", device_id, [this, device_id] {
            SendDisplayState("ready", "", device_id);
        });
        return;
    }
    auto cycle = std::make_unique<SubtitleCycle>();
    cycle->device_id = device_id;
    cycle->session_id = *session_id;
    cycle->capture_clock = {start_ms, 0};
    cycle->asr = asr_factory_(config_);
    cycle->debug_audio_recorder = DebugAudioRecorder(config_.debug_audio_cache, config_.debug_audio_directory);
    ConfigureSubtitleAsrCallbacks(cycle.get());
    cycle->debug_audio_recorder.Start(device_id, session_id);
    subtitle_cycles_[{device_id, *session_id}] = std::move(cycle);
    active_subtitle_sessions_[device_id] = *session_id;
    ui_->ShowListening(device_id);
    SendDisplayState("recording", "", device_id);
}

void VoiceStickCoordinator::HandleSubtitleAudioFrame(const AudioStreamFrame& frame,
                                                     std::uint32_t utterance_id,
                                                     const std::string& device_id) {
    auto* cycle = FindSubtitleCycle(device_id, utterance_id);
    if (!cycle || cycle->sent_final_audio_chunk) return;
    cycle->capture_clock.Observe(frame.timestamp_ms);
    if (frame.IsEnd() && frame.payload.empty()) {
        CancelSubtitleAudioEndTimeout(cycle);
        SendSubtitleFinalOggChunkIfNeeded(device_id, utterance_id);
        return;
    }
    if (frame.payload.empty()) return;
    if (cycle->last_audio_seq.has_value() && frame.seq != *cycle->last_audio_seq + 1) {
        LogCoordinatorLine("subtitle audio seq gap dev=VS-" + device_id +
                           " session=" + std::to_string(cycle->session_id) +
                           " expected=" + std::to_string(*cycle->last_audio_seq + 1) +
                           " got=" + std::to_string(frame.seq));
    }
    cycle->last_audio_seq = frame.seq;
    ++cycle->received_audio_frames;
    const double duration = cycle->capture_clock.Seconds();
    auto ogg_chunk = cycle->ogg_muxer.Append(frame.payload, frame.IsEnd());
    cycle->debug_audio_recorder.Append(ogg_chunk);
    SendOrBufferSubtitleOggChunk(cycle, ogg_chunk, frame.IsEnd(),
                                 duration >= kMinimumRecordingDurationSeconds &&
                                     (!cycle->waiting_for_audio_end || frame.IsEnd()));
    if (frame.IsEnd()) {
        cycle = FindSubtitleCycle(device_id, utterance_id);
        if (!cycle) return;
        CancelSubtitleAudioEndTimeout(cycle);
        cycle->sent_final_audio_chunk = true;
        if (!cycle->asr_started && duration < kMinimumRecordingDurationSeconds) {
            CancelSubtitleCycle(device_id, "short_recording");
            return;
        }
        cycle->debug_audio_recorder.Finish();
        FinishSubtitleAudioInput(cycle);
    }
}

void VoiceStickCoordinator::BeginWaitingForSubtitleAudioEnd(SubtitleCycle* cycle, std::string_view reason) {
    if (!cycle || cycle->waiting_for_audio_end) return;
    cycle->waiting_for_audio_end = true;
    LogCoordinatorLine("waiting for subtitle audio END VS-" + cycle->device_id +
                       (reason.empty() ? std::string() : " reason=" + std::string(reason)));
    if (config_.interaction_mode != InteractionMode::kHoldToTalk) {
        ui_->SetStatus("Processing");
        SendDisplayState("thinking", "", cycle->device_id);
    }
    ScheduleSubtitleAudioEndTimeout(cycle->device_id, cycle->session_id);
}

void VoiceStickCoordinator::ScheduleSubtitleAudioEndTimeout(const std::string& device_id,
                                                            std::uint32_t session_id) {
    auto* cycle = FindSubtitleCycle(device_id, session_id);
    if (!cycle) return;
    const auto generation = ++cycle->audio_end_wait_generation;
    std::thread([this, alive = alive_, device_id, session_id, generation] {
        std::this_thread::sleep_for(kAudioEndTimeout);
        if (!alive->load()) return;
        RunOnUiThread([this, alive, device_id, session_id, generation] {
            if (!alive->load()) return;
            auto* cycle = FindSubtitleCycle(device_id, session_id);
            if (!cycle || !cycle->waiting_for_audio_end ||
                cycle->audio_end_wait_generation != generation) return;
            LogCoordinatorLine("subtitle audio END timeout VS-" + device_id +
                               "; finalizing buffered audio");
            SendSubtitleFinalOggChunkIfNeeded(device_id, session_id);
        });
    }).detach();
}

void VoiceStickCoordinator::CancelSubtitleAudioEndTimeout(SubtitleCycle* cycle) {
    if (!cycle) return;
    cycle->waiting_for_audio_end = false;
    ++cycle->audio_end_wait_generation;
}

void VoiceStickCoordinator::FinishSubtitleAudioInput(SubtitleCycle* cycle) {
    if (!cycle || (HasActiveSubtitleSession(cycle->device_id) &&
                   !IsActiveSubtitleCycle(cycle->device_id, cycle->session_id))) return;
    if (config_.interaction_mode == InteractionMode::kHoldToTalk) {
        ClearActiveSubtitleSession(cycle->device_id, cycle->session_id);
        SendDisplayState("ready", "", cycle->device_id);
    } else {
        ui_->SetStatus("Processing");
        SendDisplayState("thinking", "", cycle->device_id);
    }
}

void VoiceStickCoordinator::SendSubtitleFinalOggChunkIfNeeded(const std::string& device_id,
                                                              std::uint32_t session_id) {
    auto* cycle = FindSubtitleCycle(device_id, session_id);
    if (!cycle) return;
    if (cycle->sent_final_audio_chunk) return;
    cycle->sent_final_audio_chunk = true;
    CancelSubtitleAudioEndTimeout(cycle);
    const double duration = cycle->capture_clock.Seconds();
    if (!cycle->asr_started && duration < kMinimumRecordingDurationSeconds) {
        const bool was_active = IsActiveSubtitleCycle(device_id, session_id);
        ClearActiveSubtitleSession(device_id, session_id);
        auto it = subtitle_cycles_.find({device_id, session_id});
        if (it != subtitle_cycles_.end()) {
            if (it->second->asr) it->second->asr->Cancel();
            it->second->debug_audio_recorder.Discard();
            subtitle_cycles_.erase(it);
        }
        if (was_active) {
            ui_->HideShortRecording(device_id);
            ui_->SetStatus("Ready");
            SendDisplayState("ready", "", device_id);
        }
        return;
    }
    if (cycle->received_audio_frames == 0) {
        FinishSubtitleCycleWithError(device_id, session_id, "No audio frames from device");
        return;
    }
    auto final_chunk = cycle->ogg_muxer.Finish();
    cycle->debug_audio_recorder.Append(final_chunk);
    cycle->debug_audio_recorder.Finish();
    SendOrBufferSubtitleOggChunk(cycle, final_chunk, true, true);
    if (auto* updated = FindSubtitleCycle(device_id, session_id)) {
        FinishSubtitleAudioInput(updated);
    }
}

void VoiceStickCoordinator::SendOrBufferSubtitleOggChunk(SubtitleCycle* cycle,
                                                         const ByteVector& chunk,
                                                         bool is_last,
                                                         bool can_start_asr) {
    if (!cycle || !cycle->asr) return;
    if (cycle->asr_started) {
        cycle->asr->SendOggOpusChunk(chunk, is_last);
        return;
    }
    cycle->buffered_ogg_chunks.push_back(chunk);
    const auto device_id = cycle->device_id;
    const auto session_id = cycle->session_id;
    if (can_start_asr && !StartSubtitleAsrAndFlushBufferedChunks(cycle, is_last)) {
        std::string message = "Failed to start ASR";
        if (auto* current_cycle = FindSubtitleCycle(device_id, session_id); current_cycle && current_cycle->asr) {
            message = AsrStartFailureMessage(*current_cycle->asr);
        }
        FinishSubtitleCycleWithError(device_id, session_id, message);
    }
}

bool VoiceStickCoordinator::StartSubtitleAsrAndFlushBufferedChunks(SubtitleCycle* cycle,
                                                                   bool last_chunk_is_final) {
    if (!cycle || !cycle->asr) return false;
    if (cycle->asr_started) return true;
    AsrSessionOptions options;
    options.hotwords = config_.asr_hotwords;
    const auto profile = OutputProfileForDevice(cycle->device_id);
    if (config_.asr_provider == AsrProvider::kVoiceStickCloud &&
        profile.transform != TextTransform::kOriginal) {
        options.cloud_text_profile = profile;
    }
    const bool use_definite_segments = ShouldUseDefiniteSegments(profile);
    options.show_utterances = use_definite_segments;
    options.result_type = use_definite_segments ? AsrResultType::kSingle : AsrResultType::kFull;
    const auto device_id = cycle->device_id;
    const auto session_id = cycle->session_id;
    auto* asr = cycle->asr.get();
    if (!asr->Start(options)) {
        if (auto* current_cycle = FindSubtitleCycle(device_id, session_id)) {
            current_cycle->buffered_ogg_chunks.clear();
        }
        return false;
    }
    cycle = FindSubtitleCycle(device_id, session_id);
    if (!cycle || cycle->asr.get() != asr) return false;
    cycle->asr_started = true;
    for (std::size_t i = 0; i < cycle->buffered_ogg_chunks.size(); ++i) {
        const bool is_last = (i + 1 == cycle->buffered_ogg_chunks.size()) && last_chunk_is_final;
        cycle->asr->SendOggOpusChunk(cycle->buffered_ogg_chunks[i], is_last);
    }
    cycle->buffered_ogg_chunks.clear();
    return true;
}

void VoiceStickCoordinator::SendFinalOggChunkIfNeeded(double recording_duration_seconds) {
    if (sent_final_audio_chunk_) return;
    sent_final_audio_chunk_ = true;
    CancelAudioEndTimeout();
    if (!asr_started_ && recording_duration_seconds < kMinimumRecordingDurationSeconds) {
        CancelShortRecording();
        return;
    }
    if (received_audio_frames_ == 0) {
        active_session_id_.reset();
        FinishWithAsrError("No audio frames from device");
        return;
    }
    auto final_chunk = ogg_muxer_.Finish();
    debug_audio_recorder_.Append(final_chunk);
    debug_audio_recorder_.Finish();
    active_session_id_.reset();
    SendOrBufferOggChunk(final_chunk, true, true);
    if (!asr_started_) return;
    EnterFinalizing("final_audio_sent");
}

void VoiceStickCoordinator::SendOrBufferOggChunk(const ByteVector& chunk, bool is_last, bool can_start_asr) {
    if (asr_started_) {
        asr_->SendOggOpusChunk(chunk, is_last);
        return;
    }
    buffered_ogg_chunks_.push_back(chunk);
    if (can_start_asr && !StartAsrAndFlushBufferedChunks(is_last)) {
        if (!is_showing_asr_error_) FinishWithAsrError(AsrStartFailureMessage(*asr_));
    }
}

bool VoiceStickCoordinator::StartAsrAndFlushBufferedChunks(bool last_chunk_is_final) {
    if (asr_started_) return true;
    AsrSessionOptions options;
    options.hotwords = config_.asr_hotwords;
    const auto profile = OutputProfileForDevice(active_device_id_);
    if (config_.asr_provider == AsrProvider::kVoiceStickCloud &&
        profile.transform != TextTransform::kOriginal) {
        options.cloud_text_profile = profile;
    }
    const bool use_definite_segments = ShouldUseDefiniteSegments(profile);
    options.show_utterances = use_definite_segments;
    options.result_type = use_definite_segments ? AsrResultType::kSingle : AsrResultType::kFull;
    if (!asr_->Start(options)) {
        buffered_ogg_chunks_.clear();
        return false;
    }
    asr_started_ = true;
    for (std::size_t i = 0; i < buffered_ogg_chunks_.size(); ++i) {
        const bool is_last = (i + 1 == buffered_ogg_chunks_.size()) && last_chunk_is_final;
        asr_->SendOggOpusChunk(buffered_ogg_chunks_[i], is_last);
    }
    buffered_ogg_chunks_.clear();
    return true;
}

void VoiceStickCoordinator::CancelShortRecording() {
    active_session_id_.reset();
    capture_clock_ = {};
    CancelAudioEndTimeout();
    buffered_ogg_chunks_.clear();
    asr_->Cancel();
    debug_audio_recorder_.Discard();
    FinishRecognitionCycle();
    if (active_device_id_) ui_->HideShortRecording(*active_device_id_);
    EnterReady("short_recording", false);
}

void VoiceStickCoordinator::FinishWithFinalText(const AsrFinalResult& result) {
    if (pasted_final_text_) return;
    pasted_final_text_ = true;
    const std::string& text = result.text;
    const auto profile = OutputProfileForDevice(active_device_id_);
    if (profile.target == OutputTarget::kSubtitle) {
        if (!text.empty() && active_device_id_.has_value()) {
            OutputProfile effective = profile;
            if (result.handled_by_cloud) effective.transform = TextTransform::kOriginal;
            ShowSubtitleText(text, effective, *active_device_id_);
        }
        pending_paste_state_ = {};
        FinishRecognitionCycle();
        EnterReady("subtitle_final_done");
        return;
    }
    if (text.empty()) {
        pending_paste_state_ = {};
        FinishRecognitionCycle();
        ui_->HideOverlay();
        EnterReady("empty_final_done", false);
        return;
    }
    if (!result.handled_by_cloud && profile.transform != TextTransform::kOriginal) {
        const auto transform_id = ++pending_text_transform_id_;
        if (profile.transform == TextTransform::kPolish) {
            ui_->SetStatus("Refining");
            ui_->ShowPartial(text, active_device_id_);
        } else {
            ui_->SetStatus("Translating");
        }
        TransformText(text, profile, [this, transform_id, raw = text, transform = profile.transform](
                                         bool ok, std::string output_text) {
            if (is_shutdown_ || pending_text_transform_id_ != transform_id) return;
            if (!ok) {
                if (transform == TextTransform::kPolish) {
                    output_text = raw;
                } else {
                    FinishWithAsrError(output_text);
                    return;
                }
            }
            RememberInput(output_text);
            if (pause_confirmation_on_final_) {
                pause_confirmation_on_final_ = false;
                EnterPausedConfirmation(output_text, "disconnect_paused");
            } else {
                EnterPendingConfirmation(output_text, "transform_final");
            }
        });
        return;
    }
    RememberInput(text);
    if (pause_confirmation_on_final_) {
        pause_confirmation_on_final_ = false;
        EnterPausedConfirmation(text, "disconnect_paused");
        return;
    }
    EnterPendingConfirmation(text, "asr_final");
}

void VoiceStickCoordinator::HandleDefiniteSegment(const AsrSegment& segment) {
    if (!segment.definite || !active_device_id_.has_value()) return;
    const auto profile = OutputProfileForDevice(active_device_id_);
    if (!ShouldUseDefiniteSegments(profile)) return;
    ui_->HideOverlay();
    ShowSubtitleText(segment.text, profile, *active_device_id_);
}

void VoiceStickCoordinator::HandleSubtitleDefiniteSegment(const AsrSegment& segment,
                                                          const std::string& device_id) {
    if (!segment.definite) return;
    const auto profile = OutputProfileForDevice(device_id);
    if (!ShouldUseDefiniteSegments(profile)) return;
    ui_->HideOverlay();
    ShowSubtitleText(segment.text, profile, device_id);
}

void VoiceStickCoordinator::FinishSubtitleCycleWithFinalText(const std::string& device_id,
                                                             std::uint32_t session_id,
                                                             const AsrFinalResult& result) {
    auto it = subtitle_cycles_.find({device_id, session_id});
    if (it == subtitle_cycles_.end() || it->second->finished_final_text) return;
    it->second->finished_final_text = true;
    auto profile = OutputProfileForDevice(device_id);
    if (result.handled_by_cloud) profile.transform = TextTransform::kOriginal;
    if (!result.text.empty()) {
        ShowSubtitleText(result.text, profile, device_id, [this, device_id, session_id](bool did_show_subtitle) {
            FinishSubtitleCycle(
                device_id,
                session_id,
                did_show_subtitle && ShouldHideOverlayForFinishedSubtitleCycle(device_id, session_id));
        });
        return;
    }
    FinishSubtitleCycle(device_id, session_id,
                        ShouldHideOverlayForFinishedSubtitleCycle(device_id, session_id));
}

void VoiceStickCoordinator::FinishSubtitleCycleWithError(const std::string& device_id,
                                                         std::uint32_t session_id,
                                                         const std::string& message) {
    auto it = subtitle_cycles_.find({device_id, session_id});
    if (it == subtitle_cycles_.end()) return;
    LogCoordinatorLine("subtitle ASR error VS-" + device_id + ": " + message);
    if (it->second->asr) it->second->asr->Cancel();
    it->second->debug_audio_recorder.Discard();
    CancelSubtitleAudioEndTimeout(it->second.get());
    ClearActiveSubtitleSession(device_id, session_id);
    if (!HasActiveSubtitleSession(device_id)) {
        ui_->ShowError(message, device_id, [this, device_id] {
            if (!HasActiveSubtitleSession(device_id)) SendDisplayState("ready", "", device_id);
        });
    }
    subtitle_cycles_.erase(it);
}

void VoiceStickCoordinator::CancelSubtitleCycle(const std::string& device_id, std::string_view reason) {
    auto* cycle = FindActiveSubtitleCycle(device_id);
    if (!cycle) return;
    const auto session_id = cycle->session_id;
    auto it = subtitle_cycles_.find({device_id, session_id});
    if (it == subtitle_cycles_.end()) return;
    LogCoordinatorLine("cancel subtitle cycle VS-" + device_id + " reason=" + std::string(reason));
    if (it->second->asr) it->second->asr->Cancel();
    it->second->debug_audio_recorder.Discard();
    CancelSubtitleAudioEndTimeout(it->second.get());
    ui_->HideOverlay();
    SendDisplayState("ready", "", device_id);
    ClearActiveSubtitleSession(device_id, session_id);
    subtitle_cycles_.erase(it);
}

void VoiceStickCoordinator::FinishSubtitleCycle(const std::string& device_id,
                                                std::uint32_t session_id,
                                                bool hide_overlay) {
    auto it = subtitle_cycles_.find({device_id, session_id});
    if (it == subtitle_cycles_.end()) return;
    LogCoordinatorLine("finish subtitle cycle VS-" + device_id +
                       " session=" + std::to_string(session_id) +
                       " hide_overlay=" + (hide_overlay ? "true" : "false"));
    if (hide_overlay) ui_->HideOverlay();
    ClearActiveSubtitleSession(device_id, session_id);
    if (!HasActiveSubtitleSession(device_id)) {
        ui_->SetStatus("Ready");
        SendDisplayState("ready", "", device_id);
    }
    subtitle_cycles_.erase(it);
}

bool VoiceStickCoordinator::ShouldHideOverlayForFinishedSubtitleCycle(
    const std::string& device_id,
    std::uint32_t session_id) const {
    return IsActiveSubtitleCycle(device_id, session_id) || !HasActiveSubtitleSession(device_id);
}

bool VoiceStickCoordinator::CanUpdateOverlayForSubtitleCycle(
    const std::string& device_id,
    std::uint32_t session_id) const {
    auto it = active_subtitle_sessions_.find(device_id);
    return it == active_subtitle_sessions_.end() || it->second == session_id;
}

bool VoiceStickCoordinator::ShouldSendPartialToDevice() const {
    return sent_final_audio_chunk_;
}

bool VoiceStickCoordinator::ShouldSendSubtitlePartialToDevice(const SubtitleCycle* cycle) const {
    return cycle && IsActiveSubtitleCycle(cycle->device_id, cycle->session_id) &&
           cycle->sent_final_audio_chunk;
}

VoiceStickCoordinator::SubtitleCycle* VoiceStickCoordinator::FindSubtitleCycle(
    const std::string& device_id,
    std::uint32_t session_id) {
    auto it = subtitle_cycles_.find({device_id, session_id});
    return it == subtitle_cycles_.end() ? nullptr : it->second.get();
}

VoiceStickCoordinator::SubtitleCycle* VoiceStickCoordinator::FindActiveSubtitleCycle(
    const std::string& device_id) {
    auto it = active_subtitle_sessions_.find(device_id);
    if (it == active_subtitle_sessions_.end()) return nullptr;
    return FindSubtitleCycle(device_id, it->second);
}

bool VoiceStickCoordinator::IsActiveSubtitleCycle(const std::string& device_id,
                                                  std::uint32_t session_id) const {
    auto it = active_subtitle_sessions_.find(device_id);
    return it != active_subtitle_sessions_.end() && it->second == session_id;
}

bool VoiceStickCoordinator::HasActiveSubtitleSession(const std::string& device_id) const {
    return active_subtitle_sessions_.contains(device_id);
}

void VoiceStickCoordinator::ClearActiveSubtitleSession(const std::string& device_id,
                                                       std::uint32_t session_id) {
    auto it = active_subtitle_sessions_.find(device_id);
    if (it != active_subtitle_sessions_.end() && it->second == session_id) {
        active_subtitle_sessions_.erase(it);
    }
}

void VoiceStickCoordinator::CancelSubtitleCyclesForDevice(const std::string& device_id,
                                                          std::string_view reason) {
    LogCoordinatorLine("cancel subtitle cycles VS-" + device_id + " reason=" + std::string(reason));
    active_subtitle_sessions_.erase(device_id);
    for (auto it = subtitle_cycles_.begin(); it != subtitle_cycles_.end();) {
        if (it->first.first != device_id) {
            ++it;
            continue;
        }
        if (it->second->asr) it->second->asr->Cancel();
        it->second->debug_audio_recorder.Discard();
        CancelSubtitleAudioEndTimeout(it->second.get());
        it = subtitle_cycles_.erase(it);
    }
    ui_->HideOverlay();
    SendDisplayState("ready", "", device_id);
}

void VoiceStickCoordinator::ShowSubtitleText(const std::string& text,
                                             const OutputProfile& profile,
                                             const std::string& device_id,
                                             std::function<void(bool)> completion) {
    TransformText(text, profile, [this, device_id, completion = std::move(completion)](bool ok, std::string result) mutable {
        if (ok) {
            if (!HasActiveSubtitleSession(device_id)) ui_->HideOverlay();
            ui_->ShowSubtitle(result, device_id, ThemeColorForDevice(device_id));
            if (completion) completion(true);
        } else {
            ui_->ShowError(result, device_id, [] {});
            if (completion) completion(false);
        }
    });
}

void VoiceStickCoordinator::TransformText(const std::string& text,
                                          const OutputProfile& profile,
                                          std::function<void(bool, std::string)> completion) {
    if (profile.transform == TextTransform::kOriginal) {
        completion(true, text);
        return;
    }
    translator_.Transform(text, profile, config_.asr_hotwords, std::move(completion));
}

void VoiceStickCoordinator::BeginWaitingForAudioEnd(std::string_view reason) {
    if (waiting_for_audio_end_.load()) return;
    waiting_for_audio_end_.store(true);
    LogCoordinatorLine(std::string("waiting for audio END") +
                       (reason.empty() ? std::string() : " reason=" + std::string(reason)));
    EnterFinalizing("waiting_audio_end");
    ScheduleAudioEndTimeout(active_session_id_, active_device_id_);
}

void VoiceStickCoordinator::ScheduleAudioEndTimeout(std::optional<std::uint32_t> session_id,
                                                    std::optional<std::string> device_id) {
    const auto generation = audio_end_wait_generation_.fetch_add(1) + 1;
    std::thread([this, alive = alive_, generation, session_id, device_id = std::move(device_id)] {
        std::this_thread::sleep_for(kAudioEndTimeout);
        if (!alive->load()) return;
        RunOnUiThread([this, alive, generation, session_id, device_id] {
            if (!alive->load()) return;
            std::lock_guard lock(audio_mutex_);
            if (audio_end_wait_generation_.load() != generation ||
                !waiting_for_audio_end_.load() ||
                active_session_id_ != session_id ||
                active_device_id_ != device_id) return;
            LogCoordinatorLine("audio END timeout; finalizing buffered audio");
            SendFinalOggChunkIfNeeded(capture_clock_.SecondsWithoutEnd());
        });
    }).detach();
}

void VoiceStickCoordinator::CancelAudioEndTimeout() {
    waiting_for_audio_end_.store(false);
    audio_end_wait_generation_.fetch_add(1);
}

void VoiceStickCoordinator::FinishWithAsrError(const std::string& message,
                                               const std::string& partial_text) {
    CancelAudioEndTimeout();
    asr_->Cancel();
    pending_paste_state_ = {};
    active_session_id_.reset();
    debug_audio_recorder_.Discard();
    FinishRecognitionCycle();
    const auto profile = OutputProfileForDevice(active_device_id_);
    if (active_device_id_.has_value() && profile.target == OutputTarget::kFocusedApp &&
        !TrimWhitespace(partial_text).empty()) {
        RememberInput(partial_text);
        EnterPausedConfirmation(partial_text, "asr_error_partial");
        return;
    }
    EnterError(message, "asr_error");
}

void VoiceStickCoordinator::RecoverFromAsrError(bool hide_overlay) {
    if (!is_showing_asr_error_) return;
    is_showing_asr_error_ = false;
    EnterReady("error_recovered", hide_overlay);
}

void VoiceStickCoordinator::RememberInput(const std::string& text) {
    last_recoverable_text_ = text;
    last_recoverable_device_id_ = active_device_id_;
    ui_->SetHasRecoverableInput(true);
}

void VoiceStickCoordinator::CommitPendingPaste(const std::string& text, bool use_current_field) {
    if (pending_paste_state_.text == text) CompletePendingPaste(text, use_current_field);
}

void VoiceStickCoordinator::CompletePendingPaste(const std::string& text, bool use_current_field) {
    const bool should_press_enter = use_current_field ? false : config_.auto_enter;
    const bool allow_shake_cancel = !pending_paste_state_.editing_started;
    RememberInput(text);
    const bool pasted = input_injector_->Paste(text, should_press_enter);
    if (!pasted) {
        EnterPausedConfirmation(text, "paste_failed", allow_shake_cancel);
        ui_->ShowConfirmationSendFailure(active_device_id_);
        return;
    }
    StopShakeCancellation();
    pending_paste_state_ = {};
    FinishRecognitionCycle();
    EnterReady("paste_complete", false);
}

ConfirmationShortcuts VoiceStickCoordinator::ShortcutsForDevice(const std::optional<std::string>& device_id) {
    if (!device_id.has_value() || !IsDeviceConnected(*device_id)) {
        return {};
    }
    std::lock_guard lock(firmware_mutex_);
    auto it = firmware_info_by_device_id_.find(*device_id);
    if (it == firmware_info_by_device_id_.end()) return {};
    return ConfirmationShortcuts::ForDevice(
        it->second.hardware, it->second.buttons, !pending_paste_state_.editing_started);
}

void VoiceStickCoordinator::RefreshConfirmationShortcuts() {
    if (session_state_ != SessionState::kPausedConfirmation) return;
    ui_->SetConfirmationShortcuts(active_device_id_, ShortcutsForDevice(active_device_id_));
}

bool VoiceStickCoordinator::RestoreLastInputConfirmation(std::optional<std::string> device_id) {
    if (!pending_paste_state_.IsIdle() || session_state_ != SessionState::kReady ||
        active_session_id_.has_value() || !last_recoverable_text_.has_value()) {
        return false;
    }
    active_device_id_ = std::move(device_id);
    EnterPausedConfirmation(*last_recoverable_text_, "restore_last_input");
    return true;
}

bool VoiceStickCoordinator::HandleFrontButtonDuringPendingPaste(const std::string& device_id) {
    if (pending_paste_state_.IsIdle()) return false;
    if (active_device_id_ != device_id) return true;
    ble_->ConsumeConfirmationPress(device_id);
    if (pending_paste_state_.kind == PendingPasteKind::kWaitingToPaste) {
        EnterPausedConfirmation(pending_paste_state_.text, "pause_pending_paste");
        return true;
    }
    std::string text = pending_paste_state_.text;
    if (auto edited = ui_->CurrentConfirmationDraft(active_device_id_); edited.has_value()) {
        if (TrimWhitespace(*edited).empty()) return true;
        text = std::move(*edited);
        pending_paste_state_.text = text;
    }
    ui_->HideOverlay([this, text] { CommitPendingPaste(text); });
    return true;
}

void VoiceStickCoordinator::CancelPendingPaste(const std::string& device_id) {
    if (active_session_id_.has_value()) {
        if (active_device_id_ == device_id) {
            CancelRecognitionInProgress();
        }
        return;
    }
    if (IsWaitingForFinalText()) {
        if (active_device_id_ == device_id) CancelRecognitionInProgress();
        else RefreshDeviceUiState(device_id);
        return;
    }
    if (pending_paste_state_.IsIdle()) {
        RestoreLastInputConfirmation(device_id);
        return;
    }
    if (active_device_id_ != device_id) return;
    if (pending_paste_state_.kind == PendingPasteKind::kPaused) {
        if (const auto edited = ui_->CurrentConfirmationDraft(active_device_id_);
            edited && !TrimWhitespace(*edited).empty()) {
            RememberInput(*edited);
        }
    }
    StopShakeCancellation();
    pending_paste_state_ = {};
    FinishRecognitionCycle();
    EnterReady("cancel_pending_paste");
}

void VoiceStickCoordinator::CancelRecognitionInProgress() {
    ++pending_text_transform_id_;
    StopShakeCancellation();
    active_session_id_.reset();
    capture_clock_ = {};
    CancelAudioEndTimeout();
    asr_->Cancel();
    pending_paste_state_ = {};
    FinishRecognitionCycle();
    EnterReady("cancel_recognition");
}

void VoiceStickCoordinator::CancelActiveCycleIfDeviceDisconnected() {
    if (is_shutdown_) return;
    for (auto it = subtitle_cycles_.begin(); it != subtitle_cycles_.end();) {
        const auto& device_id = it->first.first;
        if (!ble_->IsConnected(device_id)) {
            if (it->second->asr) it->second->asr->Cancel();
            it->second->debug_audio_recorder.Discard();
            ui_->HideOverlay();
            active_subtitle_sessions_.erase(device_id);
            it = subtitle_cycles_.erase(it);
        } else {
            ++it;
        }
    }
    if (active_device_id_.has_value() && !ble_->IsConnected(*active_device_id_)) {
        if (waiting_for_audio_end_.load() || session_state_ == SessionState::kRecording) {
            LogCoordinatorLine("device disconnected; finalize buffered audio");
            pause_confirmation_on_final_ = true;
            SendFinalOggChunkIfNeeded(capture_clock_.SecondsWithoutEnd());
            return;
        }
        if (!pending_paste_state_.IsIdle() || session_state_ == SessionState::kFinalizing) {
            LogCoordinatorLine("device disconnected; keep recognized text");
            return;
        }
        asr_->Cancel();
        pending_paste_state_ = {};
        active_session_id_.reset();
        debug_audio_recorder_.Discard();
        FinishRecognitionCycle();
        EnterReady("device_disconnected");
    }
}

void VoiceStickCoordinator::FinishRecognitionCycle() {
    CancelAudioEndTimeout();
    asr_started_ = false;
    sent_final_audio_chunk_ = false;
    pasted_final_text_ = false;
    buffered_ogg_chunks_.clear();
}

void VoiceStickCoordinator::UpdateDeviceFirmwareInfo(const std::string& hardware,
                                                     const std::string& firmware_version,
                                                     const std::vector<std::string>& buttons,
                                                     bool supports_display_power_control,
                                                     bool requires_update,
                                                     const std::string& device_id) {
    std::string hardware_to_save;
    std::string version_to_save;
    std::string resolved_hardware;
    {
        std::lock_guard lock(firmware_mutex_);
        auto& info = firmware_info_by_device_id_[device_id];
        if (!hardware.empty()) {
            info.hardware = hardware;
            hardware_to_save = hardware;
        }
        if (!firmware_version.empty()) {
            info.current_version = firmware_version;
            version_to_save = firmware_version;
        }
        if (!buttons.empty()) {
            info.buttons = buttons;
        }
        info.reported_on_connection = true;
        info.requires_input_firmware = requires_update;
        info.supports_display_power_control = supports_display_power_control;
        info.error_message.clear();
        resolved_hardware = info.hardware;
    }
    if (!hardware_to_save.empty() || !version_to_save.empty()) {
        config_.SavePairedDeviceInfo(device_id, hardware_to_save, version_to_save);
    }
    RefreshFirmwareAvailability();
    if (!resolved_hardware.empty()) {
        CheckFirmwareFeedForHardware(resolved_hardware, false, false);
    }
}

void VoiceStickCoordinator::CheckFirmwareUpdatesIfNeeded(bool force, bool show_errors) {
    if (paired_device_ids_.empty() && !force) return;
    for (auto hardware : FirmwareManifestClient::supported_hardware) {
        CheckFirmwareFeedForHardware(std::string(hardware), force, show_errors);
    }
}

void VoiceStickCoordinator::CheckFirmwareFeedForHardware(const std::string& hardware,
                                                         bool force,
                                                         bool show_errors,
                                                         std::function<void()> on_done) {
    const auto url = FirmwareManifestClient::ManifestUrlForHardware(hardware);
    if (url.empty()) {
        if (on_done) on_done();
        return;
    }
    {
        std::lock_guard lock(firmware_mutex_);
        auto& feed = firmware_feeds_by_url_[url];
        if (feed.in_flight) {
            if (on_done) on_done();
            return;
        }
        if (!force && feed.has_checked && feed.manifest.has_value() &&
            std::chrono::steady_clock::now() - feed.last_checked_at < kFirmwareManifestCacheDuration) {
            // Already cached and fresh.
            if (on_done) on_done();
            return;
        }
        feed.in_flight = true;
        for (auto& [_, info] : firmware_info_by_device_id_) {
            if (FirmwareManifestClient::ManifestUrlForHardware(info.hardware) == url) {
                info.is_checking = true;
                if (show_errors) info.error_message.clear();
            }
        }
    }
    RefreshFirmwareAvailability();
    std::thread([this, alive = alive_, hardware, url, show_errors, on_done = std::move(on_done)]() mutable {
        std::string error;
        auto manifest = FirmwareManifestClient(url).FetchManifestSync(error);
        if (!alive->load()) return;
        {
            std::lock_guard lock(firmware_mutex_);
            auto& feed = firmware_feeds_by_url_[url];
            feed.in_flight = false;
            feed.last_checked_at = std::chrono::steady_clock::now();
            feed.has_checked = true;
            if (manifest && IsFirmwareHardwareCompatible(hardware, {}, manifest->hardware)) {
                feed.manifest = std::move(*manifest);
                feed.error_message.clear();
            } else {
                feed.error_message = error.empty() ? "Firmware manifest does not match the device model." : error;
            }
            for (auto& [_, info] : firmware_info_by_device_id_) {
                if (FirmwareManifestClient::ManifestUrlForHardware(info.hardware) == url) {
                    info.is_checking = false;
                    if (!feed.error_message.empty() && show_errors) {
                        info.error_message = feed.error_message;
                    } else if (feed.manifest.has_value()) {
                        info.error_message.clear();
                    }
                }
            }
        }
        RefreshFirmwareAvailability();
        if (on_done) on_done();
    }).detach();
}

void VoiceStickCoordinator::RefreshFirmwareAvailability() {
    std::map<std::string, DeviceFirmwareInfo> snapshot;
    std::vector<std::pair<std::string, DeviceFirmwareInfo>> requirements_to_show;
    std::vector<std::string> requirements_to_hide;
    {
        std::lock_guard lock(firmware_mutex_);
        for (auto& [device_id, info] : firmware_info_by_device_id_) {
            info.latest_version.clear();
            info.required_app_version.clear();
            info.update_available = false;
            const auto url = FirmwareManifestClient::ManifestUrlForHardware(info.hardware);
            const auto feed = firmware_feeds_by_url_.find(url);
            if (feed != firmware_feeds_by_url_.end() && feed->second.manifest && !info.current_version.empty()) {
                const auto& manifest = *feed->second.manifest;
                info.latest_version = manifest.version;
                if (!manifest.SupportsLinuxAppVersion(VOICESTICK_VERSION_STR)) {
                    info.required_app_version = manifest.minimum_linux_app_version;
                } else {
                    info.update_available = FirmwareVersion::IsOlderThan(info.current_version, manifest.version) &&
                        (!info.requires_input_firmware || !FirmwareVersion::IsOlderThan(
                            manifest.version, AppConfig::minimum_compatible_firmware_version));
                }
            }
            if (info.reported_on_connection && info.requires_input_firmware) {
                active_firmware_requirement_device_ids_.insert(device_id);
                requirements_to_show.emplace_back(device_id, info);
            } else if (active_firmware_requirement_device_ids_.erase(device_id) > 0) {
                requirements_to_hide.push_back(device_id);
            }
            snapshot[device_id] = info;
        }
    }
    ui_->SetFirmwareInfo(snapshot);
    for (const auto& id : requirements_to_hide) {
        ui_->HideFirmwareRequirement(id);
    }
    for (const auto& [device_id, info] : requirements_to_show) {
        ui_->ShowFirmwareRequirement(device_id, info, SupportsFirmwareUpdate(device_id));
    }
    ShowFirmwareUpdatePromptIfReady();
}

bool VoiceStickCoordinator::IsIdleForFirmwarePrompt() const {
    return session_state_ == SessionState::kReady &&
           !active_session_id_.has_value() &&
           pending_paste_state_.IsIdle() &&
           subtitle_cycles_.empty() &&
           !firmware_update_window_open_;
}

void VoiceStickCoordinator::ShowFirmwareUpdatePromptIfReady() {
    if (is_shutdown_ || !IsIdleForFirmwarePrompt()) return;
    std::optional<std::tuple<std::string, std::string, std::string>> candidate;
    {
        std::lock_guard lock(firmware_mutex_);
        for (const auto& [device_id, info] : firmware_info_by_device_id_) {
            if (!info.reported_on_connection || info.requires_input_firmware ||
                !info.update_available || info.current_version.empty() || info.latest_version.empty()) {
                continue;
            }
            if (config_.RemindedFirmwareVersion(device_id) == info.latest_version) {
                continue;
            }
            candidate = std::make_tuple(device_id, info.current_version, info.latest_version);
            break;
        }
    }
    if (!candidate) return;
    const auto& [device_id, current_version, latest_version] = *candidate;
    config_.RecordFirmwareUpdateReminder(device_id, latest_version);
    try { config_.Save(); } catch (...) {}
    ui_->ShowFirmwareUpdatePrompt(device_id, current_version, latest_version, false);
}

void VoiceStickCoordinator::SetFirmwareChecking(bool is_checking) {
    std::map<std::string, DeviceFirmwareInfo> snapshot;
    {
        std::lock_guard lock(firmware_mutex_);
        for (const auto& device_id : paired_device_ids_) {
            auto& info = firmware_info_by_device_id_[device_id];
            info.is_checking = is_checking;
            if (is_checking) info.error_message.clear();
            snapshot[device_id] = info;
        }
    }
    ui_->SetFirmwareInfo(snapshot);
}

bool VoiceStickCoordinator::IsWaitingForFinalText() const {
    return session_state_ == SessionState::kFinalizing;
}

void VoiceStickCoordinator::SetSessionState(SessionState state, std::string_view reason) {
    if (session_state_ == state) return;
    auto state_name = [](SessionState value) {
        switch (value) {
        case SessionState::kReady: return "ready";
        case SessionState::kRecording: return "recording";
        case SessionState::kFinalizing: return "finalizing";
        case SessionState::kPendingConfirmation: return "pending_confirmation";
        case SessionState::kPausedConfirmation: return "paused_confirmation";
        case SessionState::kError: return "error";
        }
        return "unknown";
    };
    LogCoordinatorLine("state " + std::string(state_name(session_state_)) +
                       " -> " + state_name(state) +
                       (reason.empty() ? std::string() : " reason=" + std::string(reason)));
    session_state_ = state;
}

void VoiceStickCoordinator::EnterReady(std::string_view reason, bool hide_overlay) {
    pause_confirmation_on_final_ = false;
    EndGesture(false);
    StopShakeCancellation();
    const auto previous_device = active_device_id_;
    SetSessionState(SessionState::kReady, reason);
    ui_->SetStatus("Ready");
    if (previous_device) {
        ble_->StartAudioIn(*previous_device, config_.interaction_mode);
        SyncGesture(*previous_device);
    }
    SendDisplayState("ready", "", previous_device);
    if (hide_overlay) ui_->HideOverlay();
    active_device_id_.reset();
    ShowFirmwareUpdatePromptIfReady();
}

void VoiceStickCoordinator::EnterFinalizing(std::string_view reason) {
    SetSessionState(SessionState::kFinalizing, reason);
    ui_->SetStatus("Processing");
    SendUiStateForActiveDevice("thinking");
}

void VoiceStickCoordinator::EnterPendingConfirmation(const std::string& text, std::string_view reason) {
    if (config_.confirmation_countdown_ms == 0) {
        pending_paste_state_ = {PendingPasteKind::kWaitingToPaste, next_confirmation_id_++, text};
        ui_->HideOverlay([this, text] { CommitPendingPaste(text); });
        return;
    }
    if (config_.confirmation_countdown_ms < 0) {
        EnterPausedConfirmation(text, "manual_confirmation");
        return;
    }
    pending_paste_state_ = {PendingPasteKind::kWaitingToPaste, next_confirmation_id_++, text};
    SetSessionState(SessionState::kPendingConfirmation, reason);
    if (active_device_id_) {
        ble_->StopAudioIn(*active_device_id_);
    }
    SendUiStateForActiveDevice("pending_confirmation");
    const auto id = pending_paste_state_.confirmation_id;
    ui_->ShowFinalCountdown(text, active_device_id_, [this, id, text] {
        if (pending_paste_state_.kind == PendingPasteKind::kWaitingToPaste &&
            pending_paste_state_.confirmation_id == id) {
            CommitPendingPaste(text);
        }
    });
}

void VoiceStickCoordinator::EnterPausedConfirmation(const std::string& text, std::string_view reason,
                                                    bool allow_shake_cancel) {
    const auto confirmation_id = next_confirmation_id_++;
    pending_paste_state_ = {PendingPasteKind::kPaused, confirmation_id, text, !allow_shake_cancel};
    SetSessionState(SessionState::kPausedConfirmation, reason);
    ui_->SetStatus("Awaiting confirmation");
    ui_->ShowPausedConfirmation(confirmation_id, text, active_device_id_,
                                ShortcutsForDevice(active_device_id_));
    if (active_device_id_) {
        ble_->StopAudioIn(*active_device_id_);
        if (allow_shake_cancel) {
            StartShakeCancellationIfSupported(*active_device_id_);
        } else {
            StopShakeCancellation();
        }
    }
    SendUiStateForActiveDevice("pending_confirmation");
}

void VoiceStickCoordinator::EnterError(const std::string& message, std::string_view reason) {
    pause_confirmation_on_final_ = false;
    StopShakeCancellation();
    is_showing_asr_error_ = true;
    SetSessionState(SessionState::kError, reason);
    SendUiStateForActiveDevice("error", message);
    ui_->ShowError(message, active_device_id_, [this] { RecoverFromAsrError(false); });
}

void VoiceStickCoordinator::RefreshDeviceUiState(const std::string& device_id) {
    switch (session_state_) {
    case SessionState::kRecording:
        SendDisplayState(active_device_id_ == device_id ? "recording" : "ready", "", device_id);
        break;
    case SessionState::kFinalizing:
        SendDisplayState(active_device_id_ == device_id ? "thinking" : "ready", "", device_id);
        break;
    case SessionState::kPendingConfirmation:
    case SessionState::kPausedConfirmation:
        if (active_device_id_ == device_id) {
            SendDisplayState("pending_confirmation", "", device_id);
        } else {
            SendDisplayState("ready", "", device_id);
        }
        break;
    case SessionState::kError:
        SendDisplayState(active_device_id_ == device_id ? "error" : "ready", "", device_id);
        break;
    case SessionState::kReady:
        SendDisplayState("ready", "", device_id);
        break;
    }
}

void VoiceStickCoordinator::SendDisplayState(const std::string& state,
                                             const std::string& text,
                                             const std::optional<std::string>& device_id) {
    if (state == "ready") {
        const std::string idle_hint =
            config_.interaction_mode == InteractionMode::kHoldToTalk ? "Hold to Talk" : "Click to Talk";
        ble_->SetDisplay("idle", idle_hint, device_id);
    } else if (state == "recording") {
        if (device_id) ble_->SetVoiceWindow(*device_id, true);
        ble_->SetDisplay("recording", "", device_id);
    } else if (state == "thinking") {
        ble_->SetDisplay("busy", text, device_id);
    } else if (state == "pending_confirmation") {
        if (device_id) ble_->SetVoiceWindow(*device_id, true);
        ble_->SetDisplay("confirmation", "Confirm or cancel", device_id);
    } else if (state == "error") {
        ble_->SetDisplay("error", text, device_id);
    } else {
        ble_->SetDisplay("idle", text, device_id);
    }
    if (device_id && (state == "ready" || state == "error")) {
        ble_->SetVoiceWindow(*device_id, false);
    }
}

void VoiceStickCoordinator::SendUiStateForActiveDevice(const std::string& state, const std::string& text) {
    SendDisplayState(state, text, active_device_id_);
}

OutputProfile VoiceStickCoordinator::OutputProfileForDevice(const std::optional<std::string>& device_id) const {
    return config_.OutputProfileForDevice(device_id);
}

OverlayThemeColor VoiceStickCoordinator::ThemeColorForDevice(const std::string& device_id) const {
    auto it = config_.device_theme_colors.find(device_id);
    return it == config_.device_theme_colors.end() ? OverlayThemeColor::kWhite : it->second;
}

bool VoiceStickCoordinator::ShouldUseDefiniteSegments(const OutputProfile& profile) const {
    if (profile.transform == TextTransform::kPolish) return false;
    if (config_.asr_provider == AsrProvider::kVoiceStickCloud &&
        profile.transform != TextTransform::kOriginal) {
        return false;
    }
    return profile.target == OutputTarget::kSubtitle &&
           config_.interaction_mode == InteractionMode::kClickToTalk;
}

} // namespace voicestick

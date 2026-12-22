#pragma once

#include "app_config.h"
#include "asr_protocol.h"
#include "ble_protocol.h"
#include "debug_audio_recorder.h"
#include "firmware_manifest.h"
#include "gesture_tracker.h"
#include "llm_translation_client.h"
#include "motion_input.h"
#include "ogg_opus_muxer.h"
#include "confirmation_shortcuts.h"
#include "../../shared/secondary_button_clicks.h"
#include "../../shared/shake_detector.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

struct OpusDecoder;

namespace voicestick {

struct ConnectedDevice {
    std::string id;
    std::string name;
};

struct DeviceInfo {
    std::string device_id;
    std::string hardware;
    std::string firmware_version;
};

struct FirmwareUpdateProgress {
    int written_bytes = 0;
    int total_bytes = 0;
    bool is_device_confirmed = false;
};

class BleCentral {
public:
    virtual ~BleCentral() = default;
    virtual void Start() = 0;
    virtual void UpdatePairedDeviceIds(const std::vector<std::string>& ids) = 0;
    virtual void ConnectPairedDevice(const std::string& device_id,
                                     std::uint64_t bluetooth_address,
                                     BluetoothAddressKind address_kind,
                                     const std::string& name) = 0;
    virtual void SetVoiceWindow(const std::string& device_id, bool active) {}
    virtual void SetDisplay(const std::string& scene,
                            const std::string& text,
                            const std::optional<std::string>& device_id) = 0;
    virtual void SetDisplayPower(bool enabled, const std::optional<std::string>& device_id) {
        (void)enabled;
        (void)device_id;
    }
    virtual void TriggerHaptic(double intensity,
                               int duration_ms,
                               int freq_hz,
                               int brake,
                               const std::optional<std::string>& device_id) {
        (void)intensity;
        (void)duration_ms;
        (void)freq_hz;
        (void)brake;
        (void)device_id;
    }
    virtual void ConsumeConfirmationPress(const std::string& device_id) = 0;
    virtual void StartAudioIn(const std::string& device_id, InteractionMode mode) = 0;
    virtual void StopAudioIn(const std::string& device_id) = 0;
    virtual void StartImu(const std::string& device_id, bool include_gyro, int rate_hz, int lease_ms,
                          bool hold = false) {
        (void)device_id;
        (void)include_gyro;
        (void)rate_hz;
        (void)lease_ms;
        (void)hold;
    }
    virtual void RenewImu(const std::string& device_id) { (void)device_id; }
    virtual void StopImu(const std::string& device_id) { (void)device_id; }
    virtual std::vector<std::string> ConnectedReadyDeviceIds() const = 0;
    virtual void UpdateFirmware(ByteVector image,
                                const std::string& device_id,
                                std::function<void(FirmwareUpdateProgress)> progress,
                                std::function<void(bool, std::string)> completion) = 0;
    virtual void CancelFirmwareUpdate() = 0;
    virtual bool SupportsFirmwareUpdate(const std::string& device_id) const {
        return IsConnected(device_id);
    }
    virtual bool IsConnected(const std::string& device_id) const = 0;
    virtual void CancelPendingConnect(const std::string& device_id) {}
    virtual void Shutdown() {}

    std::function<void(std::vector<ConnectedDevice>)> on_connection_change;
    std::function<void(std::string, std::string)> on_connection_error;
    std::function<void(std::string)> on_scan_error;
    std::function<void(std::string, DeviceInfoResult)> on_device_info;
    std::function<void(std::string, DeviceInfoResult)> on_device_ready;
    std::function<void(std::string, LegacyDeviceInfo)> on_legacy_device_info;
    std::function<void(std::string, DeviceBatteryStatus)> on_battery_changed;
    std::function<void(std::string, std::string, bool, std::uint32_t)> on_button_event;
    std::function<void(std::string)> on_input_gap;
    std::function<void(std::string, AudioStreamFrame)> on_audio_frame;
    std::function<void(std::string, ImuStreamFrame)> on_imu_frame;
    std::function<void(std::string)> on_imu_closed;
    std::function<void(std::string, std::uint16_t, std::string)> on_stream_closed;
};

struct FirmwareCheckResult {
    bool ok = false;
    std::string current_version;
    std::string latest_version;
    std::string required_app_version;
    std::string error_message;
};

class AsrClient {
public:
    virtual ~AsrClient() = default;
    virtual bool Start(AsrSessionOptions options = {}) = 0;
    virtual void SendOggOpusChunk(std::span<const std::uint8_t> data, bool is_last) = 0;
    virtual void Cancel() = 0;
    virtual std::string LastStartError() const { return {}; }

    std::function<void(std::string)> on_partial;
    std::function<void(AsrSegment)> on_segment;
    std::function<void(AsrFinalResult)> on_final;
    std::function<void(std::string, std::string)> on_error;
    std::function<void(std::string, std::string)> on_upgrade_url;
};

class VoiceStickUi {
public:
    virtual ~VoiceStickUi() = default;
    virtual void SetStatus(const std::string& status) = 0;
    virtual void SetConnectedDevices(const std::vector<ConnectedDevice>& devices) = 0;
    virtual void SetDeviceInfo(const DeviceInfo& info) = 0;
    virtual void SetDeviceBatteryStatus(const std::string& device_id,
                                        std::optional<DeviceBatteryStatus> status) {
        (void)device_id;
        (void)status;
    }
    virtual void SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id) = 0;
    virtual void SetPairingError(const std::string& device_id, const std::string& message) = 0;
    virtual void ShowFirmwareUpdatePrompt(const std::string& device_id,
                                          const std::string& current_version,
                                          const std::string& latest_version,
                                          bool is_below_minimum) = 0;
    virtual void ShowFirmwareRequirement(const std::string& device_id,
                                         const DeviceFirmwareInfo& info,
                                         bool supports_ota) {
        (void)device_id;
        (void)info;
        (void)supports_ota;
    }
    virtual void HideFirmwareRequirement(const std::string& device_id) { (void)device_id; }
    virtual void SetPairedDeviceIds(const std::vector<std::string>& ids) = 0;
    virtual void SetHasRecoverableInput(bool has_recoverable_input) = 0;
    virtual void ShowListening(const std::optional<std::string>& device_id) = 0;
    virtual void SetAudioLevel(double level, const std::optional<std::string>& device_id) {
        (void)level;
        (void)device_id;
    }
    virtual void ShowPartial(const std::string& text, const std::optional<std::string>& device_id) = 0;
    virtual void ShowFinalCountdown(const std::string& text,
                                    const std::optional<std::string>& device_id,
                                    std::function<void()> on_complete) = 0;
    virtual void ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) = 0;
    virtual void ShowPausedConfirmation(std::uint64_t confirmation_id,
                                        const std::string& text,
                                        const std::optional<std::string>& device_id,
                                        const ConfirmationShortcuts& shortcuts) {
        (void)confirmation_id;
        (void)shortcuts;
        ShowPausedFinal(text, device_id);
    }
    virtual void SetConfirmationShortcuts(const std::optional<std::string>& device_id,
                                          const ConfirmationShortcuts& shortcuts) {
        (void)device_id;
        (void)shortcuts;
    }
    virtual void ShowConfirmationSendFailure(const std::optional<std::string>& device_id) {
        (void)device_id;
    }
    virtual std::optional<std::string> CurrentConfirmationDraft(const std::optional<std::string>& device_id) {
        (void)device_id;
        return std::nullopt;
    }
    virtual void ShowOutputModeToast(const std::string& text,
                                     const std::optional<std::string>& device_id) {
        (void)text;
        (void)device_id;
    }
    virtual void ShowError(const std::string& text,
                           const std::optional<std::string>& device_id,
                           std::function<void()> on_complete) = 0;
    virtual void ShowCloudUpgrade(const std::string& message,
                                  const std::string& url,
                                  const std::optional<std::string>& device_id) = 0;
    virtual void HideOverlay(std::function<void()> on_hidden = {}) = 0;
    virtual void HideShortRecording(const std::string&) { HideOverlay(); }
    virtual void ShowSubtitle(const std::string& text,
                              const std::string& device_id,
                              OverlayThemeColor color) = 0;
    virtual void HideSubtitles() = 0;
};

class InputInjector {
public:
    virtual ~InputInjector() = default;
    virtual bool Paste(const std::string& text, bool press_enter) = 0;
};

class VoiceStickCoordinator {
public:
    VoiceStickCoordinator(AppConfig config,
                          std::unique_ptr<BleCentral> ble,
                          std::unique_ptr<AsrClient> asr,
                          VoiceStickUi* ui,
                          InputInjector* input_injector,
                          std::function<std::unique_ptr<AsrClient>(const AppConfig&)> asr_factory = {});
    ~VoiceStickCoordinator();

    void Start();
    void Shutdown();
    void UpdateConfig(AppConfig config);
    void ReconnectPairedDevices();
    void ConnectPairedDevice(const std::string& device_id,
                             std::uint64_t bluetooth_address,
                             BluetoothAddressKind address_kind,
                             const std::string& name);
    void ConfirmPairedDeviceIds(const std::vector<std::string>& device_ids);
    void RemovePairedDevice(const std::string& device_id);
    void CancelPendingConnect(const std::string& device_id);
    bool RestoreLastInputConfirmation();
    void BeginEditingConfirmation(std::uint64_t confirmation_id);
    void ConfirmPendingPaste(std::uint64_t confirmation_id,
                             const std::string& edited_text,
                             bool use_current_field = false);
    void DismissPendingConfirmation(std::uint64_t confirmation_id);
    void HandleAsyncPasteFailure(const std::string& text);
    void CheckFirmwareUpdatesNow();
    void CheckFirmwareUpdatesNow(const std::string& device_id,
                                 std::function<void(FirmwareCheckResult)> completion);
    void CheckFirmwareAfterPairing(const std::string& device_id);
    bool IsDeviceConnected(const std::string& device_id) const;
    bool SupportsFirmwareUpdate(const std::string& device_id) const;
    void SetFirmwareUpdateWindowOpen(bool open);
    void SetUiTimerScheduler(SecondaryButtonClicks::Scheduler scheduler);
    void SetMotionBridge(MotionBridge* bridge);
    std::vector<MotionDevice> ConnectedMotionDevices() const;
    bool IsVoiceBusy() const;
    void UpdateFirmwareFromLatest(const std::string& device_id,
                                  std::function<void(FirmwareUpdateProgress)> progress,
                                  std::function<void(bool, std::string)> completion);
    void CancelFirmwareUpdate();

    std::function<void(const std::string&)> on_toggle_translation_mode;
    std::function<void(GestureAction, double)> on_gesture_menu;
    std::function<void(bool)> on_hide_gesture_menu;
    std::function<void(GestureAction, const std::string&)> on_gesture_action;
    std::function<void(const std::string&)> on_switch_app;
    std::function<void(const std::string&)> on_toggle_saved_app;

private:
    enum class PendingPasteKind {
        kIdle,
        kWaitingToPaste,
        kPaused,
    };

    enum class SessionState {
        kReady,
        kRecording,
        kFinalizing,
        kPendingConfirmation,
        kPausedConfirmation,
        kError,
    };

    struct PendingPasteState {
        PendingPasteKind kind = PendingPasteKind::kIdle;
        std::uint64_t confirmation_id = 0;
        std::string text;
        bool editing_started = false;

        bool IsIdle() const { return kind == PendingPasteKind::kIdle; }
    };

    struct FirmwareFeedState {
        std::optional<FirmwareManifest> manifest;
        std::chrono::steady_clock::time_point last_checked_at{};
        bool has_checked = false;
        bool in_flight = false;
        std::string error_message;
    };

    struct CaptureClock {
        std::uint32_t start_ms = 0;
        std::uint32_t elapsed_ms = 0;
        void Observe(std::uint32_t timestamp_ms) {
            const std::uint32_t elapsed = timestamp_ms - start_ms;
            // A button event can precede START or arrive before buffered audio.
            if (static_cast<std::int32_t>(elapsed) >= 0) {
                elapsed_ms = std::max(elapsed_ms, elapsed);
            }
        }
        std::chrono::steady_clock::time_point host_start = std::chrono::steady_clock::now();
        double SecondsWithoutEnd() const {
            return std::max(Seconds(), std::chrono::duration<double>(
                std::chrono::steady_clock::now() - host_start).count());
        }
        double Seconds() const { return elapsed_ms / 1000.0; }
    };

    struct SubtitleCycle {
        std::string device_id;
        std::uint32_t session_id = 0;
        CaptureClock capture_clock;
        std::unique_ptr<AsrClient> asr;
        OggOpusMuxer ogg_muxer{16000, 1};
        DebugAudioRecorder debug_audio_recorder{false, {}};
        int received_audio_frames = 0;
        std::optional<std::uint32_t> last_audio_seq;
        std::vector<ByteVector> buffered_ogg_chunks;
        bool asr_started = false;
        bool sent_final_audio_chunk = false;
        bool finished_final_text = false;
        bool waiting_for_audio_end = false;
        std::uint64_t audio_end_wait_generation = 0;
    };

    void ConfigureAsrCallbacks();
    void ConfigureSubtitleAsrCallbacks(SubtitleCycle* cycle);
    void HandleDeviceInfo(const DeviceInfoResult& info, const std::string& device_id);
    void HandleLegacyDeviceInfo(const LegacyDeviceInfo& info, const std::string& device_id);
    void HandleDeviceReady(const DeviceInfoResult& info, const std::string& device_id);
    void ApplyDisplayPower(const std::optional<std::string>& device_id = std::nullopt);
    void RestoreDisplayScene(const std::string& device_id);
    void RestoreVoiceMode(const std::string& device_id);
    bool CanUseDeviceInput(const std::string& device_id);
    void HandleButtonEvent(const std::string& device_id, const std::string& button,
                           bool is_down, std::uint32_t timestamp_ms);
    bool CanDoubleClickSecondary(const std::string& device_id) const;
    void HandleSecondaryButtonClick(const std::string& device_id);
    void HandlePrimaryButtonDown(std::optional<std::uint32_t> session_id, const std::string& device_id,
                                 std::uint32_t start_ms);
    void HandleCaptureStop(std::uint32_t session_id, const std::string& device_id,
                           std::string_view reason, std::optional<std::uint32_t> timestamp_ms = {});
    void HandleAudioFrame(const AudioStreamFrame& frame, const std::string& device_id);
    void HandleImuFrame(const std::string& device_id, const ImuStreamFrame& frame);
    void StartShakeCancellationIfSupported(const std::string& device_id);
    void StopShakeCancellation();
    void HandleStreamClosed(const std::string& device_id, std::uint16_t stream_id, const std::string& reason);
    void HandleSubtitlePrimaryButtonDown(std::optional<std::uint32_t> session_id, const std::string& device_id,
                                 std::uint32_t start_ms);
    void HandleSubtitleAudioFrame(const AudioStreamFrame& frame, std::uint32_t utterance_id, const std::string& device_id);
    void BeginWaitingForSubtitleAudioEnd(SubtitleCycle* cycle, std::string_view reason);
    void ScheduleSubtitleAudioEndTimeout(const std::string& device_id, std::uint32_t session_id);
    void CancelSubtitleAudioEndTimeout(SubtitleCycle* cycle);
    void FinishSubtitleAudioInput(SubtitleCycle* cycle);
    void SendSubtitleFinalOggChunkIfNeeded(const std::string& device_id, std::uint32_t session_id);
    void SendOrBufferSubtitleOggChunk(SubtitleCycle* cycle, const ByteVector& chunk,
                                      bool is_last, bool can_start_asr);
    bool StartSubtitleAsrAndFlushBufferedChunks(SubtitleCycle* cycle, bool last_chunk_is_final);
    void HandleDefiniteSegment(const AsrSegment& segment);
    void HandleSubtitleDefiniteSegment(const AsrSegment& segment, const std::string& device_id);
    void FinishSubtitleCycleWithFinalText(const std::string& device_id, std::uint32_t session_id,
                                          const AsrFinalResult& result);
    void FinishSubtitleCycleWithError(const std::string& device_id, std::uint32_t session_id,
                                      const std::string& message);
    void CancelSubtitleCycle(const std::string& device_id, std::string_view reason);
    void FinishSubtitleCycle(const std::string& device_id, std::uint32_t session_id, bool hide_overlay);
    bool ShouldHideOverlayForFinishedSubtitleCycle(const std::string& device_id, std::uint32_t session_id) const;
    bool CanUpdateOverlayForSubtitleCycle(const std::string& device_id, std::uint32_t session_id) const;
    bool ShouldSendPartialToDevice() const;
    bool ShouldSendSubtitlePartialToDevice(const SubtitleCycle* cycle) const;
    SubtitleCycle* FindSubtitleCycle(const std::string& device_id, std::uint32_t session_id);
    SubtitleCycle* FindActiveSubtitleCycle(const std::string& device_id);
    bool IsActiveSubtitleCycle(const std::string& device_id, std::uint32_t session_id) const;
    bool HasActiveSubtitleSession(const std::string& device_id) const;
    void ClearActiveSubtitleSession(const std::string& device_id, std::uint32_t session_id);
    void CancelSubtitleCyclesForDevice(const std::string& device_id, std::string_view reason);
    void ShowSubtitleText(const std::string& text, const OutputProfile& profile, const std::string& device_id,
                          std::function<void(bool)> completion = {});
    void TransformText(const std::string& text, const OutputProfile& profile,
                       std::function<void(bool, std::string)> completion);
    void BeginWaitingForAudioEnd(std::string_view reason);
    void ScheduleAudioEndTimeout(std::optional<std::uint32_t> session_id,
                                 std::optional<std::string> device_id);
    void CancelAudioEndTimeout();
    void SendFinalOggChunkIfNeeded(double recording_duration_seconds);
    void SendOrBufferOggChunk(const ByteVector& chunk, bool is_last, bool can_start_asr);
    bool StartAsrAndFlushBufferedChunks(bool last_chunk_is_final);
    void CancelShortRecording();
    void FinishWithFinalText(const AsrFinalResult& result);
    void FinishWithAsrError(const std::string& message, const std::string& partial_text = {});
    void RecoverFromAsrError(bool hide_overlay = true);
    void RememberInput(const std::string& text);
    void CommitPendingPaste(const std::string& text, bool use_current_field = false);
    void CompletePendingPaste(const std::string& text, bool use_current_field = false);
    ConfirmationShortcuts ShortcutsForDevice(const std::optional<std::string>& device_id);
    void RefreshConfirmationShortcuts();
    bool RestoreLastInputConfirmation(std::optional<std::string> device_id);
    bool HandleFrontButtonDuringPendingPaste(const std::string& device_id);
    void CancelPendingPaste(const std::string& device_id);
    void CancelRecognitionInProgress();
    void CancelActiveCycleIfDeviceDisconnected();
    void FinishRecognitionCycle();
    void UpdateDeviceFirmwareInfo(const std::string& hardware,
                                  const std::string& firmware_version,
                                  const std::vector<std::string>& buttons,
                                  bool supports_display_power_control,
                                  bool requires_update,
                                  const std::string& device_id);
    void CheckFirmwareUpdatesIfNeeded(bool force, bool show_errors);
    void CheckFirmwareFeedForHardware(const std::string& hardware,
                                      bool force,
                                      bool show_errors,
                                      std::function<void()> on_done = {});
    void RefreshFirmwareAvailability();
    void ShowFirmwareUpdatePromptIfReady();
    void SetFirmwareChecking(bool is_checking);
    bool IsIdleForFirmwarePrompt() const;
    bool IsWaitingForFinalText() const;
    void SetSessionState(SessionState state, std::string_view reason);
    void EnterReady(std::string_view reason, bool hide_overlay = true);
    void EnterFinalizing(std::string_view reason);
    void EnterPendingConfirmation(const std::string& text, std::string_view reason);
    void EnterPausedConfirmation(const std::string& text, std::string_view reason,
                                 bool allow_shake_cancel = true);
    void EnterError(const std::string& message, std::string_view reason);
    void RefreshDeviceUiState(const std::string& device_id);
    void MeterAudio(const AudioStreamFrame& frame, const std::string& device_id);
    bool CanArmGesture(const std::string& device_id) const;
    void SyncGesture(const std::string& device_id);
    void ArmGesture(const std::string& device_id);
    void EndGesture(bool execute = false);
    void SendDisplayState(const std::string& state, const std::string& text,
                          const std::optional<std::string>& device_id);
    void SendUiStateForActiveDevice(const std::string& state, const std::string& text = "");
    OutputProfile OutputProfileForDevice(const std::optional<std::string>& device_id) const;
    OverlayThemeColor ThemeColorForDevice(const std::string& device_id) const;
    bool ShouldUseDefiniteSegments(const OutputProfile& profile) const;

    AppConfig config_;
    std::unique_ptr<BleCentral> ble_;
    std::unique_ptr<AsrClient> asr_;
    std::function<std::unique_ptr<AsrClient>(const AppConfig&)> asr_factory_;
    LLMTranslationClient translator_;
    VoiceStickUi* ui_;
    InputInjector* input_injector_;
    std::mutex audio_mutex_;
    OggOpusMuxer ogg_muxer_{16000, 1};
    std::shared_ptr<OpusDecoder> meter_;
    DebugAudioRecorder debug_audio_recorder_;
    SessionState session_state_ = SessionState::kReady;
    std::optional<std::uint32_t> active_session_id_;
    std::optional<std::string> active_device_id_;
    CaptureClock capture_clock_;
    int received_audio_frames_ = 0;
    std::optional<std::uint32_t> last_audio_seq_;
    std::vector<ByteVector> buffered_ogg_chunks_;
    bool asr_started_ = false;
    bool sent_final_audio_chunk_ = false;
    bool pasted_final_text_ = false;
    std::atomic_bool waiting_for_audio_end_{false};
    std::atomic_uint64_t audio_end_wait_generation_{0};
    PendingPasteState pending_paste_state_;
    std::uint64_t next_confirmation_id_ = 1;
    std::uint64_t pending_text_transform_id_ = 0;
    std::optional<std::string> last_recoverable_text_;
    std::optional<std::string> last_recoverable_device_id_;
    std::vector<std::string> paired_device_ids_;
    std::map<std::string, std::uint32_t> secondary_down_ms_;
    SecondaryButtonClicks secondary_clicks_;
    std::map<std::string, DeviceImuCapabilities> device_imu_caps_;
    std::map<std::string, std::string> device_reported_uuids_;
    std::map<std::string, std::string> connected_device_names_;
    MotionBridge* motion_bridge_ = nullptr;
    ShakeDetector shake_detector_;
    std::optional<std::string> shake_device_id_;
    std::atomic_uint64_t shake_generation_{0};
    GestureTracker gesture_;
    std::optional<std::string> gesture_device_;
    std::set<std::string> armed_hold_;
    std::uint32_t gesture_renew_ms_ = 0;
    std::map<std::string, std::uint32_t> active_capture_utterance_;
    std::uint32_t next_utterance_id_ = 1;
    std::map<std::string, DeviceFirmwareInfo> firmware_info_by_device_id_;
    std::map<std::string, FirmwareFeedState> firmware_feeds_by_url_;
    std::set<std::string> active_firmware_requirement_device_ids_;
    bool firmware_update_window_open_ = false;
    std::mutex firmware_mutex_;
    std::shared_ptr<std::atomic_bool> alive_{std::make_shared<std::atomic_bool>(true)};
    bool is_showing_asr_error_ = false;
    bool is_shutdown_ = false;
    bool pause_confirmation_on_final_ = false;
    std::map<std::pair<std::string, std::uint32_t>, std::unique_ptr<SubtitleCycle>> subtitle_cycles_;
    std::map<std::string, std::uint32_t> active_subtitle_sessions_;
    static constexpr double kMinimumRecordingDurationSeconds = 0.5;
    static constexpr std::chrono::milliseconds kAudioEndTimeout{1000};
    static constexpr std::chrono::hours kFirmwareManifestCacheDuration{24};
    static constexpr int kShakeImuRateHz = 50;
    static constexpr int kShakeImuLeaseMs = 3000;
    static constexpr std::chrono::milliseconds kShakeImuRenewInterval{800};
};

} // namespace voicestick

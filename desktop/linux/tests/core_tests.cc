#include "../../shared/tests/audio_input_stream_test.h"
#include "../../shared/tests/control_write_queue_test.h"
#include "app_update_linux.h"
#include "asr_protocol.h"
#include "ble_protocol.h"
#include "byte_utils.h"
#include "cJSON.h"
#include "firmware_manifest.h"
#include "llm_translation_client.h"
#include "ogg_opus_muxer.h"
#include "voice_stick_coordinator.h"

#include <glib.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace voicestick;

namespace {

void TestLinuxAppUpdate() {
    const std::string digest = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const auto appcast = [](const std::string& items) {
        return R"(<rss version="2.0" xmlns:sp="http://www.andymatuschak.org/xml-namespaces/sparkle")"
               R"( xmlns:vs="https://78.github.io/voicestick/appcast"><channel>)" +
               items + "</channel></rss>";
    };
    const auto linux_item = [&digest](const std::string& version) {
        const LinuxAppRelease release{version, digest, 3};
        return R"(<item><enclosure sp:os="linux" sp:version=")" + version +
               R"(" vs:sha256=")" + digest + R"(" url=")" + release.PackageUrl() + R"(" length="3"/></item>)";
    };
    const std::string other_platforms =
        R"(<item><enclosure sp:os="windows" sp:version="11.0.0"/></item>)"
        R"(<item><enclosure sp:os="macos" sp:version="12.0.0"/></item>)";
    const auto manifest = appcast(other_platforms + linux_item("0.10.0") + linux_item("0.9.8"));
    const auto update = ParseLinuxAppUpdate(manifest, "0.9.9");
    assert(update.error.empty() && update.release && update.release->version == "0.10.0");
    assert(update.release->PackageName() == "voicestick_0.10.0_amd64.deb");
    assert(update.release->MatchesPackage(ByteVector{'a', 'b', 'c'}));
    assert(!update.release->MatchesPackage(ByteVector{'a', 'b', 'd'}));
    assert(!update.release->MatchesPackage(ByteVector{'a', 'b'}));
    assert(!ParseLinuxAppUpdate(manifest, "0.10.0").release);
    assert(!ParseLinuxAppUpdate(manifest, "1.0.0").release);
    assert(!ParseLinuxAppUpdate(appcast(other_platforms), "0.9.9").error.empty());
    assert(!ParseLinuxAppUpdate(manifest + " trailing data", "0.9.9").error.empty());
    assert(!ParseLinuxAppUpdate("<!DOCTYPE rss>" + manifest, "0.9.9").error.empty());
    assert(!ParseLinuxAppUpdate(appcast(linux_item("0.10.0-rc1")), "0.9.9").error.empty());

    const auto valid_item = linux_item("0.10.0");
    auto invalid_item = valid_item;
    invalid_item.replace(invalid_item.find(digest), digest.size(), "invalid");
    assert(!ParseLinuxAppUpdate(appcast(invalid_item), "0.9.9").error.empty());
    invalid_item = valid_item;
    invalid_item.replace(invalid_item.find(R"(length="3")"), sizeof(R"(length="3")") - 1, R"(length="3.5")");
    assert(!ParseLinuxAppUpdate(appcast(invalid_item), "0.9.9").error.empty());
    invalid_item = valid_item;
    invalid_item.replace(invalid_item.find("github.com"), sizeof("github.com") - 1, "example.org");
    assert(!ParseLinuxAppUpdate(appcast(invalid_item), "0.9.9").error.empty());
}

struct SentDisplay {
    std::string scene;
    std::string text;
    std::optional<std::string> device_id;
};

class FakeBleCentral : public BleCentral {
public:
    void Start() override {
        if (announce_v2) {
            AnnounceV2("5A74");
            AnnounceV2("6B85");
        }
    }
    void AnnounceV2(const std::string& device_id, bool supported = true, bool with_imu = false,
                    std::string hardware = "m5stack_stick_s3") {
        if (supported) {
            DeviceInfoResult info;
            info.protocol_versions = {2};
            info.hardware = std::move(hardware);
            info.firmware_version = "0.5.0";
            info.buttons = {"primary"};
            if (info.hardware != "magiclick_2p5") info.buttons.push_back("secondary");
            info.has_audio_in = true;
            info.has_display = true;
            if (with_imu) {
                DeviceImuCapabilities imu;
                imu.accel_lsb_per_g = 4096;
                imu.has_accel = true;
                imu.has_gyro = true;
                imu.rates_hz = {50, 100};
                imu.max_rate_hz = 100;
                imu.max_lease_ms = 5000;
                info.imu = imu;
            }
            connected_device_ids.insert(device_id);
            ready_device_ids.insert(device_id);
            if (on_device_info) on_device_info(device_id, info);
            if (on_device_ready) on_device_ready(device_id, info);
        } else {
            LegacyDeviceInfo legacy;
            legacy.hardware = std::move(hardware);
            legacy.firmware_version = "0.4.2";
            connected_device_ids.insert(device_id);
            ready_device_ids.erase(device_id);
            if (on_legacy_device_info) on_legacy_device_info(device_id, legacy);
        }
    }
    bool announce_v2 = true;
    void UpdatePairedDeviceIds(const std::vector<std::string>& ids) override {
        paired_device_ids = ids;
    }
    void ConnectPairedDevice(const std::string&,
                             std::uint64_t,
                             BluetoothAddressKind,
                             const std::string&) override {}
    void SetDisplay(const std::string& scene,
                    const std::string& text,
                    const std::optional<std::string>& device_id) override {
        output_sequence.push_back(scene);
        sent_displays.push_back(SentDisplay{scene, text, device_id});
    }
    std::vector<std::pair<std::optional<std::string>, bool>> display_power_calls;
    void SetDisplayPower(bool enabled, const std::optional<std::string>& device_id) override {
        display_power_calls.emplace_back(device_id, enabled);
    }
    std::vector<std::string> confirmation_presses;
    void ConsumeConfirmationPress(const std::string& device_id) override {
        confirmation_presses.push_back(device_id);
    }
    void StartAudioIn(const std::string& device_id, InteractionMode mode) override {
        started_audio_in.emplace_back(device_id, mode);
    }
    void StopAudioIn(const std::string& device_id) override {
        stopped_audio_in.push_back(device_id);
    }
    struct StartedImuCall {
        std::string device_id;
        bool include_gyro = false;
        int rate_hz = 0;
        int lease_ms = 0;
        bool hold = false;
    };
    void StartImu(const std::string& device_id, bool include_gyro, int rate_hz, int lease_ms,
                  bool hold = false) override {
        started_imu.emplace_back(device_id, rate_hz);
        started_imu_calls.push_back(StartedImuCall{device_id, include_gyro, rate_hz, lease_ms, hold});
    }
    void RenewImu(const std::string& device_id) override {
        renewed_imu.push_back(device_id);
    }
    void StopImu(const std::string& device_id) override {
        stopped_imu.push_back(device_id);
    }
    std::vector<std::string> ConnectedReadyDeviceIds() const override {
        return std::vector<std::string>(ready_device_ids.begin(), ready_device_ids.end());
    }
    void UpdateFirmware(ByteVector,
                        const std::string&,
                        std::function<void(FirmwareUpdateProgress)>,
                        std::function<void(bool, std::string)> completion) override {
        completion(false, "not implemented");
    }
    void CancelFirmwareUpdate() override {}
    bool IsConnected(const std::string& device_id) const override {
        return connected_device_ids.contains(device_id);
    }

    std::vector<std::string> paired_device_ids;
    std::set<std::string> connected_device_ids;
    std::set<std::string> ready_device_ids;
    void SetVoiceWindow(const std::string& device, bool active) override {
        output_sequence.push_back(active ? "window_start" : "window_stop");
        voice_windows.emplace_back(device, active);
    }
    std::vector<std::pair<std::string, bool>> voice_windows;
    std::vector<std::string> output_sequence;
    std::vector<SentDisplay> sent_displays;
    std::vector<std::pair<std::string, InteractionMode>> started_audio_in;
    std::vector<std::string> stopped_audio_in;
    std::vector<std::pair<std::string, int>> started_imu;
    std::vector<StartedImuCall> started_imu_calls;
    std::vector<std::string> renewed_imu;
    std::vector<std::string> stopped_imu;
};

class FakeAsrClient : public AsrClient {
public:
    bool Start(AsrSessionOptions options = {}) override {
        last_options = std::move(options);
        started = true;
        return start_result;
    }
    void SendOggOpusChunk(std::span<const std::uint8_t>, bool is_last) override {
        ++sent_chunks;
        last_chunk_was_final = is_last;
    }
    void Cancel() override {
        cancelled = true;
    }
    std::string LastStartError() const override {
        return start_error;
    }

    bool start_result = true;
    std::string start_error;
    bool started = false;
    bool cancelled = false;
    int sent_chunks = 0;
    bool last_chunk_was_final = false;
    AsrSessionOptions last_options;
};

class FakeUi : public VoiceStickUi {
public:
    void SetStatus(const std::string& status) override {
        statuses.push_back(status);
    }
    void SetConnectedDevices(const std::vector<ConnectedDevice>& devices) override {
        connected_devices = devices;
    }
    void SetDeviceInfo(const DeviceInfo& info) override {
        device_infos.push_back(info);
    }
    void SetDeviceBatteryStatus(const std::string& device_id,
                                std::optional<DeviceBatteryStatus> status) override {
        battery_updates.emplace_back(device_id, status);
    }
    void SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id) override {
        firmware_info_by_device_id = info_by_device_id;
    }
    void SetPairingError(const std::string& device_id, const std::string& message) override {
        pairing_errors.push_back(device_id + ":" + message);
    }
    void ShowFirmwareUpdatePrompt(const std::string& device_id,
                                  const std::string& current_version,
                                  const std::string& latest_version,
                                  bool is_below_minimum) override {
        firmware_update_prompts.push_back(device_id + ":" + current_version + ":" + latest_version +
                                          (is_below_minimum ? ":minimum" : ":latest"));
    }
    void ShowFirmwareRequirement(const std::string& device_id,
                                 const DeviceFirmwareInfo&,
                                 bool) override {
        shown_firmware_requirements.push_back(device_id);
    }
    void HideFirmwareRequirement(const std::string& device_id) override {
        hidden_firmware_requirements.push_back(device_id);
    }
    void SetPairedDeviceIds(const std::vector<std::string>& ids) override {
        paired_device_ids = ids;
    }
    void SetHasRecoverableInput(bool has_recoverable_input) override {
        has_recoverable_input_set = has_recoverable_input;
    }
    void ShowListening(const std::optional<std::string>&) override {
        ++show_listening_count;
    }
    void ShowPartial(const std::string& text, const std::optional<std::string>&) override {
        partials.push_back(text);
    }
    void ShowFinalCountdown(const std::string& text,
                            const std::optional<std::string>&,
                            std::function<void()> on_complete) override {
        final_countdowns.push_back(text);
        final_countdown_completion = std::move(on_complete);
    }
    void ShowPausedFinal(const std::string& text, const std::optional<std::string>&) override {
        paused_finals.push_back(text);
    }
    void ShowPausedConfirmation(std::uint64_t confirmation_id,
                                const std::string& text,
                                const std::optional<std::string>& device_id,
                                const ConfirmationShortcuts& shortcuts) override {
        last_confirmation_id = confirmation_id;
        last_confirmation_shortcuts = shortcuts;
        ShowPausedFinal(text, device_id);
    }
    void SetConfirmationShortcuts(const std::optional<std::string>&,
                                  const ConfirmationShortcuts& shortcuts) override {
        last_confirmation_shortcuts = shortcuts;
    }
    std::optional<std::string> CurrentConfirmationDraft(const std::optional<std::string>&) override {
        return current_confirmation_draft;
    }
    void ShowConfirmationSendFailure(const std::optional<std::string>&) override {
        ++send_failure_count;
    }
    void ShowError(const std::string& text,
                   const std::optional<std::string>&,
                   std::function<void()> on_complete) override {
        errors.push_back(text);
        error_completion = std::move(on_complete);
    }
    void ShowCloudUpgrade(const std::string& message,
                          const std::string& url,
                          const std::optional<std::string>&) override {
        cloud_upgrades.push_back(message + "|" + url);
    }
    void HideOverlay(std::function<void()> on_hidden = {}) override {
        ++hide_overlay_count;
        if (on_hidden) on_hidden();
    }
    void ShowSubtitle(const std::string& text,
                      const std::string& device_id,
                      OverlayThemeColor color) override {
        subtitles.push_back(device_id + ":" + text + ":" + OverlayThemeColorName(color));
    }
    void HideSubtitles() override {
        ++hide_subtitles_count;
    }

    std::vector<std::string> statuses;
    std::vector<ConnectedDevice> connected_devices;
    std::vector<DeviceInfo> device_infos;
    std::vector<std::pair<std::string, std::optional<DeviceBatteryStatus>>> battery_updates;
    std::map<std::string, DeviceFirmwareInfo> firmware_info_by_device_id;
    std::vector<std::string> pairing_errors;
    std::vector<std::string> firmware_update_prompts;
    std::vector<std::string> shown_firmware_requirements;
    std::vector<std::string> hidden_firmware_requirements;
    std::vector<std::string> paired_device_ids;
    std::vector<std::string> partials;
    std::vector<std::string> cloud_upgrades;
    std::vector<std::string> final_countdowns;
    std::vector<std::string> paused_finals;
    std::vector<std::string> errors;
    std::vector<std::string> subtitles;
    std::function<void()> final_countdown_completion;
    std::function<void()> error_completion;
    std::uint64_t last_confirmation_id = 0;
    ConfirmationShortcuts last_confirmation_shortcuts;
    std::optional<std::string> current_confirmation_draft;
    int send_failure_count = 0;
    bool has_recoverable_input_set = false;
    int show_listening_count = 0;
    int hide_overlay_count = 0;
    int hide_subtitles_count = 0;
};

class FakeInputInjector : public InputInjector {
public:
    bool Paste(const std::string& text, bool press_enter) override {
        pasted_text = text;
        pasted_enter = press_enter;
        return paste_result;
    }

    bool paste_result = true;
    std::string pasted_text;
    bool pasted_enter = false;
};

AudioStreamFrame AudioStartFrame(std::uint16_t stream_id = 1, std::uint32_t seq = 0) {
    AudioStreamFrame frame;
    frame.timestamp_ms = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    frame.stream_id = stream_id;
    frame.seq = seq;
    frame.flags = 0x01;
    return frame;
}

AudioStreamFrame AudioDataFrame(std::uint16_t stream_id, std::uint32_t seq, bool is_end = false) {
    AudioStreamFrame frame;
    frame.timestamp_ms = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    frame.stream_id = stream_id;
    frame.seq = seq;
    frame.flags = is_end ? 0x02 : 0;
    frame.payload = {1, 2, 3, 4};
    return frame;
}

AudioStreamFrame EmptyEndFrame(std::uint16_t stream_id, std::uint32_t seq) {
    AudioStreamFrame frame;
    frame.timestamp_ms = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    frame.stream_id = stream_id;
    frame.seq = seq;
    frame.flags = 0x02;
    return frame;
}

bool HasDisplayScene(const FakeBleCentral& ble, const std::string& scene, const std::string& device_id) {
    return std::any_of(ble.sent_displays.begin(), ble.sent_displays.end(),
                       [&](const SentDisplay& sent) {
                           return sent.scene == scene &&
                                  sent.device_id.has_value() &&
                                  *sent.device_id == device_id;
                       });
}

bool HasDisplayText(const FakeBleCentral& ble,
                    const std::string& scene,
                    const std::string& text,
                    const std::string& device_id) {
    return std::any_of(ble.sent_displays.begin(), ble.sent_displays.end(),
                       [&](const SentDisplay& sent) {
                           return sent.scene == scene &&
                                  sent.text == text &&
                                  sent.device_id.has_value() &&
                                  *sent.device_id == device_id;
                       });
}

void TestDeviceIds() {
    assert(BleProtocol::NormalizeDeviceId("vs-c3d8") == "C3D8");
    assert(BleProtocol::NormalizeDeviceId("09af") == "09AF");
    assert(!BleProtocol::DeviceIdFromName("Other").has_value());
    assert(BleProtocol::DeviceIdFromName("VS-C3D8").value() == "C3D8");
}

void TestAudioAndInputFrameParsingV2() {
    ByteVector frame = {2, 0x01, 18, 0};
    AppendLe16(frame, 4);
    frame.push_back(0x03);
    frame.push_back(0);
    AppendLe32(frame, 7);
    AppendLe32(frame, 12345);
    AppendLe16(frame, 3);
    frame.push_back(10);
    frame.push_back(11);
    frame.push_back(12);
    auto parsed = BleProtocol::ParseAudioStreamFrame(frame);
    assert(parsed.has_value());
    assert(parsed->stream_id == 4);
    assert(parsed->seq == 7);
    assert(parsed->timestamp_ms == 12345);
    assert(parsed->IsStart() && parsed->IsEnd());
    assert(parsed->payload.size() == 3);

    frame[2] = 21;
    frame.insert(frame.begin() + 18, {0xAA, 0xBB, 0xCC});
    const auto extended = BleProtocol::ParseAudioStreamFrame(frame);
    assert(extended && extended->payload == parsed->payload);
    frame.pop_back();
    assert(!BleProtocol::ParseAudioStreamFrame(frame));

    ByteVector input_frame = {2, 0x04, 12, 0};
    AppendLe16(input_frame, 1);
    AppendLe16(input_frame, 5);
    AppendLe32(input_frame, 200);
    AppendLe32(input_frame, 0x01);
    auto parsed_input = BleProtocol::ParseInputStreamFrame(input_frame);
    assert(parsed_input && parsed_input->stream_id == 1 && parsed_input->buttons_mask == 1);
}

void TestControlParsingAndChunkingV2() {
    const auto rpc = BleProtocol::ParseControlMessage(
        R"({"id":1,"result":{"protocol_version":2,"hardware":"voicestick_c3","firmware_version":"0.5.0",)"
        R"("buttons":["primary","secondary"],)"
        R"("streams":{"input":{},"audio_in":{"codecs":["opus"],"frame_ms":[60]}},)"
        R"("display":{"scenes":["idle","recording","busy","error"]}}})");
    assert(rpc && rpc->kind == ControlMessage::Kind::kRpcResponse && !rpc->rpc_response.is_error);
    assert(rpc->rpc_response.device_info && rpc->rpc_response.device_info->SupportsProtocolV2());

    assert(!rpc->rpc_response.device_info->supports_voice_nop);
    const auto capable = BleProtocol::ParseControlMessage(
        R"({"id":1,"result":{"protocol_version":2,"display":{"output":"rgb","effects":["breathe"]},)"
        R"("nop_window":{"min_interval_ms":100,"max_interval_ms":1000,"max_lease_ms":10000}}})");
    assert(capable && capable->rpc_response.device_info->supports_voice_nop);
    assert(capable->rpc_response.device_info->output_kind == "rgb");
    assert(capable->rpc_response.device_info->supports_breathe);
    assert(!rpc->rpc_response.device_info->supports_breathe);
    assert(BleProtocol::RpcDisplaySet(7, "recording", "", "rgb", true) ==
           R"({"id":7,"method":"output.set","params":{"kind":"rgb","rgb":16711680,"effect":"breathe","period_ms":2000}})");
    assert(BleProtocol::RpcDisplaySet(9, "busy", "partial", "rgb", true) ==
           R"({"id":9,"method":"output.set","params":{"kind":"rgb","rgb":65280,"effect":"breathe","period_ms":2000}})");
    assert(BleProtocol::RpcDisplaySet(10, "error", "", "rgb", true) ==
           R"({"id":10,"method":"output.set","params":{"kind":"rgb","rgb":8388863}})");
    assert(BleProtocol::RpcDisplaySet(8, "recording", "", "rgb").find("effect") == std::string::npos);
    assert(BleProtocol::RpcNopWindow(2, 300, 5000) ==
           R"({"id":2,"method":"link.set_nop_window","params":{"lease_ms":5000,"interval_ms":300}})");
    assert(BleProtocol::RpcNopWindow(3, 0, 0) ==
           R"({"id":3,"method":"link.set_nop_window","params":{"lease_ms":0}})");
    assert(BleProtocol::RpcDisplaySet(4, "confirmation", "", "rgb") ==
           R"({"id":4,"method":"output.set","params":{"kind":"rgb","rgb":0}})");
    assert(BleProtocol::RpcDisplaySet(5, "idle", "Player \"A\"", "lcd").find(R"("text":"Player \"A\"")") != std::string::npos);
    assert(BleProtocol::RpcDisplaySet(6, "confirmation", "").find(R"("scene":"busy")") != std::string::npos);

    const auto closed = BleProtocol::ParseControlMessage(
        R"({"event":"stream.closed","data":{"stream_id":2,"reason":"ota"}})");
    assert(closed && closed->kind == ControlMessage::Kind::kEvent);
    assert(closed->control_event.stream_id == 2 && closed->control_event.reason == "ota");

    assert(!BleProtocol::ParseControlMessage(R"({"id":1,"event":"stream.closed","data":{"stream_id":2}})"));

    std::uint8_t next_msg_id = 1;
    const std::string long_rpc = BleProtocol::RpcDisplaySet(2, "busy", std::string(64, 'a'));
    const auto chunks = BleProtocol::EncodeControlFrames(long_rpc, 20, next_msg_id);
    assert(chunks.size() > 1);
    ControlReassembler reassembler;
    std::optional<std::string> assembled;
    for (const auto& chunk : chunks) {
        assembled = reassembler.Push(chunk);
    }
    assert(assembled && *assembled == long_rpc);

    const std::string full_message(1024, 'a');
    const auto large_mtu_chunks = BleProtocol::EncodeControlFrames(full_message, 514, next_msg_id);
    assert(large_mtu_chunks.size() == 5);
    for (const auto& chunk : large_mtu_chunks) {
        assert(chunk.size() <= 244);
        assembled = reassembler.Push(chunk);
    }
    assert(assembled && *assembled == full_message);
}

void TestOggMuxer() {
    OggOpusMuxer muxer(16000, 1);
    ByteVector opus = {1, 2, 3, 4};
    auto ogg = muxer.Append(opus, false);
    assert(ogg.size() > 64);
    assert(std::string(reinterpret_cast<const char*>(ogg.data()), 4) == "OggS");
    auto tail = muxer.Finish();
    assert(std::string(reinterpret_cast<const char*>(tail.data()), 4) == "OggS");
}

void TestAsrProtocol() {
    AppConfig config = AppConfig::Defaults();
    config.asr_hotwords = {"小智", "VoiceStick"};
    auto event_payload = [](const ByteVector& frame, const std::string& session_id) {
        const std::size_t payload_size_offset = 12 + session_id.size();
        const auto payload_size = ReadBe32(std::span(frame.data() + payload_size_offset, 4));
        const std::size_t payload_offset = payload_size_offset + 4;
        assert(payload_size == frame.size() - payload_offset);
        return std::string(reinterpret_cast<const char*>(frame.data() + payload_offset),
                           frame.size() - payload_offset);
    };

    const std::string payload_session_id = "payload-session";
    auto request = AsrProtocol::MakeStartSessionFrame(config, payload_session_id);
    assert(request.size() > 16 + payload_session_id.size());
    assert(request[0] == 0x11);
    assert((request[1] >> 4) == 0x01);
    assert(ReadBe32(std::span(request.data() + 4, 4)) == 100);
    const auto payload = event_payload(request, payload_session_id);
    assert(payload.find("\"corpus\"") != std::string::npos);
    assert(payload.find("\\\"hotwords\\\"") != std::string::npos);
    assert(payload.find("\\\"word\\\":\\\"VoiceStick\\\"") != std::string::npos);

    const std::string body =
        "{\"error\":\"invalid_token\",\"message\":\"VoiceStick Cloud API key is invalid.\","
        "\"upgrade_url\":\"https://example.test/upgrade\"}";
    ByteVector response = {0x11, 0xf0, 0x10, 0x00};
    AppendBe32(response, 44002);
    AppendBe32(response, static_cast<std::uint32_t>(body.size()));
    response.insert(response.end(), body.begin(), body.end());
    auto parsed = AsrProtocol::ParseResponse(response);
    assert(parsed.has_value());
    assert(parsed->is_error);
    assert(parsed->text == "ASR 44002: VoiceStick Cloud API key is invalid.");
    assert(parsed->upgrade_url && *parsed->upgrade_url == "https://example.test/upgrade");

    auto start_connection = AsrProtocol::MakeStartConnectionFrame(config);
    assert(start_connection.size() > 12);
    assert((start_connection[1] >> 4) == 0x01);
    assert((start_connection[1] & 0x0f) == 0x04);
    assert(ReadBe32(std::span(start_connection.data() + 4, 4)) == 1);

    const std::string session_id = "session-1";
    auto start_session = AsrProtocol::MakeStartSessionFrame(config, session_id);
    assert(ReadBe32(std::span(start_session.data() + 4, 4)) == 100);
    assert(ReadBe32(std::span(start_session.data() + 8, 4)) == session_id.size());
    assert(std::string(reinterpret_cast<const char*>(start_session.data() + 12),
                       session_id.size()) == session_id);

    ByteVector opus = {1, 2, 3};
    auto task = AsrProtocol::MakeTaskRequestFrame(opus, session_id);
    assert((task[1] >> 4) == 0x02);
    assert(ReadBe32(std::span(task.data() + 4, 4)) == 200);

    const std::string event_body = "{\"result\":{\"text\":\"hi\"}}";
    ByteVector event_response = {0x11, 0x94, 0x10, 0x00};
    AppendBe32(event_response, 451);
    AppendBe32(event_response, static_cast<std::uint32_t>(session_id.size()));
    event_response.insert(event_response.end(), session_id.begin(), session_id.end());
    AppendBe32(event_response, static_cast<std::uint32_t>(event_body.size()));
    event_response.insert(event_response.end(), event_body.begin(), event_body.end());
    auto parsed_event = AsrProtocol::ParseEventResponse(event_response);
    assert(parsed_event.has_value());
    assert(parsed_event->event == AsrEvent::kAsrResponse);
    assert(parsed_event->session_id == session_id);
    assert(AsrProtocol::ExtractTranscript(parsed_event->payload_text) == "hi");

    AsrSessionOptions options;
    options.hotwords = {"VoiceStick"};
    options.show_utterances = true;
    options.result_type = AsrResultType::kSingle;
    options.cloud_text_profile = OutputProfile{OutputTarget::kFocusedApp, TextTransform::kPolish, "en"};
    const std::string utterance_session_id = "utterance-session";
    auto utterance_request = AsrProtocol::MakeStartSessionFrame(config, utterance_session_id, options, true);
    const auto utterance_payload = event_payload(utterance_request, utterance_session_id);
    assert(utterance_payload.find("\"show_utterances\":true") != std::string::npos);
    assert(utterance_payload.find("\"result_type\":\"single\"") != std::string::npos);
    assert(utterance_payload.find("\"voicestick_text\":{\"operation\":\"refine\"}") != std::string::npos);

    const std::string segment_json =
        "{\"result\":{\"text\":\"hello world\",\"utterances\":["
        "{\"text\":\"hello\",\"definite\":true,\"start_time\":0,\"end_time\":500},"
        "{\"text\":\"world\",\"definite\":false,\"start_time\":500,\"end_time\":900}]}}";
    auto segments = AsrProtocol::ExtractSegments(segment_json);
    assert(segments.size() == 2);
    assert(segments[0].text == "hello");
    assert(segments[0].definite);
    std::set<std::string> emitted;
    auto definite = AsrProtocol::ExtractNewDefiniteSegments(segment_json, &emitted);
    assert(definite.size() == 1);
    assert(AsrProtocol::ExtractNewDefiniteSegments(segment_json, &emitted).empty());
}

void TestLLMRequestBody() {
    // ASR text and hotwords can carry control characters, such as a stray \b from the recognizer.
    const std::string text = "caf\xc3\xa9 \"quoted\" back\\slash\b\f\x01\x1f\n\t end";
    const std::vector<std::string> hotwords = {"Voice\bStick", "hot\x02word"};
    const OutputProfile polish{OutputTarget::kFocusedApp, TextTransform::kPolish, "en"};
    const OutputProfile translate{OutputTarget::kFocusedApp, TextTransform::kTranslate, "ja"};
    const auto content = [](cJSON* messages, int index) {
        return std::string(cJSON_GetStringValue(
            cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(messages, index), "content")));
    };

    AppConfig config;
    config.asr_provider = AsrProvider::kVoiceStickCloud;
    config.llm_model = "test-model";
    for (const auto& profile : {polish, translate}) {
        const auto body = LLMTranslationClient(config).RequestBody(text, profile, hotwords);
        assert(std::none_of(body.begin(), body.end(), [](unsigned char ch) { return ch < 0x20; }));
        assert(body.starts_with(R"({"model":"test-model","temperature":0,"messages":[{"role":"system","content":")"));
        auto* root = cJSON_Parse(body.c_str());
        assert(root);
        auto* messages = cJSON_GetObjectItemCaseSensitive(root, "messages");
        assert(cJSON_GetArraySize(messages) == 2);
        const auto system = content(messages, 0);
        assert(system.find(profile.transform == TextTransform::kPolish ? "raw transcript" : "into ja.") !=
               std::string::npos);
        assert(system.find("- Voice\bStick\n- hot\x02word\n") != std::string::npos);
        assert(content(messages, 1) == text);
        cJSON_Delete(root);
    }

    config.asr_provider = AsrProvider::kOpenAI;
    const auto body = LLMTranslationClient(config).RequestBody(text, translate, hotwords);
    assert(body.starts_with(R"({"model":"gpt-6-luna","reasoning_effort":"none","store":false,"messages":[)"));
    auto* root = cJSON_Parse(body.c_str());
    assert(root);
    assert(content(cJSON_GetObjectItemCaseSensitive(root, "messages"), 1) == text);
    cJSON_Delete(root);
}

void TestAppConfig() {
    AppConfig cloud = AppConfig::Defaults();
    assert(cloud.asr_provider == AsrProvider::kVoiceStickCloud);
    cloud.asr_provider = AsrProvider::kVoiceStickCloud;
    cloud.voicestick_cloud_url = "";
    assert(cloud.ActiveWebsocketUrl() == "wss://api.xiaozhi.me/voicestick/asr/");

    cloud.voicestick_cloud_url = "  wss://example.test/asr?token=1  ";
    assert(cloud.ActiveWebsocketUrl() == "wss://example.test/asr?token=1");

    AppConfig openai = AppConfig::Defaults();
    openai.asr_provider = AsrProvider::kOpenAI;
    openai.openai_api_key = "sk-test";
    assert(openai.ActiveApiKey() == "sk-test");
    assert(openai.ActiveWebsocketUrl() == "wss://api.openai.com/v1/realtime?intent=transcription");
    assert(TextTransformFromName("polish") == TextTransform::kPolish);
    assert(TextTransformDisplayName(TextTransform::kPolish) == "Refine");

    PairedDeviceEntry entry;
    entry.device_id = "5A74";
    entry.bluetooth_address = 0x70041DDA5A76;
    entry.address_kind = BluetoothAddressKind::kPublic;
    entry.name = "VS-5A74";
    entry.hardware = "stick_s3";
    entry.firmware_version = "0.1.2";
    AppConfig cache = AppConfig::Defaults();
    cache.paired_devices.push_back(entry);
    cache.paired_device_ids.push_back(entry.device_id);
    assert(cache.paired_devices.front().hardware == "stick_s3");
    assert(cache.paired_devices.front().firmware_version == "0.1.2");
    assert(OverlayThemeColorFromName("pink") == OverlayThemeColor::kPink);
    assert(OverlayThemeColorName(OverlayThemeColor::kGreen) == "green");
    assert(OverlayThemeColorDisplayName(OverlayThemeColor::kYellow) == "Yellow");
    assert(OverlayPositionFromName("top_right") == OverlayPosition::kTopRight);
    assert(OverlayPositionName(OverlayPosition::kBottomLeft) == "bottom_left");
    assert(OverlayPositionDisplayName(OverlayPosition::kCenter) == "Center");
    cache.default_output_profile.target = OutputTarget::kSubtitle;
    cache.default_output_profile.transform = TextTransform::kOriginal;
    cache.device_output_profiles["5A74"] = OutputProfile{
        OutputTarget::kSubtitle,
        TextTransform::kTranslate,
        "zh-Hans",
    };
    auto profile = cache.OutputProfileForDevice(std::optional<std::string>("5A74"));
    assert(profile.target == OutputTarget::kSubtitle);
    assert(profile.transform == TextTransform::kTranslate);
    assert(profile.translation_target == "zh-Hans");
    assert(OutputTargetName(OutputTarget::kFocusedApp) == "focused_app");
    assert(TextTransformFromName("translate") == TextTransform::kTranslate);
    const auto hotwords = ParseHotwordList(" 小智,VoiceStick\r\n小智\n豆包 ");
    assert((hotwords == std::vector<std::string>{"小智", "VoiceStick", "豆包"}));
    assert(AppConfig::Defaults().confirmation_countdown_ms == 1000);
}

void TestFirmwareManifestParsingAndVersionCompare() {
    const std::string json =
        "{\"hardware\":\"sticks3\",\"version\":\"0.2.3\",\"ota_url\":\"https://example.test/ota.bin\","
        "\"ota_sha256\":\"abc\",\"ota_size\":123,\"merged_url\":\"https://example.test/merged.bin\","
        "\"merged_sha256\":\"def\",\"merged_size\":456}";
    auto manifest = ParseFirmwareManifest(json);
    assert(manifest.has_value());
    assert(manifest->hardware == "sticks3");
    assert(manifest->version == "0.2.3");
    assert(manifest->ota_size == 123);
    assert(FirmwareVersion::IsOlderThan("0.2.2", "0.2.3"));
    assert(FirmwareVersion::IsOlderThan("0.2.3-beta", "0.2.3"));
    assert(!FirmwareVersion::IsOlderThan("0.2.3", "0.2.3-beta"));
    assert(IsFirmwareHardwareCompatible("sticks3", "0.1.2", "stick_s3"));
    assert(IsFirmwareHardwareCompatible("", "0.1.2", "stick_s3"));
    assert(IsFirmwareHardwareCompatible("", "", "stick_s3"));
}

void TestFirmwareLinuxAppVersionRequirement() {
    const std::string required_fields =
        R"("hardware":"sticks3","version":"1.0.0","ota_url":"https://example.test/ota.bin",)"
        R"("ota_sha256":"abc","ota_size":123)";
    const auto unrestricted = ParseFirmwareManifest("{" + required_fields + "}");
    assert(unrestricted && unrestricted->SupportsLinuxAppVersion(""));
    const auto other_platform = ParseFirmwareManifest(
        "{" + required_fields + R"(,"minimum_app_versions":{"macos":"0.4.0"}})");
    assert(other_platform && other_platform->SupportsLinuxAppVersion("0.1.0"));
    const auto restricted = ParseFirmwareManifest(
        "{" + required_fields + R"(,"minimum_app_versions":{"linux":"0.4.0"}})");
    assert(restricted && restricted->minimum_linux_app_version == "0.4.0");
    assert(!restricted->SupportsLinuxAppVersion("0.3.9"));
    assert(!restricted->SupportsLinuxAppVersion("0.4.0-beta"));
    assert(restricted->SupportsLinuxAppVersion("0.4.0"));
    assert(restricted->SupportsLinuxAppVersion("0.4.1"));
    assert(!ParseFirmwareManifest(
        "{" + required_fields + R"(,"minimum_app_versions":{"linux":"invalid"}})"));
}

void TestCoordinatorRequiresInputProtocolOnEachConnection() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    ble_ptr->announce_v2 = false;
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble),
                                      std::make_unique<FakeAsrClient>(), &ui, &input);
    coordinator.Start();

    ble_ptr->AnnounceV2("5A74", false);
    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    assert(ui.show_listening_count == 0);

    ble_ptr->AnnounceV2("5A74", true);
    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    assert(ui.show_listening_count == 1);

    ble_ptr->on_connection_change({});
    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 1));
    assert(ui.show_listening_count == 1);
}

void TestCoordinatorCancelsShortPrimaryPress() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->output_sequence.clear();
    auto start = AudioStartFrame();
    auto data = AudioDataFrame(1, 1);
    data.timestamp_ms = start.timestamp_ms + 60;
    auto end = EmptyEndFrame(1, 2);
    end.timestamp_ms = start.timestamp_ms + 155;
    ble_ptr->on_audio_frame("5A74", start);
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", data);
    ble_ptr->on_audio_frame("5A74", end);

    assert((ble_ptr->output_sequence == std::vector<std::string>{
        "window_start", "recording", "idle", "window_stop"}));
    assert(!asr_ptr->started);
    assert(asr_ptr->cancelled);
    assert(ui.show_listening_count == 1);
    assert(ui.hide_overlay_count == 1);
    assert(HasDisplayScene(*ble_ptr, "recording", "5A74"));
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));

    asr_ptr->cancelled = false;
    ble_ptr->on_audio_frame("5A74", start);
    ble_ptr->on_button_event("5A74", "primary", false, start.timestamp_ms - 1);
    assert(asr_ptr->cancelled);
    assert(!asr_ptr->started);
}

void TestCoordinatorPrimaryDuringFinalizingRefreshesThinking() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    // The SF32 can deliver an entire utterance in one connection event.
    auto start = AudioStartFrame(1, 0);
    start.timestamp_ms = UINT32_MAX - 199;
    auto data = AudioDataFrame(1, 1);
    data.timestamp_ms = start.timestamp_ms;
    auto end = EmptyEndFrame(1, 2);
    end.timestamp_ms = start.timestamp_ms + 706;
    ble_ptr->on_audio_frame("5A74", start);
    ble_ptr->on_audio_frame("5A74", data);
    ble_ptr->on_audio_frame("5A74", end);
    assert(asr_ptr->started);
    assert(asr_ptr->last_chunk_was_final);

    const auto before = ble_ptr->sent_displays.size();
    ble_ptr->on_button_event("5A74", "primary", true, 1600);

    assert(ble_ptr->sent_displays.size() == before + 1);
    assert(ble_ptr->sent_displays.back().scene == "busy");
    assert(ble_ptr->sent_displays.back().device_id == std::optional<std::string>("5A74"));
}

void TestCoordinatorRecoversWhenAudioEndIsMissing() {
    for (const auto mode : {InteractionMode::kHoldToTalk, InteractionMode::kClickToTalk}) {
        auto config = AppConfig::Defaults();
        config.interaction_mode = mode;
        auto ble = std::make_unique<FakeBleCentral>();
        auto* ble_ptr = ble.get();
        auto asr = std::make_unique<FakeAsrClient>();
        auto* asr_ptr = asr.get();
        FakeUi ui;
        FakeInputInjector input;
        VoiceStickCoordinator coordinator(config, std::move(ble), std::move(asr), &ui, &input);
        coordinator.Start();

        auto* context = g_main_context_default();
        assert(g_main_context_acquire(context));
        auto start = AudioStartFrame(1, 0);
        start.timestamp_ms = 1000;
        auto audio = AudioDataFrame(1, 1);
        audio.timestamp_ms = 1600;
        ble_ptr->on_button_event("5A74", "primary", true, 1000);
        ble_ptr->on_audio_frame("5A74", start);
        if (mode == InteractionMode::kClickToTalk) {
            ble_ptr->on_button_event("5A74", "primary", false, 1010);
        }
        ble_ptr->on_audio_frame("5A74", audio);
        assert(asr_ptr->started);
        assert(!asr_ptr->last_chunk_was_final);
        ble_ptr->on_button_event("5A74", "primary", mode == InteractionMode::kClickToTalk, 1700);
        assert(ui.statuses.back() == "Processing");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (!asr_ptr->last_chunk_was_final && std::chrono::steady_clock::now() < deadline) {
            g_main_context_iteration(context, FALSE);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        g_main_context_release(context);
        assert(asr_ptr->last_chunk_was_final);
        const auto sent_chunks = asr_ptr->sent_chunks;
        ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
        assert(asr_ptr->sent_chunks == sent_chunks);

        asr_ptr->on_error("ASR timeout", "");
        assert(!ui.errors.empty());
        ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 3));
        assert(ui.show_listening_count == 2);
        ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 4));
        assert(ui.show_listening_count == 3);
    }
}

void TestCoordinatorSecondaryCancelsFinalizing() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));

    ble_ptr->on_button_event("5A74", "secondary", true, 1000);
    ble_ptr->on_button_event("5A74", "secondary", false, 1100);

    assert(asr_ptr->cancelled);
    assert(ui.hide_overlay_count == 1);
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));
}

void TestCoordinatorAcceptsAudioFramesUntilEnd() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 2));
    assert(asr_ptr->started);
    assert(!asr_ptr->last_chunk_was_final);

    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 3));
    assert(asr_ptr->sent_chunks >= 3);
    assert(asr_ptr->last_chunk_was_final);
}

void TestCoordinatorPrimaryPausesPendingConfirmation() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    assert((ble_ptr->voice_windows.back() == std::pair<std::string, bool>{"5A74", true}));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    asr_ptr->on_final(AsrFinalResult{"hello", false});

    assert(!ble_ptr->stopped_audio_in.empty() && ble_ptr->stopped_audio_in.back() == "5A74");
    assert((ble_ptr->voice_windows.back() == std::pair<std::string, bool>{"5A74", true}));
    const auto previous_countdown = ui.final_countdown_completion;
    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 3));
    assert(ui.paused_finals.empty());
    ble_ptr->on_button_event("5A74", "primary", true, 2000);
    assert(ble_ptr->confirmation_presses.size() == 1 && ble_ptr->confirmation_presses.back() == "5A74");
    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 4));
    previous_countdown();
    assert(input.pasted_text.empty());

    assert(ui.final_countdowns.size() == 1);
    assert(ui.final_countdowns.back() == "hello");
    assert((ble_ptr->voice_windows.back() == std::pair<std::string, bool>{"5A74", true}));
    assert(ui.paused_finals.size() == 1);
    assert(ui.paused_finals.back() == "hello");
    assert(ble_ptr->sent_displays.back().scene == "confirmation");
    ble_ptr->on_button_event("5A74", "primary", false, 2100);
    ble_ptr->on_button_event("5A74", "primary", true, 2400);
    assert(ble_ptr->confirmation_presses.size() == 2 && ble_ptr->confirmation_presses.back() == "5A74");
    assert(input.pasted_text == "hello");
    assert((ble_ptr->voice_windows.back() == std::pair<std::string, bool>{"5A74", false}));
}

void TestCoordinatorZeroCountdownHidesOverlayAndPastes() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    AppConfig config = AppConfig::Defaults();
    config.confirmation_countdown_ms = 0;
    VoiceStickCoordinator coordinator(config, std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    const int hides_before = ui.hide_overlay_count;
    asr_ptr->on_final(AsrFinalResult{"hello", false});

    assert(ui.final_countdowns.empty());
    assert(ui.hide_overlay_count > hides_before);
    assert(input.pasted_text == "hello");
}

void TestCoordinatorDisconnectDuringRecordingPausesConfirmation() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->connected_device_ids.erase("5A74");
    ble_ptr->on_connection_change({});
    asr_ptr->on_final(AsrFinalResult{"hello", false});

    assert(ui.paused_finals.size() == 1);
    assert(ui.paused_finals.back() == "hello");
    assert(ui.final_countdowns.empty());
    assert(input.pasted_text.empty());
}

void TestCoordinatorOtherDeviceDuringRecordingGetsReady() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));

    const auto before = ble_ptr->sent_displays.size();
    ble_ptr->on_audio_frame("6B85", AudioStartFrame(2, 0));

    assert(ble_ptr->sent_displays.size() == before + 1);
    assert(ble_ptr->sent_displays.back().scene == "idle");
    assert(ble_ptr->sent_displays.back().device_id == std::optional<std::string>("6B85"));
}

void TestCoordinatorSubtitleOutputSkipsPaste() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto primary_asr = std::make_unique<FakeAsrClient>();
    FakeAsrClient* subtitle_asr_ptr = nullptr;
    FakeUi ui;
    FakeInputInjector input;
    AppConfig config = AppConfig::Defaults();
    config.default_output_profile.target = OutputTarget::kSubtitle;
    config.interaction_mode = InteractionMode::kClickToTalk;
    config.device_theme_colors["5A74"] = OverlayThemeColor::kBlue;
    VoiceStickCoordinator coordinator(
        config,
        std::move(ble),
        std::move(primary_asr),
        &ui,
        &input,
        [&](const AppConfig&) {
            auto asr = std::make_unique<FakeAsrClient>();
            subtitle_asr_ptr = asr.get();
            return asr;
        });
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    assert(subtitle_asr_ptr != nullptr);
    assert(!subtitle_asr_ptr->started);
    subtitle_asr_ptr->on_partial("early subtitle");
    assert(!ui.partials.empty());
    assert(ui.partials.back() == "early subtitle");
    assert(ble_ptr->sent_displays.back().text != "early subtitle");
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    assert(subtitle_asr_ptr->started);
    assert(subtitle_asr_ptr->last_options.show_utterances);
    assert(subtitle_asr_ptr->last_options.result_type == AsrResultType::kSingle);
    subtitle_asr_ptr->on_partial("interim subtitle");
    assert(!ui.partials.empty());
    assert(ui.partials.back() == "interim subtitle");
    subtitle_asr_ptr->on_final(AsrFinalResult{"hello subtitle", false});

    assert(input.pasted_text.empty());
    assert(!ui.subtitles.empty());
    assert(ui.subtitles.back() == "5A74:hello subtitle:blue");
    assert(ui.hide_overlay_count > 0);
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));
}

void TestCoordinatorSubtitleFinalDoesNotBlockNextSession() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto primary_asr = std::make_unique<FakeAsrClient>();
    std::vector<FakeAsrClient*> subtitle_asrs;
    FakeUi ui;
    FakeInputInjector input;
    AppConfig config = AppConfig::Defaults();
    config.default_output_profile.target = OutputTarget::kSubtitle;
    config.interaction_mode = InteractionMode::kHoldToTalk;
    config.device_theme_colors["5A74"] = OverlayThemeColor::kBlue;
    VoiceStickCoordinator coordinator(
        config,
        std::move(ble),
        std::move(primary_asr),
        &ui,
        &input,
        [&](const AppConfig&) {
            auto asr = std::make_unique<FakeAsrClient>();
            subtitle_asrs.push_back(asr.get());
            return asr;
        });
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    assert(subtitle_asrs.size() == 1);
    assert(subtitle_asrs[0]->started);
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));

    const auto idle_count_after_first_release = std::count_if(
        ble_ptr->sent_displays.begin(), ble_ptr->sent_displays.end(), [](const SentDisplay& sent) {
            return sent.scene == "idle" && sent.device_id == std::optional<std::string>("5A74");
        });

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 3));
    assert(subtitle_asrs.size() == 2);
    assert(ble_ptr->sent_displays.back().scene == "recording");

    subtitle_asrs[0]->on_final(AsrFinalResult{"first late subtitle", false});
    assert(!ui.subtitles.empty());
    assert(ui.subtitles.back() == "5A74:first late subtitle:blue");
    const auto idle_count_after_late_final = std::count_if(
        ble_ptr->sent_displays.begin(), ble_ptr->sent_displays.end(), [](const SentDisplay& sent) {
            return sent.scene == "idle" && sent.device_id == std::optional<std::string>("5A74");
        });
    assert(idle_count_after_late_final == idle_count_after_first_release);
}

void TestCoordinatorShortSubtitleEndReturnsReady() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto primary_asr = std::make_unique<FakeAsrClient>();
    FakeUi ui;
    FakeInputInjector input;
    AppConfig config = AppConfig::Defaults();
    config.default_output_profile.target = OutputTarget::kSubtitle;
    config.interaction_mode = InteractionMode::kHoldToTalk;
    VoiceStickCoordinator coordinator(
        config,
        std::move(ble),
        std::move(primary_asr),
        &ui,
        &input,
        [](const AppConfig&) {
            return std::make_unique<FakeAsrClient>();
        });
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    assert(ble_ptr->sent_displays.back().scene == "recording");
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 1));

    assert(ui.hide_overlay_count > 0);
    assert(!ui.statuses.empty());
    assert(ui.statuses.back() == "Ready");
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));
}

void TestCoordinatorMainPartialSentToDeviceOnlyAfterFinalAudio() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    asr_ptr->on_partial("early");
    assert(!ui.partials.empty());
    assert(ui.partials.back() == "early");
    assert(ble_ptr->sent_displays.back().text != "early");

    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    asr_ptr->on_partial("late");

    assert(ble_ptr->sent_displays.back().scene == "busy");
    assert(ble_ptr->sent_displays.back().text == "late");
}

void TestCoordinatorShowsDetailedAsrStartError() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    asr_ptr->start_result = false;
    asr_ptr->start_error = "Missing ASR API key";
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));

    assert(!ui.errors.empty());
    assert(ui.errors.back() == "Missing ASR API key");
    assert(HasDisplayText(*ble_ptr, "error", "Missing ASR API key", "5A74"));
}

void TestCoordinatorCloudUpgradeRecoversDeviceAfterAsrError() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    asr_ptr->on_error("ASR 44002: VoiceStick Cloud API key is invalid.", "");
    asr_ptr->on_upgrade_url("https://example.test/upgrade",
                            "ASR 44002: VoiceStick Cloud API key is invalid.");

    assert(HasDisplayText(*ble_ptr, "error", "ASR 44002: VoiceStick Cloud API key is invalid.", "5A74"));
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));
    assert(!ui.cloud_upgrades.empty());
}

void TestBleProtocolOtaChunkSizeAndImuCapabilities() {
    assert(!BleProtocol::OtaChunkSize(12).has_value());
    assert(BleProtocol::OtaChunkSize(172) == std::optional<std::size_t>(160));
    assert(BleProtocol::OtaChunkSize(512) == std::optional<std::size_t>(244));

    const auto renew = BleProtocol::RpcStreamRenewNotification(7);
    assert(renew.find("\"id\"") == std::string::npos);
    assert(renew.find("\"stream.renew\"") != std::string::npos);
    assert(renew.find("\"stream_id\":7") != std::string::npos);

    const auto rpc = BleProtocol::ParseControlMessage(
        R"({"id":1,"result":{"protocol_version":2,"hardware":"magiclick_2p5","firmware_version":"0.5.1",)"
        R"("buttons":["primary"],)"
        R"("ota":{"max_chunk_bytes":244,"window_bytes":4096},)"
        R"("streams":{"imu":{"channels":["accel","gyro"],"rates_hz":[50,100],"accel_lsb_per_g":4096,"gyro_lsb_per_dps":16.4,"max_lease_ms":5000}},)"
        R"("battery":{"percent":82,"charging":true,"usb_powered":true}}})");
    assert(rpc && rpc->rpc_response.device_info);
    const auto& info = *rpc->rpc_response.device_info;
    assert(info.ota && info.ota->max_chunk_bytes == 244 && info.ota->window_bytes == 4096);
    assert(info.imu && info.imu->has_accel && info.imu->has_gyro);
    assert(!info.imu->UsesStandardCoordinateFrame());
    assert((info.imu->rates_hz == std::vector<std::uint32_t>{50, 100}));
    assert(info.imu->max_lease_ms == 5000);
    assert(info.battery && info.battery->percent == 82 && info.battery->charging);

    const auto rpc_handheld = BleProtocol::ParseControlMessage(
        R"({"id":2,"result":{"protocol_version":2,"hardware":"voicestick_sf32","firmware_version":"0.6.11",)"
        R"("streams":{"imu":{"channels":["accel","gyro"],"coordinate_frame":"right_up_front","rates_hz":[50,100],"accel_lsb_per_g":8192,"gyro_lsb_per_dps":16.384,"max_lease_ms":5000}}}})");
    assert(rpc_handheld && rpc_handheld->rpc_response.device_info && rpc_handheld->rpc_response.device_info->imu);
    assert(rpc_handheld->rpc_response.device_info->imu->UsesStandardCoordinateFrame());

    ImuStreamFrame legacy_frame;
    legacy_frame.ax = -8192;
    legacy_frame.ay = 1200;
    legacy_frame.az = 300;
    legacy_frame.gx = std::numeric_limits<std::int16_t>::min();
    legacy_frame.gy = 500;
    legacy_frame.gz = -40;
    legacy_frame.NormalizeFromLegacyStickS3();
    assert(legacy_frame.ax == 1200 && legacy_frame.ay == 8192 && legacy_frame.az == 300);
    assert(*legacy_frame.gx == 500 && *legacy_frame.gy == std::numeric_limits<std::int16_t>::max() && *legacy_frame.gz == -40);
}

void TestAppConfigConfirmationModesAndReminders() {
    AppConfig config = AppConfig::Defaults();
    config.paired_device_ids = {"5A74"};
    config.confirmation_countdown_ms = AppConfig::kManualConfirmationCountdownMs;
    config.RecordFirmwareUpdateReminder("5A74", "0.5.1");
    config.Save();

    AppConfig loaded = AppConfig::Load();
    assert(loaded.confirmation_countdown_ms == AppConfig::kManualConfirmationCountdownMs);
    assert(loaded.RemindedFirmwareVersion("5A74") == "0.5.1");

    const auto toggled = loaded.ToggleDeviceTranslation("5A74");
    assert(toggled.transform == TextTransform::kTranslate);
    const auto toggled_back = loaded.ToggleDeviceTranslation("5A74");
    assert(toggled_back.transform == TextTransform::kOriginal);

    loaded.confirmation_countdown_ms = 15000;
    loaded.Save();
    assert(AppConfig::Load().confirmation_countdown_ms == 15000);
}

void TestCoordinatorAsrErrorKeepsPartialText() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));

    asr_ptr->on_error("ASR connection closed", "partial transcript");
    asr_ptr->on_upgrade_url("https://example.test/upgrade", "quota");

    assert(ui.errors.empty());
    assert(ui.cloud_upgrades.empty());
    assert(ui.paused_finals.size() == 1 && ui.paused_finals.back() == "partial transcript");
    assert(ui.has_recoverable_input_set);
    assert(!ui.statuses.empty() && ui.statuses.back() == "Awaiting confirmation");
}

void TestCoordinatorManualConfirmationAndSendFailureRecovery() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    input.paste_result = false;
    AppConfig config = AppConfig::Defaults();
    config.confirmation_countdown_ms = AppConfig::kManualConfirmationCountdownMs;
    config.auto_enter = true;
    VoiceStickCoordinator coordinator(config, std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    asr_ptr->on_final(AsrFinalResult{"draft", false});

    assert(ui.final_countdowns.empty());
    assert(ui.paused_finals.size() == 1 && ui.paused_finals.back() == "draft");
    const auto id1 = ui.last_confirmation_id;
    assert(id1 > 0);

    coordinator.ConfirmPendingPaste(id1, "edited draft", false);
    assert(ui.send_failure_count == 1);
    const auto id2 = ui.last_confirmation_id;
    assert(id2 > id1);

    input.paste_result = true;
    coordinator.ConfirmPendingPaste(id2, "edited draft", true);
    assert(input.pasted_text == "edited draft");
    assert(!input.pasted_enter);
}

void TestCoordinatorShakeCancelDuringPausedConfirmation() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    ble_ptr->announce_v2 = false;
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    AppConfig config = AppConfig::Defaults();
    config.confirmation_countdown_ms = 1000;
    VoiceStickCoordinator coordinator(config, std::move(ble), std::move(asr), &ui, &input);
    coordinator.Start();
    ble_ptr->AnnounceV2("5A74", true, true, "magiclick_2p5");

    ble_ptr->on_audio_frame("5A74", AudioStartFrame(1, 0));
    ble_ptr->on_audio_frame("5A74", AudioDataFrame(1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(520));
    ble_ptr->on_audio_frame("5A74", EmptyEndFrame(1, 2));
    assert(ble_ptr->started_imu.empty());
    asr_ptr->on_final(AsrFinalResult{"shake me", false});
    assert(ui.paused_finals.empty());
    assert(ble_ptr->started_imu.empty());
    auto send_imu = [&](std::uint32_t ts_ms, std::int16_t ax) {
        ImuStreamFrame f;
        f.stream_id = 3;
        f.timestamp_ms = ts_ms;
        f.ax = ax;
        ble_ptr->on_imu_frame("5A74", f);
    };
    // Three strong, alternating changes during the countdown must not cancel.
    send_imu(1000, 0);
    send_imu(1020, 3200);
    send_imu(1080, -3200);
    send_imu(1140, 3200);
    assert(ble_ptr->stopped_imu.empty());
    ble_ptr->on_button_event("5A74", "primary", true, 1200);
    assert(ui.paused_finals.size() == 1);
    assert(ui.last_confirmation_shortcuts.cancel == "Shake");
    assert(ble_ptr->started_imu.size() == 1 && ble_ptr->started_imu.front().first == "5A74");
    // A single bump and its return to rest must not cancel.
    send_imu(1220, 0);
    send_imu(1240, 3200);
    send_imu(1280, 0);
    send_imu(2020, 0);
    assert(ble_ptr->stopped_imu.empty());
    // Three turns with no wall-clock warmup after pausing.
    send_imu(2040, 3200);
    send_imu(2100, -3200);
    send_imu(2160, 3200);

    assert(!ble_ptr->stopped_imu.empty() && ble_ptr->stopped_imu.back() == "5A74");
    assert(ui.hide_overlay_count > 0);

    // Restoring and beginning to edit disables shake cancellation and clears the Shake shortcut.
    const auto hide_count_before_restore = ui.hide_overlay_count;
    assert(coordinator.RestoreLastInputConfirmation());
    assert(ui.last_confirmation_shortcuts.cancel == "Shake");
    const auto stopped_before_edit = ble_ptr->stopped_imu.size();
    coordinator.BeginEditingConfirmation(ui.last_confirmation_id);
    assert(ble_ptr->stopped_imu.size() == stopped_before_edit + 1 && ble_ptr->stopped_imu.back() == "5A74");
    assert(ui.last_confirmation_shortcuts.cancel.empty());
    send_imu(3000, 0);
    send_imu(3020, 3200);
    send_imu(3080, -3200);
    send_imu(3140, 3200);
    assert(ui.hide_overlay_count == hide_count_before_restore);

    // Dismissing after editing preserves the edited draft for the next restore.
    ui.current_confirmation_draft = "edited shake draft";
    coordinator.DismissPendingConfirmation(ui.last_confirmation_id);
    assert(ui.hide_overlay_count == hide_count_before_restore + 1);
    assert(coordinator.RestoreLastInputConfirmation());
    assert(ui.paused_finals.back() == "edited shake draft");
}

void TestCoordinatorSecondaryDoubleClickAndWraparound() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble),
                                      std::make_unique<FakeAsrClient>(), &ui, &input);
    std::vector<std::function<void()>> scheduled;
    coordinator.SetUiTimerScheduler([&](std::chrono::milliseconds, std::function<void()> fn) {
        scheduled.push_back(std::move(fn));
    });
    std::vector<std::string> toggled;
    coordinator.on_toggle_translation_mode = [&](const std::string& id) {
        toggled.push_back(id);
    };
    coordinator.Start();

    // Double-click across 32-bit wraparound boundary
    ble_ptr->on_button_event("5A74", "secondary", true, 0xFFFFFFE0u);
    ble_ptr->on_button_event("5A74", "secondary", false, 0xFFFFFFF0u);
    ble_ptr->on_button_event("5A74", "secondary", true, 0x00000020u);
    ble_ptr->on_button_event("5A74", "secondary", false, 0x00000040u);
    assert((toggled == std::vector<std::string>{"5A74"}));
    for (auto& fn : scheduled) fn();
    assert(ui.paused_finals.empty());
}

void TestCoordinatorBatteryAndFirmwareRequirementAndShortcuts() {
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    ble_ptr->announce_v2 = false;
    FakeUi ui;
    FakeInputInjector input;
    VoiceStickCoordinator coordinator(AppConfig::Defaults(), std::move(ble),
                                      std::make_unique<FakeAsrClient>(), &ui, &input);
    coordinator.Start();

    ble_ptr->AnnounceV2("5A74", false);
    assert(!ui.shown_firmware_requirements.empty() && ui.shown_firmware_requirements.back() == "5A74");

    ble_ptr->AnnounceV2("5A74", true);
    assert(!ui.hidden_firmware_requirements.empty() && ui.hidden_firmware_requirements.back() == "5A74");

    ble_ptr->on_battery_changed("5A74", DeviceBatteryStatus{77, true, true});
    assert(!ui.battery_updates.empty() && ui.battery_updates.back().first == "5A74");
    assert(ui.battery_updates.back().second && ui.battery_updates.back().second->percent == 77);

    ble_ptr->connected_device_ids.erase("5A74");
    ble_ptr->on_connection_change({});
    assert(ui.battery_updates.back().first == "5A74" && !ui.battery_updates.back().second.has_value());

    const auto c3 = ConfirmationShortcuts::ForDevice("voicestick_c3", {"primary", "secondary"});
    assert(c3.cancel == "Side" && c3.send == "Main");
    const auto mc = ConfirmationShortcuts::ForDevice("magiclick_2p5", {"primary"});
    assert(mc.cancel == "Shake" && mc.send == "Main");
    const auto mc_editing = ConfirmationShortcuts::ForDevice("magiclick_2p5", {"primary"}, false);
    assert(mc_editing.cancel.empty() && mc_editing.send == "Main");
    const auto s3_editing = ConfirmationShortcuts::ForDevice("stick_s3", {"primary", "secondary"}, false);
    assert(s3_editing.cancel == "Side" && s3_editing.send == "Main");
}

void TestMotionInputAndBridgeProtocol() {
    // Origin normalization and trust rules
    assert(NormalizeMotionOrigin("HTTPS://78.GitHub.io/voicestick-games/") == "https://78.github.io");
    assert(NormalizeMotionOrigin("http://127.0.0.1:47891/index.html") == "http://127.0.0.1:47891");
    assert(NormalizeMotionOrigin("http://localhost:8080") == "http://localhost:8080");
    assert(NormalizeMotionOrigin("null").empty());
    assert(IsStructurallyValidMotionOrigin(""));
    assert(IsStructurallyValidMotionOrigin("https://78.github.io"));
    assert(!IsStructurallyValidMotionOrigin("file://local"));
    assert(IsLoopbackMotionOrigin("http://127.0.0.1:47891"));
    assert(IsLoopbackMotionOrigin("http://localhost:3000"));
    assert(!IsLoopbackMotionOrigin("https://78.github.io"));

    // MotionUuid + 36-byte MotionWire binary sample
    const auto uuid1 = MotionUuidForDevice("5A74");
    const auto uuid2 = MotionUuidForDevice("5A74");
    assert(uuid1 == uuid2 && uuid1.text.size() == 36);
    const auto parsed_uuid = ParseMotionUuid(uuid1.text);
    assert(parsed_uuid.has_value() && *parsed_uuid == uuid1);

    ImuStreamFrame imu;
    imu.seq = 42;
    imu.timestamp_ms = 123456;
    imu.ax = 100;
    imu.ay = -200;
    imu.az = 4096;
    imu.gx = 500;
    imu.gy = -600;
    imu.gz = 700;
    const auto wire = EncodeMotionWireSample(imu, uuid1.bytes);
    assert(wire.has_value() && wire->size() == 36);
    assert((*wire)[0] == 0x01 && (*wire)[1] == 0x11);
    assert(ReadLe16(std::span(*wire).subspan(2, 2)) == 42);
    assert(ReadLe32(std::span(*wire).subspan(4, 4)) == 123456);
    assert(static_cast<std::int16_t>(ReadLe16(std::span(*wire).subspan(8, 2))) == 100);
    assert(static_cast<std::int16_t>(ReadLe16(std::span(*wire).subspan(18, 2))) == 700);
    assert(std::equal(uuid1.bytes.begin(), uuid1.bytes.end(), wire->begin() + 20));

    // SwingProbeDetector: quiet >= 100ms then sustained turn >= 135 dps for >= 30ms
    SwingProbeDetector probe;
    assert(!probe.Sample(0, 0, 0, 16.4, 1'000'000));
    assert(!probe.Sample(0, 0, 0, 16.4, 1'060'000));
    assert(!probe.Sample(0, 0, 0, 16.4, 1'120'000)); // now armed
    assert(!probe.Sample(3000, 0, 0, 16.4, 1'140'000)); // ~183 dps, 0ms duration
    assert(probe.Sample(3000, 0, 0, 16.4, 1'180'000));  // 40ms >= 30ms -> triggered!

    // SwingJoin sequential two-hand binding
    SwingJoin join({MotionRole::kLeftHand, MotionRole::kRightHand});
    const auto u_left = MotionUuidForDevice("1111").text;
    const auto u_right = MotionUuidForDevice("2222").text;
    const std::set<std::string> avail{u_left, u_right};
    join.Update(avail, false, 10.0);
    assert(join.Prompt().phase == SwingPromptPhase::kListening);
    assert(join.Prompt().role == MotionRole::kLeftHand);
    assert(join.Report(u_left, join.Token(), 10.1));
    join.Update(avail, false, 10.5);
    assert(join.Prompt().phase == SwingPromptPhase::kListening);
    assert(join.Prompt().role == MotionRole::kRightHand);
    assert(join.Report(u_right, join.Token(), 10.6));
    join.Update(avail, false, 11.0);
    assert(join.Prompt().phase == SwingPromptPhase::kJoined);
    assert(join.Chosen().at("leftHand") == u_left);
    assert(join.Chosen().at("rightHand") == u_right);

    // MotionBindings + JSON request/roster roundtrip
    MotionDevice d1{"5A74", uuid1, "VS-5A74", 16.4, true};
    auto req = ParseMotionInputRequest("{\"roles\":[\"racket\"],\"swingToJoin\":true}");
    assert(req.has_value() && req->roles.size() == 1 && req->swing_to_join == true);
    MotionBindings bindings;
    assert(bindings.Apply(*req, {d1}));
    assert(bindings.Assignments().empty());

    auto assign_req = ParseMotionInputRequest(
        "{\"roles\":[\"racket\"],\"assignments\":{\"racket\":\"" + uuid1.text + "\"}}");
    assert(assign_req.has_value());
    assert(bindings.Apply(*assign_req, {d1}));
    assert(bindings.RoleForUuid(uuid1.text) == MotionRole::kRacket);

    // Authorized motion origins persistence in config.toml
    AppConfig cfg = AppConfig::Defaults();
    cfg.AddAuthorizedMotionOrigin("https://78.github.io");
    cfg.AddAuthorizedMotionOrigin("https://78.github.io");
    cfg.Save();
    AppConfig reloaded = AppConfig::Load();
    assert(reloaded.authorized_motion_origins.size() == 1);
    assert(reloaded.authorized_motion_origins[0] == "https://78.github.io");
    reloaded.ClearAuthorizedMotionOrigins();
    reloaded.Save();
    assert(AppConfig::Load().authorized_motion_origins.empty());
}

void TestDisplayPowerControlAndScreenOffConfig() {
    // BLE protocol: display.power_control requires output == "lcd"
    const auto lcd_rpc = BleProtocol::ParseControlMessage(
        R"({"id":1,"result":{"protocol_version":2,"hardware":"m5stack_stick_s3","firmware_version":"0.7.0",)"
        R"("display":{"scenes":["idle","recording"],"output":"lcd","power_control":true}}})");
    assert(lcd_rpc && lcd_rpc->rpc_response.device_info);
    assert(lcd_rpc->rpc_response.device_info->SupportsDisplayPowerControl());

    const auto rgb_rpc = BleProtocol::ParseControlMessage(
        R"({"id":2,"result":{"protocol_version":2,"hardware":"voicestick_c3","firmware_version":"0.7.0",)"
        R"("display":{"scenes":["idle"],"output":"rgb","power_control":true}}})");
    assert(rgb_rpc && rgb_rpc->rpc_response.device_info);
    assert(!rgb_rpc->rpc_response.device_info->SupportsDisplayPowerControl());

    const auto set_off = BleProtocol::RpcDisplaySetPower(7, false);
    assert(set_off == R"({"id":7,"method":"display.set_power","params":{"enabled":false}})");
    const auto set_on = BleProtocol::RpcDisplaySetPower(8, true);
    assert(set_on == R"({"id":8,"method":"display.set_power","params":{"enabled":true}})");

    const auto haptic = BleProtocol::RpcOutputSetHapticNotification(0.8, 12, 170, 1);
    assert(haptic.find("\"id\"") == std::string::npos);
    assert(haptic.find("\"method\":\"output.set\"") != std::string::npos);
    assert(haptic.find("\"kind\":\"haptic\"") != std::string::npos);
    assert(haptic.find("\"duration_ms\":12") != std::string::npos);
    assert(haptic.find("\"freq_hz\":170") != std::string::npos);
    assert(haptic.find("\"brake\":1") != std::string::npos);

    const auto haptic_clamped = BleProtocol::RpcOutputSetHapticNotification(2.5, 5000, 10, 99);
    assert(haptic_clamped.find("\"intensity\":1") != std::string::npos);
    assert(haptic_clamped.find("\"duration_ms\":2000") != std::string::npos);
    assert(haptic_clamped.find("\"freq_hz\":50") != std::string::npos);
    assert(haptic_clamped.find("\"brake\":10") != std::string::npos);

    // AppConfig persistence and forget cleanup
    AppConfig cfg = AppConfig::Defaults();
    cfg.paired_device_ids = {"5A74", "6B85"};
    cfg.device_screen_off_ids = {"5A74"};
    cfg.Save();
    AppConfig loaded = AppConfig::Load();
    assert(loaded.IsDeviceScreenOff(std::optional<std::string>("5a74")));
    assert(!loaded.IsDeviceScreenOff(std::optional<std::string>("6B85")));
    loaded.RemovePairedDevice("5A74");
    assert(!AppConfig::Load().IsDeviceScreenOff(std::optional<std::string>("5A74")));

    // Coordinator applies screen-off on ready, updates on config change, restores scene on wake
    auto ble = std::make_unique<FakeBleCentral>();
    auto* ble_ptr = ble.get();
    FakeUi ui;
    FakeInputInjector input;
    AppConfig coord_cfg = AppConfig::Defaults();
    coord_cfg.paired_device_ids = {"5A74", "6B85"};
    coord_cfg.device_screen_off_ids = {"5A74"};
    VoiceStickCoordinator coordinator(coord_cfg, std::move(ble),
                                      std::make_unique<FakeAsrClient>(), &ui, &input);
    coordinator.Start();

    bool saw_5a74_off = false;
    bool saw_6b85_on = false;
    for (const auto& [dev, enabled] : ble_ptr->display_power_calls) {
        if (dev == std::optional<std::string>("5A74") && !enabled) saw_5a74_off = true;
        if (dev == std::optional<std::string>("6B85") && enabled) saw_6b85_on = true;
    }
    assert(saw_5a74_off);
    assert(saw_6b85_on);

    ble_ptr->display_power_calls.clear();
    ble_ptr->sent_displays.clear();
    coord_cfg.device_screen_off_ids.erase("5A74");
    coordinator.UpdateConfig(coord_cfg);
    assert(!ble_ptr->display_power_calls.empty());
    assert(ble_ptr->display_power_calls.back().first == std::optional<std::string>("5A74"));
    assert(ble_ptr->display_power_calls.back().second == true);
    assert(HasDisplayScene(*ble_ptr, "idle", "5A74"));
}

void TestCoordinatorRearmsGestureMenuAfterPausedConfirmationAndImuClose() {
    auto ble = std::make_unique<FakeBleCentral>();
    ble->announce_v2 = false;
    auto* ble_ptr = ble.get();
    auto asr = std::make_unique<FakeAsrClient>();
    auto* asr_ptr = asr.get();
    FakeUi ui;
    FakeInputInjector input;
    AppConfig config = AppConfig::Defaults();
    config.voice_gesture_menu = true;
    config.confirmation_countdown_ms = -1;
    VoiceStickCoordinator coordinator(config, std::move(ble), std::move(asr), &ui, &input);
    coordinator.on_gesture_menu = [](GestureAction, double) {};
    coordinator.Start();

    DeviceInfoResult info;
    info.protocol_versions = {2};
    info.hardware = "voicestick_sf32";
    info.firmware_version = "0.7.0";
    info.buttons = {"primary", "secondary"};
    info.has_audio_in = true;
    info.has_display = true;
    DeviceImuCapabilities imu;
    imu.accel_lsb_per_g = 8192;
    imu.gyro_lsb_per_dps = 16.384;
    imu.has_accel = true;
    imu.has_gyro = true;
    imu.button_hold = true;
    imu.coordinate_frame = std::string(DeviceImuCapabilities::kStandardCoordinateFrame);
    imu.rates_hz = {50, 100};
    imu.max_rate_hz = 100;
    imu.max_lease_ms = 5000;
    info.imu = imu;
    ble_ptr->connected_device_ids.insert("AF33");
    ble_ptr->ready_device_ids.insert("AF33");
    ble_ptr->on_device_info("AF33", info);
    ble_ptr->on_device_ready("AF33", info);

    assert(!ble_ptr->started_imu_calls.empty());
    assert(ble_ptr->started_imu_calls.back().device_id == "AF33");
    assert(ble_ptr->started_imu_calls.back().include_gyro);
    assert(ble_ptr->started_imu_calls.back().hold);

    // Record and enter paused_confirmation, which supersedes button_hold with 3-axis shake cancel.
    ble_ptr->started_imu_calls.clear();
    ble_ptr->stopped_imu.clear();
    ble_ptr->on_button_event("AF33", "primary", true, 100);
    ble_ptr->on_audio_frame("AF33", AudioStreamFrame{1, 0x01, 0, 100, {1, 2, 3}});
    ble_ptr->on_audio_frame("AF33", AudioStreamFrame{1, 0x02, 1, 700, {4, 5, 6}});
    asr_ptr->on_final(AsrFinalResult{"hello", 0});
    assert(!ble_ptr->started_imu_calls.empty());
    assert(!ble_ptr->started_imu_calls.back().include_gyro);
    assert(!ble_ptr->started_imu_calls.back().hold);

    // Cancelling paused_confirmation stops shake cancel and must re-arm button_hold 6-axis IMU.
    ble_ptr->started_imu_calls.clear();
    ble_ptr->stopped_imu.clear();
    ble_ptr->on_button_event("AF33", "secondary", true, 900);
    ble_ptr->on_button_event("AF33", "secondary", false, 950);
    assert(!ble_ptr->stopped_imu.empty());
    assert(!ble_ptr->started_imu_calls.empty());
    assert(ble_ptr->started_imu_calls.back().device_id == "AF33");
    assert(ble_ptr->started_imu_calls.back().include_gyro);
    assert(ble_ptr->started_imu_calls.back().hold);

    // Unexpected IMU stream close while connected must also re-arm button_hold 6-axis IMU.
    ble_ptr->started_imu_calls.clear();
    ble_ptr->on_imu_closed("AF33");
    assert(!ble_ptr->started_imu_calls.empty());
    assert(ble_ptr->started_imu_calls.back().device_id == "AF33");
    assert(ble_ptr->started_imu_calls.back().include_gyro);
    assert(ble_ptr->started_imu_calls.back().hold);
}

} // namespace

int main() {
    char directory[] = "/tmp/voicestick-linux-tests-XXXXXX";
    if (!mkdtemp(directory) || setenv("XDG_CONFIG_HOME", directory, 1) != 0 ||
        setenv("XDG_DATA_HOME", directory, 1) != 0) return 1;
    TestLinuxAppUpdate();
    TestDeviceIds();
    TestAudioAndInputFrameParsingV2();
    TestControlParsingAndChunkingV2();
    TestOggMuxer();
    TestAsrProtocol();
    TestAppConfig();
    TestLLMRequestBody();
    TestFirmwareManifestParsingAndVersionCompare();
    TestFirmwareLinuxAppVersionRequirement();
    TestCoordinatorRequiresInputProtocolOnEachConnection();
    TestRapidTapControlQueue();
    TestLostAudioReplies();
    TestCoordinatorCancelsShortPrimaryPress();
    TestCoordinatorPrimaryDuringFinalizingRefreshesThinking();
    TestCoordinatorRecoversWhenAudioEndIsMissing();
    TestCoordinatorSecondaryCancelsFinalizing();
    TestCoordinatorAcceptsAudioFramesUntilEnd();
    TestCoordinatorPrimaryPausesPendingConfirmation();
    TestCoordinatorZeroCountdownHidesOverlayAndPastes();
    TestCoordinatorDisconnectDuringRecordingPausesConfirmation();
    TestCoordinatorOtherDeviceDuringRecordingGetsReady();
    TestCoordinatorSubtitleOutputSkipsPaste();
    TestCoordinatorSubtitleFinalDoesNotBlockNextSession();
    TestCoordinatorShortSubtitleEndReturnsReady();
    TestCoordinatorMainPartialSentToDeviceOnlyAfterFinalAudio();
    TestCoordinatorShowsDetailedAsrStartError();
    TestCoordinatorCloudUpgradeRecoversDeviceAfterAsrError();
    TestBleProtocolOtaChunkSizeAndImuCapabilities();
    TestAppConfigConfirmationModesAndReminders();
    TestCoordinatorAsrErrorKeepsPartialText();
    TestCoordinatorManualConfirmationAndSendFailureRecovery();
    TestCoordinatorShakeCancelDuringPausedConfirmation();
    TestCoordinatorSecondaryDoubleClickAndWraparound();
    TestCoordinatorBatteryAndFirmwareRequirementAndShortcuts();
    TestMotionInputAndBridgeProtocol();
    TestDisplayPowerControlAndScreenOffConfig();
    TestCoordinatorRearmsGestureMenuAfterPausedConfirmationAndImuClose();
    std::filesystem::remove_all(directory);
    return 0;
}

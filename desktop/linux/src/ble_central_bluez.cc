#include "ble_central_bluez.h"

#include "../../shared/audio_input_stream.h"
#include "../../shared/control_write_queue.h"
#include "log.h"
#include "ui_dispatch.h"

#include <gio/gio.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace voicestick {

namespace {

constexpr const char* kBluez = "org.bluez";
constexpr const char* kAdapterIface = "org.bluez.Adapter1";
constexpr const char* kDeviceIface = "org.bluez.Device1";
constexpr const char* kGattCharIface = "org.bluez.GattCharacteristic1";
constexpr const char* kServiceUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5100";
constexpr const char* kStreamTxUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5101";
constexpr const char* kControlTxUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5102";
constexpr const char* kControlRxUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5103";
constexpr const char* kOtaRxUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5104";
constexpr const char* kOtaStateUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5105";
constexpr const char* kPairingAdvUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5106";
constexpr const char* kReconnectAdvUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5107";
constexpr const char* kAuthorizedUuid = "8f2f0b84-6e6f-4b23-88f7-3a3ceafc5108";

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool UuidMatch(std::string_view left, std::string_view right) {
    return Lower(std::string(left)) == Lower(std::string(right));
}

std::uint64_t AddressToUint64(const std::string& address) {
    std::uint64_t value = 0;
    unsigned bytes[6] = {};
    if (std::sscanf(address.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x",
                    &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4], &bytes[5]) != 6) {
        return 0;
    }
    for (unsigned byte : bytes) {
        value = (value << 8) | byte;
    }
    return value;
}

std::string AddressFromUint64(std::uint64_t address) {
    char buf[18] = {};
    std::snprintf(buf, sizeof(buf), ":%02X:%02X:%02X:%02X:%02X:%02X",
                  static_cast<unsigned>((address >> 40) & 0xff),
                  static_cast<unsigned>((address >> 32) & 0xff),
                  static_cast<unsigned>((address >> 24) & 0xff),
                  static_cast<unsigned>((address >> 16) & 0xff),
                  static_cast<unsigned>((address >> 8) & 0xff),
                  static_cast<unsigned>(address & 0xff));
    return buf + 1;
}

GVariant* GetProperty(GDBusProxy* proxy, const char* name) {
    return g_dbus_proxy_get_cached_property(proxy, name);
}

std::string PropertyString(GDBusProxy* proxy, const char* name) {
    auto* value = GetProperty(proxy, name);
    if (!value) return {};
    const char* text = g_variant_get_string(value, nullptr);
    std::string result = text ? text : "";
    g_variant_unref(value);
    return result;
}

bool PropertyBool(GDBusProxy* proxy, const char* name) {
    auto* value = GetProperty(proxy, name);
    if (!value) return false;
    const bool result = g_variant_get_boolean(value);
    g_variant_unref(value);
    return result;
}

std::optional<int> PropertyOptionalInt16(GDBusProxy* proxy, const char* name) {
    auto* value = GetProperty(proxy, name);
    if (!value) return std::nullopt;
    const int result = g_variant_get_int16(value);
    g_variant_unref(value);
    return result;
}

std::vector<std::string> PropertyStringArray(GDBusProxy* proxy, const char* name) {
    std::vector<std::string> out;
    auto* value = GetProperty(proxy, name);
    if (!value) return out;
    GVariantIter iter;
    g_variant_iter_init(&iter, value);
    const gchar* item = nullptr;
    while (g_variant_iter_next(&iter, "&s", &item)) {
        if (item) out.emplace_back(item);
    }
    g_variant_unref(value);
    return out;
}

bool ContainsUuid(const std::vector<std::string>& uuids, const char* target) {
    return std::any_of(uuids.begin(), uuids.end(), [&](const std::string& uuid) {
        return UuidMatch(uuid, target);
    });
}

enum class PairingAdvertisement { None, Legacy, PairingWindow };

bool HasAdvertisingUpdate(GVariant* properties) {
    for (const char* field : {"RSSI", "AdvertisingFlags", "ManufacturerData", "ServiceData"}) {
        if (auto* value = g_variant_lookup_value(properties, field, nullptr)) {
            g_variant_unref(value);
            return true;
        }
    }
    return false;
}

bool IsConnectedVoiceStickBond(GDBusProxy* device) {
    return PropertyBool(device, "Connected") && PropertyBool(device, "Bonded") &&
           PropertyBool(device, "ServicesResolved") &&
           ContainsUuid(PropertyStringArray(device, "UUIDs"), kServiceUuid);
}

PairingAdvertisement GetPairingAdvertisement(GDBusProxy* device, int rssi) {
    if (rssi >= 0 || PropertyBool(device, "Connected")) return PairingAdvertisement::None;

    // BlueZ can retain the pairing UUID from an earlier scan while RSSI is
    // refreshed by reconnect advertisements. Those clear both GAP discoverable bits.
    if (auto* flags = GetProperty(device, "AdvertisingFlags")) {
        gsize length = 0;
        const auto* bytes = static_cast<const guint8*>(g_variant_get_fixed_array(flags, &length, 1));
        const bool non_discoverable = length > 0 && (bytes[0] & 0x03) == 0;
        g_variant_unref(flags);
        if (non_discoverable) return PairingAdvertisement::None;
    }
    const auto uuids = PropertyStringArray(device, "UUIDs");
    if (ContainsUuid(uuids, kPairingAdvUuid)) return PairingAdvertisement::PairingWindow;
    if (ContainsUuid(uuids, kServiceUuid) && !ContainsUuid(uuids, kReconnectAdvUuid))
        return PairingAdvertisement::Legacy;
    return PairingAdvertisement::None;
}

bool IsAuthOrBondError(std::string_view message) {
    const auto lower = Lower(std::string(message));
    return lower.find("authentication") != std::string::npos ||
           lower.find("encryption") != std::string::npos ||
           lower.find("notpermitted") != std::string::npos ||
           lower.find("not authorized") != std::string::npos ||
           lower.find("insufficient") != std::string::npos ||
           lower.find("key missing") != std::string::npos ||
           lower.find("pin or key") != std::string::npos ||
           lower.find("removed pairing") != std::string::npos ||
           lower.find("bonding") != std::string::npos;
}

GDBusProxy* MakeProxy(GDBusConnection* connection, const char* path, const char* iface) {
    GError* error = nullptr;
    auto* proxy = g_dbus_proxy_new_sync(connection, G_DBUS_PROXY_FLAGS_NONE, nullptr,
                                        kBluez, path, iface, nullptr, &error);
    if (error) {
        LogBle(std::string("proxy failed: ") + error->message);
        g_error_free(error);
    }
    return proxy;
}

bool CallWithError(GDBusProxy* proxy, const char* method, GVariant* args, std::string* error_out,
                   int timeout_ms = 15000) {
    GError* error = nullptr;
    auto* result = g_dbus_proxy_call_sync(proxy, method, args, G_DBUS_CALL_FLAGS_NONE,
                                          timeout_ms, nullptr, &error);
    if (error) {
        if (error_out) *error_out = error->message ? error->message : "";
        LogBle(std::string(method) + " failed: " + error->message);
        g_error_free(error);
        return false;
    }
    if (result) g_variant_unref(result);
    return true;
}

bool Call(GDBusProxy* proxy, const char* method, GVariant* args = nullptr) {
    return CallWithError(proxy, method, args, nullptr);
}

// The physical pairing button authorizes this VoiceStick. Register only for
// our outgoing Pair call; the desktop agent still handles other applications.
bool PairVoiceStick(GDBusProxy* device, std::string* error) {
    constexpr char path[] = "/me/voicestick/PairingAgent";
    constexpr char xml[] = "<node><interface name='org.bluez.Agent1'>"
        "<method name='Release'/><method name='Cancel'/>"
        "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
        "</interface></node>";
    static const GDBusInterfaceVTable handlers = {
        [](GDBusConnection*, const gchar* sender, const gchar*, const gchar*, const gchar* method,
           GVariant* args, GDBusMethodInvocation* reply, gpointer data) {
            auto* selected = G_DBUS_PROXY(data);
            gchar* bluez = g_dbus_proxy_get_name_owner(selected);
            bool allow = bluez && g_strcmp0(bluez, sender) == 0;
            g_free(bluez);
            if (g_str_equal(method, "RequestAuthorization")) {
                const gchar* peer = nullptr;
                g_variant_get(args, "(&o)", &peer);
                allow = allow && g_str_equal(peer, g_dbus_proxy_get_object_path(selected));
            }
            if (allow) g_dbus_method_invocation_return_value(reply, nullptr);
            else g_dbus_method_invocation_return_dbus_error(reply, "org.bluez.Error.Rejected",
                                                            "Device was not selected for pairing");
        }, nullptr, nullptr, {}
    };
    auto* conn = g_dbus_proxy_get_connection(device);
    auto* info = g_dbus_node_info_new_for_xml(xml, nullptr);
    auto id = g_dbus_connection_register_object(conn, path, info->interfaces[0], &handlers,
                                                g_object_ref(device), g_object_unref, nullptr);
    if (!id) g_object_unref(device);
    g_dbus_node_info_unref(info);
    auto* manager = id ? MakeProxy(conn, "/org/bluez", "org.bluez.AgentManager1") : nullptr;
    const bool registered = manager && Call(manager, "RegisterAgent",
                                             g_variant_new("(os)", path, "NoInputNoOutput"));
    const bool paired = CallWithError(device, "Pair", nullptr, error, 60000);
    if (registered) Call(manager, "UnregisterAgent", g_variant_new("(o)", path));
    if (manager) g_object_unref(manager);
    if (id) g_dbus_connection_unregister_object(conn, id);
    return paired;
}

std::optional<ByteVector> ReadCharacteristic(GDBusConnection* connection,
                                             const std::string& path,
                                             std::string* error_out = nullptr) {
    auto* proxy = MakeProxy(connection, path.c_str(), kGattCharIface);
    if (!proxy) return std::nullopt;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    GError* error = nullptr;
    auto* result = g_dbus_proxy_call_sync(proxy, "ReadValue", g_variant_new("(a{sv})", &opts),
                                          G_DBUS_CALL_FLAGS_NONE, 15000, nullptr, &error);
    g_object_unref(proxy);
    if (error) {
        if (error_out) *error_out = error->message ? error->message : "";
        LogBle(std::string("ReadValue failed: ") + error->message);
        g_error_free(error);
        return std::nullopt;
    }
    if (!result) return std::nullopt;
    GVariant* value = nullptr;
    g_variant_get(result, "(@ay)", &value);
    g_variant_unref(result);
    if (!value) return std::nullopt;
    gsize n = 0;
    const auto* bytes = static_cast<const std::uint8_t*>(g_variant_get_fixed_array(value, &n, 1));
    ByteVector out(bytes, bytes + n);
    g_variant_unref(value);
    return out;
}

std::string TruncateUiText(std::string_view text) {
    // Firmware copies ui_state text into a 96-byte buffer. A long transcript
    // only needs to travel as a hint; sending the whole paragraph exceeds the
    // GATT write and BlueZ drops the session.
    constexpr std::size_t kMax = 80;
    if (text.size() <= kMax) return std::string(text);
    std::size_t end = kMax;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    return std::string(text.substr(0, end));
}

GVariant* WriteValueArgs(const ByteVector& payload, const char* type = "request") {
    GVariantBuilder bytes;
    g_variant_builder_init(&bytes, G_VARIANT_TYPE("ay"));
    for (auto byte : payload) g_variant_builder_add(&bytes, "y", byte);
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "type", g_variant_new_string(type));
    return g_variant_new("(@aya{sv})", g_variant_builder_end(&bytes), &opts);
}

bool WriteCharacteristicProxy(GDBusProxy* proxy, const ByteVector& payload, const char* type = "request") {
    if (!proxy) return false;
    return Call(proxy, "WriteValue", WriteValueArgs(payload, type));
}

bool WriteCharacteristic(GDBusConnection* connection, const std::string& path, const ByteVector& payload,
                         const char* type = "request") {
    auto* proxy = MakeProxy(connection, path.c_str(), kGattCharIface);
    if (!proxy) return false;
    const bool ok = WriteCharacteristicProxy(proxy, payload, type);
    g_object_unref(proxy);
    return ok;
}

bool HasCharacteristicFlag(GVariant* props, std::string_view wanted) {
    GVariant* flags = g_variant_lookup_value(props, "Flags", G_VARIANT_TYPE("as"));
    if (!flags) return false;
    GVariantIter iter;
    g_variant_iter_init(&iter, flags);
    const gchar* flag = nullptr;
    bool found = false;
    while (g_variant_iter_next(&iter, "&s", &flag)) {
        if (flag && std::string_view(flag) == wanted) {
            found = true;
            break;
        }
    }
    g_variant_unref(flags);
    return found;
}

} // namespace

struct BleCentralBluez::Impl {
    using RpcCallback = std::function<void(std::optional<ControlRpcResponse>)>;

    struct DeviceProtocolState {
        std::size_t max_write_len = 20;
        std::size_t ota_max_write_len = 20;
        bool ota_write_without_response = false;
        ControlReassembler control_reassembler;
        std::uint8_t next_control_msg_id = 1;
        std::map<std::uint32_t, RpcCallback> pending_rpcs;
        ControlWriteQueue control_write_queue;
        bool control_write_in_flight = false;
        std::optional<DeviceInfoResult> info;
        std::uint16_t input_stream_id = 0;
        std::shared_ptr<AudioInputStream> audio_input = std::make_shared<AudioInputStream>();
        struct ImuRequest {
            bool include_gyro = false;
            int rate_hz = 0;
            int lease_ms = 0;
            bool hold = false;
            bool operator==(const ImuRequest&) const = default;
        };
        std::uint16_t imu_stream_id = 0;
        bool imu_rpc_pending = false;
        std::optional<ImuRequest> requested_imu;
        std::optional<ImuRequest> running_imu;
        std::optional<std::uint16_t> last_input_seq;
        std::uint32_t buttons_mask = 0;
        bool initialized = false;
        guint nop_timer = 0;
        std::uint64_t nop_request = 0;
        std::optional<std::string> last_display_scene;
        std::optional<std::string> last_display_text;
        std::uint64_t display_request = 0;
        bool display_powered_off = false;
        std::optional<bool> last_requested_display_power_off;
        gint64 legacy_ready_sent_at_us = 0;
    };

    // Keep late replies and timeouts from matching a new session after reconnect.
    std::uint32_t next_rpc_id = 1;
    std::uint64_t next_window_request = 0;
    std::uint64_t next_display_request = 0;
    BleCentralBluez* owner = nullptr;
    GDBusConnection* connection = nullptr;
    GDBusProxy* adapter = nullptr;
    std::string adapter_path;
    guint object_signal = 0;
    guint removed_signal = 0;
    guint props_signal = 0;
    guint sleep_signal = 0;
    guint watch_timeout = 0;
    mutable std::mutex mutex;
    std::set<std::string> paired_ids;
    std::map<std::string, ScannedBleDevice> scanned;
    std::map<std::string, ScannedBleDevice> pairing_scanned;
    std::map<std::string, std::string> sessions;  // device_id -> device path
    std::map<std::string, std::string> control_paths;
    std::map<std::string, GDBusProxy*> control_proxies;
    std::map<std::string, std::string> ota_rx_paths;
    std::map<std::string, DeviceProtocolState> proto_states;
    std::map<std::string, guint> notify_subs;
    std::map<std::string, std::vector<GDBusProxy*>> notify_proxies;
    std::map<std::string, gint64> last_connect_try;
    std::map<std::string, gint64> last_audio_reconnect;
    gint64 last_scan_publish_us = 0;
    std::set<std::string> cancelled;
    std::set<std::string> connecting;
    std::set<std::string> stale_bond_ids;
    std::atomic<bool> alive{true};
    std::shared_ptr<std::atomic<bool>> alive_token = std::make_shared<std::atomic<bool>>(true);
    std::atomic<std::uint64_t> pairing_generation{0};
    bool pairing_scan = false;
    bool discovering = false;
    std::atomic<bool> firmware_cancel{false};
    std::string ota_active_device_id;
    std::uint32_t ota_transfer_id = 0;
    std::uint32_t ota_total_bytes = 0;
    std::uint32_t ota_next_transfer_id = 1;

    void PublishScan() {
        if (!owner || !owner->on_scan_updated) return;
        std::vector<ScannedBleDevice> devices;
        {
            std::lock_guard lock(mutex);
            for (const auto& [_, device] : pairing_scanned) devices.push_back(device);
        }
        RunOnUiThread([owner = owner, devices = std::move(devices)] {
            if (owner->on_scan_updated) owner->on_scan_updated(devices);
        });
    }

    void PublishConnections() {
        if (!owner || !owner->on_connection_change) return;
        std::vector<ConnectedDevice> devices;
        for (const auto& [id, path] : sessions) {
            devices.push_back(ConnectedDevice{id, "VS-" + id});
        }
        RunOnUiThread([owner = owner, devices = std::move(devices)] {
            if (owner->on_connection_change) owner->on_connection_change(devices);
        });
    }

    void EnsureDiscovery() {
        // BlueZ may pause scanning while connecting without releasing our session.
        if (!adapter || discovering || !PropertyBool(adapter, "Powered")) return;
        GVariantBuilder filter;
        g_variant_builder_init(&filter, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&filter, "{sv}", "Transport", g_variant_new_string("le"));
        g_variant_builder_add(&filter, "{sv}", "DuplicateData", g_variant_new_boolean(TRUE));
        Call(adapter, "SetDiscoveryFilter", g_variant_new("(a{sv})", &filter));
        discovering = Call(adapter, "StartDiscovery");
        if (discovering) LogBle("Started BLE discovery");
    }

    void MaybeStopDiscovery() {
        if (!adapter || !discovering) return;
        std::lock_guard lock(mutex);
        if (pairing_scan || sessions.size() < paired_ids.size()) return;
        Call(adapter, "StopDiscovery");
        discovering = false;
    }

    void CleanupNotify(const std::string& device_id) {
        auto it = notify_proxies.find(device_id);
        if (it == notify_proxies.end()) return;
        for (auto* proxy : it->second) {
            if (const char* path = g_dbus_proxy_get_object_path(proxy)) {
                notify_subs.erase(path);
            }
            g_signal_handlers_disconnect_by_data(proxy, this);
            g_object_unref(proxy);
        }
        notify_proxies.erase(it);
    }

    std::string DeviceIdForPath(const std::string& path) const {
        for (const auto& [id, session_path] : sessions) {
            if (session_path == path) return id;
        }
        for (const auto& [id, device] : scanned) {
            if (device.object_path == path) return id;
        }
        return {};
    }

    void FailOta(const std::string& message) {
        std::function<void(bool, std::string)> done;
        {
            std::lock_guard lock(mutex);
            done = std::move(ota_done);
            ota_done = {};
            ota_progress = {};
            ota_active_device_id.clear();
            ota_transfer_id = 0;
            ota_total_bytes = 0;
        }
        ota_cv.notify_all();
        if (done) {
            RunOnUiThread([done = std::move(done), message]() mutable {
                done(false, message);
            });
        }
    }

    void DropSession(const std::string& device_id, const char* reason) {
        bool had = false;
        bool was_ota_target = false;
        GDBusProxy* old_control_proxy = nullptr;
        {
            std::lock_guard lock(mutex);
            had = sessions.erase(device_id) > 0;
            control_paths.erase(device_id);
            if (auto it = control_proxies.find(device_id); it != control_proxies.end()) {
                old_control_proxy = it->second;
                control_proxies.erase(it);
            }
            ota_rx_paths.erase(device_id);
            proto_states.erase(device_id);
            was_ota_target = (ota_active_device_id == device_id);
        }
        if (old_control_proxy) g_object_unref(old_control_proxy);
        CleanupNotify(device_id);
        if (was_ota_target) {
            firmware_cancel = true;
            FailOta("Device disconnected during firmware update");
        }
        if (had) {
            LogBle(std::string("Disconnected ") + device_id + " (" + reason + ")");
            PublishConnections();
        }
        EnsureDiscovery();
    }

    void DropSessionByPath(const std::string& path, const char* reason) {
        std::string device_id;
        {
            std::lock_guard lock(mutex);
            device_id = DeviceIdForPath(path);
        }
        if (!device_id.empty()) DropSession(device_id, reason);
    }

    void HandleDevice(const std::string& path, bool advertising_update = false) {
        auto* proxy = MakeProxy(connection, path.c_str(), kDeviceIface);
        if (!proxy) return;
        const auto name = PropertyString(proxy, "Name");
        const auto alias = PropertyString(proxy, "Alias");
        const auto address = PropertyString(proxy, "Address");
        const auto address_type = Lower(PropertyString(proxy, "AddressType"));
        const int rssi = PropertyOptionalInt16(proxy, "RSSI").value_or(0);
        auto device_id = BleProtocol::DeviceIdFromName(name.empty() ? alias : name);
        if (!device_id && !name.empty()) device_id = BleProtocol::DeviceIdFromName(alias);
        if (device_id && device_id->size() == 4) {
            const auto advertisement = GetPairingAdvertisement(proxy, rssi);
            ScannedBleDevice scanned_device;
            scanned_device.device_id = *device_id;
            scanned_device.name = name.empty() ? alias : name;
            scanned_device.bluetooth_address = AddressToUint64(address);
            scanned_device.address_kind = address_type == "random"
                                              ? BluetoothAddressKind::kRandom
                                              : BluetoothAddressKind::kPublic;
            scanned_device.rssi = rssi;
            scanned_device.object_path = path;
            scanned_device.requires_authorization = advertisement == PairingAdvertisement::PairingWindow;
            bool scan_changed = false;
            {
                std::lock_guard lock(mutex);
                scanned_device.restore_connection = !paired_ids.contains(*device_id) &&
                                                    IsConnectedVoiceStickBond(proxy);
                scanned[*device_id] = scanned_device;
                auto prev = pairing_scanned.find(*device_id);
                // BlueZ also returns old RSSI and UUIDs when enumerating known devices.
                // Admit a disconnected device only on a scan report in this window.
                const bool seen_in_scan = advertising_update ||
                    (prev != pairing_scanned.end() && !prev->second.restore_connection &&
                     prev->second.object_path == path);
                if (pairing_scan && (scanned_device.restore_connection ||
                    (seen_in_scan && advertisement != PairingAdvertisement::None))) {
                    const bool structural_change =
                        prev == pairing_scanned.end() ||
                        prev->second.name != scanned_device.name ||
                        prev->second.restore_connection != scanned_device.restore_connection ||
                        prev->second.requires_authorization != scanned_device.requires_authorization;
                    const bool rssi_changed =
                        prev != pairing_scanned.end() && prev->second.rssi != scanned_device.rssi;
                    if (structural_change) {
                        pairing_scanned[*device_id] = scanned_device;
                        last_scan_publish_us = g_get_monotonic_time();
                        scan_changed = true;
                    } else if (rssi_changed) {
                        const gint64 now = g_get_monotonic_time();
                        if (now - last_scan_publish_us >= 1000 * 1000) {
                            pairing_scanned[*device_id] = scanned_device;
                            last_scan_publish_us = now;
                            scan_changed = true;
                        }
                    }
                } else if (pairing_scanned.erase(*device_id) > 0) {
                    last_scan_publish_us = g_get_monotonic_time();
                    scan_changed = true;
                }
            }
            if (pairing_scan && scan_changed) PublishScan();
            bool should_connect = false;
            {
                std::lock_guard lock(mutex);
                should_connect = !pairing_scan && paired_ids.contains(*device_id) &&
                                 !sessions.contains(*device_id) &&
                                 !connecting.contains(*device_id) &&
                                 !cancelled.contains(*device_id) &&
                                 !stale_bond_ids.contains(*device_id);
            }
            // GetManagedObjects also lists offline bonds. Only initiate an automatic
            // connection on a scan report or adopt a link BlueZ already established.
            if (should_connect && (advertising_update || PropertyBool(proxy, "Connected"))) {
                ConnectPath(*device_id, path);
            }
        }
        g_object_unref(proxy);
    }

    void ConnectPath(const std::string& device_id, const std::string& path) {
        {
            std::lock_guard lock(mutex);
            if (!alive || sessions.contains(device_id) || connecting.contains(device_id) ||
                cancelled.contains(device_id) || stale_bond_ids.contains(device_id)) {
                return;
            }
            const gint64 now = g_get_monotonic_time();
            if (auto it = last_connect_try.find(device_id);
                it != last_connect_try.end() && now - it->second < 1500 * 1000) {
                return;
            }
            last_connect_try[device_id] = now;
            connecting.insert(device_id);
        }
        LogBle("Connecting " + device_id + " at " + path);
        // BlueZ Connect + service discovery can take several seconds. Never do
        // that on the GTK thread, and never while holding mutex (Finish used
        // to deadlock here).
        std::thread([this, device_id, path] {
            bool resolved = false;
            bool auth_error = false;
            auto* device = MakeProxy(connection, path.c_str(), kDeviceIface);
            if (device) {
                std::string connect_err;
                const bool connected = PropertyBool(device, "Connected") ||
                                       CallWithError(device, "Connect", nullptr, &connect_err);
                if (!connected && IsAuthOrBondError(connect_err)) {
                    auth_error = true;
                }
                if (connected) {
                    for (int i = 0; i < 40 && alive && !PropertyBool(device, "ServicesResolved"); ++i) {
                        g_usleep(100 * 1000);
                    }
                    resolved = PropertyBool(device, "ServicesResolved");
                }
                g_object_unref(device);
            }
            RunOnUiThread([this, device_id, path, resolved, auth_error] {
                FinishConnect(device_id, path, resolved, auth_error);
            });
        }).detach();
    }

    void FinishConnect(const std::string& device_id, const std::string& path,
                       bool resolved, bool auth_error) {
        {
            std::lock_guard lock(mutex);
            connecting.erase(device_id);
            if (!alive || cancelled.contains(device_id) || !paired_ids.contains(device_id)) return;
        }
        if (auth_error) {
            {
                std::lock_guard lock(mutex);
                stale_bond_ids.insert(device_id);
            }
            LogBle("Stale Bluetooth pairing detected for " + device_id + "; pausing reconnects");
            if (owner && owner->on_connection_error) {
                owner->on_connection_error(device_id,
                    "Forget VS-" + device_id + " in Bluetooth settings and pair again");
            }
            return;
        }
        if (!resolved) {
            LogBle("Connect failed for " + device_id);
            if (pairing_scan && owner && owner->on_connection_error) {
                owner->on_connection_error(device_id, "Failed to connect");
            }
            EnsureDiscovery();
            return;
        }
        bool gatt_auth_error = false;
        if (!SubscribeGatt(device_id, path, &gatt_auth_error)) {
            LogBle("GATT subscribe/authorization failed for " + device_id);
            if (gatt_auth_error) {
                std::lock_guard lock(mutex);
                stale_bond_ids.insert(device_id);
            }
            if (auto* device = MakeProxy(connection, path.c_str(), kDeviceIface)) {
                Call(device, "Disconnect");
                g_object_unref(device);
            }
            if (gatt_auth_error && owner && owner->on_connection_error) {
                owner->on_connection_error(device_id,
                    "Forget VS-" + device_id + " in Bluetooth settings and pair again");
            } else {
                EnsureDiscovery();
            }
            return;
        }
        {
            std::lock_guard lock(mutex);
            sessions[device_id] = path;
            stale_bond_ids.erase(device_id);
        }
        LogBle("Connected " + device_id + "; starting Protocol v2 handshake");
        PublishConnections();
        StartV2Handshake(device_id);
        MaybeStopDiscovery();
    }

    void ScheduleControlPump(const std::string& device_id) {
        RunOnUiThread([this, token = alive_token, device_id] {
            if (!token->load()) return;
            PumpControlWriteQueue(device_id);
        });
    }

    void PumpControlWriteQueue(const std::string& device_id) {
        if (!alive || !connection) return;
        std::optional<ControlWriteQueue::Frame> frame;
        GDBusProxy* proxy = nullptr;
        {
            std::lock_guard lock(mutex);
            auto state_it = proto_states.find(device_id);
            if (state_it == proto_states.end()) return;
            auto& state = state_it->second;
            if (state.control_write_in_flight) return;
            auto proxy_it = control_proxies.find(device_id);
            if (proxy_it == control_proxies.end() || !proxy_it->second) return;
            frame = state.control_write_queue.TakeFrame();
            if (!frame) return;
            state.control_write_in_flight = true;
            proxy = G_DBUS_PROXY(g_object_ref(proxy_it->second));
        }
        if (frame->state_rpc_id) ScheduleRpcTimeout(device_id, frame->state_rpc_id, frame->timeout_ms);
        struct ControlWriteCtx {
            Impl* impl;
            std::shared_ptr<std::atomic<bool>> alive_token;
            std::string device_id;
        };
        auto* ctx = new ControlWriteCtx{this, alive_token, device_id};
        g_dbus_proxy_call(proxy, "WriteValue", WriteValueArgs(frame->payload), G_DBUS_CALL_FLAGS_NONE, 6500, nullptr,
            [](GObject* source, GAsyncResult* result, gpointer user_data) {
                std::unique_ptr<ControlWriteCtx> ctx(static_cast<ControlWriteCtx*>(user_data));
                GError* error = nullptr;
                auto* reply = g_dbus_proxy_call_finish(G_DBUS_PROXY(source), result, &error);
                if (error) {
                    LogBle(std::string("WriteValue failed: ") + error->message);
                    g_error_free(error);
                }
                if (reply) g_variant_unref(reply);
                g_object_unref(source);
                if (!ctx->alive_token->load()) return;
                {
                    std::lock_guard lock(ctx->impl->mutex);
                    auto it = ctx->impl->proto_states.find(ctx->device_id);
                    auto proxy = ctx->impl->control_proxies.find(ctx->device_id);
                    if (it == ctx->impl->proto_states.end() || proxy == ctx->impl->control_proxies.end() ||
                        G_OBJECT(proxy->second) != source) return;
                    it->second.control_write_in_flight = false;
                }
                ctx->impl->PumpControlWriteQueue(ctx->device_id);
            }, ctx);
    }

    struct RpcTimeoutCtx {
        Impl* impl;
        std::shared_ptr<std::atomic<bool>> alive_token;
        std::string device_id;
        std::uint32_t rpc_id;
    };

    void SendRpc(const std::string& device_id,
                 std::function<std::string(std::uint32_t)> build_json,
                 RpcCallback completion = {},
                 guint timeout_ms = 8000,
                 ControlUpdate update = ControlUpdate::kOrdered) {
        std::uint32_t rpc_id = 0;
        {
            std::unique_lock lock(mutex);
            if (!alive || !control_paths.contains(device_id)) {
                lock.unlock();
                if (completion) completion(std::nullopt);
                return;
            }
            auto& state = proto_states[device_id];
            rpc_id = next_rpc_id++;
            if (next_rpc_id == 0) next_rpc_id = 1;
            const std::string json = build_json(rpc_id);
            auto frames = BleProtocol::EncodeControlFrames(json, state.max_write_len, state.next_control_msg_id);
            if (frames.empty()) {
                lock.unlock();
                if (completion) completion(std::nullopt);
                return;
            }
            if (completion) {
                state.pending_rpcs[rpc_id] = std::move(completion);
            }
            const auto replaced = state.control_write_queue.Enqueue(std::move(frames), update, rpc_id, timeout_ms);
            if (replaced) state.pending_rpcs.erase(replaced);
        }
        ScheduleControlPump(device_id);
        if (update == ControlUpdate::kOrdered && timeout_ms) ScheduleRpcTimeout(device_id, rpc_id, timeout_ms);
    }

    void ScheduleRpcTimeout(const std::string& device_id, std::uint32_t rpc_id, guint timeout_ms) {
        auto* ctx = new RpcTimeoutCtx{this, alive_token, device_id, rpc_id};
        g_timeout_add(timeout_ms, [](gpointer user_data) -> gboolean {
            std::unique_ptr<RpcTimeoutCtx> ctx(static_cast<RpcTimeoutCtx*>(user_data));
            RpcCallback cb;
            bool resume = false;
            if (ctx->alive_token->load()) {
                std::lock_guard lock(ctx->impl->mutex);
                auto state_it = ctx->impl->proto_states.find(ctx->device_id);
                if (state_it != ctx->impl->proto_states.end()) {
                    resume = state_it->second.control_write_queue.FinishStateRpc(ctx->rpc_id);
                    auto rpc_it = state_it->second.pending_rpcs.find(ctx->rpc_id);
                    if (rpc_it != state_it->second.pending_rpcs.end()) {
                        cb = std::move(rpc_it->second);
                        state_it->second.pending_rpcs.erase(rpc_it);
                    }
                }
            }
            if (cb) cb(std::nullopt);
            if (resume && ctx->alive_token->load()) ctx->impl->ScheduleControlPump(ctx->device_id);
            return G_SOURCE_REMOVE;
        }, ctx);
    }

    void SendNopWindow(const std::string& device_id, bool active, bool retry = true) {
        std::uint64_t request;
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(device_id);
            if (it == proto_states.end()) return;
            it->second.nop_request = request = ++next_window_request;
        }
        SendRpc(device_id, [active](std::uint32_t id) {
            return BleProtocol::RpcNopWindow(id, 300, active ? 5000 : 0);
        }, [this, device_id, active, retry, request](std::optional<ControlRpcResponse> reply) {
            if (reply || !retry) return;
            {
                std::lock_guard lock(mutex);
                auto it = proto_states.find(device_id);
                if (it == proto_states.end() || it->second.nop_request != request) return;
            }
            SendNopWindow(device_id, active, false);
        }, 3000, active ? ControlUpdate::kWindowStart : ControlUpdate::kWindowStop);
    }

    void StartVoiceWindow(const std::string& device_id) {
        struct Renewal {
            Impl* impl;
            std::shared_ptr<std::atomic<bool>> alive;
            std::string device;
        };
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(device_id);
            if (it == proto_states.end() || !it->second.info || !it->second.info->supports_voice_nop ||
                it->second.nop_timer) return;
            it->second.nop_timer = g_timeout_add_full(G_PRIORITY_DEFAULT, 3000, [](gpointer data) -> gboolean {
                auto* ctx = static_cast<Renewal*>(data);
                if (!ctx->alive->load()) return G_SOURCE_REMOVE;
                {
                    std::lock_guard lock(ctx->impl->mutex);
                    auto it = ctx->impl->proto_states.find(ctx->device);
                    if (it == ctx->impl->proto_states.end() ||
                        it->second.nop_timer != g_source_get_id(g_main_current_source())) return G_SOURCE_REMOVE;
                }
                ctx->impl->SendNopWindow(ctx->device, true);
                return G_SOURCE_CONTINUE;
            }, new Renewal{this, alive_token, device_id}, [](gpointer data) { delete static_cast<Renewal*>(data); });
        }
        SendNopWindow(device_id, true);
    }

    void WriteDisplay(const std::string& device_id, const std::string& scene, const std::string& text,
                      std::uint64_t request, bool retry) {
        std::string output;
        bool supports_breathe;
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(device_id);
            if (it == proto_states.end() || !it->second.info) return;
            output = it->second.info->DisplayFormat();
            supports_breathe = it->second.info->supports_breathe;
        }
        SendRpc(device_id, [scene, text, output, supports_breathe](std::uint32_t id) {
            return BleProtocol::RpcDisplaySet(id, scene, text, output, supports_breathe);
        }, [this, device_id, scene, text, request, retry](std::optional<ControlRpcResponse> reply) {
            if (reply && !reply->is_error) return;
            {
                std::lock_guard lock(mutex);
                auto it = proto_states.find(device_id);
                if (!alive || it == proto_states.end() || it->second.display_request != request ||
                    it->second.display_powered_off) return;
                if (reply || !retry) {
                    it->second.last_display_scene.reset();
                    it->second.last_display_text.reset();
                    return;
                }
            }
            // display.set is idempotent. Only repeat the latest desired scene.
            WriteDisplay(device_id, scene, text, request, false);
        }, 8000, ControlUpdate::kDisplay);
    }

    void SendControlNotification(const std::string& device_id, std::string_view json) {
        bool queued = false;
        {
            std::lock_guard lock(mutex);
            if (!alive || !control_paths.contains(device_id)) return;
            auto& state = proto_states[device_id];
            auto frames = BleProtocol::EncodeControlFrames(json, state.max_write_len, state.next_control_msg_id);
            queued = !frames.empty();
            state.control_write_queue.Enqueue(std::move(frames));
        }
        if (queued) ScheduleControlPump(device_id);
    }

    bool EnsureLegacyReadySent(const std::string& device_id) {
        {
            std::lock_guard lock(mutex);
            if (!alive || !control_paths.contains(device_id)) return false;
            auto state_it = proto_states.find(device_id);
            if (state_it == proto_states.end()) return false;
            if (state_it->second.legacy_ready_sent_at_us != 0) return false;
            state_it->second.legacy_ready_sent_at_us = g_get_monotonic_time();
            state_it->second.control_write_queue.Enqueue({BleProtocol::LegacyUiStateReadyPayload()});
        }
        ScheduleControlPump(device_id);
        return true;
    }

    void ProbeLegacyDeviceInfo(const std::string& device_id) {
        {
            std::lock_guard lock(mutex);
            if (!alive || !control_paths.contains(device_id)) return;
            auto state_it = proto_states.find(device_id);
            if (state_it == proto_states.end()) return;
            state_it->second.control_write_queue.Enqueue({BleProtocol::LegacyGetDeviceInfoPayload()});
            if (state_it->second.legacy_ready_sent_at_us == 0) {
                state_it->second.legacy_ready_sent_at_us = g_get_monotonic_time();
                state_it->second.control_write_queue.Enqueue({BleProtocol::LegacyUiStateReadyPayload()});
            }
        }
        ScheduleControlPump(device_id);
        LogBle("Legacy get_device_info + ready sent to " + device_id);
    }

    void UpdateImuStream(const std::string& device_id) {
        std::uint16_t old_stream = 0;
        std::optional<DeviceProtocolState::ImuRequest> request;
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(device_id);
            if (it == proto_states.end() || !it->second.initialized || !it->second.info || !it->second.info->imu) {
                return;
            }
            auto& state = it->second;
            if (state.imu_rpc_pending || state.requested_imu == state.running_imu) {
                return;
            }
            if (state.imu_stream_id == 0 && !state.requested_imu) {
                state.running_imu.reset();
                return;
            }
            state.imu_rpc_pending = true;
            old_stream = std::exchange(state.imu_stream_id, 0);
            if (old_stream != 0) {
                state.running_imu.reset();
            } else {
                request = state.requested_imu;
            }
        }
        if (old_stream != 0) {
            SendRpc(device_id, [old_stream](std::uint32_t rpc_id) {
                return BleProtocol::RpcStreamStop(rpc_id, old_stream);
            }, [this, token = alive_token, device_id](std::optional<ControlRpcResponse>) {
                if (!token->load()) return;
                {
                    std::lock_guard lock(mutex);
                    auto it = proto_states.find(device_id);
                    if (it == proto_states.end()) return;
                    it->second.imu_rpc_pending = false;
                }
                UpdateImuStream(device_id);
            });
            return;
        }
        if (!request) return;
        const std::string axes = request->include_gyro ? "6axis" : "3axis";
        SendRpc(device_id, [axes, req = *request](std::uint32_t rpc_id) {
            return BleProtocol::RpcStreamStartImu(rpc_id, axes, req.rate_hz, req.lease_ms, req.hold);
        }, [this, token = alive_token, device_id, req = *request](std::optional<ControlRpcResponse> resp) {
            if (!token->load()) return;
            bool changed = false;
            {
                std::lock_guard lock(mutex);
                auto it = proto_states.find(device_id);
                if (it == proto_states.end()) return;
                auto& state = it->second;
                state.imu_rpc_pending = false;
                if (!resp || resp->is_error || !resp->stream_id) {
                    LogBle("stream.start(imu) failed for " + device_id);
                    state.running_imu.reset();
                } else {
                    state.imu_stream_id = *resp->stream_id;
                    state.running_imu = req;
                }
                changed = state.requested_imu != req;
            }
            if (changed) {
                UpdateImuStream(device_id);
            }
        });
    }

    void SetAudioInput(const std::string& id, std::optional<InteractionMode> mode, bool confirmation_press = false) {
        std::shared_ptr<AudioInputStream> audio;
        std::optional<AudioInputStream::Request> request;
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(id);
            if (it == proto_states.end() || !it->second.initialized) return;
            audio = it->second.audio_input;
            request = confirmation_press ? audio->ConsumeConfirmationPress() : audio->Set(mode);
        }
        SendAudioRequest(id, audio, request);
    }

    void DeliverAudio(const std::string& id, const std::shared_ptr<AudioInputStream>& audio,
                      AudioStreamFrame frame, bool replay = false) {
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(id);
            if (!alive || it == proto_states.end() || it->second.audio_input != audio) return;
            if (!(replay ? audio->CanReplay(frame) : audio->Receive(frame))) return;
            auto& state = it->second;
            if (frame.IsStart() && state.info && state.info->output_kind.empty()) {
                state.display_request = 0;
                state.last_display_scene = "recording";
                state.last_display_text = "";
            }
        }
        if (owner && owner->on_audio_frame) owner->on_audio_frame(id, std::move(frame));
    }

    void SendAudioRequest(const std::string& id, std::shared_ptr<AudioInputStream> audio,
                          std::optional<AudioInputStream::Request> request) {
        if (!request) return;
        bool feedback;
        std::string path;
        {
            std::lock_guard lock(mutex);
            auto it = proto_states.find(id);
            if (!alive || it == proto_states.end() || it->second.audio_input != audio) return;
            feedback = !it->second.info || it->second.info->output_kind.empty();
            if (request->kind == AudioInputStream::Request::Reconnect) {
                auto peer = sessions.find(id);
                if (peer == sessions.end() || ota_active_device_id == id) return;
                auto now = g_get_monotonic_time();
                auto last = last_audio_reconnect.find(id);
                if (last != last_audio_reconnect.end() && now - last->second < 30 * G_USEC_PER_SEC) return;
                last_audio_reconnect[id] = now;
                path = peer->second;
            }
        }
        if (request->kind == AudioInputStream::Request::Reconnect) {
            if (auto* device = MakeProxy(connection, path.c_str(), kDeviceIface)) {
                Call(device, "Disconnect");
                g_object_unref(device);
            }
            DropSession(id, "recovering audio input");
            return;
        }
        SendRpc(id, [op = *request, feedback](std::uint32_t rpc_id) { return op.Json(rpc_id, feedback); },
            [this, id, audio, op = *request](std::optional<ControlRpcResponse> reply) {
                std::vector<AudioStreamFrame> recovered;
                std::optional<AudioInputStream::Request> next;
                {
                    std::lock_guard lock(mutex);
                    auto it = proto_states.find(id);
                    if (!alive || it == proto_states.end() || it->second.audio_input != audio) return;
                    next = audio->Complete(op, reply, recovered);
                }
                for (auto& frame : recovered) DeliverAudio(id, audio, std::move(frame), true);
                SendAudioRequest(id, audio, next);
            });
    }

    void StartV2Handshake(const std::string& device_id) {
        SendRpc(device_id, [](std::uint32_t rpc_id) {
            return BleProtocol::RpcDeviceGetInfo(rpc_id);
        }, [this, device_id](std::optional<ControlRpcResponse> resp) {
            if (!alive) return;
            if (!resp || resp->is_error || !resp->device_info || !resp->device_info->SupportsProtocolV2()) {
                LogBle("v2 device.get_info fallback to legacy probe for " + device_id);
                ProbeLegacyDeviceInfo(device_id);
                return;
            }
            auto info = *resp->device_info;
            {
                std::lock_guard lock(mutex);
                if (!sessions.contains(device_id)) return;
                proto_states[device_id].info = info;
            }
            if (owner && owner->on_device_info) owner->on_device_info(device_id, info);
            if (info.battery && owner && owner->on_battery_changed) {
                owner->on_battery_changed(device_id, *info.battery);
            }

            SendRpc(device_id, [](std::uint32_t rpc_id) {
                return BleProtocol::RpcDeviceReset(rpc_id);
            }, [this, device_id, info](std::optional<ControlRpcResponse> reset_resp) {
                if (!alive || !reset_resp || reset_resp->is_error) {
                    LogBle("v2 device.reset failed for " + device_id);
                    return;
                }
                if (info.supports_voice_nop) SendNopWindow(device_id, false);
                SendRpc(device_id, [](std::uint32_t rpc_id) {
                    return BleProtocol::RpcStreamStartInput(rpc_id);
                }, [this, device_id, info](std::optional<ControlRpcResponse> input_resp) {
                    if (!alive || !input_resp || input_resp->is_error || !input_resp->stream_id) {
                        LogBle("v2 stream.start(input) failed for " + device_id);
                        return;
                    }
                    {
                        std::lock_guard lock(mutex);
                        auto it = proto_states.find(device_id);
                        if (it == proto_states.end()) return;
                        it->second.input_stream_id = *input_resp->stream_id;
                        it->second.last_input_seq.reset();
                        it->second.buttons_mask = input_resp->buttons_mask.value_or(0);
                        it->second.initialized = true;
                    }
                    LogBle("v2 handshake ready for " + device_id);
                    if (owner && owner->on_device_ready) owner->on_device_ready(device_id, info);
                });
            });
        });
    }

    void HandleControlMessage(const std::string& device_id, ControlMessage message) {
        if (message.kind == ControlMessage::Kind::kRpcResponse) {
            RpcCallback cb;
            bool resume = false;
            {
                std::lock_guard lock(mutex);
                auto state_it = proto_states.find(device_id);
                if (state_it != proto_states.end()) {
                    resume = state_it->second.control_write_queue.FinishStateRpc(message.rpc_response.id);
                    auto rpc_it = state_it->second.pending_rpcs.find(message.rpc_response.id);
                    if (rpc_it != state_it->second.pending_rpcs.end()) {
                        cb = std::move(rpc_it->second);
                        state_it->second.pending_rpcs.erase(rpc_it);
                    }
                }
            }
            if (cb) cb(std::move(message.rpc_response));
            if (resume) ScheduleControlPump(device_id);
            return;
        }
        const auto& ev = message.control_event;
        if (ev.event == "battery.changed" && ev.battery) {
            if (owner && owner->on_battery_changed) {
                owner->on_battery_changed(device_id, *ev.battery);
            }
            return;
        }
        if (ev.event == "stream.closed" && ev.stream_id) {
            bool imu_closed = false;
            {
                std::lock_guard lock(mutex);
                auto state_it = proto_states.find(device_id);
                if (state_it != proto_states.end()) {
                    state_it->second.audio_input->Closed(*ev.stream_id);
                    if (state_it->second.imu_stream_id == *ev.stream_id) {
                        imu_closed = true;
                        state_it->second.imu_stream_id = 0;
                        state_it->second.running_imu.reset();
                    }
                    if (state_it->second.input_stream_id == *ev.stream_id) {
                        state_it->second.input_stream_id = 0;
                    }
                }
            }
            if (imu_closed && owner && owner->on_imu_closed) {
                owner->on_imu_closed(device_id);
            }
            if (owner && owner->on_stream_closed) {
                owner->on_stream_closed(device_id, *ev.stream_id, ev.reason);
            }
        }
    }

    void HandleInputFrame(const std::string& device_id, const InputStreamFrame& frame) {
        std::shared_ptr<AudioInputStream> audio;
        bool has_gap = false;
        std::uint32_t prev_mask = 0;
        std::vector<std::string> buttons;
        {
            std::lock_guard lock(mutex);
            auto state_it = proto_states.find(device_id);
            if (state_it == proto_states.end()) return;
            auto& state = state_it->second;
            if (state.input_stream_id == 0 || state.input_stream_id != frame.stream_id) return;
            if (state.last_input_seq.has_value() &&
                static_cast<std::uint16_t>(*state.last_input_seq + 1) != frame.seq) {
                has_gap = true;
            }
            state.last_input_seq = frame.seq;
            audio = state.audio_input;
            prev_mask = state.buttons_mask;
            state.buttons_mask = frame.buttons_mask;
            if (state.info) buttons = state.info->buttons;
        }
        if (has_gap && owner && owner->on_input_gap) {
            owner->on_input_gap(device_id);
        }
        const std::uint32_t diff = prev_mask ^ frame.buttons_mask;
        if (diff == 0 || !owner || !owner->on_button_event) return;
        for (std::size_t bit = 0; bit < buttons.size() && bit < 32; ++bit) {
            const std::uint32_t mask = 1u << bit;
            if ((diff & mask) != 0) {
                const bool is_down = (frame.buttons_mask & mask) != 0;
                if (buttons[bit] == "primary") {
                    std::optional<AudioInputStream::Request> request;
                    {
                        std::lock_guard lock(mutex);
                        request = audio->PrimaryButton(is_down);
                    }
                    SendAudioRequest(device_id, audio, request);
                }
                owner->on_button_event(device_id, buttons[bit], is_down, frame.timestamp_ms);
            }
        }
    }

    bool SubscribeGatt(const std::string& device_id, const std::string& device_path,
                       bool* auth_error_out = nullptr) {
        GError* error = nullptr;
        auto* result = g_dbus_connection_call_sync(
            connection, kBluez, "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 8000, nullptr, &error);
        if (!result) {
            if (error) {
                LogBle(error->message);
                g_error_free(error);
            }
            return false;
        }
        GVariant* objects = nullptr;
        g_variant_get(result, "(@a{oa{sa{sv}}})", &objects);
        GVariantIter iter;
        g_variant_iter_init(&iter, objects);
        const gchar* path = nullptr;
        GVariant* ifaces = nullptr;
        std::string stream_tx;
        std::string control_tx;
        std::string control_rx;
        std::string ota_rx;
        std::string ota_state;
        std::string authorized_char;
        std::size_t control_mtu = 20;
        std::size_t ota_mtu = 0;
        bool ota_write_without_rsp = false;
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            if (std::string(path).rfind(device_path, 0) != 0) {
                g_variant_unref(ifaces);
                continue;
            }
            GVariant* props = nullptr;
            if (g_variant_lookup(ifaces, kGattCharIface, "@a{sv}", &props)) {
                const gchar* uuid = nullptr;
                if (g_variant_lookup(props, "UUID", "&s", &uuid) && uuid) {
                    if (UuidMatch(uuid, kStreamTxUuid)) stream_tx = path;
                    if (UuidMatch(uuid, kControlTxUuid)) control_tx = path;
                    if (UuidMatch(uuid, kControlRxUuid)) {
                        control_rx = path;
                        guint16 mtu = 0;
                        if (g_variant_lookup(props, "MTU", "q", &mtu) && mtu > 3) {
                            control_mtu = static_cast<std::size_t>(mtu) - 3;
                        }
                    }
                    if (UuidMatch(uuid, kOtaRxUuid)) {
                        ota_rx = path;
                        guint16 mtu = 0;
                        if (g_variant_lookup(props, "MTU", "q", &mtu) && mtu > 3) {
                            ota_mtu = static_cast<std::size_t>(mtu) - 3;
                        }
                        ota_write_without_rsp = HasCharacteristicFlag(props, "write-without-response");
                    }
                    if (UuidMatch(uuid, kOtaStateUuid)) ota_state = path;
                    if (UuidMatch(uuid, kAuthorizedUuid)) authorized_char = path;
                }
                g_variant_unref(props);
            }
            g_variant_unref(ifaces);
        }
        g_variant_unref(objects);
        g_variant_unref(result);
        if (stream_tx.empty() || control_tx.empty() || control_rx.empty()) {
            LogBle("Missing VoiceStick characteristics on " + device_id);
            return false;
        }
        if (!authorized_char.empty()) {
            std::string read_err;
            const auto auth_bytes = ReadCharacteristic(connection, authorized_char, &read_err);
            if (!auth_bytes || auth_bytes->size() != 1 || (*auth_bytes)[0] != 1) {
                LogBle("Host not authorized for " + device_id +
                       (read_err.empty() ? "" : (": " + read_err)));
                if (auth_error_out && IsAuthOrBondError(read_err)) {
                    *auth_error_out = true;
                }
                return false;
            }
        }
        auto* control_proxy = MakeProxy(connection, control_rx.c_str(), kGattCharIface);
        if (!control_proxy) {
            LogBle("Failed to create control_rx proxy for " + device_id);
            return false;
        }
        GDBusProxy* old_control_proxy = nullptr;
        {
            std::lock_guard lock(mutex);
            control_paths[device_id] = control_rx;
            if (auto prev = control_proxies.find(device_id); prev != control_proxies.end()) {
                old_control_proxy = prev->second;
            }
            control_proxies[device_id] = control_proxy;
            ota_rx_paths[device_id] = ota_rx;
            DeviceProtocolState state;
            state.max_write_len = std::max<std::size_t>(control_mtu, 20);
            state.ota_max_write_len = ota_mtu > 0 ? ota_mtu : state.max_write_len;
            state.ota_write_without_response = ota_write_without_rsp;
            proto_states[device_id] = std::move(state);
        }
        if (old_control_proxy) g_object_unref(old_control_proxy);
        StartNotify(device_id, control_tx, false);
        StartNotify(device_id, stream_tx, true);
        if (!ota_state.empty()) StartNotify(device_id, ota_state, false);
        return true;
    }

    void StartNotify(const std::string& device_id, const std::string& path, bool) {
        auto* proxy = MakeProxy(connection, path.c_str(), kGattCharIface);
        if (!proxy) return;
        const guint sub = g_signal_connect(proxy, "g-properties-changed",
            reinterpret_cast<GCallback>(+[](GDBusProxy* proxy, GVariant* changed, GStrv, gpointer data) {
                auto* impl = static_cast<Impl*>(data);
                GVariant* value = nullptr;
                if (!g_variant_lookup(changed, "Value", "@ay", &value)) return;
                gsize n = 0;
                const auto* bytes = static_cast<const std::uint8_t*>(g_variant_get_fixed_array(value, &n, 1));
                ByteVector payload(bytes, bytes + n);
                g_variant_unref(value);
                const auto uuid = PropertyString(proxy, "UUID");
                auto* owner = impl->owner;
                if (!owner) return;
                const auto dev_id = impl->DeviceIdForProxy(proxy);
                if (UuidMatch(uuid, kStreamTxUuid)) {
                    if (payload.size() < 4 || payload[0] != BleProtocol::protocol_version) return;
                    if (payload[1] == BleProtocol::type_nop) return;
                    if (payload[1] == BleProtocol::type_audio_in) {
                        if (auto frame = BleProtocol::ParseAudioStreamFrame(payload)) {
                            std::shared_ptr<AudioInputStream> audio;
                            {
                                std::lock_guard lock(impl->mutex);
                                auto it = impl->proto_states.find(dev_id);
                                if (it == impl->proto_states.end()) return;
                                audio = it->second.audio_input;
                            }
                            RunOnUiThread([impl, alive = impl->alive_token, dev_id, audio, f = std::move(*frame)]() mutable {
                                if (alive->load()) impl->DeliverAudio(dev_id, audio, std::move(f));
                            });
                        }
                    } else if (payload[1] == BleProtocol::type_imu) {
                        if (auto frame = BleProtocol::ParseImuStreamFrame(payload)) {
                            bool accept = false;
                            bool remap_legacy_axes = false;
                            {
                                std::lock_guard lock(impl->mutex);
                                auto it = impl->proto_states.find(dev_id);
                                if (it != impl->proto_states.end() &&
                                    it->second.imu_stream_id != 0 &&
                                    it->second.imu_stream_id == frame->stream_id) {
                                    accept = true;
                                    remap_legacy_axes = !(it->second.info && it->second.info->imu &&
                                                          it->second.info->imu->UsesStandardCoordinateFrame());
                                }
                            }
                            if (accept) {
                                if (remap_legacy_axes) frame->NormalizeFromLegacyStickS3();
                                RunOnUiThread([owner, dev_id, f = *frame] {
                                    if (owner->on_imu_frame) owner->on_imu_frame(dev_id, f);
                                });
                            }
                        }
                    } else if (payload[1] == BleProtocol::type_input) {
                        if (auto frame = BleProtocol::ParseInputStreamFrame(payload)) {
                            RunOnUiThread([impl, dev_id, f = *frame] {
                                if (impl->alive) impl->HandleInputFrame(dev_id, f);
                            });
                        }
                    }
                } else if (UuidMatch(uuid, kControlTxUuid)) {
                    if (payload.size() >= 4 && payload[0] == 1 && payload[1] == 0x10) {
                        if (auto legacy = BleProtocol::ParseLegacyDeviceInfo(payload)) {
                            impl->EnsureLegacyReadySent(dev_id);
                            RunOnUiThread([owner, dev_id, info = std::move(*legacy)] {
                                if (owner->on_legacy_device_info) owner->on_legacy_device_info(dev_id, info);
                            });
                        }
                        return;
                    }
                    std::optional<std::string> json;
                    {
                        std::lock_guard lock(impl->mutex);
                        auto it = impl->proto_states.find(dev_id);
                        if (it != impl->proto_states.end()) {
                            json = it->second.control_reassembler.Push(payload);
                        }
                    }
                    if (!json) return;
                    if (auto message = BleProtocol::ParseControlMessage(*json)) {
                        RunOnUiThread([impl, dev_id, msg = std::move(*message)]() mutable {
                            if (impl->alive) impl->HandleControlMessage(dev_id, std::move(msg));
                        });
                    }
                } else if (UuidMatch(uuid, kOtaStateUuid)) {
                    if (auto event = BleProtocol::ParseFirmwareOtaStateEvent(payload)) {
                        impl->HandleOtaState(*event);
                    }
                }
            }), this);
        notify_subs[path] = sub;
        g_object_set_data_full(G_OBJECT(proxy), "voicestick-device",
                               g_strdup(device_id.c_str()), g_free);
        notify_proxies[device_id].push_back(proxy);
        Call(proxy, "StartNotify");
    }

    void WatchConnections() {
        if (!alive) return;
        std::vector<std::pair<std::string, std::string>> active;
        std::vector<std::string> missing;
        std::vector<std::pair<std::string, std::string>> removed;
        {
            std::lock_guard lock(mutex);
            for (const auto& [id, path] : sessions) {
                if (!paired_ids.contains(id)) {
                    removed.emplace_back(id, path);
                } else {
                    active.emplace_back(id, path);
                }
            }
            for (const auto& id : paired_ids) {
                if (!sessions.contains(id) && !connecting.contains(id) &&
                    !cancelled.contains(id) && !stale_bond_ids.contains(id)) {
                    missing.push_back(id);
                }
            }
        }
        for (const auto& [id, path] : removed) {
            DropSession(id, "unpaired");
            DisconnectPathAsync(path);
        }
        for (const auto& [id, path] : active) {
            auto* device = MakeProxy(connection, path.c_str(), kDeviceIface);
            const bool connected = device && PropertyBool(device, "Connected");
            if (device) g_object_unref(device);
            if (!connected) DropSession(id, "connection lost");
        }
        if (!pairing_scan && !missing.empty()) {
            EnsureDiscovery();
            RefreshKnownDevices();
        }
    }

    void DisconnectPathAsync(const std::string& path) {
        if (!connection || path.empty()) return;
        auto* conn = static_cast<GDBusConnection*>(g_object_ref(connection));
        std::thread([conn, path] {
            if (auto* device = MakeProxy(conn, path.c_str(), kDeviceIface)) {
                Call(device, "Disconnect");
                g_object_unref(device);
            }
            g_object_unref(conn);
        }).detach();
    }

    std::string DeviceIdForProxy(GDBusProxy* proxy) const {
        const char* id = static_cast<const char*>(g_object_get_data(G_OBJECT(proxy), "voicestick-device"));
        return id ? id : "";
    }

    std::function<void(FirmwareUpdateProgress)> ota_progress;
    std::function<void(bool, std::string)> ota_done;
    std::uint32_t ota_written = 0;
    std::condition_variable ota_cv;

    void HandleOtaState(const FirmwareOtaStateEvent& event) {
        std::function<void(FirmwareUpdateProgress)> progress_cb;
        std::function<void(bool, std::string)> done_cb;
        FirmwareUpdateProgress progress;
        bool has_progress = false;
        bool finished = false;
        bool ok = false;
        std::string error_message;
        {
            std::lock_guard lock(mutex);
            if (ota_transfer_id != 0 && event.transfer_id && *event.transfer_id != ota_transfer_id) {
                return;
            }
            if (event.written) ota_written = *event.written;
            if (ota_progress) {
                progress.written_bytes = static_cast<int>(ota_written);
                progress.total_bytes = static_cast<int>(event.size.value_or(ota_total_bytes));
                progress.is_device_confirmed = event.written.has_value();
                progress_cb = ota_progress;
                has_progress = true;
            }
            if (event.event == "done" || event.event == "end") {
                finished = true;
                ok = true;
                done_cb = std::move(ota_done);
                ota_done = {};
                ota_progress = {};
                ota_active_device_id.clear();
                ota_transfer_id = 0;
                ota_total_bytes = 0;
            } else if (event.event == "error" || event.event == "abort") {
                finished = true;
                ok = false;
                error_message = event.code.empty() ? "OTA failed" : event.code;
                done_cb = std::move(ota_done);
                ota_done = {};
                ota_progress = {};
                ota_active_device_id.clear();
                ota_transfer_id = 0;
                ota_total_bytes = 0;
            }
        }
        ota_cv.notify_all();
        if (has_progress || finished) {
            RunOnUiThread([progress_cb = std::move(progress_cb), progress, has_progress,
                           done_cb = std::move(done_cb), finished, ok, error_message]() mutable {
                if (has_progress && progress_cb) progress_cb(progress);
                if (finished && done_cb) done_cb(ok, error_message);
            });
        }
    }

    void RefreshKnownDevices() {
        GError* error = nullptr;
        auto* result = g_dbus_connection_call_sync(
            connection, kBluez, "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 8000, nullptr, &error);
        if (!result) {
            if (error) g_error_free(error);
            return;
        }
        GVariant* objects = nullptr;
        g_variant_get(result, "(@a{oa{sa{sv}}})", &objects);
        GVariantIter iter;
        g_variant_iter_init(&iter, objects);
        const gchar* path = nullptr;
        GVariant* ifaces = nullptr;
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            if (g_variant_lookup(ifaces, kDeviceIface, "@a{sv}", nullptr)) {
                HandleDevice(path);
            }
            g_variant_unref(ifaces);
        }
        g_variant_unref(objects);
        g_variant_unref(result);
    }
};

BleCentralBluez::BleCentralBluez(std::vector<std::string> paired_device_ids)
    : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    impl_->paired_ids.insert(paired_device_ids.begin(), paired_device_ids.end());
}

BleCentralBluez::~BleCentralBluez() {
    Shutdown();
}

void BleCentralBluez::Start() {
    GError* error = nullptr;
    impl_->connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
    if (!impl_->connection) {
        LogBle(error ? error->message : "No system bus");
        if (error) g_error_free(error);
        if (on_scan_error) on_scan_error("Bluetooth is not available");
        return;
    }

    auto* result = g_dbus_connection_call_sync(
        impl_->connection, kBluez, "/", "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NONE, 8000, nullptr, &error);
    if (!result) {
        LogBle(error ? error->message : "BlueZ object manager failed");
        if (error) g_error_free(error);
        if (on_scan_error) on_scan_error("Turn on Bluetooth");
        return;
    }
    GVariant* objects = nullptr;
    g_variant_get(result, "(@a{oa{sa{sv}}})", &objects);
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const gchar* path = nullptr;
    GVariant* ifaces = nullptr;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        if (!impl_->adapter && g_variant_lookup(ifaces, kAdapterIface, "@a{sv}", nullptr)) {
            impl_->adapter_path = path;
            impl_->adapter = MakeProxy(impl_->connection, path, kAdapterIface);
        }
        g_variant_unref(ifaces);
    }
    g_variant_unref(objects);
    g_variant_unref(result);

    if (!impl_->adapter) {
        if (on_scan_error) on_scan_error("Turn on Bluetooth");
        return;
    }
    g_signal_connect(impl_->adapter, "g-properties-changed",
        G_CALLBACK(+[](GDBusProxy*, GVariant* changed, const gchar* const*, gpointer data) {
            gboolean powered = FALSE;
            if (g_variant_lookup(changed, "Powered", "b", &powered) && !powered) {
                static_cast<Impl*>(data)->discovering = false;
            }
        }), impl_.get());
    g_signal_connect(impl_->adapter, "notify::g-name-owner",
        G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
            static_cast<Impl*>(data)->discovering = false;
        }), impl_.get());
    impl_->object_signal = g_dbus_connection_signal_subscribe(
        impl_->connection, kBluez, "org.freedesktop.DBus.ObjectManager",
        "InterfacesAdded", "/", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
           GVariant* parameters, gpointer data) {
            auto* impl = static_cast<Impl*>(data);
            const gchar* path = nullptr;
            GVariant* interfaces = nullptr;
            g_variant_get(parameters, "(&o@a{sa{sv}})", &path, &interfaces);
            if (auto* device = g_variant_lookup_value(interfaces, kDeviceIface, G_VARIANT_TYPE_VARDICT)) {
                impl->HandleDevice(path, HasAdvertisingUpdate(device));
                g_variant_unref(device);
            }
            g_variant_unref(interfaces);
        },
        impl_.get(), nullptr);

    impl_->removed_signal = g_dbus_connection_signal_subscribe(
        impl_->connection, kBluez, "org.freedesktop.DBus.ObjectManager",
        "InterfacesRemoved", "/", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
           GVariant* parameters, gpointer data) {
            auto* impl = static_cast<Impl*>(data);
            const gchar* path = nullptr;
            GVariant* ifaces = nullptr;
            g_variant_get(parameters, "(&o@as)", &path, &ifaces);
            if (ifaces) {
                GVariantIter iter;
                g_variant_iter_init(&iter, ifaces);
                const gchar* iface = nullptr;
                while (g_variant_iter_next(&iter, "&s", &iface)) {
                    if (g_strcmp0(iface, kDeviceIface) == 0 && path) {
                        impl->DropSessionByPath(path, "device removed");
                        bool removed;
                        {
                            std::lock_guard lock(impl->mutex);
                            const auto matches = [path](const auto& entry) {
                                return entry.second.object_path == path;
                            };
                            std::erase_if(impl->scanned, matches);
                            removed = std::erase_if(impl->pairing_scanned, matches) != 0;
                        }
                        if (removed && impl->pairing_scan) impl->PublishScan();
                    }
                }
                g_variant_unref(ifaces);
            }
        },
        impl_.get(), nullptr);

    impl_->props_signal = g_dbus_connection_signal_subscribe(
        impl_->connection, kBluez, "org.freedesktop.DBus.Properties",
        "PropertiesChanged", nullptr, kDeviceIface, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar* object_path, const gchar*, const gchar*,
           GVariant* parameters, gpointer data) {
            auto* impl = static_cast<Impl*>(data);
            if (!object_path) return;
            GVariant* changed = nullptr;
            g_variant_get(parameters, "(&s@a{sv}@as)", nullptr, &changed, nullptr);
            if (changed) {
                const bool advertising_update = HasAdvertisingUpdate(changed);
                gboolean connected = FALSE;
                if (g_variant_lookup(changed, "Connected", "b", &connected) && !connected) {
                    impl->DropSessionByPath(object_path, "bluez disconnected");
                }
                g_variant_unref(changed);
                impl->HandleDevice(object_path, advertising_update);
            }
        },
        impl_.get(), nullptr);

    impl_->RefreshKnownDevices();
    impl_->EnsureDiscovery();
    impl_->watch_timeout = g_timeout_add_seconds(2, [](gpointer data) -> gboolean {
        auto* impl = static_cast<Impl*>(data);
        if (!impl->alive) return G_SOURCE_REMOVE;
        impl->WatchConnections();
        return G_SOURCE_CONTINUE;
    }, impl_.get());

    GError* login_error = nullptr;
    auto* login = g_dbus_proxy_new_sync(impl_->connection, G_DBUS_PROXY_FLAGS_NONE, nullptr,
                                        "org.freedesktop.login1", "/org/freedesktop/login1",
                                        "org.freedesktop.login1.Manager", nullptr, &login_error);
    if (login) {
        impl_->sleep_signal = g_signal_connect(login, "g-signal",
            reinterpret_cast<GCallback>(+[](GDBusProxy*, const gchar*, const gchar* signal, GVariant* params, gpointer data) {
                if (g_strcmp0(signal, "PrepareForSleep") != 0) return;
                gboolean sleeping = FALSE;
                g_variant_get(params, "(b)", &sleeping);
                auto* impl = static_cast<Impl*>(data);
                if (sleeping) {
                    std::vector<std::string> ids;
                    {
                        std::lock_guard lock(impl->mutex);
                        for (const auto& [id, _] : impl->sessions) ids.push_back(id);
                    }
                    for (const auto& id : ids) impl->DropSession(id, "system sleep");
                } else {
                    impl->EnsureDiscovery();
                    impl->RefreshKnownDevices();
                }
            }), impl_.get());
        g_object_set_data_full(G_OBJECT(impl_->adapter), "login1", login, g_object_unref);
    } else if (login_error) {
        g_error_free(login_error);
    }
}

void BleCentralBluez::UpdatePairedDeviceIds(const std::vector<std::string>& ids) {
    std::vector<std::pair<std::string, std::string>> removed;
    {
        std::lock_guard lock(impl_->mutex);
        std::set<std::string> updated(ids.begin(), ids.end());
        for (const auto& [id, path] : impl_->sessions) {
            if (!updated.contains(id)) {
                removed.emplace_back(id, path);
            }
        }
        impl_->paired_ids = std::move(updated);
        impl_->stale_bond_ids.clear();
        for (const auto& id : ids) {
            impl_->cancelled.erase(id);
        }
    }
    for (const auto& [id, path] : removed) {
        impl_->DropSession(id, "unpaired");
        impl_->DisconnectPathAsync(path);
    }
    if (impl_->connection && impl_->adapter) {
        impl_->EnsureDiscovery();
        impl_->RefreshKnownDevices();
        impl_->MaybeStopDiscovery();
    }
}

void BleCentralBluez::ConnectPairedDevice(const std::string& device_id,
                                          std::uint64_t bluetooth_address,
                                          BluetoothAddressKind,
                                          const std::string&) {
    std::string path;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->cancelled.erase(device_id);
        impl_->stale_bond_ids.erase(device_id);
        impl_->paired_ids.insert(device_id);
    }
    if (bluetooth_address != 0) {
        impl_->RefreshKnownDevices();
        {
            std::lock_guard lock(impl_->mutex);
            for (const auto& [id, device] : impl_->scanned) {
                if (id == device_id || device.bluetooth_address == bluetooth_address) {
                    path = device.object_path;
                    break;
                }
            }
        }
        if (!path.empty()) {
            impl_->ConnectPath(device_id, path);
            return;
        }
    }
    impl_->EnsureDiscovery();
}

void BleCentralBluez::SetVoiceWindow(const std::string& device_id, bool active) {
    if (active) {
        impl_->StartVoiceWindow(device_id);
        return;
    }
    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->proto_states.find(device_id);
        if (it == impl_->proto_states.end() || !it->second.nop_timer) return;
        g_source_remove(it->second.nop_timer);
        it->second.nop_timer = 0;
    }
    impl_->SendNopWindow(device_id, false);
}

void BleCentralBluez::SetDisplay(const std::string& scene,
                                 const std::string& text,
                                 const std::optional<std::string>& device_id) {
    const auto trimmed = TruncateUiText(text);
    std::vector<std::string> targets;
    {
        std::lock_guard lock(impl_->mutex);
        if (device_id) {
            auto it = impl_->proto_states.find(*device_id);
            if (it != impl_->proto_states.end() && it->second.initialized &&
                it->second.info && it->second.info->has_display) {
                targets.push_back(*device_id);
            }
        } else {
            for (const auto& [id, state] : impl_->proto_states) {
                if (state.initialized && state.info && state.info->has_display) {
                    targets.push_back(id);
                }
            }
        }
    }
    for (const auto& id : targets) {
        std::uint64_t request;
        {
            std::lock_guard lock(impl_->mutex);
            auto it = impl_->proto_states.find(id);
            if (it == impl_->proto_states.end()) continue;
            auto& state = it->second;
            if (state.display_powered_off) continue;
            if (state.last_display_scene == scene && state.last_display_text == trimmed) continue;
            state.last_display_scene = scene;
            state.last_display_text = trimmed;
            state.display_request = request = ++impl_->next_display_request;
        }
        impl_->WriteDisplay(id, scene, trimmed, request, true);
    }
}

void BleCentralBluez::SetDisplayPower(bool enabled, const std::optional<std::string>& device_id) {
    std::vector<std::string> targets;
    {
        std::lock_guard lock(impl_->mutex);
        if (device_id) {
            auto it = impl_->proto_states.find(*device_id);
            if (it != impl_->proto_states.end() && it->second.initialized &&
                it->second.info && it->second.info->SupportsDisplayPowerControl()) {
                targets.push_back(*device_id);
            }
        } else {
            for (const auto& [id, state] : impl_->proto_states) {
                if (state.initialized && state.info && state.info->SupportsDisplayPowerControl()) {
                    targets.push_back(id);
                }
            }
        }
    }
    const bool want_off = !enabled;
    for (const auto& id : targets) {
        {
            std::lock_guard lock(impl_->mutex);
            auto it = impl_->proto_states.find(id);
            if (it == impl_->proto_states.end()) continue;
            auto& state = it->second;
            if (state.last_requested_display_power_off == want_off) continue;
            if (enabled && !state.last_requested_display_power_off.has_value()) continue;
            state.display_powered_off = want_off;
            state.last_requested_display_power_off = want_off;
            state.display_request = ++impl_->next_display_request;
            state.last_display_scene.reset();
            state.last_display_text.reset();
        }
        impl_->SendRpc(
            id,
            [enabled](std::uint32_t rpc_id) {
                return BleProtocol::RpcDisplaySetPower(rpc_id, enabled);
            },
            [this, id, enabled, want_off](std::optional<ControlRpcResponse> reply) {
                if (reply && !reply->is_error) {
                    LogBle("BLE display.set_power ok dev=VS-" + id +
                           " enabled=" + (enabled ? "true" : "false"));
                    return;
                }
                LogBle("BLE display.set_power failed dev=VS-" + id +
                       (reply && !reply->error_message.empty() ? (": " + reply->error_message) : ""));
                std::lock_guard lock(impl_->mutex);
                auto it = impl_->proto_states.find(id);
                if (!impl_->alive || it == impl_->proto_states.end()) return;
                if (it->second.last_requested_display_power_off == want_off) {
                    it->second.last_requested_display_power_off.reset();
                    if (want_off) {
                        it->second.display_powered_off = false;
                    }
                }
            },
            8000, ControlUpdate::kDisplay);
    }
}

void BleCentralBluez::TriggerHaptic(double intensity,
                                    int duration_ms,
                                    int freq_hz,
                                    int brake,
                                    const std::optional<std::string>& device_id) {
    std::vector<std::string> targets;
    {
        std::lock_guard lock(impl_->mutex);
        if (device_id) {
            auto it = impl_->proto_states.find(*device_id);
            if (it != impl_->proto_states.end() && it->second.initialized) {
                targets.push_back(*device_id);
            }
        } else {
            for (const auto& [id, state] : impl_->proto_states) {
                if (state.initialized) {
                    targets.push_back(id);
                }
            }
        }
    }
    if (targets.empty()) return;
    const auto payload = BleProtocol::RpcOutputSetHapticNotification(intensity, duration_ms, freq_hz, brake);
    for (const auto& id : targets) {
        impl_->SendControlNotification(id, payload);
    }
}

void BleCentralBluez::ConsumeConfirmationPress(const std::string& id) {
    impl_->SetAudioInput(id, std::nullopt, true);
}

void BleCentralBluez::StartAudioIn(const std::string& id, InteractionMode mode) {
    impl_->SetAudioInput(id, mode);
}

void BleCentralBluez::StopAudioIn(const std::string& id) {
    impl_->SetAudioInput(id, std::nullopt);
}

void BleCentralBluez::StartImu(const std::string& device_id, bool include_gyro, int rate_hz, int lease_ms, bool hold) {
    std::uint16_t renew_stream_id = 0;
    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->proto_states.find(device_id);
        if (it == impl_->proto_states.end() || !it->second.initialized ||
            !it->second.info || !it->second.info->imu) {
            return;
        }
        const Impl::DeviceProtocolState::ImuRequest req{include_gyro, rate_hz, lease_ms, hold};
        if (!it->second.imu_rpc_pending &&
            it->second.imu_stream_id != 0 &&
            it->second.running_imu == req) {
            it->second.requested_imu = req;
            if (hold) return;
            renew_stream_id = it->second.imu_stream_id;
        } else {
            it->second.requested_imu = req;
        }
    }
    if (renew_stream_id != 0) {
        impl_->SendControlNotification(device_id, BleProtocol::RpcStreamRenewNotification(renew_stream_id));
        return;
    }
    impl_->UpdateImuStream(device_id);
}

void BleCentralBluez::RenewImu(const std::string& device_id) {
    std::uint16_t stream_id = 0;
    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->proto_states.find(device_id);
        if (it == impl_->proto_states.end() || !it->second.initialized) return;
        if (it->second.requested_imu == it->second.running_imu) {
            stream_id = it->second.imu_stream_id;
        }
    }
    if (stream_id != 0) {
        impl_->SendControlNotification(device_id, BleProtocol::RpcStreamRenewNotification(stream_id));
    } else {
        impl_->UpdateImuStream(device_id);
    }
}

void BleCentralBluez::StopImu(const std::string& device_id) {
    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->proto_states.find(device_id);
        if (it == impl_->proto_states.end() || !it->second.initialized) return;
        it->second.requested_imu.reset();
    }
    impl_->UpdateImuStream(device_id);
}

std::vector<std::string> BleCentralBluez::ConnectedReadyDeviceIds() const {
    std::vector<std::string> ids;
    std::lock_guard lock(impl_->mutex);
    for (const auto& [id, state] : impl_->proto_states) {
        if (state.initialized) ids.push_back(id);
    }
    return ids;
}

bool BleCentralBluez::SupportsFirmwareUpdate(const std::string& device_id) const {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->ota_rx_paths.find(device_id);
    return impl_->sessions.contains(device_id) && it != impl_->ota_rx_paths.end() && !it->second.empty();
}

void BleCentralBluez::UpdateFirmware(ByteVector image,
                                     const std::string& device_id,
                                     std::function<void(FirmwareUpdateProgress)> progress,
                                     std::function<void(bool, std::string)> completion) {
    std::string ota_path;
    std::size_t ota_max_write_len = 172;
    std::size_t window_bytes = 0;
    bool sf32 = false;
    bool can_write_without_rsp = false;
    bool is_legacy = false;
    gint64 legacy_ready_sent_at_us = 0;
    std::uint32_t transfer_id = 1;
    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->ota_rx_paths.find(device_id);
        if (!impl_->sessions.contains(device_id) || it == impl_->ota_rx_paths.end() || it->second.empty()) {
            completion(false, "Device does not support firmware update");
            return;
        }
        ota_path = it->second;
        auto state_it = impl_->proto_states.find(device_id);
        if (state_it != impl_->proto_states.end()) {
            ota_max_write_len = state_it->second.ota_max_write_len;
            can_write_without_rsp = state_it->second.ota_write_without_response;
            if (state_it->second.info) {
                sf32 = state_it->second.info->hardware == "voicestick_sf32";
                if (state_it->second.info->ota) {
                    ota_max_write_len = std::min<std::size_t>(
                        ota_max_write_len, 12 + state_it->second.info->ota->max_chunk_bytes);
                    if (can_write_without_rsp) {
                        window_bytes = state_it->second.info->ota->window_bytes;
                    }
                }
            }
            is_legacy = !state_it->second.info.has_value();
            legacy_ready_sent_at_us = state_it->second.legacy_ready_sent_at_us;
        }
        const auto chunk_size_opt = BleProtocol::OtaChunkSize(ota_max_write_len);
        if (!chunk_size_opt) {
            completion(false, "Bluetooth write size is too small for firmware update");
            return;
        }
        transfer_id = impl_->ota_next_transfer_id++;
        if (impl_->ota_next_transfer_id == 0) impl_->ota_next_transfer_id = 1;
        impl_->firmware_cancel = false;
        impl_->ota_progress = std::move(progress);
        impl_->ota_done = std::move(completion);
        impl_->ota_written = 0;
        impl_->ota_active_device_id = device_id;
        impl_->ota_transfer_id = transfer_id;
        impl_->ota_total_bytes = static_cast<std::uint32_t>(image.size());
    }
    if (is_legacy && legacy_ready_sent_at_us == 0) {
        if (impl_->EnsureLegacyReadySent(device_id)) {
            std::lock_guard lock(impl_->mutex);
            auto state_it = impl_->proto_states.find(device_id);
            if (state_it != impl_->proto_states.end()) {
                legacy_ready_sent_at_us = state_it->second.legacy_ready_sent_at_us;
            }
        }
    }
    const std::size_t chunk_size = BleProtocol::OtaChunkSize(ota_max_write_len).value_or(160);
    std::thread([this, image = std::move(image), ota_path, device_id, transfer_id,
                 chunk_size, window_bytes, sf32, can_write_without_rsp, is_legacy, legacy_ready_sent_at_us]() {
        if (is_legacy && legacy_ready_sent_at_us != 0) {
            const gint64 elapsed_us = g_get_monotonic_time() - legacy_ready_sent_at_us;
            constexpr gint64 kSettleUs = 800 * 1000;
            constexpr gint64 kMinSleepUs = 50 * 1000;
            if (elapsed_us < kSettleUs - kMinSleepUs) {
                g_usleep(static_cast<gulong>(kSettleUs - elapsed_us));
            }
        }
        if (impl_->firmware_cancel || !impl_->alive) {
            impl_->FailOta("Cancelled");
            return;
        }
        auto* ota_proxy = MakeProxy(impl_->connection, ota_path.c_str(), kGattCharIface);
        if (!ota_proxy) {
            impl_->FailOta("Failed to open firmware update characteristic");
            return;
        }
        struct ProxyGuard {
            GDBusProxy* p;
            ~ProxyGuard() { if (p) g_object_unref(p); }
        } guard{ota_proxy};

        if (!WriteCharacteristicProxy(ota_proxy,
                                      BleProtocol::OtaBeginPayload(static_cast<std::uint32_t>(image.size()), transfer_id),
                                      "request")) {
            impl_->FailOta("Failed to start firmware transfer");
            return;
        }
        constexpr int kPacketsPerBatch = 16;
        const int packets_per_ack = (!sf32 && can_write_without_rsp) ? kPacketsPerBatch : 1;
        int packets_since_ack = 0;
        std::size_t offset = 0;
        while (offset < image.size()) {
            if (impl_->firmware_cancel || !impl_->alive) {
                WriteCharacteristicProxy(ota_proxy, BleProtocol::OtaAbortPayload(transfer_id), "request");
                impl_->FailOta("Cancelled");
                return;
            }
            if (window_bytes > 0) {
                std::size_t confirmed = 0;
                {
                    std::unique_lock lock(impl_->mutex);
                    const bool ready = impl_->ota_cv.wait_for(lock, std::chrono::seconds(15), [&] {
                        return impl_->firmware_cancel || !impl_->alive ||
                               impl_->ota_transfer_id != transfer_id ||
                               static_cast<std::size_t>(impl_->ota_written) + window_bytes > offset;
                    });
                    if (impl_->firmware_cancel || !impl_->alive) {
                        lock.unlock();
                        WriteCharacteristicProxy(ota_proxy, BleProtocol::OtaAbortPayload(transfer_id), "request");
                        impl_->FailOta("Cancelled");
                        return;
                    }
                    if (impl_->ota_transfer_id != transfer_id) return;
                    if (!ready) {
                        lock.unlock();
                        impl_->FailOta("Timed out waiting for BLE OTA sector confirmation");
                        return;
                    }
                    confirmed = impl_->ota_written;
                }
                const auto end = std::min(offset + chunk_size, std::min(confirmed + window_bytes, image.size()));
                if (!WriteCharacteristicProxy(ota_proxy,
                                              BleProtocol::OtaDataPayload(transfer_id, static_cast<std::uint32_t>(offset),
                                                                          std::span(image.data() + offset, end - offset)),
                                              "command")) {
                    impl_->FailOta("Failed while writing firmware data");
                    return;
                }
                offset = end;
                continue;
            }

            const auto end = std::min(offset + chunk_size, image.size());
            const bool acknowledge = ++packets_since_ack == packets_per_ack || end == image.size();
            if (!WriteCharacteristicProxy(ota_proxy,
                                          BleProtocol::OtaDataPayload(transfer_id, static_cast<std::uint32_t>(offset),
                                                                      std::span(image.data() + offset, end - offset)),
                                          acknowledge ? "request" : "command")) {
                impl_->FailOta("Failed while writing firmware data");
                return;
            }
            offset = end;
            if (!acknowledge) continue;
            packets_since_ack = 0;
            std::function<void(FirmwareUpdateProgress)> progress_cb;
            {
                std::lock_guard lock(impl_->mutex);
                progress_cb = impl_->ota_progress;
            }
            if (progress_cb) {
                FirmwareUpdateProgress p;
                p.written_bytes = static_cast<int>(end);
                p.total_bytes = static_cast<int>(image.size());
                RunOnUiThread([progress_cb = std::move(progress_cb), p]() mutable {
                    progress_cb(p);
                });
            }
        }
        if (window_bytes > 0) {
            std::unique_lock lock(impl_->mutex);
            const bool ready = impl_->ota_cv.wait_for(lock, std::chrono::seconds(15), [&] {
                return impl_->firmware_cancel || !impl_->alive ||
                       impl_->ota_transfer_id != transfer_id ||
                       static_cast<std::size_t>(impl_->ota_written) >= image.size();
            });
            if (impl_->firmware_cancel || !impl_->alive) {
                lock.unlock();
                WriteCharacteristicProxy(ota_proxy, BleProtocol::OtaAbortPayload(transfer_id), "request");
                impl_->FailOta("Cancelled");
                return;
            }
            if (impl_->ota_transfer_id != transfer_id) return;
            if (!ready) {
                lock.unlock();
                impl_->FailOta("Timed out waiting for final BLE OTA sector confirmation");
                return;
            }
        }
        if (!WriteCharacteristicProxy(ota_proxy,
                                      BleProtocol::OtaEndPayload(transfer_id, static_cast<std::uint32_t>(image.size())),
                                      "request")) {
            impl_->FailOta("Failed to finalize firmware transfer");
            return;
        }
    }).detach();
}

void BleCentralBluez::CancelFirmwareUpdate() {
    impl_->firmware_cancel = true;
    impl_->ota_cv.notify_all();
}

bool BleCentralBluez::IsConnected(const std::string& device_id) const {
    std::lock_guard lock(impl_->mutex);
    return impl_->sessions.contains(device_id);
}

void BleCentralBluez::CancelPendingConnect(const std::string& device_id) {
    std::lock_guard lock(impl_->mutex);
    impl_->cancelled.insert(device_id);
}

void BleCentralBluez::Shutdown() {
    impl_->alive = false;
    impl_->alive_token->store(false);
    std::vector<GDBusProxy*> control_proxies_to_unref;
    {
        std::lock_guard lock(impl_->mutex);
        for (auto& [_, proxy] : impl_->control_proxies) {
            if (proxy) control_proxies_to_unref.push_back(proxy);
        }
        impl_->control_proxies.clear();
    }
    for (auto* proxy : control_proxies_to_unref) g_object_unref(proxy);
    if (impl_->watch_timeout) {
        g_source_remove(impl_->watch_timeout);
        impl_->watch_timeout = 0;
    }
    if (!impl_->connection) return;
    if (impl_->discovering && impl_->adapter) {
        Call(impl_->adapter, "StopDiscovery");
        impl_->discovering = false;
    }
    if (impl_->object_signal) {
        g_dbus_connection_signal_unsubscribe(impl_->connection, impl_->object_signal);
        impl_->object_signal = 0;
    }
    if (impl_->removed_signal) {
        g_dbus_connection_signal_unsubscribe(impl_->connection, impl_->removed_signal);
        impl_->removed_signal = 0;
    }
    if (impl_->props_signal) {
        g_dbus_connection_signal_unsubscribe(impl_->connection, impl_->props_signal);
        impl_->props_signal = 0;
    }
    if (impl_->adapter) {
        g_object_unref(impl_->adapter);
        impl_->adapter = nullptr;
    }
    g_object_unref(impl_->connection);
    impl_->connection = nullptr;
}

void BleCentralBluez::StartPairingScan() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->pairing_scanned.clear();
        impl_->last_scan_publish_us = 0;
    }
    impl_->pairing_scan = true;
    impl_->EnsureDiscovery();
    // Include an existing live bond for Restore, even when it no longer advertises.
    impl_->RefreshKnownDevices();
    impl_->PublishScan();
}

void BleCentralBluez::StopPairingScan() {
    impl_->pairing_scan = false;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->pairing_scanned.clear();
    }
    CancelPairingAttempt();
    impl_->MaybeStopDiscovery();
}

void BleCentralBluez::CancelPairingAttempt() {
    impl_->pairing_generation.fetch_add(1);
}

void BleCentralBluez::PairScannedDevice(const ScannedBleDevice& device,
                                        std::function<void(std::string)> on_status,
                                        std::function<void(PairingAttemptResult)> on_complete) {
    if (!impl_->connection || device.object_path.empty()) {
        if (on_complete) {
            on_complete(PairingAttemptResult{
                false, false, "Press the main voice button while disconnected and try again"});
        }
        return;
    }
    const auto gen = impl_->pairing_generation.fetch_add(1) + 1;
    if (on_status) on_status(device.restore_connection ? "Checking device authorization…"
                                                       : "Connecting to " + device.name + "…");
    auto* conn = static_cast<GDBusConnection*>(g_object_ref(impl_->connection));
    std::thread([this, conn, device, gen, on_status = std::move(on_status),
                 on_complete = std::move(on_complete)]() mutable {
        auto status = [&](std::string message) {
            if (!on_status) return;
            RunOnUiThread([this, alive = impl_->alive_token, gen, on_status, message = std::move(message)] {
                if (alive->load() && impl_->pairing_generation.load() == gen) on_status(message);
            });
        };
        auto finish = [&](PairingAttemptResult result) {
            g_object_unref(conn);
            if (!impl_->alive || impl_->pairing_generation.load() != gen) return;
            RunOnUiThread([on_complete = std::move(on_complete), result = std::move(result)]() mutable {
                if (on_complete) on_complete(result);
            });
        };

        auto* dev_proxy = MakeProxy(conn, device.object_path.c_str(), kDeviceIface);
        if (!dev_proxy) {
            finish(PairingAttemptResult{
                false, false, "Press the main voice button while disconnected and try again"});
            return;
        }
        const auto advertisement = GetPairingAdvertisement(
            dev_proxy, PropertyOptionalInt16(dev_proxy, "RSSI").value_or(0));
        if (device.restore_connection && !IsConnectedVoiceStickBond(dev_proxy)) {
            g_object_unref(dev_proxy);
            finish(PairingAttemptResult{false, false, "System connection changed. Select the device again."});
            return;
        }
        if (!device.restore_connection && advertisement == PairingAdvertisement::None) {
            g_object_unref(dev_proxy);
            finish(PairingAttemptResult{
                false, false, "Pairing window closed. Press the main voice button and try again"});
            return;
        }
        if (advertisement == PairingAdvertisement::Legacy && !device.requires_authorization) {
            g_object_unref(dev_proxy);
            finish(PairingAttemptResult{true, false, ""});
            return;
        }
        std::string last_error;
        bool peer_removed = false;
        const bool had_bond = PropertyBool(dev_proxy, "Paired") || PropertyBool(dev_proxy, "Bonded");
        if (!device.restore_connection && !had_bond) status("Confirm the Bluetooth prompt if shown");
        if (!device.restore_connection && !had_bond && !PairVoiceStick(dev_proxy, &last_error) &&
            Lower(last_error).find("alreadyexists") == std::string::npos) {
            if (PropertyBool(dev_proxy, "Connected")) Call(dev_proxy, "Disconnect");
            g_object_unref(dev_proxy);
            finish(PairingAttemptResult{false, false,
                "Pairing with " + device.name + " failed. Press its main voice button while disconnected, then try again."});
            return;
        }
        if (!device.restore_connection && !PropertyBool(dev_proxy, "Connected")) {
            if (!CallWithError(dev_proxy, "Connect", nullptr, &last_error, 15000)) {
                peer_removed = had_bond && IsAuthOrBondError(last_error);
                g_object_unref(dev_proxy);
                finish(PairingAttemptResult{
                    false, peer_removed,
                    peer_removed ? ("Forget " + device.name + " in Bluetooth settings")
                                 : "Press the main voice button while disconnected and try again"});
                return;
            }
        }
        const gint64 deadline_us = g_get_monotonic_time() + 45LL * 1000 * 1000;
        if (!PropertyBool(dev_proxy, "ServicesResolved")) {
            status("Connected to " + device.name + ". Waiting for Bluetooth services…");
        }
        bool saw_connection = false;
        while (impl_->alive && impl_->pairing_generation.load() == gen &&
               g_get_monotonic_time() < deadline_us &&
               !PropertyBool(dev_proxy, "ServicesResolved")) {
            const bool connected = PropertyBool(dev_proxy, "Connected");
            if (saw_connection && !connected) break;
            saw_connection = connected;
            g_usleep(100 * 1000);
        }
        if (!impl_->alive || impl_->pairing_generation.load() != gen) {
            if (!device.restore_connection) Call(dev_proxy, "Disconnect");
            g_object_unref(dev_proxy);
            g_object_unref(conn);
            return;
        }
        if (!PropertyBool(dev_proxy, "ServicesResolved")) {
            const bool connected = PropertyBool(dev_proxy, "Connected");
            if (connected && !device.restore_connection) Call(dev_proxy, "Disconnect");
            g_object_unref(dev_proxy);
            finish(PairingAttemptResult{
                false, false, connected ? "Bluetooth service discovery did not finish for " + device.name + ". Try connecting again."
                                        : device.name + " disconnected before Bluetooth service discovery finished."});
            return;
        }

        // Locate the authorized characteristic (...5108) under device.object_path
        std::string authorized_path;
        GError* om_err = nullptr;
        auto* om = g_dbus_connection_call_sync(
            conn, kBluez, "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 8000, nullptr, &om_err);
        if (om_err) g_error_free(om_err);
        if (om) {
            GVariant* objects = nullptr;
            g_variant_get(om, "(@a{oa{sa{sv}}})", &objects);
            GVariantIter iter;
            g_variant_iter_init(&iter, objects);
            const gchar* path = nullptr;
            GVariant* ifaces = nullptr;
            while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &ifaces)) {
                if (std::string(path).rfind(device.object_path, 0) == 0) {
                    GVariant* props = nullptr;
                    if (g_variant_lookup(ifaces, kGattCharIface, "@a{sv}", &props)) {
                        const gchar* uuid = nullptr;
                        if (g_variant_lookup(props, "UUID", "&s", &uuid) && uuid &&
                            UuidMatch(uuid, kAuthorizedUuid)) {
                            authorized_path = path;
                        }
                        g_variant_unref(props);
                    }
                }
                g_variant_unref(ifaces);
            }
            g_variant_unref(objects);
            g_variant_unref(om);
        }

        if (authorized_path.empty()) {
            LogBle("Bluetooth service discovery did not expose the authorization characteristic for " + device.name);
            if (!device.restore_connection) Call(dev_proxy, "Disconnect");
            g_object_unref(dev_proxy);
            finish(PairingAttemptResult{false, false,
                "Bluetooth did not find the VoiceStick authorization service on " + device.name + ". Try connecting again."});
            return;
        }
        std::string read_err;
        const auto bytes = ReadCharacteristic(conn, authorized_path, &read_err);
        const bool authorized = bytes && bytes->size() == 1 && (*bytes)[0] == 1;
        peer_removed = had_bond && IsAuthOrBondError(read_err);
        if (!device.restore_connection) Call(dev_proxy, "Disconnect");
        g_object_unref(dev_proxy);
        if (authorized) {
            {
                std::lock_guard lock(impl_->mutex);
                impl_->stale_bond_ids.erase(device.device_id);
            }
            finish(PairingAttemptResult{true, false, ""});
            return;
        }
        finish(PairingAttemptResult{
            false, peer_removed,
            peer_removed ? ("Forget " + device.name + " in Bluetooth settings")
                : device.restore_connection ? "The device could not confirm this computer as its owner."
                                            : "Press the main voice button while disconnected and try again"});
    }).detach();
}

std::vector<ScannedBleDevice> BleCentralBluez::ScannedDevices() const {
    std::lock_guard lock(impl_->mutex);
    std::vector<ScannedBleDevice> devices;
    for (const auto& [_, device] : impl_->pairing_scanned) devices.push_back(device);
    return devices;
}

} // namespace voicestick

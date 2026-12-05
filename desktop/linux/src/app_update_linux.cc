#include "app_update_linux.h"

#include "firmware_manifest.h"
#include "http_client_linux.h"
#include "log.h"
#include "version.h"

#include <expat.h>
#include <gio/gio.h>

#include <charconv>
#include <filesystem>
#include <memory>
#include <regex>
#include <string_view>
#include <type_traits>
#include <vector>

namespace voicestick {
namespace {

constexpr char kUpdateUrl[] = "https://78.github.io/voicestick/appcast.xml";
constexpr char kReleaseRoot[] = "https://github.com/78/voicestick/releases/";
constexpr std::string_view kSparkleNamespace = "http://www.andymatuschak.org/xml-namespaces/sparkle|";
constexpr std::string_view kVoiceStickNamespace = "https://78.github.io/voicestick/appcast|";
constexpr std::size_t kMaxAppcastSize = 256 * 1024;
constexpr std::size_t kMaxPackageSize = 64 * 1024 * 1024;

struct AppcastEntries {
    XML_Parser parser;
    std::vector<std::string> elements;
    std::optional<LinuxAppRelease> latest;
    bool invalid_linux_entry = false;
};

std::string_view Attribute(const XML_Char** attributes, std::string_view name,
                           std::string_view namespace_prefix = {}) {
    for (; *attributes; attributes += 2) {
        const std::string_view key = attributes[0];
        if (key.starts_with(namespace_prefix) && key.substr(namespace_prefix.size()) == name) {
            return attributes[1];
        }
    }
    return {};
}

std::optional<LinuxAppRelease> ParseLinuxEnclosure(const XML_Char** attributes) {
    const auto version = Attribute(attributes, "version", kSparkleNamespace);
    const auto digest = Attribute(attributes, "sha256", kVoiceStickNamespace);
    const auto length = Attribute(attributes, "length");
    static const std::regex version_pattern(R"([0-9]{1,9}\.[0-9]{1,9}\.[0-9]{1,9})");
    static const std::regex digest_pattern("[0-9a-f]{64}");
    if (version.empty() || digest.size() != 64 ||
        !std::regex_match(version.begin(), version.end(), version_pattern) ||
        !std::regex_match(digest.begin(), digest.end(), digest_pattern) || length.empty()) {
        return std::nullopt;
    }
    std::size_t size = 0;
    const auto parsed = std::from_chars(length.data(), length.data() + length.size(), size);
    if (parsed.ec != std::errc{} || parsed.ptr != length.data() + length.size() || size == 0 ||
        size > kMaxPackageSize) {
        return std::nullopt;
    }
    LinuxAppRelease release{std::string(version), std::string(digest), size};
    if (Attribute(attributes, "url") != release.PackageUrl()) return std::nullopt;
    return release;
}

struct TemporaryDirectory {
    std::filesystem::path path;
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

int RunCommand(const gchar* const* arguments, std::string& output, std::string& detail) {
    GError* error = nullptr;
    auto* process = g_subprocess_newv(
        arguments, static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                G_SUBPROCESS_FLAGS_STDERR_PIPE), &error);
    if (!process) {
        detail = error->message;
        g_error_free(error);
        return -1;
    }

    gchar* stdout_text = nullptr;
    gchar* stderr_text = nullptr;
    const bool completed = g_subprocess_communicate_utf8(
        process, nullptr, nullptr, &stdout_text, &stderr_text, &error);
    if (stdout_text) output = stdout_text;
    if (stderr_text) detail = stderr_text;
    if (error) detail = error->message;
    const int status = completed && g_subprocess_get_if_exited(process)
        ? g_subprocess_get_exit_status(process) : -1;
    g_free(stdout_text);
    g_free(stderr_text);
    g_clear_error(&error);
    g_object_unref(process);
    return status;
}

} // namespace

std::string LinuxAppRelease::PageUrl() const {
    return std::string(kReleaseRoot) + "tag/linux-v" + version;
}

std::string LinuxAppRelease::PackageName() const {
    return "voicestick_" + version + "_amd64.deb";
}

std::string LinuxAppRelease::PackageUrl() const {
    return std::string(kReleaseRoot) + "download/linux-v" + version + "/" + PackageName();
}

bool LinuxAppRelease::MatchesPackage(std::span<const std::uint8_t> bytes) const {
    return bytes.size() == size && Sha256Hex(bytes) == sha256;
}

LinuxAppUpdate ParseLinuxAppUpdate(const std::string& manifest, const std::string& current_version) {
    if (manifest.size() > kMaxAppcastSize) return {.error = "The app update feed is too large."};
    std::unique_ptr<std::remove_pointer_t<XML_Parser>, decltype(&XML_ParserFree)> parser(
        XML_ParserCreateNS(nullptr, '|'), XML_ParserFree);
    if (!parser) return {.error = "Could not read the app update feed."};

    AppcastEntries entries{.parser = parser.get()};
    XML_SetUserData(parser.get(), &entries);
    XML_SetElementHandler(parser.get(),
        +[](void* data, const XML_Char* name, const XML_Char** attributes) {
            auto& entries = *static_cast<AppcastEntries*>(data);
            auto& elements = entries.elements;
            elements.emplace_back(name);
            if (elements.size() != 4 || elements[0] != "rss" || elements[1] != "channel" ||
                elements[2] != "item" || elements[3] != "enclosure" ||
                Attribute(attributes, "os", kSparkleNamespace) != "linux") {
                return;
            }
            auto release = ParseLinuxEnclosure(attributes);
            if (!release) {
                entries.invalid_linux_entry = true;
            } else if (!entries.latest || FirmwareVersion::IsOlderThan(entries.latest->version, release->version)) {
                entries.latest = std::move(release);
            }
        },
        +[](void* data, const XML_Char*) { static_cast<AppcastEntries*>(data)->elements.pop_back(); });
    XML_SetStartDoctypeDeclHandler(parser.get(), +[](void* data, const XML_Char*, const XML_Char*,
                                                     const XML_Char*, int) {
        XML_StopParser(static_cast<AppcastEntries*>(data)->parser, XML_FALSE);
    });
    if (XML_Parse(parser.get(), manifest.data(), static_cast<int>(manifest.size()), XML_TRUE) != XML_STATUS_OK ||
        entries.invalid_linux_entry) {
        return {.error = "The app update feed is invalid."};
    }
    if (!entries.latest) return {.error = "The app update feed has no Linux release."};
    if (!FirmwareVersion::IsOlderThan(current_version, entries.latest->version)) return {};
    return {.release = std::move(entries.latest)};
}

LinuxAppUpdate CheckLinuxAppUpdate() {
#if defined(__x86_64__)
    const auto response = HttpGetLimited(kUpdateUrl, kMaxAppcastSize, false);
    if (!response.ok()) return {.error = response.error};
    return ParseLinuxAppUpdate(response.body, VOICESTICK_VERSION_STR);
#else
    return {.error = "VoiceStick publishes Linux updates for amd64 only."};
#endif
}

bool CanInstallLinuxAppUpdate() {
    std::error_code error;
    return std::filesystem::read_symlink("/proc/self/exe", error) == kInstalledAppPath &&
           g_file_test("/usr/bin/pkexec", G_FILE_TEST_IS_EXECUTABLE);
}

LinuxAppInstallResult InstallLinuxAppUpdate(const LinuxAppRelease& release) {
    const auto response = HttpGetLimited(release.PackageUrl(), release.size, true);
    if (!response.ok()) return {.error = response.error};
    const auto bytes = std::span(reinterpret_cast<const std::uint8_t*>(response.body.data()), response.body.size());
    if (!release.MatchesPackage(bytes)) {
        return {.error = "The downloaded package failed its SHA-256 check."};
    }

    GError* error = nullptr;
    gchar* temp_dir = g_dir_make_tmp("voicestick-update-XXXXXX", &error);
    if (!temp_dir) {
        LinuxAppInstallResult result{.error = error->message};
        g_error_free(error);
        return result;
    }
    TemporaryDirectory directory{temp_dir};
    g_free(temp_dir);
    const auto package = directory.path / release.PackageName();
    if (!g_file_set_contents(package.c_str(), response.body.data(), response.body.size(), &error)) {
        LinuxAppInstallResult result{.error = error->message};
        g_error_free(error);
        return result;
    }

    const gchar* inspect[] = {
        "/usr/bin/dpkg-deb", "--show", "--showformat=${Package}\n${Version}\n${Architecture}\n",
        package.c_str(), nullptr
    };
    std::string output;
    std::string detail;
    if (RunCommand(inspect, output, detail) != 0 || output != "voicestick\n" + release.version + "\namd64\n") {
        return {.error = "The downloaded Debian package does not match this update."};
    }

    // Authorize only the explicitly selected package. APT refuses removals and
    // aborts on a downgrade in noninteractive mode.
    const gchar* install[] = {
        "/usr/bin/pkexec", "--disable-internal-agent", "/usr/bin/apt-get", "--assume-yes",
        "--no-remove", "install", package.c_str(), nullptr
    };
    const int status = RunCommand(install, output, detail);
    if (status == 0) return {.status = LinuxAppInstallStatus::kInstalled};
    if (status == 126) return {.status = LinuxAppInstallStatus::kCancelled};
    LogApp("App update installation failed (exit " + std::to_string(status) + "): " + TrimCopy(detail));
    return {.error = "The package manager could not install the update. "
                     "Check administrator authentication or try installing the package from the release page."};
}

} // namespace voicestick

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace voicestick {

inline constexpr char kInstalledAppPath[] = "/usr/bin/VoiceStick";

struct LinuxAppRelease {
    std::string version;
    std::string sha256;
    std::size_t size;

    std::string PageUrl() const;
    std::string PackageName() const;
    std::string PackageUrl() const;
    bool MatchesPackage(std::span<const std::uint8_t> bytes) const;
};

struct LinuxAppUpdate {
    std::optional<LinuxAppRelease> release;
    std::string error;
};

LinuxAppUpdate ParseLinuxAppUpdate(const std::string& manifest, const std::string& current_version);
LinuxAppUpdate CheckLinuxAppUpdate();
bool CanInstallLinuxAppUpdate();

enum class LinuxAppInstallStatus { kInstalled, kCancelled, kFailed };

struct LinuxAppInstallResult {
    LinuxAppInstallStatus status = LinuxAppInstallStatus::kFailed;
    std::string error;
};

LinuxAppInstallResult InstallLinuxAppUpdate(const LinuxAppRelease& release);

} // namespace voicestick

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace github_updater {

constexpr const char* kInstalledNroPath = "sdmc:/switch/fns-dvr/fns-dvr.nro";

struct ReleaseInfo {
    bool ok = false;
    bool updateAvailable = false;
    std::string latestVersion;
    std::string releaseName;
    std::string downloadUrl;
    std::string errorMessage;
};

// Accepts "owner/repo" or "https://github.com/owner/repo" and returns "owner/repo"
std::string normalizeRepo(const std::string& raw);

// Compares two version strings (e.g. "v1.2.0" vs "1.1.0"). Returns >0 if a > b.
int compareVersions(const std::string& a, const std::string& b);

// Queries GitHub Releases API for latest release and .nro asset URL.
ReleaseInfo checkLatestRelease(const std::string& ownerRepo,
                               const std::string& currentVersion);

// Streams the .nro directly to SD card (.tmp), validates NRO0 header,
// atomically replaces targetNroPath, and optionally schedules envSetNextLoad.
bool downloadAndInstall(const std::string& downloadUrl,
                        const std::string& targetNroPath,
                        std::string& outError,
                        const std::function<void(int percent, int64_t dlNow, int64_t dlTotal)>& progressCb = nullptr,
                        const std::atomic<bool>* cancelFlag = nullptr);

} // namespace github_updater

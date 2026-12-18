// Optional online update from GitHub Releases (the only network feature; disabled by the autoUpdate setting).
// Uses WinHTTP for the GitHub REST API and asset download; SHA-256 (BCrypt) is verified when GitHub
// provides the asset digest. Installed copies are updated by running the downloaded setup silently after
// the application exits; portable copies download the portable zip for manual replacement.
#pragma once

#include "common/Common.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace sr {

struct UpdateInfo {
    bool available = false;
    std::string version;          // without leading 'v'
    std::string notes;            // release body (UTF-8)
    std::wstring assetName;
    std::wstring assetUrl;
    int64_t assetSize = 0;
    std::string assetSha256;      // lowercase hex, empty if GitHub did not provide a digest
    std::wstring htmlUrl;
};

enum class UpdatePhase { Idle, Checking, UpToDate, Available, Downloading, ReadyToInstall, Error };

struct UpdateStatus {
    UpdatePhase phase = UpdatePhase::Idle;
    std::string currentVersion;
    UpdateInfo info;
    double progress = 0.0;        // 0..1 while downloading
    std::wstring message;         // human readable (Russian) status / error
    std::wstring downloadedPath;  // valid in ReadyToInstall
    bool portableAsset = false;   // downloaded asset is the portable zip (no silent install)
    bool autoCheck = false;       // last check was automatic
};

class UpdateChecker {
public:
    using StatusCallback = std::function<void(const UpdateStatus&)>;

    UpdateChecker();
    ~UpdateChecker();
    UpdateChecker(const UpdateChecker&) = delete;
    UpdateChecker& operator=(const UpdateChecker&) = delete;

    // downloadDir: where update assets are stored (created on demand).
    void Configure(const std::string& currentVersion, const std::wstring& downloadDir, StatusCallback onStatus);
    // Starts (or stops) the daily background check: first check after a short delay, then every 24 h.
    void StartAutoCheck(bool enabled, bool portableMode);
    void CheckNow(bool portableMode);
    void DownloadAsync(bool portableMode);
    void CancelDownload();
    // Launches the silent installer after this process exits and restarts the installed application.
    // Returns false (and sets reason) when the application is not an installed copy or the update is not ready.
    bool InstallAndRestart(std::wstring* reason = nullptr);
    UpdateStatus Status() const;
    void Shutdown();

    // Pure helpers (unit-testable without network).
    static int CompareVersions(const std::string& a, const std::string& b);
    static bool ParseLatestRelease(const std::string& json, const std::string& currentVersion, bool preferPortableZip, UpdateInfo& out,
                                   std::string* err);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

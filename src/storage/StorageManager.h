// Storage helpers: save locations, file naming, game detection, disk quota enforcement.
#pragma once

#include "common/Settings.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sr {

class StorageManager {
public:
    struct FileEntry {
        std::wstring path;
        int64_t writeTime = 0;  // FILETIME as int64
        uint64_t size = 0;
    };

    static std::wstring SanitizeName(const std::wstring& name);

    // Executable name (without .exe) of the foreground window; "Desktop" for the shell / unknown processes.
    static std::wstring DetectForegroundGame();

    static std::wstring ResolveSaveDir(const Settings& s);
    // Directory for new files: <saveDir>\[<game>\] when organizeByGame is enabled.
    static std::wstring TargetDirectory(const Settings& s, const std::wstring& game);
    static std::wstring MakeBaseName(const std::wstring& kind, const std::wstring& gameSuffix = {});

    // Lists .mp4/.mkv files (newest first is NOT guaranteed; sorted by write time ascending). Ignores .srpart.*
    static std::vector<FileEntry> ListVideos(const std::wstring& dir, bool recursive = true);
    static uint64_t TotalVideoBytes(const std::wstring& dir);

    // Deletes oldest files until the total size of videos under saveDir is <= maxDiskGB.
    // Returns the number of removed files.
    static int EnforceQuota(const std::wstring& saveDir, double maxDiskGB, const std::function<void(const std::wstring&)>& onRemoved = {});
};

}  // namespace sr

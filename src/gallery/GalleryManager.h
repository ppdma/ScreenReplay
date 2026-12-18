// Gallery: listing recordings with cached metadata, on-demand thumbnails, lossless trim, rename/delete.
#pragma once

#include "common/Settings.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace sr {

struct GalleryItem {
    std::wstring path;
    std::wstring fileName;
    std::wstring game;
    uint64_t sizeBytes = 0;
    int64_t modifiedFileTime = 0;
    double durationSec = 0.0;
    int width = 0;
    int height = 0;
    std::wstring videoCodec;
    int audioTracks = 0;
};

enum class GallerySort { DateDesc, DateAsc, SizeDesc, SizeAsc, GameAsc, NameAsc };

class GalleryManager {
public:
    GalleryManager();
    explicit GalleryManager(const std::wstring& saveDir);

    void SetSaveDir(const std::wstring& saveDir);
    std::wstring SaveDir() const;

    // Lists recordings (recursively under saveDir). Uses a JSON metadata cache so unchanged files are not re-probed.
    std::vector<GalleryItem> List(GallerySort sort = GallerySort::DateDesc);
    // Generates a thumbnail BMP on demand (cached) and returns its path, or empty on failure.
    std::wstring Thumbnail(const GalleryItem& item, int width = 320);
    // Lossless trim: output goes next to the source as <name>_trim_<timestamp>.<ext>.
    bool Trim(const std::wstring& inPath, double startSec, double endSec, std::wstring* outPath, std::wstring* err);
    bool Rename(const std::wstring& path, const std::wstring& newBaseName, std::wstring* newPath, std::wstring* err);
    bool Delete(const std::wstring& path, std::wstring* err);
    void InvalidateCache();

    static bool RevealInExplorer(const std::wstring& path);
    static bool OpenInPlayer(const std::wstring& path, std::wstring* err = nullptr);

private:
    struct Meta {
        int64_t mtime = 0;
        uint64_t size = 0;
        double durationSec = 0;
        int width = 0;
        int height = 0;
        std::string codec;
        int audioTracks = 0;
    };
    void LoadCacheLocked();
    void SaveCacheLocked() const;

    mutable std::mutex mu_;
    std::wstring saveDir_;
    std::wstring cacheFile_;
    std::wstring thumbDir_;
    bool cacheLoaded_ = false;
    std::vector<std::pair<std::wstring, Meta>> cache_;
};

}  // namespace sr

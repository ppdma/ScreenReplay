#include "gallery/GalleryManager.h"

#include "common/Common.h"
#include "common/Json.h"
#include "common/Logger.h"
#include "media/MediaRemuxer.h"
#include "storage/StorageManager.h"

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <filesystem>

namespace sr {

namespace {
uint32_t HashString(const std::wstring& s) {
    uint32_t h = 2166136261u;
    for (wchar_t c : s) {
        h ^= static_cast<uint32_t>(c);
        h *= 16777619u;
    }
    return h;
}
}  // namespace

GalleryManager::GalleryManager() {
    cacheFile_ = JoinPath(DefaultDataDir(), L"cache\\gallery.json");
    thumbDir_ = JoinPath(DefaultDataDir(), L"cache\\thumbs");
}

GalleryManager::GalleryManager(const std::wstring& saveDir) : GalleryManager() {
    saveDir_ = saveDir;
}

void GalleryManager::SetSaveDir(const std::wstring& saveDir) {
    std::lock_guard<std::mutex> lk(mu_);
    if (saveDir_ != saveDir) {
        saveDir_ = saveDir;
        cacheLoaded_ = false;
    }
}

std::wstring GalleryManager::SaveDir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return saveDir_;
}

void GalleryManager::LoadCacheLocked() {
    if (cacheLoaded_) return;
    cacheLoaded_ = true;
    cache_.clear();
    FILE* f = nullptr;
    if (_wfopen_s(&f, cacheFile_.c_str(), L"rb") != 0 || !f) return;
    std::string text;
    char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    std::fclose(f);
    Json j = Json::Parse(text);
    if (!j.IsObject()) return;
    const Json* items = j.Find("items");
    if (!items || !items->IsObject()) return;
    for (const auto& kv : items->Members()) {
        const Json& v = kv.second;
        Meta m;
        m.mtime = v.GetInt64("mtime", 0);
        m.size = static_cast<uint64_t>(v.GetInt64("size", 0));
        m.durationSec = v.GetDouble("duration", 0.0);
        m.width = v.GetInt("width", 0);
        m.height = v.GetInt("height", 0);
        m.codec = v.GetString("codec", "");
        m.audioTracks = v.GetInt("audio", 0);
        cache_.emplace_back(Utf8ToWide(kv.first), m);
    }
}

void GalleryManager::SaveCacheLocked() const {
    Json j = Json::Object();
    Json items = Json::Object();
    for (const auto& kv : cache_) {
        Json v = Json::Object();
        v.Set("mtime", kv.second.mtime);
        v.Set("size", static_cast<int64_t>(kv.second.size));
        v.Set("duration", kv.second.durationSec);
        v.Set("width", kv.second.width);
        v.Set("height", kv.second.height);
        v.Set("codec", kv.second.codec);
        v.Set("audio", kv.second.audioTracks);
        items.Set(WideToUtf8(kv.first), v);
    }
    j.Set("version", 1);
    j.Set("items", items);
    const std::string text = j.Dump(1);
    EnsureParentDir(cacheFile_);
    FILE* f = nullptr;
    if (_wfopen_s(&f, cacheFile_.c_str(), L"wb") == 0 && f) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
}

void GalleryManager::InvalidateCache() {
    std::lock_guard<std::mutex> lk(mu_);
    cacheLoaded_ = false;
}

std::vector<GalleryItem> GalleryManager::List(GallerySort sort) {
    std::lock_guard<std::mutex> lk(mu_);
    LoadCacheLocked();
    std::vector<GalleryItem> out;
    if (saveDir_.empty()) return out;
    const auto files = StorageManager::ListVideos(saveDir_, true);
    bool cacheDirty = false;
    for (const auto& f : files) {
        GalleryItem item;
        item.path = f.path;
        item.fileName = FileNameOf(f.path);
        item.sizeBytes = f.size;
        item.modifiedFileTime = f.writeTime;
        // Game = first directory component below saveDir, if any.
        const std::wstring parent = ParentDir(f.path);
        if (ToLower(parent) != ToLower(saveDir_)) {
            if (parent.size() > saveDir_.size()) item.game = FileNameOf(parent);
        }
        // Metadata cache lookup.
        auto it = std::find_if(cache_.begin(), cache_.end(), [&](const auto& kv) { return _wcsicmp(kv.first.c_str(), f.path.c_str()) == 0; });
        const bool hit = it != cache_.end() && it->second.mtime == f.writeTime && it->second.size == f.size;
        if (!hit) {
            MediaRemuxer::MediaInfo info;
            if (MediaRemuxer::Probe(f.path, info)) {
                Meta m;
                m.mtime = f.writeTime;
                m.size = f.size;
                m.durationSec = info.durationSec;
                m.width = info.width;
                m.height = info.height;
                m.codec = info.videoCodec;
                m.audioTracks = info.audioTracks;
                if (it != cache_.end()) it->second = m;
                else cache_.emplace_back(f.path, m);
                cacheDirty = true;
            } else if (it == cache_.end()) {
                Meta m;
                m.mtime = f.writeTime;
                m.size = f.size;
                cache_.emplace_back(f.path, m);
                cacheDirty = true;
            }
            it = std::find_if(cache_.begin(), cache_.end(), [&](const auto& kv) { return _wcsicmp(kv.first.c_str(), f.path.c_str()) == 0; });
        }
        if (it != cache_.end()) {
            item.durationSec = it->second.durationSec;
            item.width = it->second.width;
            item.height = it->second.height;
            item.videoCodec = Utf8ToWide(it->second.codec);
            item.audioTracks = it->second.audioTracks;
        }
        out.push_back(std::move(item));
    }
    // Drop cache entries for files that no longer exist.
    const size_t before = cache_.size();
    cache_.erase(std::remove_if(cache_.begin(), cache_.end(),
                                [&](const auto& kv) {
                                    return std::none_of(files.begin(), files.end(), [&](const auto& f) { return _wcsicmp(f.path.c_str(), kv.first.c_str()) == 0; });
                                }),
                 cache_.end());
    if (cacheDirty || cache_.size() != before) SaveCacheLocked();

    std::wstring needle;
    std::sort(out.begin(), out.end(), [&](const GalleryItem& a, const GalleryItem& b) {
        switch (sort) {
            case GallerySort::DateDesc: return a.modifiedFileTime > b.modifiedFileTime;
            case GallerySort::DateAsc: return a.modifiedFileTime < b.modifiedFileTime;
            case GallerySort::SizeDesc: return a.sizeBytes > b.sizeBytes;
            case GallerySort::SizeAsc: return a.sizeBytes < b.sizeBytes;
            case GallerySort::GameAsc:
                if (_wcsicmp(a.game.c_str(), b.game.c_str()) != 0) return _wcsicmp(a.game.c_str(), b.game.c_str()) < 0;
                return a.modifiedFileTime > b.modifiedFileTime;
            case GallerySort::NameAsc: return _wcsicmp(a.fileName.c_str(), b.fileName.c_str()) < 0;
        }
        return false;
    });
    return out;
}

std::wstring GalleryManager::Thumbnail(const GalleryItem& item, int width) {
    // Cache key: path + mtime + requested width. Generate outside the gallery lock so probing/decoding does not block.
    const std::wstring key = item.path + L"|" + std::to_wstring(item.modifiedFileTime);
    const std::wstring fileName = FormatStrW(L"thumb_%08X_%d.bmp", HashString(key), width);
    const std::wstring outPath = JoinPath(thumbDir_, fileName);
    if (FileExists(outPath)) return outPath;
    EnsureDir(thumbDir_);
    double at = 0.0;
    if (item.durationSec > 2.0) at = std::min(2.0, item.durationSec * 0.25);
    std::string err;
    if (!MediaRemuxer::ExtractThumbnail(item.path, outPath, width, at, &err)) {
        SR_WARN("thumbnail failed for %s: %s", WideToUtf8(item.path).c_str(), err.c_str());
        return {};
    }
    return outPath;
}

bool GalleryManager::Trim(const std::wstring& inPath, double startSec, double endSec, std::wstring* outPath, std::wstring* err) {
    if (endSec > 0 && endSec <= startSec) {
        if (err) *err = L"Конец обрезки должен быть позже начала";
        return false;
    }
    const std::wstring dir = ParentDir(inPath);
    std::wstring stem = FileNameOf(inPath);
    const size_t dot = stem.find_last_of(L'.');
    std::wstring ext = L".mp4";
    if (dot != std::wstring::npos) {
        ext = ToLower(stem.substr(dot));
        stem = stem.substr(0, dot);
    }
    const bool mkv = ext == L".mkv";
    std::wstring out = JoinPath(dir, stem + L"_trim_" + TimestampForFile() + (mkv ? L".mkv" : L".mp4"));
    for (int i = 2; FileExists(out) && i < 1000; ++i) {
        out = JoinPath(dir, stem + L"_trim_" + TimestampForFile() + L"_" + std::to_wstring(i) + (mkv ? L".mkv" : L".mp4"));
    }
    std::string e;
    if (!MediaRemuxer::Trim(inPath, out, startSec, endSec, mkv, &e)) {
        if (err) *err = Utf8ToWide(e);
        return false;
    }
    if (outPath) *outPath = out;
    return true;
}

bool GalleryManager::Rename(const std::wstring& path, const std::wstring& newBaseName, std::wstring* newPath, std::wstring* err) {
    const std::wstring dir = ParentDir(path);
    const std::wstring oldName = FileNameOf(path);
    const size_t dot = oldName.find_last_of(L'.');
    const std::wstring ext = dot == std::wstring::npos ? L"" : oldName.substr(dot);
    std::wstring base = StorageManager::SanitizeName(newBaseName);
    if (base.empty()) {
        if (err) *err = L"Пустое имя";
        return false;
    }
    std::wstring target = JoinPath(dir, base + ext);
    if (_wcsicmp(target.c_str(), path.c_str()) == 0) {
        if (newPath) *newPath = target;
        return true;
    }
    if (FileExists(target)) {
        if (err) *err = L"Файл с таким именем уже существует";
        return false;
    }
    if (!MoveFileExW(path.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        if (err) *err = FormatStrW(L"Не удалось переименовать (код %lu)", GetLastError());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        cache_.erase(std::remove_if(cache_.begin(), cache_.end(), [&](const auto& kv) { return _wcsicmp(kv.first.c_str(), path.c_str()) == 0; }),
                     cache_.end());
        SaveCacheLocked();
    }
    if (newPath) *newPath = target;
    return true;
}

bool GalleryManager::Delete(const std::wstring& path, std::wstring* err) {
    if (!DeleteFileW(path.c_str())) {
        const DWORD e = GetLastError();
        if (err) *err = FormatStrW(e == ERROR_SHARING_VIOLATION ? L"Файл открыт в другой программе" : L"Не удалось удалить файл (код %lu)", e);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        cache_.erase(std::remove_if(cache_.begin(), cache_.end(), [&](const auto& kv) { return _wcsicmp(kv.first.c_str(), path.c_str()) == 0; }),
                     cache_.end());
        SaveCacheLocked();
    }
    return true;
}

bool GalleryManager::RevealInExplorer(const std::wstring& path) {
    const std::wstring args = L"/select,\"" + path + L"\"";
    const HINSTANCE h = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(h) > 32;
}

bool GalleryManager::OpenInPlayer(const std::wstring& path, std::wstring* err) {
    const HINSTANCE h = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(h) <= 32) {
        if (err) *err = L"Не удалось открыть файл";
        return false;
    }
    return true;
}

}  // namespace sr

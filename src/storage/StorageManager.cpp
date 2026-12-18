#include "storage/StorageManager.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <algorithm>
#include <tlhelp32.h>

namespace sr {

namespace {
bool IsShellProcess(const std::wstring& lowerExe) {
    static const wchar_t* kShell[] = {L"explorer.exe", L"applicationframehost.exe", L"shellexperiencehost.exe", L"searchhost.exe",
                                      L"searchapp.exe", L"startmenuexperiencehost.exe", L"textinputhost.exe", L"lockapp.exe",
                                      L"dwm.exe", L"screenreplay.exe", L"taskmgr.exe", L"systemsettings.exe", L"shellhost.exe"};
    for (const wchar_t* s : kShell) {
        if (lowerExe == s) return true;
    }
    return false;
}

bool EndsWithNoCase(const std::wstring& s, const std::wstring& suffix) {
    if (s.size() < suffix.size()) return false;
    return ToLower(s.substr(s.size() - suffix.size())) == ToLower(suffix);
}
}  // namespace

std::wstring StorageManager::SanitizeName(const std::wstring& name) {
    std::wstring out;
    for (wchar_t c : name) {
        if (c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*' || c < 32)
            out.push_back(L'_');
        else
            out.push_back(c);
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    size_t first = 0;
    while (first < out.size() && out[first] == L' ') ++first;
    out = out.substr(first);
    if (out.empty()) out = L"Unknown";
    return out;
}

std::wstring StorageManager::DetectForegroundGame() {
    HWND fg = GetForegroundWindow();
    if (!fg) return L"Desktop";
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0) return L"Desktop";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"Desktop";
    wchar_t path[MAX_PATH * 2]{};
    DWORD size = _countof(path);
    std::wstring exe;
    if (QueryFullProcessImageNameW(h, 0, path, &size)) {
        exe = FileNameOf(std::wstring(path, size));
    }
    CloseHandle(h);
    if (exe.empty()) return L"Desktop";
    if (IsShellProcess(ToLower(exe))) return L"Desktop";
    if (EndsWithNoCase(exe, L".exe")) exe.resize(exe.size() - 4);
    return SanitizeName(exe);
}

std::wstring StorageManager::ResolveSaveDir(const Settings& s) {
    std::wstring dir = s.recording.saveDir.empty() ? DefaultVideoDir() : Utf8ToWide(s.recording.saveDir);
    return dir;
}

std::wstring StorageManager::TargetDirectory(const Settings& s, const std::wstring& game) {
    const std::wstring base = ResolveSaveDir(s);
    if (s.recording.organizeByGame && s.recording.gameDetection && !game.empty() && game != L"Desktop") {
        return JoinPath(base, SanitizeName(game));
    }
    return base;
}

std::wstring StorageManager::MakeBaseName(const std::wstring& kind, const std::wstring& gameSuffix) {
    std::wstring base = L"ScreenReplay";
    if (!kind.empty()) base += L"_" + kind;
    if (!gameSuffix.empty()) base += L"_" + SanitizeName(gameSuffix);
    return base + L"_" + TimestampForFile();
}

std::vector<StorageManager::FileEntry> StorageManager::ListVideos(const std::wstring& dir, bool recursive) {
    std::vector<FileEntry> out;
    if (dir.empty()) return out;
    std::function<void(const std::wstring&)> scan = [&](const std::wstring& d) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(JoinPath(d, L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = JoinPath(d, name);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (recursive) scan(full);
                continue;
            }
            const std::wstring lower = ToLower(name);
            if (lower.find(L".srpart.") != std::wstring::npos) continue;
            if (!(EndsWithNoCase(lower, L".mp4") || EndsWithNoCase(lower, L".mkv"))) continue;
            FileEntry e;
            e.path = full;
            ULARGE_INTEGER u{};
            u.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            u.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            e.writeTime = static_cast<int64_t>(u.QuadPart);
            ULARGE_INTEGER sz{};
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            e.size = sz.QuadPart;
            out.push_back(e);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    scan(dir);
    std::sort(out.begin(), out.end(), [](const FileEntry& a, const FileEntry& b) {
        if (a.writeTime != b.writeTime) return a.writeTime < b.writeTime;
        return a.path < b.path;
    });
    return out;
}

uint64_t StorageManager::TotalVideoBytes(const std::wstring& dir) {
    uint64_t total = 0;
    for (const auto& f : ListVideos(dir, true)) total += f.size;
    return total;
}

int StorageManager::EnforceQuota(const std::wstring& saveDir, double maxDiskGB, const std::function<void(const std::wstring&)>& onRemoved) {
    if (maxDiskGB <= 0.0) return 0;
    const uint64_t limit = static_cast<uint64_t>(maxDiskGB * 1024.0 * 1024.0 * 1024.0);
    auto files = ListVideos(saveDir, true);
    uint64_t total = 0;
    for (const auto& f : files) total += f.size;
    int removed = 0;
    for (const auto& f : files) {
        if (total <= limit) break;
        if (DeleteFileW(f.path.c_str())) {
            total -= f.size;
            ++removed;
            SR_INFO("quota: removed old recording %s", WideToUtf8(f.path).c_str());
            if (onRemoved) onRemoved(f.path);
        }
    }
    return removed;
}

}  // namespace sr

#include "common/Common.h"

#include <shlobj.h>
#include <knownfolders.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <mutex>

namespace sr {

namespace {
int64_t QpcFreq() {
    static int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? f.QuadPart : 10000000LL;
    }();
    return freq;
}
}  // namespace

int64_t NowUs() {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    const int64_t f = QpcFreq();
    // Split to avoid overflow on long uptimes.
    return (c.QuadPart / f) * 1000000LL + ((c.QuadPart % f) * 1000000LL) / f;
}

int64_t UptimeMs() {
    return GetTickCount64();
}

int64_t UnixNowSec() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return static_cast<int64_t>((u.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string FormatStr(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    const int n = _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n < 0) return std::string(buf, sizeof(buf) - 1);
    return std::string(buf, static_cast<size_t>(n));
}

std::wstring FormatStrW(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    const int n = _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n < 0) return std::wstring(buf, _countof(buf) - 1);
    return std::wstring(buf, static_cast<size_t>(n));
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::wstring ToLower(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    std::wstring p(buf, n);
    const size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

std::wstring KnownFolderPath(const GUID& id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

// Portable distribution: a "portable.flag" file next to the executable keeps all data in the app folder.
static bool IsPortableMode() {
    static const bool portable = FileExists(JoinPath(ExeDir(), L"portable.flag"));
    return portable;
}

std::wstring DefaultDataDir() {
    if (IsPortableMode()) return JoinPath(ExeDir(), L"data");
    std::wstring base = KnownFolderPath(FOLDERID_LocalAppData);
    if (base.empty()) base = ExeDir();
    return JoinPath(base, L"ScreenReplay");
}

std::wstring DefaultVideoDir() {
    if (IsPortableMode()) return JoinPath(ExeDir(), L"Videos");
    std::wstring base = KnownFolderPath(FOLDERID_Videos);
    if (base.empty()) base = ExeDir();
    return JoinPath(base, L"ScreenReplay");
}

bool EnsureDir(const std::wstring& path) {
    if (path.empty()) return false;
    if (CreateDirectoryW(path.c_str(), nullptr)) return true;
    if (GetLastError() == ERROR_ALREADY_EXISTS) return true;
    // Create parents recursively.
    const std::wstring parent = ParentDir(path);
    if (parent.empty() || parent == path) return false;
    if (!EnsureDir(parent)) return false;
    return CreateDirectoryW(path.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

bool EnsureParentDir(const std::wstring& filePath) {
    return EnsureDir(ParentDir(filePath));
}

bool FileExists(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint64_t FileSizeBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
    ULARGE_INTEGER u{};
    u.LowPart = d.nFileSizeLow;
    u.HighPart = d.nFileSizeHigh;
    return u.QuadPart;
}

uint64_t FreeBytesOnDisk(const std::wstring& path) {
    ULARGE_INTEGER avail{}, total{}, free{};
    std::wstring probe = path;
    while (!probe.empty() && !GetDiskFreeSpaceExW(probe.c_str(), &avail, &total, &free)) {
        std::wstring p = ParentDir(probe);
        if (p == probe) break;
        probe = p;
    }
    return avail.QuadPart;
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

std::wstring ParentDir(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    if (pos == 0) return path.substr(0, 1);
    // Keep drive root like "C:\".
    if (pos == 2 && path[1] == L':') return path.substr(0, 3);
    return path.substr(0, pos);
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (name.empty()) return dir;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L"\\" + name;
}

std::wstring TimestampForFile(time_t t) {
    SYSTEMTIME st{};
    if (t == 0) {
        GetLocalTime(&st);
    } else {
        const time_t local = t;
        tm tmv{};
        localtime_s(&tmv, &local);
        st.wYear = static_cast<WORD>(tmv.tm_year + 1900);
        st.wMonth = static_cast<WORD>(tmv.tm_mon + 1);
        st.wDay = static_cast<WORD>(tmv.tm_mday);
        st.wHour = static_cast<WORD>(tmv.tm_hour);
        st.wMinute = static_cast<WORD>(tmv.tm_min);
        st.wSecond = static_cast<WORD>(tmv.tm_sec);
    }
    return FormatStrW(L"%04u-%02u-%02u_%02u-%02u-%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

std::wstring FormatDurationHms(int64_t ms) {
    if (ms < 0) ms = 0;
    const int64_t totalSec = ms / 1000;
    const int64_t h = totalSec / 3600;
    const int64_t m = (totalSec % 3600) / 60;
    const int64_t s = totalSec % 60;
    if (h > 0) return FormatStrW(L"%lld:%02lld:%02lld", h, m, s);
    return FormatStrW(L"%02lld:%02lld", m, s);
}

}  // namespace sr

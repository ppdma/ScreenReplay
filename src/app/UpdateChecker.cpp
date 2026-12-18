#include "app/UpdateChecker.h"

#include "common/Json.h"
#include "common/Logger.h"

#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <vector>

namespace sr {

namespace {

constexpr const wchar_t* kLatestReleaseUrl = L"https://api.github.com/repos/ppdma/ScreenReplay/releases/latest";
constexpr const wchar_t* kReleasesPageUrl = L"https://github.com/ppdma/ScreenReplay/releases";

std::string TrimVersion(const std::string& v) {
    std::string s = Trim(v);
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(s.begin());
    return s;
}

std::string HexOf(const uint8_t* data, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.resize(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out[i * 2] = digits[data[i] >> 4];
        out[i * 2 + 1] = digits[data[i] & 0x0F];
    }
    return out;
}

bool Sha256File(const std::wstring& path, std::string& hex, std::wstring* err) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        if (err) *err = L"BCryptOpenAlgorithmProvider failed";
        return false;
    }
    DWORD objLen = 0, cbData = 0, hashLen = 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
    BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0);
    std::vector<uint8_t> obj(objLen);
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (hashLen == 32 && BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) == 0) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"rb") == 0 && f) {
            std::vector<uint8_t> buf(1 << 20);
            size_t got = 0;
            bool readOk = true;
            while ((got = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
                if (BCryptHashData(hash, buf.data(), static_cast<ULONG>(got), 0) != 0) {
                    readOk = false;
                    break;
                }
            }
            std::fclose(f);
            uint8_t digest[32]{};
            if (readOk && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                hex = HexOf(digest, sizeof(digest));
                ok = true;
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok && err) *err = L"Не удалось вычислить SHA-256 файла";
    return ok;
}

// Minimal WinHTTP GET/POST helper. Returns the HTTP status code or 0 on transport failure.
struct HttpResponse {
    DWORD status = 0;
    std::string body;
    std::wstring error;
};

bool WinHttpRequest(const std::wstring& url, const std::wstring& userAgent, HttpResponse& out) {
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = _countof(path);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        out.error = L"Некорректный URL";
        return false;
    }
    HINTERNET session = WinHttpOpen(userAgent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        out.error = FormatStrW(L"WinHttpOpen: %lu", GetLastError());
        return false;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 20000, 30000);
    bool ok = false;
    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    if (connect) {
        const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (req) {
            const wchar_t* headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
            if (WinHttpSendRequest(req, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, sz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                out.status = status;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
                    std::vector<char> buf(avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(req, buf.data(), avail, &got) || got == 0) break;
                    out.body.append(buf.data(), got);
                    if (out.body.size() > 4 * 1024 * 1024) break;
                }
                ok = (status != 0);
            } else {
                out.error = FormatStrW(L"Сетевая ошибка WinHTTP: %lu", GetLastError());
            }
            WinHttpCloseHandle(req);
        } else {
            out.error = L"WinHttpOpenRequest failed";
        }
        WinHttpCloseHandle(connect);
    } else {
        out.error = FormatStrW(L"WinHttpConnect: %lu", GetLastError());
    }
    WinHttpCloseHandle(session);
    return ok;
}

std::wstring ExeDirNormalized() {
    std::wstring d = ToLower(ExeDir());
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    return d;
}

// Returns the installation directory if this executable is a copy installed by the NSIS installer.
std::wstring InstalledLocation() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ScreenReplay", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD size = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(key, L"InstallLocation", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS && type == REG_SZ) {
            RegCloseKey(key);
            std::wstring dir = ToLower(buf);
            while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
            if (!dir.empty() && dir == ExeDirNormalized()) return std::wstring(buf);
            return {};
        }
        RegCloseKey(key);
    }
    return {};
}

bool FileSizeIs(const std::wstring& path, int64_t size) { return size <= 0 || static_cast<int64_t>(FileSizeBytes(path)) == size; }

}  // namespace

// ---------------------------------------------------------------------------------------------
// Pure helpers

int UpdateChecker::CompareVersions(const std::string& a, const std::string& b) {
    const std::string va = TrimVersion(a), vb = TrimVersion(b);
    size_t ia = 0, ib = 0;
    for (int part = 0; part < 4; ++part) {
        auto next = [](const std::string& s, size_t& pos) -> int {
            if (pos >= s.size()) return 0;
            size_t end = pos;
            while (end < s.size() && s[end] >= '0' && s[end] <= '9') ++end;
            const int v = end > pos ? std::atoi(s.substr(pos, end - pos).c_str()) : 0;
            pos = end;
            if (pos < s.size() && (s[pos] == '.' || s[pos] == '-')) ++pos;
            else pos = s.size();
            return v;
        };
        const int pa = next(va, ia), pb = next(vb, ib);
        if (pa != pb) return pa < pb ? -1 : 1;
    }
    return 0;
}

bool UpdateChecker::ParseLatestRelease(const std::string& json, const std::string& currentVersion, bool preferPortableZip, UpdateInfo& out, std::string* err) {
    out = UpdateInfo{};
    std::string perr;
    Json j = Json::Parse(json, &perr);
    if (!j.IsObject()) {
        if (err) *err = "Некорректный ответ GitHub: " + perr;
        return false;
    }
    const std::string tag = j.GetString("tag_name", "");
    if (tag.empty()) {
        if (err) *err = "В ответе GitHub нет tag_name";
        return false;
    }
    out.version = TrimVersion(tag);
    out.notes = j.GetString("body", "");
    out.htmlUrl = Utf8ToWide(j.GetString("html_url", ""));
    out.available = CompareVersions(out.version, currentVersion) > 0;
    if (err) err->clear();

    const std::string wantedSetup = "ScreenReplay-" + out.version + "-setup.exe";
    const std::string wantedZip = "ScreenReplay-" + out.version + "-portable-win64.zip";
    const Json* assets = j.Find("assets");
    if (!assets || !assets->IsArray()) return true;  // available may be true, but no asset to download
    struct Cand {
        std::wstring name, url;
        int64_t size = 0;
        std::string sha;
    };
    Cand setup, zip, fallback;
    for (const Json& a : assets->Items()) {
        Cand c;
        c.name = Utf8ToWide(a.GetString("name", ""));
        c.url = Utf8ToWide(a.GetString("browser_download_url", ""));
        c.size = a.GetInt64("size", 0);
        std::string digest = a.GetString("digest", "");
        if (digest.rfind("sha256:", 0) == 0) c.sha = ToLowerAscii(digest.substr(7));
        if (c.url.empty()) continue;
        if (c.name == Utf8ToWide(wantedSetup)) setup = c;
        else if (c.name == Utf8ToWide(wantedZip)) zip = c;
        else if (fallback.url.empty()) fallback = c;
    }
    const Cand* chosen = preferPortableZip ? (!zip.url.empty() ? &zip : (!setup.url.empty() ? &setup : &fallback)) : (!setup.url.empty() ? &setup : (!zip.url.empty() ? &zip : &fallback));
    if (chosen && !chosen->url.empty()) {
        out.assetName = chosen->name;
        out.assetUrl = chosen->url;
        out.assetSize = chosen->size;
        out.assetSha256 = chosen->sha;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Implementation

struct UpdateChecker::Impl {
    mutable std::mutex mu;
    UpdateStatus status;
    StatusCallback cb;
    std::wstring downloadDir;
    std::string version;
    std::wstring userAgent = L"ScreenReplay/" SR_VERSION_W;

    std::thread checkThread;
    std::thread downloadThread;
    std::thread autoThread;
    HANDLE autoStop = nullptr;
    std::atomic<bool> cancelDownload{false};
    std::atomic<bool> shuttingDown{false};
    bool portableMode = false;

    void SetStatus(const std::function<void(UpdateStatus&)>& fn) {
        UpdateStatus copy;
        StatusCallback callback;
        {
            std::lock_guard<std::mutex> lk(mu);
            fn(status);
            copy = status;
            callback = cb;
        }
        if (callback) {
            try {
                callback(copy);
            } catch (...) {
            }
        }
    }

    void Join(std::thread& t) {
        if (t.joinable()) t.join();
    }

    void DoCheck(bool portable, bool automatic) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (status.phase == UpdatePhase::Checking || status.phase == UpdatePhase::Downloading) return;
        }
        SetStatus([&](UpdateStatus& s) {
            s.phase = UpdatePhase::Checking;
            s.message = L"Проверка обновлений на GitHub…";
            s.autoCheck = automatic;
            s.info = UpdateInfo{};
            s.progress = 0;
        });
        HttpResponse resp;
        if (!WinHttpRequest(kLatestReleaseUrl, userAgent, resp) || resp.status != 200) {
            std::wstring msg = !resp.error.empty() ? resp.error : FormatStrW(L"GitHub вернул HTTP %lu", resp.status);
            SetStatus([&](UpdateStatus& s) {
                s.phase = UpdatePhase::Error;
                s.message = L"Не удалось проверить обновления: " + msg;
            });
            return;
        }
        UpdateInfo info;
        std::string perr;
        if (!ParseLatestRelease(resp.body, version, portable, info, &perr)) {
            SetStatus([&](UpdateStatus& s) {
                s.phase = UpdatePhase::Error;
                s.message = L"Не удалось разобрать ответ GitHub: " + Utf8ToWide(perr);
            });
            return;
        }
        if (!info.available) {
            SetStatus([&](UpdateStatus& s) {
                s.phase = UpdatePhase::UpToDate;
                s.info = info;
                s.message = L"Установлена последняя версия (" + Utf8ToWide(version) + L").";
            });
            return;
        }
        SetStatus([&](UpdateStatus& s) {
            s.phase = UpdatePhase::Available;
            s.info = info;
            s.portableAsset = (info.assetName.size() >= 4 && ToLower(info.assetName.substr(info.assetName.size() - 4)) == L".zip");
            s.message = L"Доступно обновление " + Utf8ToWide(info.version) + L".";
        });
        if (info.assetUrl.empty()) {
            SetStatus([&](UpdateStatus& s) {
                s.phase = UpdatePhase::Error;
                s.message = L"В релизе " + Utf8ToWide(info.version) + L" не найден файл обновления.";
            });
            return;
        }
        // Download immediately (both manual and automatic checks).
        DoDownload(portable);
    }

    void DoDownload(bool /*portable*/) {
        UpdateInfo info;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (status.info.assetUrl.empty()) return;
            info = status.info;
        }
        EnsureDir(downloadDir);
        const std::wstring path = JoinPath(downloadDir, info.assetName);
        // Already downloaded and verified earlier?
        if (FileExists(path) && FileSizeIs(path, info.assetSize)) {
            if (info.assetSha256.empty()) {
                SetStatus([&](UpdateStatus& s) {
                    s.phase = UpdatePhase::ReadyToInstall;
                    s.downloadedPath = path;
                    s.progress = 1.0;
                    s.message = L"Обновление " + Utf8ToWide(info.version) + L" загружено.";
                });
                return;
            }
            std::string sha;
            if (Sha256File(path, sha, nullptr) && sha == info.assetSha256) {
                SetStatus([&](UpdateStatus& s) {
                    s.phase = UpdatePhase::ReadyToInstall;
                    s.downloadedPath = path;
                    s.progress = 1.0;
                    s.message = L"Обновление " + Utf8ToWide(info.version) + L" загружено и проверено.";
                });
                return;
            }
        }
        cancelDownload.store(false);
        SetStatus([&](UpdateStatus& s) {
            s.phase = UpdatePhase::Downloading;
            s.progress = 0.0;
            s.message = L"Загрузка обновления " + Utf8ToWide(info.version) + L"…";
        });

        // Streamed download to <path>.part via WinHTTP.
        std::wstring url = info.assetUrl;
        URL_COMPONENTSW uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256]{}, urlPath[2048]{};
        uc.lpszHostName = host;
        uc.dwHostNameLength = _countof(host);
        uc.lpszUrlPath = urlPath;
        uc.dwUrlPathLength = _countof(urlPath);
        bool ok = false;
        std::wstring err;
        std::wstring finalPath = path;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
            err = L"Некорректная ссылка на файл обновления";
        } else {
            HINTERNET session = WinHttpOpen(userAgent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!session) {
                err = FormatStrW(L"WinHttpOpen: %lu", GetLastError());
            } else {
                WinHttpSetTimeouts(session, 15000, 15000, 20000, 30000);
                HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
                HINTERNET req = connect ? WinHttpOpenRequest(connect, L"GET", urlPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                             (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0)
                                        : nullptr;
                if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
                    DWORD code = 0, sz = sizeof(code);
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
                    if (code == 200) {
                        const std::wstring partPath = path + L".part";
                        FILE* f = nullptr;
                        if (_wfopen_s(&f, partPath.c_str(), L"wb") == 0 && f) {
                            uint64_t total = 0;
                            std::vector<char> buf(256 * 1024);
                            bool writeOk = true;
                            for (;;) {
                                if (cancelDownload.load() || shuttingDown.load()) {
                                    err = L"Загрузка отменена";
                                    writeOk = false;
                                    break;
                                }
                                DWORD avail = 0;
                                if (!WinHttpQueryDataAvailable(req, &avail)) {
                                    err = FormatStrW(L"Ошибка сети при загрузке (%lu)", GetLastError());
                                    writeOk = false;
                                    break;
                                }
                                if (avail == 0) break;
                                DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
                                DWORD got = 0;
                                if (!WinHttpReadData(req, buf.data(), want, &got)) {
                                    err = FormatStrW(L"Ошибка чтения данных обновления (%lu)", GetLastError());
                                    writeOk = false;
                                    break;
                                }
                                if (got == 0) break;
                                if (std::fwrite(buf.data(), 1, got, f) != got) {
                                    err = L"Не удалось записать файл обновления на диск";
                                    writeOk = false;
                                    break;
                                }
                                total += got;
                                const double totalExpected = info.assetSize > 0 ? static_cast<double>(info.assetSize) : 0.0;
                                const double prog = totalExpected > 0 ? std::min(1.0, static_cast<double>(total) / totalExpected) : 0.0;
                                SetStatus([&](UpdateStatus& s) {
                                    s.progress = prog;
                                    s.message = totalExpected > 0 ? FormatStrW(L"Загрузка обновления %s: %.0f %%", Utf8ToWide(info.version).c_str(), prog * 100.0)
                                                                  : (L"Загрузка обновления " + Utf8ToWide(info.version) + L"…");
                                });
                            }
                            std::fclose(f);
                            if (writeOk) {
                                if (info.assetSize > 0 && static_cast<int64_t>(total) != info.assetSize) {
                                    err = L"Размер загруженного файла не совпадает с ожидаемым";
                                    writeOk = false;
                                } else if (!info.assetSha256.empty()) {
                                    std::string sha;
                                    if (!Sha256File(partPath, sha, &err) || sha != info.assetSha256) {
                                        err = L"SHA-256 загруженного файла не совпадает с указанным в релизе";
                                        writeOk = false;
                                    }
                                }
                            }
                            if (writeOk) {
                                DeleteFileW(finalPath.c_str());
                                if (MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                                    ok = true;
                                } else {
                                    err = FormatStrW(L"Не удалось сохранить файл обновления (%lu)", GetLastError());
                                }
                            }
                            if (!ok) DeleteFileW(partPath.c_str());
                        } else {
                            err = L"Не удалось создать файл обновления";
                        }
                    } else {
                        err = FormatStrW(L"Сервер обновлений вернул HTTP %lu", code);
                    }
                } else if (err.empty()) {
                    err = FormatStrW(L"Не удалось скачать обновление (%lu)", GetLastError());
                }
                if (req) WinHttpCloseHandle(req);
                if (connect) WinHttpCloseHandle(connect);
                WinHttpCloseHandle(session);
            }
        }
        if (ok) {
            SetStatus([&](UpdateStatus& s) {
                s.phase = UpdatePhase::ReadyToInstall;
                s.downloadedPath = finalPath;
                s.progress = 1.0;
                s.message = L"Обновление " + Utf8ToWide(info.version) + L" загружено" + (info.assetSha256.empty() ? L"." : L" и проверено (SHA-256).");
            });
        } else {
            SetStatus([&](UpdateStatus& s) {
                s.phase = UpdatePhase::Error;
                s.message = L"Ошибка загрузки обновления: " + err;
            });
        }
    }

    void AutoLoop() {
        // First check ~15 seconds after start (do not slow down startup), then every 24 hours.
        for (int i = 0; i < 15 && !shuttingDown.load(); ++i) {
            if (WaitForSingleObject(autoStop, 1000) == WAIT_OBJECT_0) return;
        }
        while (!shuttingDown.load()) {
            DoCheck(portableMode, true);
            const int64_t waitStart = NowUs();
            while (!shuttingDown.load() && (NowUs() - waitStart) < 24LL * 3600 * 1000000) {
                if (WaitForSingleObject(autoStop, 500) == WAIT_OBJECT_0) return;
            }
        }
    }
};

UpdateChecker::UpdateChecker() : impl_(std::make_unique<Impl>()) {}
UpdateChecker::~UpdateChecker() { Shutdown(); }

void UpdateChecker::Configure(const std::string& currentVersion, const std::wstring& downloadDir, StatusCallback onStatus) {
    Impl& d = *impl_;
    std::lock_guard<std::mutex> lk(d.mu);
    d.version = currentVersion;
    d.downloadDir = downloadDir;
    d.cb = std::move(onStatus);
    d.status = UpdateStatus{};
    d.status.currentVersion = currentVersion;
}

void UpdateChecker::StartAutoCheck(bool enabled, bool portableMode) {
    Impl& d = *impl_;
    if (d.autoStop) {
        SetEvent(d.autoStop);
        if (d.autoThread.joinable()) d.autoThread.join();
        CloseHandle(d.autoStop);
        d.autoStop = nullptr;
    }
    d.portableMode = portableMode;
    if (!enabled || d.shuttingDown.load()) return;
    d.autoStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d.autoThread = std::thread([&d] { d.AutoLoop(); });
}

void UpdateChecker::CheckNow(bool portableMode) {
    Impl& d = *impl_;
    {
        std::lock_guard<std::mutex> lk(d.mu);
        if (d.status.phase == UpdatePhase::Checking || d.status.phase == UpdatePhase::Downloading) return;  // already busy
    }
    d.Join(d.checkThread);
    d.checkThread = std::thread([&d, portableMode] {
        d.cancelDownload.store(false);
        d.DoCheck(portableMode, false);
    });
}

void UpdateChecker::DownloadAsync(bool portableMode) {
    Impl& d = *impl_;
    (void)portableMode;
    d.Join(d.downloadThread);
    {
        std::lock_guard<std::mutex> lk(d.mu);
        if (d.status.phase == UpdatePhase::Downloading) return;
        if (d.status.phase != UpdatePhase::Available && d.status.phase != UpdatePhase::Error) return;
        if (d.status.info.assetUrl.empty()) return;
    }
    d.Join(d.downloadThread);
    d.downloadThread = std::thread([&d] {
        d.cancelDownload.store(false);
        d.DoDownload(d.portableMode);
    });
}

void UpdateChecker::CancelDownload() { impl_->cancelDownload.store(true); }

bool UpdateChecker::InstallAndRestart(std::wstring* reason) {
    UpdateStatus st = Status();
    if (st.phase != UpdatePhase::ReadyToInstall || st.downloadedPath.empty()) {
        if (reason) *reason = L"Обновление ещё не готово к установке";
        return false;
    }
    const std::wstring loc = InstalledLocation();
    if (loc.empty()) {
        if (reason) *reason = L"Автоустановка доступна только для версии, установленной через установщик. Откройте папку с загруженным файлом.";
        return false;
    }
    if (GetFileAttributesW(st.downloadedPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (reason) *reason = L"Файл обновления не найден";
        return false;
    }
    const std::wstring appExe = JoinPath(loc, L"ScreenReplay.exe");
    // Helper command: waits briefly for this process to exit, installs silently and restarts the app.
    std::wstring cmd = L"/c ping -n 5 127.0.0.1 >nul & \"" + st.downloadedPath + L"\" /S & start \"\" \"" + appExe + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(L"C:\\Windows\\System32\\cmd.exe", cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, loc.c_str(), &si, &pi);
    if (!ok) {
        if (reason) *reason = FormatStrW(L"Не удалось запустить установщик (код %lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    SR_INFO("update: installer launched for version %s", st.info.version.c_str());
    return true;
}

UpdateStatus UpdateChecker::Status() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->status;
}

void UpdateChecker::Shutdown() {
    Impl& d = *impl_;
    d.shuttingDown.store(true);
    d.cancelDownload.store(true);
    if (d.autoStop) SetEvent(d.autoStop);
    if (d.autoThread.joinable()) d.autoThread.join();
    if (d.autoStop) {
        CloseHandle(d.autoStop);
        d.autoStop = nullptr;
    }
    if (d.checkThread.joinable()) d.checkThread.join();
    if (d.downloadThread.joinable()) d.downloadThread.join();
}

}  // namespace sr

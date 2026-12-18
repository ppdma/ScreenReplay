#include "triggers/EventTriggerEngine.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace sr {

struct EventTriggerEngine::Impl {
    mutable std::mutex mu;
    TriggerSettings cfg;
    Callback cb;

    HANDLE stopEvent = nullptr;
    HANDLE timer = nullptr;
    HANDLE externalEvent = nullptr;
    std::wstring externalObjectName;
    std::thread timerThread;
    std::thread fileThread;
    std::atomic<bool> running{false};

    // Loudness trigger state.
    double thresholdDb = -10.0;
    bool armed = true;
    int64_t lastTriggerUs = 0;

    void Fire(const TriggerEvent& ev) {
        Callback c;
        {
            std::lock_guard<std::mutex> lk(mu);
            c = cb;
        }
        if (c) c(ev);
    }

    void TimerThreadLoop(TriggerSettings t) {
        std::vector<HANDLE> handles{stopEvent};
        if (externalEvent) handles.push_back(externalEvent);
        if (timer) handles.push_back(timer);
        const DWORD extIdx = externalEvent ? 1 : 0xFFFFFFFF;
        const DWORD timerIdx = timer ? (externalEvent ? 2 : 1) : 0xFFFFFFFF;
        while (running.load()) {
            const DWORD w = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) break;  // stop
            if (extIdx != 0xFFFFFFFF && w == WAIT_OBJECT_0 + extIdx) {
                TriggerEvent ev;
                ev.source = L"external";
                ev.name = L"External";
                ev.preSeconds = t.preSeconds;
                ev.postSeconds = t.postSeconds;
                SR_INFO("trigger: external event");
                Fire(ev);
            } else if (timerIdx != 0xFFFFFFFF && w == WAIT_OBJECT_0 + timerIdx) {
                TriggerEvent ev;
                ev.source = L"interval";
                ev.name = L"Interval";
                ev.preSeconds = t.preSeconds;
                ev.postSeconds = t.postSeconds;
                SR_INFO("trigger: interval timer");
                Fire(ev);
            }
        }
    }

    void FileWatchThreadLoop(std::wstring file, std::wstring pattern, TriggerSettings t) {
        const std::wstring dir = ParentDir(file);
        const std::wstring name = FileNameOf(file);
        const std::string needle = ToLowerAscii(WideToUtf8(pattern));
        if (dir.empty() || name.empty() || needle.empty()) return;
        HANDLE dirHandle = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (dirHandle == INVALID_HANDLE_VALUE) {
            SR_WARN("trigger: cannot watch directory %s (err %lu)", WideToUtf8(dir).c_str(), GetLastError());
            return;
        }
        HANDLE changeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ov{};
        ov.hEvent = changeEvent;
        std::vector<uint8_t> buffer(64 * 1024);
        uint64_t offset = FileSizeBytes(file);  // only new content triggers events
        bool pending = false;
        auto issue = [&]() -> bool {
            ResetEvent(changeEvent);
            DWORD bytes = 0;
            const BOOL ok = ReadDirectoryChangesW(dirHandle, buffer.data(), static_cast<DWORD>(buffer.size()), FALSE,
                                                  FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_FILE_NAME, &bytes, &ov,
                                                  nullptr);
            if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
            pending = true;
            return true;
        };
        while (running.load() && issue()) {
            HANDLE waits[2] = {stopEvent, changeEvent};
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) break;  // stop
            if (w != WAIT_OBJECT_0 + 1) continue;
            DWORD bytes = 0;
            if (!GetOverlappedResult(dirHandle, &ov, &bytes, FALSE)) {
                pending = false;
                continue;
            }
            pending = false;
            bool relevant = false;
            size_t pos = 0;
            while (pos + sizeof(FILE_NOTIFY_INFORMATION) <= bytes) {
                const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data() + pos);
                const std::wstring changed(fni->FileName, fni->FileNameLength / sizeof(wchar_t));
                if (ToLower(changed) == ToLower(name)) relevant = true;
                if (fni->NextEntryOffset == 0) break;
                pos += fni->NextEntryOffset;
            }
            if (!relevant) continue;
            const uint64_t size = FileSizeBytes(file);
            if (size < offset) offset = 0;
            if (size > offset) {
                HANDLE f = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER li{};
                    li.QuadPart = static_cast<LONGLONG>(offset);
                    std::string chunk;
                    if (SetFilePointerEx(f, li, nullptr, FILE_BEGIN)) {
                        const uint64_t toRead = std::min<uint64_t>(size - offset, 4ULL * 1024 * 1024);
                        chunk.resize(static_cast<size_t>(toRead));
                        DWORD got = 0;
                        if (ReadFile(f, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr)) chunk.resize(got);
                        else chunk.clear();
                    }
                    CloseHandle(f);
                    offset = size;
                    const std::string lower = ToLowerAscii(chunk);
                    if (!chunk.empty() && lower.find(needle) != std::string::npos) {
                        TriggerEvent ev;
                        ev.source = L"log";
                        ev.name = pattern;
                        ev.preSeconds = t.preSeconds;
                        ev.postSeconds = t.postSeconds;
                        SR_INFO("trigger: log pattern matched in %s", WideToUtf8(name).c_str());
                        Fire(ev);
                    }
                }
            }
        }
        if (pending) {
            CancelIoEx(dirHandle, &ov);
            DWORD bytes = 0;
            GetOverlappedResult(dirHandle, &ov, &bytes, TRUE);
        }
        if (changeEvent) CloseHandle(changeEvent);
        CloseHandle(dirHandle);
    }

    void StopThreads() {
        running.store(false);
        if (stopEvent) SetEvent(stopEvent);
        if (timer) CancelWaitableTimer(timer);
        if (fileThread.joinable()) fileThread.join();
        if (timerThread.joinable()) timerThread.join();
        for (const auto& c : cfg.customHotkeys) (void)c;
        if (externalEvent) {
            CloseHandle(externalEvent);
            externalEvent = nullptr;
        }
        if (timer) {
            CloseHandle(timer);
            timer = nullptr;
        }
        if (stopEvent) {
            CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
    }

    void StartThreads(const TriggerSettings& t) {
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        running.store(true);
        if (t.intervalEnabled) {
            timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            if (timer) {
                LARGE_INTEGER due{};
                const int64_t interval100ns = static_cast<int64_t>(std::max(1, t.intervalMinutes)) * 60LL * 10000000LL;
                due.QuadPart = -interval100ns;
                if (!SetWaitableTimer(timer, &due, static_cast<LONG>(interval100ns), nullptr, nullptr, FALSE)) {
                    SR_WARN("trigger: SetWaitableTimer failed (%lu)", GetLastError());
                }
            }
        }
        if (t.externalEnabled && !t.externalEventName.empty()) {
            externalObjectName = ExternalEventObjectName(t.externalEventName);
            externalEvent = CreateEventW(nullptr, FALSE, FALSE, externalObjectName.c_str());
            if (!externalEvent) SR_WARN("trigger: cannot create external event object (%lu)", GetLastError());
        }
        if (timer || externalEvent) {
            timerThread = std::thread([this, t] { TimerThreadLoop(t); });
        }
        if (t.fileWatchEnabled && !t.watchFile.empty() && !t.watchPattern.empty()) {
            fileThread = std::thread([this, t] { FileWatchThreadLoop(Utf8ToWide(t.watchFile), Utf8ToWide(t.watchPattern), t); });
        }
    }
};

std::wstring EventTriggerEngine::ExternalEventObjectName(const std::string& configuredName) {
    std::wstring safe;
    for (char c : configuredName) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') safe.push_back(static_cast<wchar_t>(c));
    }
    if (safe.empty()) safe = L"ScreenReplaySave";
    return L"Local\\ScreenReplay.Trigger." + safe;
}

EventTriggerEngine::EventTriggerEngine() : impl_(std::make_unique<Impl>()) {}
EventTriggerEngine::~EventTriggerEngine() { Shutdown(); }

void EventTriggerEngine::Initialize(const Settings& s, Callback cb) {
    Impl& d = *impl_;
    d.StopThreads();
    {
        std::lock_guard<std::mutex> lk(d.mu);
        d.cfg = s.triggers;
        d.cb = std::move(cb);
        d.thresholdDb = s.triggers.loudnessThresholdDb;
        d.armed = true;
        d.lastTriggerUs = 0;
    }
    d.StartThreads(s.triggers);
}

void EventTriggerEngine::ApplySettings(const Settings& s) {
    Impl& d = *impl_;
    d.StopThreads();
    {
        std::lock_guard<std::mutex> lk(d.mu);
        d.cfg = s.triggers;
        d.thresholdDb = s.triggers.loudnessThresholdDb;
        d.armed = true;
    }
    d.StartThreads(s.triggers);
}

void EventTriggerEngine::Shutdown() {
    Impl& d = *impl_;
    d.StopThreads();
    std::lock_guard<std::mutex> lk(d.mu);
    d.cb = nullptr;
}

void EventTriggerEngine::NotifyCustomHotkey(size_t index) {
    Impl& d = *impl_;
    TriggerEvent ev;
    bool fire = false;
    {
        std::lock_guard<std::mutex> lk(d.mu);
        if (index < d.cfg.customHotkeys.size()) {
            const CustomTriggerHotkey& c = d.cfg.customHotkeys[index];
            if (c.enabled) {
                ev.source = L"hotkey";
                ev.name = Utf8ToWide(c.name.empty() ? c.hotkey : c.name);
                ev.preSeconds = c.preSeconds;
                ev.postSeconds = c.postSeconds;
                fire = true;
            }
        }
    }
    if (fire) d.Fire(ev);
}

void EventTriggerEngine::UpdateAudioLevel(int trackId, float db) {
    (void)trackId;
    Impl& d = *impl_;
    TriggerEvent ev;
    bool fire = false;
    const int64_t now = NowUs();
    {
        std::lock_guard<std::mutex> lk(d.mu);
        if (!d.cfg.loudnessEnabled) return;
        const double threshold = d.thresholdDb;
        if (!d.armed) {
            // Re-arm only after the level dropped clearly below the threshold (hysteresis) and cooldown passed.
            if (db < threshold - 3.0 && now - d.lastTriggerUs > 3000000) d.armed = true;
            return;
        }
        if (db >= threshold) {
            if (now - d.lastTriggerUs < 2000000) return;  // cooldown: avoid duplicate triggers
            d.armed = false;
            d.lastTriggerUs = now;
            ev.source = L"loudness";
            ev.name = L"Loudness";
            ev.preSeconds = d.cfg.preSeconds;
            ev.postSeconds = d.cfg.postSeconds;
            fire = true;
        }
    }
    if (fire) {
        SR_INFO("trigger: loudness %.1f dB >= %.1f dB", db, d.thresholdDb);
        d.Fire(ev);
    }
}

}  // namespace sr

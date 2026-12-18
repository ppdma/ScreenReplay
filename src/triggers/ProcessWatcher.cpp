#include "triggers/ProcessWatcher.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace sr {

std::string NormalizeProcessName(const std::string& name) {
    std::string s = Trim(name);
    if (s.empty()) return {};
    // Strip any directory part ("C:\Games\game.exe" -> "game.exe").
    const size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    s = ToLowerAscii(s);
    if (s.size() < 4 || s.compare(s.size() - 4, 4, ".exe") != 0) {
        // Also handle names like "game.bin" or "game" - only append for plain names without an extension.
        if (s.find('.') == std::string::npos) s += ".exe";
    }
    return s;
}

struct ProcessWatcher::Impl {
    Callback cb;
    mutable std::mutex mu;
    std::vector<AppAutoRule> rules;            // enabled rules with non-empty process, deduplicated by process
    std::map<std::string, AppAutoRule> byProcess;
    std::set<std::string> active;              // processes currently matched

    HANDLE stopEvent = nullptr;
    HANDLE wakeEvent = nullptr;
    HANDLE timer = nullptr;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<unsigned> intervalMs{2000};

    void Scan() {
        std::set<std::string> snapshot;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    snapshot.insert(ToLowerAscii(WideToUtf8(pe.szExeFile)));
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
        std::vector<std::pair<AppAutoRule, bool>> events;
        Callback cbCopy;
        {
            std::lock_guard<std::mutex> lk(mu);
            cbCopy = cb;
            std::set<std::string> now;
            for (const auto& r : rules) {
                if (snapshot.count(r.process)) now.insert(r.process);
            }
            for (const std::string& p : now) {
                if (!active.count(p)) {
                    auto it = byProcess.find(p);
                    if (it != byProcess.end()) events.emplace_back(it->second, true);
                }
            }
            for (const std::string& p : active) {
                if (!now.count(p)) {
                    auto it = byProcess.find(p);
                    if (it != byProcess.end()) events.emplace_back(it->second, false);
                }
            }
            active = std::move(now);
        }
        if (cbCopy) {
            for (const auto& ev : events) cbCopy(ev.first, ev.second);
        }
    }

    void Loop() {
        for (;;) {
            HANDLE handles[3] = {stopEvent, wakeEvent, timer};
            const DWORD w = WaitForMultipleObjects(3, handles, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) break;                                        // stop
            if (w == WAIT_OBJECT_0 + 1 || w == WAIT_OBJECT_0 + 2) Scan();        // wake or timer tick
        }
    }
};

ProcessWatcher::ProcessWatcher() : impl_(std::make_unique<Impl>()) {}
ProcessWatcher::~ProcessWatcher() { Shutdown(); }

void ProcessWatcher::Initialize(Callback cb) {
    Impl& d = *impl_;
    if (d.thread.joinable()) Shutdown();
    d.cb = std::move(cb);
    d.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d.wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    d.timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    d.running.store(true);
    d.thread = std::thread([&d] { d.Loop(); });
}

void ProcessWatcher::ApplyRules(const std::vector<AppAutoRule>& inRules) {
    Impl& d = *impl_;
    std::vector<AppAutoRule> rules;
    std::map<std::string, AppAutoRule> byProcess;
    for (const AppAutoRule& raw : inRules) {
        if (!raw.enabled) continue;
        AppAutoRule r = raw;
        r.process = NormalizeProcessName(raw.process);
        if (r.process.empty()) continue;
        if (byProcess.count(r.process)) continue;  // first enabled rule per process wins
        byProcess[r.process] = r;
        rules.push_back(r);
    }

    std::vector<std::pair<AppAutoRule, bool>> events;
    Callback cbCopy;
    {
        std::lock_guard<std::mutex> lk(d.mu);
        cbCopy = d.cb;
        // Processes that were active under the old rules but are not covered by the new set are "ended"
        // so that automation can release what it enabled.
        for (auto it = d.active.begin(); it != d.active.end();) {
            if (!byProcess.count(*it)) {
                auto old = d.byProcess.find(*it);
                if (old != d.byProcess.end()) events.emplace_back(old->second, false);
                it = d.active.erase(it);
            } else {
                ++it;
            }
        }
        d.rules = std::move(rules);
        d.byProcess = std::move(byProcess);
    }
    if (d.timer) {
        if (!d.rules.empty()) {
            const unsigned ms = std::max(50u, d.intervalMs.load());
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL;
            SetWaitableTimer(d.timer, &due, static_cast<LONG>(ms), nullptr, nullptr, FALSE);
        } else {
            CancelWaitableTimer(d.timer);
        }
    }
    if (cbCopy) {
        for (const auto& ev : events) cbCopy(ev.first, ev.second);
    }
    RefreshNow();
}

void ProcessWatcher::Shutdown() {
    Impl& d = *impl_;
    if (!d.thread.joinable()) {
        d.running.store(false);
        return;
    }
    d.running.store(false);
    if (d.stopEvent) SetEvent(d.stopEvent);
    d.thread.join();
    if (d.stopEvent) {
        CloseHandle(d.stopEvent);
        d.stopEvent = nullptr;
    }
    if (d.wakeEvent) {
        CloseHandle(d.wakeEvent);
        d.wakeEvent = nullptr;
    }
    if (d.timer) {
        CloseHandle(d.timer);
        d.timer = nullptr;
    }
    std::lock_guard<std::mutex> lk(d.mu);
    d.active.clear();
    d.rules.clear();
    d.byProcess.clear();
    d.cb = nullptr;
}

void ProcessWatcher::RefreshNow() {
    if (impl_->wakeEvent) SetEvent(impl_->wakeEvent);
}

void ProcessWatcher::SetScanIntervalMs(unsigned ms) {
    Impl& d = *impl_;
    d.intervalMs.store(std::clamp(ms, 50u, 60000u));
    if (d.timer) {
        bool hasRules = false;
        {
            std::lock_guard<std::mutex> lk(d.mu);
            hasRules = !d.rules.empty();
        }
        if (hasRules) {
            const unsigned v = d.intervalMs.load();
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(v) * 10000LL;
            SetWaitableTimer(d.timer, &due, static_cast<LONG>(v), nullptr, nullptr, FALSE);
        }
    }
}

std::vector<std::string> ProcessWatcher::ActiveProcesses() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return std::vector<std::string>(impl_->active.begin(), impl_->active.end());
}

}  // namespace sr

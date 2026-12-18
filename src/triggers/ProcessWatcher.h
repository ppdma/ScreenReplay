// Watches running processes against auto-start rules (AppAutoRule).
// Event-driven core: a waitable timer wakes the watcher only while at least one enabled rule exists
// (default every 2 seconds); with no rules the thread sleeps on events and uses no CPU.
// Uses Toolhelp32 process snapshots only - no DLL injection, no reading of other processes' memory.
#pragma once

#include "common/Settings.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sr {

// "Cyberpunk2077", "CYBERPUNK2077.EXE", "C:\\Games\\game.exe" -> "cyberpunk2077.exe" / "game.exe".
std::string NormalizeProcessName(const std::string& name);

class ProcessWatcher {
public:
    // Invoked from the watcher thread when a rule's process starts (started=true) or exits (started=false).
    using Callback = std::function<void(const AppAutoRule& rule, bool started)>;

    ProcessWatcher();
    ~ProcessWatcher();
    ProcessWatcher(const ProcessWatcher&) = delete;
    ProcessWatcher& operator=(const ProcessWatcher&) = delete;

    void Initialize(Callback cb);
    // Replaces the rule set. Emits "ended" callbacks for previously running processes that are no longer
    // covered by any enabled rule, then schedules an immediate re-scan (start events for new rules).
    void ApplyRules(const std::vector<AppAutoRule>& rules);
    void Shutdown();
    // Requests an immediate re-scan on the watcher thread.
    void RefreshNow();

    // Test hook: process scan period in milliseconds (default 2000).
    void SetScanIntervalMs(unsigned ms);
    // Normalized names of rule processes currently matched as running.
    std::vector<std::string> ActiveProcesses() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

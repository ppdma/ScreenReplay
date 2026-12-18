// Automatic trigger engine for automatic replays.
// Built-in event-driven sources: interval timer, loudness threshold, external named Win32 event,
// watched log file (ReadDirectoryChangesW), custom hotkeys. No polling loops, no DLL injection.
#pragma once

#include "common/Settings.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace sr {

struct TriggerEvent {
    std::wstring source;      // "interval" | "loudness" | "external" | "log" | "hotkey"
    std::wstring name;        // human readable trigger name (also used as file tag)
    int preSeconds = 30;
    int postSeconds = 15;
};

class EventTriggerEngine {
public:
    using Callback = std::function<void(const TriggerEvent&)>;

    EventTriggerEngine();
    ~EventTriggerEngine();
    EventTriggerEngine(const EventTriggerEngine&) = delete;
    EventTriggerEngine& operator=(const EventTriggerEngine&) = delete;

    void Initialize(const Settings& s, Callback cb);
    void ApplySettings(const Settings& s);
    void Shutdown();

    // Custom hotkey triggers (index into triggers.customHotkeys).
    void NotifyCustomHotkey(size_t index);

    // Called from the audio thread with the current dBFS level of a track (1=system, 2=mic, 3=app).
    void UpdateAudioLevel(int trackId, float db);

    // Name of the Win32 event that external programs can signal to trigger an automatic replay.
    static std::wstring ExternalEventObjectName(const std::string& configuredName);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

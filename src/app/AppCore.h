// Application core: glues recording, replay, hotkeys, triggers, performance monitoring, gallery and
// settings. Has no dependency on the UI; callbacks are invoked from worker threads and must be
// marshalled by the UI.
#pragma once

#include "app/UpdateChecker.h"
#include "audio/AudioEngine.h"
#include "common/Settings.h"
#include "gallery/GalleryManager.h"
#include "hardware/HardwareDetector.h"
#include "hotkeys/HotkeyManager.h"
#include "perf/PerformanceMonitor.h"
#include "recording/RecordingManager.h"
#include "triggers/EventTriggerEngine.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sr {

class AppCore {
public:
    // Called (possibly from a worker thread) when a user notification should be shown.
    std::function<void(const std::wstring& title, const std::wstring& message, bool isError)> OnNotify;
    // Called (possibly from a worker thread) when the UI should refresh its state.
    std::function<void()> OnStateChanged;
    // Called on the hotkey/UI thread when the user asks to open the UI (Alt+F6).
    std::function<void()> OnOpenUi;

    AppCore();
    ~AppCore();

    bool Initialize(const std::wstring& settingsPath = {});
    void Shutdown();

    Settings SnapshotSettings();
    bool ApplySettings(Settings newSettings, std::wstring* err = nullptr);

    void SetReplayEnabled(bool on);
    bool StartRecording();
    void StopRecording();
    void ToggleRecording();
    void SaveReplay();
    void ToggleMicMuted();
    void TakeScreenshot();
    void SetPttDown(bool down);
    void HandleHotkey(int id);

    RecordingState State() const;
    PerfSample SamplePerf();  // samples CPU/RAM/GPU now (UI calls at most once per second while visible)
    PerfSample LastPerf() const;

    SettingsManager& Config();
    RecordingManager& Recorder();
    HotkeyManager& Hotkeys();
    EventTriggerEngine& Triggers();
    PerformanceMonitor& PerfMon();
    GalleryManager& Gallery();
    UpdateChecker& Updates();

    const HardwareInfo& Hardware();
    const std::vector<DisplayInfo>& Displays();
    const std::vector<AudioDeviceInfo>& AudioDevices();
    // Normalized process names that currently match an enabled auto-start rule.
    std::vector<std::string> ActiveAutoProcesses() const;
    // Human-readable list of hotkeys that could not be registered (occupied by other applications).
    std::wstring HotkeyWarnings() const;

private:
    // Actual replay toggle; autoReason non-empty when triggered by an auto-start rule.
    void ApplyReplayEnabled(bool on, const std::wstring& autoReason);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

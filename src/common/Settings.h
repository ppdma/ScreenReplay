// Application settings model, JSON persistence and quality profiles.
#pragma once

#include <mutex>
#include <string>
#include <vector>

namespace sr {

struct VideoSettings {
    std::string codec = "h264";            // h264 | hevc | av1
    int width = 1920;
    int height = 1080;
    bool sourceResolution = false;         // ignore width/height, encode at captured size
    int fps = 60;
    int bitrateMbps = 20;
    std::string rateControl = "cbr";       // cbr | vbr | cqp
    int cq = 22;                           // CQP quality (lower = better)
    std::string container = "mp4";         // mp4 | mkv
    int monitorIndex = 0;
    std::string captureMode = "monitor";   // monitor | window
    int64_t windowHandle = 0;              // HWND (as integer) for window capture
    std::string windowTitle;               // last selected window title (for the UI)
    bool captureCursor = true;
    bool gpuScaling = true;
    bool lookahead = false;
    std::string encoderPreset = "P4";      // P1..P7
    int keyframeIntervalSec = 2;
    int splitMinutes = 0;                  // 0 = do not split
    int stopDelaySec = 0;                  // unused, reserved
};

struct AudioSettings {
    bool systemEnabled = true;
    float systemGain = 1.0f;
    bool micEnabled = false;
    float micGain = 1.0f;
    std::string micDeviceId;               // empty = default capture device
    bool appEnabled = false;               // per-process loopback (Windows 10 2004+)
    std::string appProcessName;            // e.g. "chrome.exe"
    float appGain = 1.0f;
    int aacBitrateKbps = 192;
    bool pushToTalk = false;
    bool micMuted = false;
};

struct ReplaySettings {
    bool enabled = false;                  // start instant replay buffering when app starts
    int durationSec = 300;
    std::string storageMode = "auto";      // auto | ram | disk
    int memoryLimitMB = 2048;              // upper bound for RAM mode
    int ramPercentThreshold = 25;          // auto: max % of available RAM
};

struct RecordingSettings {
    std::string saveDir;                   // empty = Videos\ScreenReplay
    bool organizeByGame = true;
    bool autoDeleteOld = false;
    double maxDiskGB = 50.0;
    bool notifications = true;
    bool gameDetection = true;
    std::string lastGame;
};

struct CustomTriggerHotkey {
    std::string name;
    std::string hotkey;
    int preSeconds = 30;
    int postSeconds = 15;
    bool enabled = true;
};

struct TriggerSettings {
    int preSeconds = 30;
    int postSeconds = 15;
    bool intervalEnabled = false;
    int intervalMinutes = 10;
    bool loudnessEnabled = false;
    double loudnessThresholdDb = -10.0;
    bool externalEnabled = false;
    std::string externalEventName = "ScreenReplaySave";
    bool fileWatchEnabled = false;
    std::string watchFile;
    std::string watchPattern = "GAME EVENT";
    std::vector<CustomTriggerHotkey> customHotkeys;
};

// Auto-start rule: while the given executable is running, automatically enable instant replay
// (and optionally start recording). When it exits, automation reverts what it enabled itself.
struct AppAutoRule {
    std::string process;            // executable name, e.g. "Cyberpunk2077.exe" (case-insensitive, ".exe" optional)
    bool enableReplay = true;       // keep the instant replay buffer on while the process runs
    bool startRecording = false;    // optionally start a normal recording together with the process
    bool enabled = true;            // rule is active
};

struct HotkeySettings {
    std::string record = "Alt+F9";
    std::string saveReplay = "Alt+F10";
    std::string toggleReplay = "Alt+F8";
    std::string toggleMic = "Alt+F7";
    std::string openUi = "Alt+F6";
    std::string screenshot = "Alt+F12";
    std::string pushToTalk = "Alt+`";
};

struct GeneralSettings {
    bool autoStart = false;
    bool startMinimized = false;
    bool closeToTray = true;
    bool startReplayOnLaunch = false;
    bool autoUpdate = true;                 // check GitHub Releases once a day and pre-download updates in the background
    std::string uiLanguage = "ru";
};

struct PerformanceSettings {
    bool adaptive = true;                  // automatically lower load when the system is overloaded
    int maxQueuePackets = 512;
    bool preferLowLatency = true;
};

struct Settings {
    std::string profile = "balanced";
    GeneralSettings general;
    VideoSettings video;
    AudioSettings audio;
    ReplaySettings replay;
    RecordingSettings recording;
    TriggerSettings triggers;
    HotkeySettings hotkeys;
    PerformanceSettings performance;
    std::vector<AppAutoRule> autoRules;
};

struct HotkeyBinding {
    std::string key;       // settings field name, e.g. "record"
    std::string label;     // human readable (Russian UI)
    std::string combo;     // current combination
    std::string* target;
};

// Quality presets. "custom" leaves the current video/audio settings untouched.
void ApplyProfile(Settings& s, const std::string& profile);
std::vector<HotkeyBinding> HotkeyBindings(Settings& s);

class SettingsManager {
public:
    explicit SettingsManager(std::wstring filePath = {});

    bool Load();
    bool Save() const;
    void ResetToDefaults();
    void ApplyProfile(const std::string& profile);

    Settings Snapshot() const;
    void Set(const Settings& s);
    // Update a single field under the lock: fn(Settings&).
    template <typename Fn>
    void Modify(Fn&& fn) {
        std::lock_guard<std::mutex> lk(mu_);
        fn(settings_);
    }

    const std::wstring& Path() const { return path_; }

private:
    mutable std::mutex mu_;
    std::wstring path_;
    Settings settings_;
};

}  // namespace sr

#include "common/Settings.h"

#include "common/Common.h"
#include "common/Json.h"
#include "common/Logger.h"

#include <fstream>
#include <sstream>

namespace sr {

namespace {

Json ToJson(const Settings& s) {
    Json j = Json::Object();
    j.Set("version", 1);
    j.Set("profile", s.profile);

    {
        Json g = Json::Object();
        g.Set("autoStart", s.general.autoStart);
        g.Set("startMinimized", s.general.startMinimized);
        g.Set("closeToTray", s.general.closeToTray);
        g.Set("startReplayOnLaunch", s.general.startReplayOnLaunch);
        g.Set("autoUpdate", s.general.autoUpdate);
        g.Set("uiLanguage", s.general.uiLanguage);
        j.Set("general", g);
    }
    {
        const VideoSettings& v = s.video;
        Json o = Json::Object();
        o.Set("codec", v.codec);
        o.Set("width", v.width);
        o.Set("height", v.height);
        o.Set("sourceResolution", v.sourceResolution);
        o.Set("fps", v.fps);
        o.Set("bitrateMbps", v.bitrateMbps);
        o.Set("rateControl", v.rateControl);
        o.Set("cq", v.cq);
        o.Set("container", v.container);
        o.Set("monitorIndex", v.monitorIndex);
        o.Set("captureMode", v.captureMode);
        o.Set("windowHandle", v.windowHandle);
        o.Set("windowTitle", v.windowTitle);
        o.Set("captureCursor", v.captureCursor);
        o.Set("gpuScaling", v.gpuScaling);
        o.Set("lookahead", v.lookahead);
        o.Set("encoderPreset", v.encoderPreset);
        o.Set("keyframeIntervalSec", v.keyframeIntervalSec);
        o.Set("splitMinutes", v.splitMinutes);
        j.Set("video", o);
    }
    {
        const AudioSettings& a = s.audio;
        Json o = Json::Object();
        o.Set("systemEnabled", a.systemEnabled);
        o.Set("systemGain", static_cast<double>(a.systemGain));
        o.Set("micEnabled", a.micEnabled);
        o.Set("micGain", static_cast<double>(a.micGain));
        o.Set("micDeviceId", a.micDeviceId);
        o.Set("appEnabled", a.appEnabled);
        o.Set("appProcessName", a.appProcessName);
        o.Set("appGain", static_cast<double>(a.appGain));
        o.Set("aacBitrateKbps", a.aacBitrateKbps);
        o.Set("pushToTalk", a.pushToTalk);
        o.Set("micMuted", a.micMuted);
        j.Set("audio", o);
    }
    {
        const ReplaySettings& r = s.replay;
        Json o = Json::Object();
        o.Set("enabled", r.enabled);
        o.Set("durationSec", r.durationSec);
        o.Set("storageMode", r.storageMode);
        o.Set("memoryLimitMB", r.memoryLimitMB);
        o.Set("ramPercentThreshold", r.ramPercentThreshold);
        j.Set("replay", o);
    }
    {
        const RecordingSettings& r = s.recording;
        Json o = Json::Object();
        o.Set("saveDir", r.saveDir);
        o.Set("organizeByGame", r.organizeByGame);
        o.Set("autoDeleteOld", r.autoDeleteOld);
        o.Set("maxDiskGB", r.maxDiskGB);
        o.Set("notifications", r.notifications);
        o.Set("gameDetection", r.gameDetection);
        j.Set("recording", o);
    }
    {
        const TriggerSettings& t = s.triggers;
        Json o = Json::Object();
        o.Set("preSeconds", t.preSeconds);
        o.Set("postSeconds", t.postSeconds);
        o.Set("intervalEnabled", t.intervalEnabled);
        o.Set("intervalMinutes", t.intervalMinutes);
        o.Set("loudnessEnabled", t.loudnessEnabled);
        o.Set("loudnessThresholdDb", t.loudnessThresholdDb);
        o.Set("externalEnabled", t.externalEnabled);
        o.Set("externalEventName", t.externalEventName);
        o.Set("fileWatchEnabled", t.fileWatchEnabled);
        o.Set("watchFile", t.watchFile);
        o.Set("watchPattern", t.watchPattern);
        Json arr = Json::Array();
        for (const auto& c : t.customHotkeys) {
            Json co = Json::Object();
            co.Set("name", c.name);
            co.Set("hotkey", c.hotkey);
            co.Set("preSeconds", c.preSeconds);
            co.Set("postSeconds", c.postSeconds);
            co.Set("enabled", c.enabled);
            arr.Push(co);
        }
        o.Set("customHotkeys", arr);
        j.Set("triggers", o);
    }
    {
        const HotkeySettings& h = s.hotkeys;
        Json o = Json::Object();
        o.Set("record", h.record);
        o.Set("saveReplay", h.saveReplay);
        o.Set("toggleReplay", h.toggleReplay);
        o.Set("toggleMic", h.toggleMic);
        o.Set("openUi", h.openUi);
        o.Set("screenshot", h.screenshot);
        o.Set("pushToTalk", h.pushToTalk);
        j.Set("hotkeys", o);
    }
    {
        const PerformanceSettings& p = s.performance;
        Json o = Json::Object();
        o.Set("adaptive", p.adaptive);
        o.Set("maxQueuePackets", p.maxQueuePackets);
        o.Set("preferLowLatency", p.preferLowLatency);
        j.Set("performance", o);
    }
    {
        Json arr = Json::Array();
        for (const auto& r : s.autoRules) {
            Json o = Json::Object();
            o.Set("process", r.process);
            o.Set("enableReplay", r.enableReplay);
            o.Set("startRecording", r.startRecording);
            o.Set("enabled", r.enabled);
            arr.Push(o);
        }
        j.Set("autoRules", arr);
    }
    return j;
}

template <typename T>
T ClampT(T v, T lo, T hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

Settings FromJson(const Json& j) {
    Settings s;
    if (!j.IsObject()) return s;
    s.profile = j.GetString("profile", s.profile);

    if (const Json* g = j.Find("general")) {
        s.general.autoStart = g->GetBool("autoStart", s.general.autoStart);
        s.general.startMinimized = g->GetBool("startMinimized", s.general.startMinimized);
        s.general.closeToTray = g->GetBool("closeToTray", s.general.closeToTray);
        s.general.startReplayOnLaunch = g->GetBool("startReplayOnLaunch", s.general.startReplayOnLaunch);
        s.general.autoUpdate = g->GetBool("autoUpdate", s.general.autoUpdate);
        s.general.uiLanguage = g->GetString("uiLanguage", s.general.uiLanguage);
    }
    if (const Json* v = j.Find("video")) {
        VideoSettings& o = s.video;
        o.codec = ToLowerAscii(v->GetString("codec", o.codec));
        if (o.codec != "h264" && o.codec != "hevc" && o.codec != "av1") o.codec = "h264";
        o.width = ClampT(v->GetInt("width", o.width), 320, 7680);
        o.height = ClampT(v->GetInt("height", o.height), 240, 4320);
        o.sourceResolution = v->GetBool("sourceResolution", o.sourceResolution);
        o.fps = ClampT(v->GetInt("fps", o.fps), 1, 240);
        o.bitrateMbps = ClampT(v->GetInt("bitrateMbps", o.bitrateMbps), 2, 150);
        o.rateControl = ToLowerAscii(v->GetString("rateControl", o.rateControl));
        if (o.rateControl != "cbr" && o.rateControl != "vbr" && o.rateControl != "cqp") o.rateControl = "cbr";
        o.cq = ClampT(v->GetInt("cq", o.cq), 1, 51);
        o.container = ToLowerAscii(v->GetString("container", o.container));
        if (o.container != "mp4" && o.container != "mkv") o.container = "mp4";
        o.monitorIndex = ClampT(v->GetInt("monitorIndex", o.monitorIndex), 0, 15);
        o.captureMode = v->GetString("captureMode", o.captureMode);
        if (o.captureMode != "monitor" && o.captureMode != "window") o.captureMode = "monitor";
        o.windowHandle = v->GetInt64("windowHandle", o.windowHandle);
        o.windowTitle = v->GetString("windowTitle", o.windowTitle);
        o.captureCursor = v->GetBool("captureCursor", o.captureCursor);
        o.gpuScaling = v->GetBool("gpuScaling", o.gpuScaling);
        o.lookahead = v->GetBool("lookahead", o.lookahead);
        o.encoderPreset = v->GetString("encoderPreset", o.encoderPreset);
        if (o.encoderPreset.size() != 2 || o.encoderPreset[0] != 'P' || o.encoderPreset[1] < '1' || o.encoderPreset[1] > '7')
            o.encoderPreset = "P4";
        o.keyframeIntervalSec = ClampT(v->GetInt("keyframeIntervalSec", o.keyframeIntervalSec), 1, 10);
        o.splitMinutes = ClampT(v->GetInt("splitMinutes", o.splitMinutes), 0, 720);
    }
    if (const Json* a = j.Find("audio")) {
        AudioSettings& o = s.audio;
        o.systemEnabled = a->GetBool("systemEnabled", o.systemEnabled);
        o.systemGain = ClampT(static_cast<float>(a->GetDouble("systemGain", o.systemGain)), 0.0f, 2.0f);
        o.micEnabled = a->GetBool("micEnabled", o.micEnabled);
        o.micGain = ClampT(static_cast<float>(a->GetDouble("micGain", o.micGain)), 0.0f, 2.0f);
        o.micDeviceId = a->GetString("micDeviceId", o.micDeviceId);
        o.appEnabled = a->GetBool("appEnabled", o.appEnabled);
        o.appProcessName = a->GetString("appProcessName", o.appProcessName);
        o.appGain = ClampT(static_cast<float>(a->GetDouble("appGain", o.appGain)), 0.0f, 2.0f);
        o.aacBitrateKbps = ClampT(a->GetInt("aacBitrateKbps", o.aacBitrateKbps), 64, 512);
        o.pushToTalk = a->GetBool("pushToTalk", o.pushToTalk);
        o.micMuted = a->GetBool("micMuted", o.micMuted);
    }
    if (const Json* r = j.Find("replay")) {
        ReplaySettings& o = s.replay;
        o.enabled = r->GetBool("enabled", o.enabled);
        o.durationSec = ClampT(r->GetInt("durationSec", o.durationSec), 5, 3600);
        o.storageMode = ToLowerAscii(r->GetString("storageMode", o.storageMode));
        if (o.storageMode != "auto" && o.storageMode != "ram" && o.storageMode != "disk") o.storageMode = "auto";
        o.memoryLimitMB = ClampT(r->GetInt("memoryLimitMB", o.memoryLimitMB), 64, 65536);
        o.ramPercentThreshold = ClampT(r->GetInt("ramPercentThreshold", o.ramPercentThreshold), 1, 90);
    }
    if (const Json* r = j.Find("recording")) {
        RecordingSettings& o = s.recording;
        o.saveDir = r->GetString("saveDir", o.saveDir);
        o.organizeByGame = r->GetBool("organizeByGame", o.organizeByGame);
        o.autoDeleteOld = r->GetBool("autoDeleteOld", o.autoDeleteOld);
        o.maxDiskGB = ClampT(r->GetDouble("maxDiskGB", o.maxDiskGB), 1.0, 100000.0);
        o.notifications = r->GetBool("notifications", o.notifications);
        o.gameDetection = r->GetBool("gameDetection", o.gameDetection);
    }
    if (const Json* t = j.Find("triggers")) {
        TriggerSettings& o = s.triggers;
        o.preSeconds = ClampT(t->GetInt("preSeconds", o.preSeconds), 0, 3600);
        o.postSeconds = ClampT(t->GetInt("postSeconds", o.postSeconds), 0, 3600);
        o.intervalEnabled = t->GetBool("intervalEnabled", o.intervalEnabled);
        o.intervalMinutes = ClampT(t->GetInt("intervalMinutes", o.intervalMinutes), 1, 1440);
        o.loudnessEnabled = t->GetBool("loudnessEnabled", o.loudnessEnabled);
        o.loudnessThresholdDb = ClampT(t->GetDouble("loudnessThresholdDb", o.loudnessThresholdDb), -60.0, 0.0);
        o.externalEnabled = t->GetBool("externalEnabled", o.externalEnabled);
        o.externalEventName = t->GetString("externalEventName", o.externalEventName);
        o.fileWatchEnabled = t->GetBool("fileWatchEnabled", o.fileWatchEnabled);
        o.watchFile = t->GetString("watchFile", o.watchFile);
        o.watchPattern = t->GetString("watchPattern", o.watchPattern);
        if (const Json* arr = t->Find("customHotkeys")) {
            for (const Json& co : arr->Items()) {
                CustomTriggerHotkey c;
                c.name = co.GetString("name", "");
                c.hotkey = co.GetString("hotkey", "");
                c.preSeconds = ClampT(co.GetInt("preSeconds", 30), 0, 3600);
                c.postSeconds = ClampT(co.GetInt("postSeconds", 15), 0, 3600);
                c.enabled = co.GetBool("enabled", true);
                if (!c.hotkey.empty()) o.customHotkeys.push_back(c);
            }
        }
    }
    if (const Json* h = j.Find("hotkeys")) {
        HotkeySettings& o = s.hotkeys;
        o.record = h->GetString("record", o.record);
        o.saveReplay = h->GetString("saveReplay", o.saveReplay);
        o.toggleReplay = h->GetString("toggleReplay", o.toggleReplay);
        o.toggleMic = h->GetString("toggleMic", o.toggleMic);
        o.openUi = h->GetString("openUi", o.openUi);
        o.screenshot = h->GetString("screenshot", o.screenshot);
        o.pushToTalk = h->GetString("pushToTalk", o.pushToTalk);
    }
    if (const Json* p = j.Find("performance")) {
        PerformanceSettings& o = s.performance;
        o.adaptive = p->GetBool("adaptive", o.adaptive);
        o.maxQueuePackets = ClampT(p->GetInt("maxQueuePackets", o.maxQueuePackets), 64, 8192);
        o.preferLowLatency = p->GetBool("preferLowLatency", o.preferLowLatency);
    }
    if (const Json* arr = j.Find("autoRules")) {
        for (const Json& ro : arr->Items()) {
            AppAutoRule r;
            r.process = Trim(ro.GetString("process", ""));
            if (r.process.empty()) continue;
            r.enableReplay = ro.GetBool("enableReplay", true);
            r.startRecording = ro.GetBool("startRecording", false);
            r.enabled = ro.GetBool("enabled", true);
            s.autoRules.push_back(r);
        }
    }
    return s;
}

}  // namespace

void ApplyProfile(Settings& s, const std::string& profile) {
    const std::string p = ToLowerAscii(profile);
    if (p == "economy") {
        s.video.codec = "h264";
        s.video.width = 1280; s.video.height = 720; s.video.sourceResolution = false;
        s.video.fps = 30;
        s.video.bitrateMbps = 8;
        s.video.rateControl = "cbr";
        s.video.encoderPreset = "P2";
        s.video.lookahead = false;
        s.audio.aacBitrateKbps = 128;
    } else if (p == "balanced") {
        // Default for RTX 3070: 1080p60, NVENC H.264, 20 Mbps, 5 min replay, GPU scaling, no look-ahead.
        s.video.codec = "h264";
        s.video.width = 1920; s.video.height = 1080; s.video.sourceResolution = false;
        s.video.fps = 60;
        s.video.bitrateMbps = 20;
        s.video.rateControl = "cbr";
        s.video.gpuScaling = true;
        s.video.encoderPreset = "P4";
        s.video.lookahead = false;
        s.video.keyframeIntervalSec = 2;
        s.replay.durationSec = 300;
        s.audio.aacBitrateKbps = 192;
    } else if (p == "high") {
        s.video.codec = "hevc";
        s.video.width = 2560; s.video.height = 1440; s.video.sourceResolution = false;
        s.video.fps = 60;
        s.video.bitrateMbps = 45;
        s.video.rateControl = "vbr";
        s.video.encoderPreset = "P5";
        s.video.lookahead = false;
        s.audio.aacBitrateKbps = 256;
    } else if (p == "max") {
        s.video.codec = "hevc";
        s.video.sourceResolution = true;
        s.video.fps = 60;
        s.video.bitrateMbps = 100;
        s.video.rateControl = "vbr";
        s.video.encoderPreset = "P6";
        s.video.lookahead = false;
        s.audio.aacBitrateKbps = 320;
    } else {
        s.profile = "custom";
        return;
    }
    s.profile = p;
}

std::vector<HotkeyBinding> HotkeyBindings(Settings& s) {
    return {
        {"record", "Начать / остановить запись", s.hotkeys.record, &s.hotkeys.record},
        {"saveReplay", "Сохранить мгновенный повтор", s.hotkeys.saveReplay, &s.hotkeys.saveReplay},
        {"toggleReplay", "Вкл/выкл мгновенные повторы", s.hotkeys.toggleReplay, &s.hotkeys.toggleReplay},
        {"toggleMic", "Вкл/выкл микрофон", s.hotkeys.toggleMic, &s.hotkeys.toggleMic},
        {"openUi", "Открыть интерфейс", s.hotkeys.openUi, &s.hotkeys.openUi},
        {"screenshot", "Скриншот", s.hotkeys.screenshot, &s.hotkeys.screenshot},
        {"pushToTalk", "Push-to-Talk (удерживать)", s.hotkeys.pushToTalk, &s.hotkeys.pushToTalk},
    };
}

SettingsManager::SettingsManager(std::wstring filePath) : path_(std::move(filePath)) {
    if (path_.empty()) path_ = JoinPath(DefaultDataDir(), L"settings.json");
    ResetToDefaults();
}

void SettingsManager::ResetToDefaults() {
    std::lock_guard<std::mutex> lk(mu_);
    settings_ = Settings{};
    sr::ApplyProfile(settings_, "balanced");
}

bool SettingsManager::Load() {
    std::ifstream in(path_, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    std::string err;
    Json j = Json::Parse(ss.str(), &err);
    if (!j.IsObject()) {
        SR_WARN("settings parse failed: %s", err.c_str());
        return false;
    }
    Settings s = FromJson(j);
    std::lock_guard<std::mutex> lk(mu_);
    settings_ = std::move(s);
    return true;
}

bool SettingsManager::Save() const {
    Settings copy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        copy = settings_;
    }
    const std::string text = ToJson(copy).Dump(2) + "\n";
    if (!EnsureParentDir(path_)) return false;
    const std::wstring tmp = path_ + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) return false;
    }
    if (!MoveFileExW(tmp.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

void SettingsManager::ApplyProfile(const std::string& profile) {
    std::lock_guard<std::mutex> lk(mu_);
    sr::ApplyProfile(settings_, profile);
}

Settings SettingsManager::Snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return settings_;
}

void SettingsManager::Set(const Settings& s) {
    std::lock_guard<std::mutex> lk(mu_);
    settings_ = s;
}

}  // namespace sr

#include "app/AppCore.h"

#include "common/Common.h"
#include "common/Localization.h"
#include "common/Logger.h"
#include "storage/Screenshot.h"
#include "storage/StorageManager.h"
#include "triggers/ProcessWatcher.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>

namespace sr {

struct AppCore::Impl {
    AppCore* owner = nullptr;
    std::unique_ptr<SettingsManager> settings;
    std::unique_ptr<RecordingManager> recorder;
    std::unique_ptr<HotkeyManager> hotkeys;
    std::unique_ptr<EventTriggerEngine> triggers;
    std::unique_ptr<ProcessWatcher> processWatcher;
    std::unique_ptr<PerformanceMonitor> perf;
    std::unique_ptr<GalleryManager> gallery;
    std::unique_ptr<UpdateChecker> updates;
    bool portableMode = false;

    // Auto-start rules state (guarded by autoMu). The watcher thread calls OnAutoRuleEvent().
    std::mutex autoMu;
    std::set<std::string> autoReplayRules;   // processes whose rule wants the replay buffer on
    bool autoReplayOwned = false;            // automation enabled the buffer and the user did not override it
    bool autoReplaySuppressed = false;       // user turned the buffer off manually -> do not auto-enable until rules end
    std::set<std::string> autoRecordRules;
    bool autoRecordOwned = false;
    HardwareInfo hardware;
    std::vector<DisplayInfo> displays;
    std::vector<AudioDeviceInfo> audioDevices;
    mutable std::mutex perfMu;
    PerfSample lastPerf;
    bool initialized = false;
    std::atomic<bool> shuttingDown{false};

    struct HotkeyPlan {
        int id;
        std::string combo;
        std::string label;
        bool isPtt = false;
    };

    static std::vector<HotkeyPlan> BuildPlan(const Settings& s, std::vector<std::string>* names = nullptr) {
        std::vector<HotkeyPlan> plan;
        plan.push_back({kHotkeyRecord, s.hotkeys.record, "Запись"});
        plan.push_back({kHotkeySaveReplay, s.hotkeys.saveReplay, "Сохранить повтор"});
        plan.push_back({kHotkeyToggleReplay, s.hotkeys.toggleReplay, "Мгновенные повторы"});
        plan.push_back({kHotkeyToggleMic, s.hotkeys.toggleMic, "Микрофон"});
        plan.push_back({kHotkeyOpenUi, s.hotkeys.openUi, "Открыть интерфейс"});
        plan.push_back({kHotkeyScreenshot, s.hotkeys.screenshot, "Скриншот"});
        if (s.audio.pushToTalk) plan.push_back({kHotkeyPushToTalk, s.hotkeys.pushToTalk, "Push-to-Talk", true});
        for (size_t i = 0; i < s.triggers.customHotkeys.size(); ++i) {
            const CustomTriggerHotkey& c = s.triggers.customHotkeys[i];
            if (!c.enabled || Trim(c.hotkey).empty()) continue;
            plan.push_back({kHotkeyCustomBase + static_cast<int>(i), c.hotkey, c.name.empty() ? c.hotkey : c.name});
        }
        return plan;
    }

    struct ValidationError {
        std::string label;
        std::string combo;
        std::string message;
    };

    mutable std::mutex hotkeyWarnMu;
    std::vector<ValidationError> lastHotkeyWarnings;

    // Pure validation of our own hotkey plan: syntax errors and duplicates among ScreenReplay actions.
    // These are hard errors: the settings are rejected and existing registrations stay untouched.
    std::vector<ValidationError> ValidateHotkeySyntax(const Settings& s) const {
        std::vector<ValidationError> errors;
        std::set<std::pair<UINT, UINT>> seen;
        for (const auto& p : BuildPlan(s)) {
            if (Trim(p.combo).empty()) continue;
            Hotkey hk;
            std::string e;
            if (!ParseHotkey(p.combo, hk, &e)) {
                errors.push_back({p.label, p.combo, e});
                continue;
            }
            if (!seen.insert({hk.mods, hk.vk}).second) {
                errors.push_back({p.label, p.combo, "Комбинация назначена на два действия"});
            }
        }
        return errors;
    }

    // Frees our own registrations and registers every plan item independently. A combo occupied by another
    // application (for example NVIDIA overlay's Alt+F9/Alt+F10) is skipped with a warning while all other
    // hotkeys remain registered, so unrelated settings and reassigned combos are still saved.
    std::vector<ValidationError> ApplyHotkeys(const Settings& s, bool applyPtt) {
        std::vector<ValidationError> warnings;
        if (!hotkeys) return warnings;
        hotkeys->UnregisterAll();
        for (const auto& p : BuildPlan(s)) {
            if (Trim(p.combo).empty()) continue;
            if (p.isPtt) {
                if (applyPtt) hotkeys->RegisterPtt(p.combo, true);
                continue;
            }
            std::string e;
            if (!hotkeys->Register(p.id, p.combo, &e)) {
                warnings.push_back({p.label, p.combo, e});
            }
        }
        {
            std::lock_guard<std::mutex> lk(hotkeyWarnMu);
            lastHotkeyWarnings = warnings;
        }
        return warnings;
    }

    std::string JoinErrors(const std::vector<ValidationError>& errs) const {
        std::string out;
        for (const auto& e : errs) {
            if (!out.empty()) out += "; ";
            out += e.label + " (" + e.combo + "): " + e.message;
        }
        return out;
    }

    void RegisterHotkeysBestEffort(const Settings& s) {
        const auto fatal = ValidateHotkeySyntax(s);
        if (!fatal.empty()) {
            SR_WARN("hotkeys: invalid configuration: %s", JoinErrors(fatal).c_str());
            if (hotkeys) hotkeys->UnregisterAll();
            {
                std::lock_guard<std::mutex> lk(hotkeyWarnMu);
                lastHotkeyWarnings.clear();
            }
            return;
        }
        const auto warnings = ApplyHotkeys(s, true);
        if (!warnings.empty()) {
            const std::string joined = JoinErrors(warnings);
            SR_WARN("hotkeys: not registered (occupied by another application or unavailable): %s", joined.c_str());
            Notify(L"Горячие клавиши",
                   L"Часть комбинаций занята другими программами и не работает: " + Utf8ToWide(joined) +
                       L". Переназначьте их на странице «Горячие клавиши» — остальные настройки при этом сохраняются.",
                   false);
        }
    }

    void Notify(const std::wstring& title, const std::wstring& message, bool isError) {
        if (owner && owner->OnNotify && !shuttingDown.load()) owner->OnNotify(Tr(title), Tr(message), isError);
    }

    // Rule state machine shared by auto-start rules and manual user actions:
    //  - process starts: automation remembers it; if the user has not suppressed replay and the buffer is off,
    //    automation turns it on and marks it as owned;
    //  - process exits: when no matching rule remains, automation turns off only what it enabled itself;
    //  - a manual toggle always wins: turning on -> user owns it (automation will not disable it on exit);
    //    turning off during a game -> suppressed until all rules stop matching.
    void OnAutoRuleEvent(const AppAutoRule& rule, bool started) {
        if (shuttingDown.load() || !owner) return;
        if (rule.startRecording) {
            bool doStart = false, doStop = false;
            {
                std::lock_guard<std::mutex> lk(autoMu);
                if (started) {
                    autoRecordRules.insert(rule.process);
                    if (!autoRecordOwned && !recorder->IsRecording()) {
                        autoRecordOwned = true;
                        doStart = true;
                    }
                } else {
                    autoRecordRules.erase(rule.process);
                    if (autoRecordRules.empty()) {
                        if (autoRecordOwned && recorder->IsRecording()) doStop = true;
                        autoRecordOwned = false;
                    }
                }
            }
            if (doStart) {
                if (!recorder->IsRecording()) {
                    const std::wstring proc = Utf8ToWide(rule.process);
                    if (recorder->StartRecording()) {
                        Notify(L"Автозапуск", L"Запись начата автоматически: " + proc, false);
                    } else {
                        std::lock_guard<std::mutex> lk(autoMu);
                        autoRecordOwned = false;
                        Notify(L"Автозапуск", L"Не удалось начать запись автоматически: " + proc, true);
                    }
                }
            }
            if (doStop) {
                owner->StopRecording();
                Notify(L"Автозапуск", L"Запись остановлена автоматически: " + Utf8ToWide(rule.process), false);
            }
        }
        if (rule.enableReplay) {
            bool doEnable = false, doDisable = false;
            {
                std::lock_guard<std::mutex> lk(autoMu);
                if (started) {
                    autoReplayRules.insert(rule.process);
                    if (!autoReplaySuppressed && !autoReplayOwned && !recorder->IsReplayEnabled()) {
                        autoReplayOwned = true;
                        doEnable = true;
                    }
                } else {
                    autoReplayRules.erase(rule.process);
                    if (autoReplayRules.empty()) {
                        if (autoReplayOwned && recorder->IsReplayEnabled()) doDisable = true;
                        autoReplayOwned = false;
                        autoReplaySuppressed = false;
                    }
                }
            }
            if (doEnable) owner->ApplyReplayEnabled(true, Utf8ToWide(rule.process));
            if (doDisable) owner->ApplyReplayEnabled(false, Utf8ToWide(rule.process));
        }
    }
};

AppCore::AppCore() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }
AppCore::~AppCore() { Shutdown(); }

bool AppCore::Initialize(const std::wstring& settingsPath) {
    Impl& d = *impl_;
    if (d.initialized) return true;
    Logger::Instance().Init(JoinPath(DefaultDataDir(), L"logs\\screenreplay.log"), LogLevel::Info);
    SR_INFO("ScreenReplay %s starting", SR_VERSION);

    d.settings = std::make_unique<SettingsManager>(settingsPath);
    d.settings->Load();

    d.recorder = std::make_unique<RecordingManager>();
    d.recorder->OnReplaySaved = [this](const std::wstring& path, bool ok, const std::wstring& msg) {
        Impl& di = *impl_;
        if (di.shuttingDown.load()) return;
        Settings s = di.settings ? di.settings->Snapshot() : Settings{};
        if (!s.recording.notifications) return;
        if (ok) di.Notify(L"ScreenReplay — повтор сохранён", FileNameOf(path), false);
        else di.Notify(L"ScreenReplay — ошибка сохранения повтора", msg.empty() ? path : msg, true);
    };
    d.recorder->OnRecordingFinalized = [this](const std::wstring& path, bool ok, const std::wstring& msg) {
        Impl& di = *impl_;
        if (di.shuttingDown.load()) return;
        Settings s = di.settings ? di.settings->Snapshot() : Settings{};
        if (s.recording.notifications) {
            if (ok) di.Notify(L"ScreenReplay — запись сохранена", FileNameOf(path), false);
            else di.Notify(L"ScreenReplay — ошибка записи", msg.empty() ? path : msg, true);
        }
        if (di.owner && di.owner->OnStateChanged) di.owner->OnStateChanged();
    };
    d.recorder->OnAudioLevel = [this](int track, float db) {
        if (impl_->triggers && !impl_->shuttingDown.load()) impl_->triggers->UpdateAudioLevel(track, db);
    };
    d.recorder->Initialize(d.settings.get());

    d.hotkeys = std::make_unique<HotkeyManager>();
    if (d.hotkeys->Init()) {
        d.hotkeys->SetHandler([this](int id) { HandleHotkey(id); });
        d.hotkeys->SetPttHandler([this](bool down) { SetPttDown(down); });
        d.RegisterHotkeysBestEffort(d.settings->Snapshot());
    } else {
        SR_WARN("hotkey window could not be created");
    }

    d.triggers = std::make_unique<EventTriggerEngine>();
    d.triggers->Initialize(d.settings->Snapshot(), [this](const TriggerEvent& ev) {
        Impl& di = *impl_;
        if (di.shuttingDown.load() || !di.recorder) return;
        if (!di.recorder->IsReplayEnabled()) {
            SR_INFO("trigger '%s' fired but instant replay is disabled", WideToUtf8(ev.name).c_str());
            return;
        }
        const std::wstring tag = L"Auto_" + StorageManager::SanitizeName(ev.name.empty() ? std::wstring(L"Trigger") : ev.name);
        di.recorder->SaveReplayWithPostWindow(ev.preSeconds, ev.postSeconds, tag);
    });

    d.processWatcher = std::make_unique<ProcessWatcher>();
    d.processWatcher->Initialize([this](const AppAutoRule& rule, bool started) { impl_->OnAutoRuleEvent(rule, started); });
    d.processWatcher->ApplyRules(d.settings->Snapshot().autoRules);

    d.perf = std::make_unique<PerformanceMonitor>();
    d.perf->Init(StorageManager::ResolveSaveDir(d.settings->Snapshot()));
    d.gallery = std::make_unique<GalleryManager>(StorageManager::ResolveSaveDir(d.settings->Snapshot()));
    d.portableMode = FileExists(JoinPath(ExeDir(), L"portable.flag"));
    d.updates = std::make_unique<UpdateChecker>();
    d.updates->Configure(SR_VERSION, JoinPath(DefaultDataDir(), L"updates"), [this](const UpdateStatus&) {
        Impl& di = *impl_;
        if (!di.shuttingDown.load() && di.owner && di.owner->OnStateChanged) di.owner->OnStateChanged();
    });
    d.updates->StartAutoCheck(d.settings->Snapshot().general.autoUpdate, d.portableMode);
    d.hardware = d.recorder->Hardware();
    d.displays = HardwareDetector::EnumerateDisplays();
    d.audioDevices = EnumerateAudioDevices();
    d.initialized = true;
    return true;
}

void AppCore::Shutdown() {
    Impl& d = *impl_;
    if (!d.initialized) return;
    d.shuttingDown.store(true);
    if (d.updates) d.updates->Shutdown();
    if (d.processWatcher) d.processWatcher->Shutdown();
    if (d.triggers) d.triggers->Shutdown();
    if (d.hotkeys) d.hotkeys->Shutdown();
    if (d.recorder) d.recorder->Shutdown();
    if (d.perf) d.perf->Shutdown();
    d.triggers.reset();
    d.processWatcher.reset();
    d.hotkeys.reset();
    d.recorder.reset();
    d.perf.reset();
    d.gallery.reset();
    d.updates.reset();
    d.settings.reset();
    d.initialized = false;
    OnNotify = nullptr;
    OnStateChanged = nullptr;
    OnOpenUi = nullptr;
    SR_INFO("ScreenReplay stopped");
    Logger::Instance().Shutdown();
}

Settings AppCore::SnapshotSettings() { return impl_->settings->Snapshot(); }

bool AppCore::ApplySettings(Settings newSettings, std::wstring* err) {
    Impl& d = *impl_;
    // Clamp/normalize a few fields.
    newSettings.video.width &= ~1;
    newSettings.video.height &= ~1;
    const Settings old = d.settings->Snapshot();
    // 1) Hard errors (syntax / duplicates among our actions) reject the whole settings change without
    //    touching current registrations. 2) External conflicts are only warnings: settings are saved and
    //    every free hotkey is registered, so one reassigned combo saves even if another is occupied.
    const auto fatal = d.ValidateHotkeySyntax(newSettings);
    if (!fatal.empty()) {
        if (err) *err = Utf8ToWide(d.JoinErrors(fatal));
        return false;
    }
    const auto warnings = d.ApplyHotkeys(newSettings, true);
    d.settings->Set(newSettings);
    if (!d.settings->Save()) SR_WARN("settings: save failed");
    // Push to the engines.
    d.recorder->SetPushToTalkActive(newSettings.audio.pushToTalk);
    d.recorder->ApplySettings(newSettings);
    d.triggers->ApplySettings(newSettings);
    if (d.processWatcher) d.processWatcher->ApplyRules(newSettings.autoRules);
    d.gallery->SetSaveDir(StorageManager::ResolveSaveDir(newSettings));
    d.perf->Init(StorageManager::ResolveSaveDir(newSettings));
    if (d.updates && old.general.autoUpdate != newSettings.general.autoUpdate) {
        d.portableMode = FileExists(JoinPath(ExeDir(), L"portable.flag"));
        d.updates->StartAutoCheck(newSettings.general.autoUpdate, d.portableMode);
    }
    if (d.displays.empty()) d.displays = HardwareDetector::EnumerateDisplays();
    if (d.audioDevices.empty()) d.audioDevices = EnumerateAudioDevices();
    if (err) *err = warnings.empty() ? std::wstring() : Utf8ToWide(d.JoinErrors(warnings));
    if (OnStateChanged) OnStateChanged();
    return true;
}

void AppCore::SetReplayEnabled(bool on) {
    Impl& d = *impl_;
    {
        // A manual action always wins over automation.
        std::lock_guard<std::mutex> lk(d.autoMu);
        if (on) {
            d.autoReplaySuppressed = false;
            d.autoReplayOwned = false;  // the user owns the enabled state now
        } else {
            if (!d.autoReplayRules.empty()) d.autoReplaySuppressed = true;
            d.autoReplayOwned = false;
        }
    }
    ApplyReplayEnabled(on, L"");
}

void AppCore::ApplyReplayEnabled(bool on, const std::wstring& autoReason) {
    Impl& d = *impl_;
    if (d.recorder->IsReplayEnabled() == on) return;
    d.recorder->SetReplayEnabled(on);
    const bool actual = d.recorder->IsReplayEnabled();
    d.settings->Modify([actual](Settings& s) { s.replay.enabled = actual; });
    d.settings->Save();
    const bool automatic = !autoReason.empty();
    if (on && !actual) {
        const RecordingState st = d.recorder->GetState();
        const std::wstring reason = st.lastError.empty() ? std::wstring(L"неизвестная ошибка") : st.lastError;
        d.Notify(automatic ? L"Автозапуск" : L"ScreenReplay",
                 (automatic ? L"Не удалось включить мгновенные повторы автоматически (" + autoReason + L"): " : L"Не удалось включить мгновенные повторы: ") + reason,
                 true);
    } else if (d.settings->Snapshot().recording.notifications) {
        if (automatic) {
            d.Notify(L"Автозапуск", on ? (L"Мгновенные повторы включены автоматически: " + autoReason)
                                        : (L"Мгновенные повторы выключены автоматически: " + autoReason),
                     false);
        } else {
            d.Notify(L"ScreenReplay", on ? L"Мгновенные повторы включены" : L"Мгновенные повторы выключены", false);
        }
    }
    if (OnStateChanged) OnStateChanged();
}

bool AppCore::StartRecording() {
    Impl& d = *impl_;
    {
        std::lock_guard<std::mutex> lk(d.autoMu);
        d.autoRecordOwned = false;  // started manually: automation must not stop it on process exit
    }
    std::string err;
    if (!d.recorder->StartRecording(&err)) {
        d.Notify(L"ScreenReplay", L"Не удалось начать запись: " + Utf8ToWide(err), true);
        return false;
    }
    if (d.settings->Snapshot().recording.notifications) d.Notify(L"ScreenReplay", L"Запись начата", false);
    if (OnStateChanged) OnStateChanged();
    return true;
}

void AppCore::StopRecording() {
    Impl& d = *impl_;
    {
        std::lock_guard<std::mutex> lk(d.autoMu);
        d.autoRecordOwned = false;  // stopped manually
    }
    if (!d.recorder->IsRecording()) return;
    d.recorder->StopRecording();
    if (OnStateChanged) OnStateChanged();
}

void AppCore::ToggleRecording() {
    if (impl_->recorder->IsRecording()) StopRecording();
    else StartRecording();
}

void AppCore::SaveReplay() {
    Impl& d = *impl_;
    if (!d.recorder->IsReplayEnabled()) {
        d.Notify(L"ScreenReplay", L"Мгновенные повторы выключены (Alt+F8 — включить)", true);
        return;
    }
    ReplaySaveRequest req;
    req.windowSeconds = -1;
    req.tag = L"Replay";
    d.recorder->SaveReplay(req);
    if (OnStateChanged) OnStateChanged();
}

void AppCore::ToggleMicMuted() {
    Impl& d = *impl_;
    const bool muted = !d.recorder->IsMicMuted();
    d.recorder->SetMicMuted(muted);
    d.settings->Save();
    if (d.settings->Snapshot().recording.notifications) d.Notify(L"ScreenReplay", muted ? L"Микрофон выключен" : L"Микрофон включён", false);
    if (OnStateChanged) OnStateChanged();
}

void AppCore::TakeScreenshot() {
    Impl& d = *impl_;
    const Settings s = d.settings->Snapshot();
    const std::wstring game = s.recording.gameDetection ? StorageManager::DetectForegroundGame() : L"Desktop";
    const std::wstring dir = StorageManager::TargetDirectory(s, game);
    EnsureDir(dir);
    const std::wstring path = JoinPath(dir, StorageManager::MakeBaseName(L"Screenshot") + L".png");
    std::wstring err;
    if (SavePrimaryScreenshotPng(path, &err)) {
        if (s.recording.notifications) d.Notify(L"ScreenReplay — скриншот", FileNameOf(path), false);
    } else {
        d.Notify(L"ScreenReplay — скриншот", L"Не удалось сохранить скриншот: " + err, true);
    }
}

void AppCore::SetPttDown(bool down) {
    impl_->recorder->SetPushToTalkDown(down);
}

void AppCore::HandleHotkey(int id) {
    Impl& d = *impl_;
    if (id == kHotkeyRecord) ToggleRecording();
    else if (id == kHotkeySaveReplay) SaveReplay();
    else if (id == kHotkeyToggleReplay) SetReplayEnabled(!d.recorder->IsReplayEnabled());
    else if (id == kHotkeyToggleMic) ToggleMicMuted();
    else if (id == kHotkeyOpenUi) {
        if (OnOpenUi) OnOpenUi();
    } else if (id == kHotkeyScreenshot) TakeScreenshot();
    else if (id >= kHotkeyCustomBase) d.triggers->NotifyCustomHotkey(static_cast<size_t>(id - kHotkeyCustomBase));
}

RecordingState AppCore::State() const { return impl_->recorder->GetState(); }

PerfSample AppCore::SamplePerf() {
    Impl& d = *impl_;
    PerfSample s = d.perf->Sample();
    std::lock_guard<std::mutex> lk(d.perfMu);
    d.lastPerf = s;
    return s;
}

PerfSample AppCore::LastPerf() const {
    std::lock_guard<std::mutex> lk(impl_->perfMu);
    return impl_->lastPerf;
}

SettingsManager& AppCore::Config() { return *impl_->settings; }
RecordingManager& AppCore::Recorder() { return *impl_->recorder; }
HotkeyManager& AppCore::Hotkeys() { return *impl_->hotkeys; }
EventTriggerEngine& AppCore::Triggers() { return *impl_->triggers; }
PerformanceMonitor& AppCore::PerfMon() { return *impl_->perf; }
GalleryManager& AppCore::Gallery() { return *impl_->gallery; }
UpdateChecker& AppCore::Updates() { return *impl_->updates; }
const HardwareInfo& AppCore::Hardware() { return impl_->hardware; }
const std::vector<DisplayInfo>& AppCore::Displays() { return impl_->displays; }
const std::vector<AudioDeviceInfo>& AppCore::AudioDevices() { return impl_->audioDevices; }

std::vector<std::string> AppCore::ActiveAutoProcesses() const {
    if (!impl_->processWatcher) return {};
    return impl_->processWatcher->ActiveProcesses();
}

std::wstring AppCore::HotkeyWarnings() const {
    Impl& d = *impl_;
    std::lock_guard<std::mutex> lk(d.hotkeyWarnMu);
    return Utf8ToWide(d.JoinErrors(d.lastHotkeyWarnings));
}

}  // namespace sr

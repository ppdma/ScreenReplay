// Global hotkeys: parsing, validation, conflict detection, registration and push-to-talk key state.
#pragma once

#include "common/Common.h"

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>

namespace sr {

enum HotkeyId : int {
    kHotkeyRecord = 1,
    kHotkeySaveReplay = 2,
    kHotkeyToggleReplay = 3,
    kHotkeyToggleMic = 4,
    kHotkeyOpenUi = 5,
    kHotkeyScreenshot = 6,
    kHotkeyPushToTalk = 7,
    kHotkeyCustomBase = 100,
};

struct Hotkey {
    UINT mods = 0;  // MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN
    UINT vk = 0;
    bool valid() const { return vk != 0; }
    bool operator==(const Hotkey& o) const { return mods == o.mods && vk == o.vk; }
};

bool ParseHotkey(const std::string& combo, Hotkey& out, std::string* err = nullptr);
std::string HotkeyToString(const Hotkey& hk);
std::string NormalizeHotkey(const std::string& combo);
std::string KeyNameFromVk(UINT vk);

class HotkeyManager {
public:
    using HotkeyHandler = std::function<void(int id)>;
    using PttHandler = std::function<void(bool down)>;

    HotkeyManager();
    ~HotkeyManager();
    HotkeyManager(const HotkeyManager&) = delete;
    HotkeyManager& operator=(const HotkeyManager&) = delete;

    void SetHandler(HotkeyHandler h) { handler_ = std::move(h); }
    void SetPttHandler(PttHandler h) { pttHandler_ = std::move(h); }
    // Creates the hidden message window (on the calling thread, which must run a message pump).
    bool Init();
    void Shutdown();

    // Check a combination without registering it for real: syntax, duplicates, other applications.
    bool Validate(const std::string& combo, int ignoreId, std::string* err = nullptr) const;

    // Register (replaces any previous registration for this id).
    bool Register(int id, const std::string& combo, std::string* err = nullptr);
    void RegisterPtt(const std::string& combo, bool enable);
    bool IsPttHooked() const { return hook_ != nullptr; }
    void Unregister(int id);
    void UnregisterAll();

    void HandleHotkeyMessage(WPARAM wParam);

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam);
    void OnKeyEvent(WPARAM wParam, const KBDLLHOOKSTRUCT* kb);

    HWND hwnd_ = nullptr;
    HotkeyHandler handler_;
    PttHandler pttHandler_;
    mutable std::mutex mu_;
    std::map<int, Hotkey> registered_;  // id -> hotkey (includes PTT)
    Hotkey ptt_;
    HHOOK hook_ = nullptr;
    std::atomic<bool> pttDown_{false};
};

}  // namespace sr

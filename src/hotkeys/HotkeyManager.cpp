#include "hotkeys/HotkeyManager.h"

#include "common/Logger.h"

#include <vector>

namespace sr {

HotkeyManager* g_activeHotkeyManager = nullptr;

namespace {

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

struct NamedKey {
    const char* name;
    UINT vk;
};

const NamedKey kNamedKeys[] = {
    {"space", VK_SPACE},       {"tab", VK_TAB},          {"enter", VK_RETURN},     {"return", VK_RETURN},
    {"esc", VK_ESCAPE},        {"escape", VK_ESCAPE},    {"backspace", VK_BACK},   {"insert", VK_INSERT},
    {"ins", VK_INSERT},        {"delete", VK_DELETE},    {"del", VK_DELETE},       {"home", VK_HOME},
    {"end", VK_END},           {"pageup", VK_PRIOR},     {"pgup", VK_PRIOR},       {"pagedown", VK_NEXT},
    {"pgdown", VK_NEXT},       {"pgdn", VK_NEXT},        {"up", VK_UP},            {"down", VK_DOWN},
    {"left", VK_LEFT},         {"right", VK_RIGHT},      {"printscreen", VK_SNAPSHOT}, {"prtsc", VK_SNAPSHOT},
    {"pause", VK_PAUSE},       {"capslock", VK_CAPITAL}, {"numlock", VK_NUMLOCK},  {"scrolllock", VK_SCROLL},
    {"backtick", VK_OEM_3},    {"`", VK_OEM_3},          {"grave", VK_OEM_3},      {"minus", VK_OEM_MINUS},
    {"-", VK_OEM_MINUS},       {"equal", VK_OEM_PLUS},   {"=", VK_OEM_PLUS},       {"comma", VK_OEM_COMMA},
    {",", VK_OEM_COMMA},       {"period", VK_OEM_PERIOD}, {"." , VK_OEM_PERIOD},   {"slash", VK_OEM_2},
    {"/", VK_OEM_2},           {"semicolon", VK_OEM_1},  {";", VK_OEM_1},          {"quote", VK_OEM_7},
    {"'", VK_OEM_7},           {"bracketleft", VK_OEM_4}, {"[", VK_OEM_4},         {"bracketright", VK_OEM_6},
    {"]", VK_OEM_6},           {"backslash", VK_OEM_5},  {"\\", VK_OEM_5},         {"multiply", VK_MULTIPLY},
    {"add", VK_ADD},           {"subtract", VK_SUBTRACT}, {"decimal", VK_DECIMAL}, {"divide", VK_DIVIDE},
};

UINT LookupKey(const std::string& tok) {
    const std::string t = ToLowerAscii(tok);
    if (t.size() == 1) {
        const char c = t[0];
        if (c >= 'a' && c <= 'z') return static_cast<UINT>(c - 'a' + 'A');
        if (c >= '0' && c <= '9') return static_cast<UINT>(c);
    }
    if (t.size() >= 2 && t[0] == 'f') {
        const int n = std::atoi(t.c_str() + 1);
        if (n >= 1 && n <= 24) {
            bool digitsOnly = true;
            for (size_t i = 1; i < t.size(); ++i)
                if (t[i] < '0' || t[i] > '9') digitsOnly = false;
            if (digitsOnly) return VK_F1 + static_cast<UINT>(n - 1);
        }
    }
    if (t.rfind("numpad", 0) == 0 && t.size() == 7 && t[6] >= '0' && t[6] <= '9')
        return VK_NUMPAD0 + static_cast<UINT>(t[6] - '0');
    if (t.rfind("num", 0) == 0 && t.size() == 4 && t[3] >= '0' && t[3] <= '9')
        return VK_NUMPAD0 + static_cast<UINT>(t[3] - '0');
    for (const auto& k : kNamedKeys) {
        if (t == k.name) return k.vk;
    }
    return 0;
}

std::string ModsToString(UINT mods) {
    std::string s;
    if (mods & MOD_CONTROL) s += "Ctrl+";
    if (mods & MOD_ALT) s += "Alt+";
    if (mods & MOD_SHIFT) s += "Shift+";
    if (mods & MOD_WIN) s += "Win+";
    return s;
}

}  // namespace

std::string KeyNameFromVk(UINT vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Numpad" + std::to_string(vk - VK_NUMPAD0);
    if (vk == VK_OEM_3) return "Backtick";
    for (const auto& k : kNamedKeys) {
        if (k.vk == vk && k.name[0] != '`' && k.name[0] != '-' && k.name[0] != '=' && k.name[0] != ',' &&
            k.name[0] != '.' && k.name[0] != '/' && k.name[0] != ';' && k.name[0] != '\'' && k.name[0] != '[' &&
            k.name[0] != ']' && k.name[0] != '\\') {
            std::string n = k.name;
            if (!n.empty()) n[0] = static_cast<char>(toupper(static_cast<unsigned char>(n[0])));
            return n;
        }
    }
    return "VK" + std::to_string(vk);
}

bool ParseHotkey(const std::string& combo, Hotkey& out, std::string* err) {
    out = Hotkey{};
    const std::string trimmed = Trim(combo);
    if (trimmed.empty()) {
        if (err) *err = "Комбинация не задана";
        return false;
    }
    const auto tokens = Split(trimmed, '+');
    UINT mods = 0;
    UINT vk = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const std::string t = Trim(tokens[i]);
        if (t.empty()) {
            if (err) *err = "Некорректная комбинация";
            return false;
        }
        const std::string lt = ToLowerAscii(t);
        const bool last = (i + 1 == tokens.size());
        if (lt == "ctrl" || lt == "control") {
            if (last) {
                if (err) *err = "Не указана клавиша";
                return false;
            }
            mods |= MOD_CONTROL;
        } else if (lt == "alt") {
            if (last) { if (err) *err = "Не указана клавиша"; return false; }
            mods |= MOD_ALT;
        } else if (lt == "shift") {
            if (last) { if (err) *err = "Не указана клавиша"; return false; }
            mods |= MOD_SHIFT;
        } else if (lt == "win" || lt == "super" || lt == "meta") {
            if (last) { if (err) *err = "Не указана клавиша"; return false; }
            mods |= MOD_WIN;
        } else {
            if (!last) {
                if (err) *err = "Неизвестный модификатор: " + t;
                return false;
            }
            vk = LookupKey(t);
            if (vk == 0) {
                if (err) *err = "Неизвестная клавиша: " + t;
                return false;
            }
        }
    }
    if (vk == 0) {
        if (err) *err = "Не указана клавиша";
        return false;
    }
    // Function keys and named keys are allowed without modifiers; printable keys require a modifier
    // to avoid stealing normal typing from games and the desktop.
    if (mods == 0) {
        const bool isFKey = vk >= VK_F1 && vk <= VK_F24;
        const bool isNamed = vk == VK_PAUSE || vk == VK_SCROLL || vk == VK_PRINT || vk == VK_SNAPSHOT;
        if (!isFKey && !isNamed) {
            if (err) *err = "Для обычной клавиши нужен модификатор (Ctrl, Alt, Shift или Win)";
            return false;
        }
    }
    out.mods = mods;
    out.vk = vk;
    return true;
}

std::string HotkeyToString(const Hotkey& hk) {
    if (!hk.valid()) return {};
    return ModsToString(hk.mods) + KeyNameFromVk(hk.vk);
}

std::string NormalizeHotkey(const std::string& combo) {
    Hotkey hk;
    if (!ParseHotkey(combo, hk)) return combo;
    return HotkeyToString(hk);
}

HotkeyManager::HotkeyManager() = default;
HotkeyManager::~HotkeyManager() { Shutdown(); }

bool HotkeyManager::Init() {
    if (hwnd_) return true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &HotkeyManager::WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ScreenReplayHotkeyWindow";
    RegisterClassExW(&wc);  // ok if already registered
    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
    return hwnd_ != nullptr;
}

void HotkeyManager::Shutdown() {
    UnregisterAll();
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

bool HotkeyManager::Validate(const std::string& combo, int ignoreId, std::string* err) const {
    if (err) err->clear();
    Hotkey hk;
    if (!ParseHotkey(combo, hk, err)) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& kv : registered_) {
            if (kv.first == ignoreId) continue;
            if (kv.second == hk) {
                if (err) *err = "Комбинация уже назначена на другое действие";
                return false;
            }
        }
        // If this combination is already owned by ignoreId itself, it is obviously valid.
        auto own = registered_.find(ignoreId);
        if (own != registered_.end() && own->second == hk) return true;
    }
    // Probe real global conflicts: RegisterHotKey fails if another application owns the combination.
    const int probeId = 0x6D00 + (ignoreId & 0xFF);
    if (RegisterHotKey(nullptr, probeId, hk.mods | MOD_NOREPEAT, hk.vk)) {
        UnregisterHotKey(nullptr, probeId);
        return true;
    }
    const DWORD e = GetLastError();
    if (e == ERROR_HOTKEY_ALREADY_REGISTERED) {
        if (err) *err = "Комбинация уже занята другой программой";
    } else {
        if (err) *err = "Не удалось проверить комбинацию (код " + std::to_string(e) + ")";
    }
    return false;
}

bool HotkeyManager::Register(int id, const std::string& combo, std::string* err) {
    if (err) err->clear();
    if (!hwnd_) {
        if (err) *err = "Менеджер горячих клавиш не инициализирован";
        return false;
    }
    if (Trim(combo).empty()) {
        Unregister(id);
        return true;  // empty = disabled
    }
    Hotkey hk;
    if (!ParseHotkey(combo, hk, err)) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& kv : registered_) {
            if (kv.first != id && kv.second == hk) {
                if (err) *err = "Комбинация уже назначена на другое действие";
                return false;
            }
        }
        if (registered_.count(id)) {
            UnregisterHotKey(hwnd_, id);
            registered_.erase(id);
        }
    }
    if (!RegisterHotKey(hwnd_, id, hk.mods | MOD_NOREPEAT, hk.vk)) {
        const DWORD e = GetLastError();
        if (err) *err = (e == ERROR_HOTKEY_ALREADY_REGISTERED) ? "Комбинация уже занята другой программой"
                                                               : "Не удалось зарегистрировать (код " + std::to_string(e) + ")";
        return false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    registered_[id] = hk;
    return true;
}

void HotkeyManager::RegisterPtt(const std::string& combo, bool enable) {
    Unregister(kHotkeyPushToTalk);
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
    }
    pttDown_.store(false);
    if (!enable || Trim(combo).empty()) return;
    Hotkey hk;
    if (!ParseHotkey(combo, hk)) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ptt_ = hk;
        registered_[kHotkeyPushToTalk] = hk;
    }
    // A low-level keyboard hook gives us key-up events (RegisterHotKey only reports key-down).
    hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &HotkeyManager::KeyboardHookProc, GetModuleHandleW(nullptr), 0);
    if (!hook_) {
        SR_WARN("PTT keyboard hook failed: %lu", GetLastError());
        std::lock_guard<std::mutex> lk(mu_);
        registered_.erase(kHotkeyPushToTalk);
        ptt_ = Hotkey{};
    }
}

void HotkeyManager::Unregister(int id) {
    if (hwnd_ && id != kHotkeyPushToTalk) UnregisterHotKey(hwnd_, id);
    std::lock_guard<std::mutex> lk(mu_);
    registered_.erase(id);
}

void HotkeyManager::UnregisterAll() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (hwnd_) {
            for (const auto& kv : registered_) {
                if (kv.first != kHotkeyPushToTalk) UnregisterHotKey(hwnd_, kv.first);
            }
        }
        registered_.clear();
        ptt_ = Hotkey{};
    }
    pttDown_.store(false);
}

void HotkeyManager::HandleHotkeyMessage(WPARAM wParam) {
    const int id = static_cast<int>(wParam);
    if (id == kHotkeyPushToTalk) return;  // handled by the keyboard hook
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (registered_.find(id) == registered_.end()) return;
    }
    if (handler_) handler_(id);
}

LRESULT CALLBACK HotkeyManager::KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && lParam) {
        // Find the manager instance: hooks are only installed for one manager in this process.
        // Thread-safe enough: ptt_ is read under the lock.
        auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (g_activeHotkeyManager) g_activeHotkeyManager->OnKeyEvent(wParam, kb);
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void HotkeyManager::OnKeyEvent(WPARAM wParam, const KBDLLHOOKSTRUCT* kb) {
    Hotkey ptt;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ptt = ptt_;
    }
    if (!ptt.valid() || kb->vkCode != static_cast<DWORD>(ptt.vk)) return;
    if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
        if ((ptt.mods & MOD_ALT) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) return;
        if ((ptt.mods & MOD_CONTROL) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000)) return;
        if ((ptt.mods & MOD_SHIFT) && !(GetAsyncKeyState(VK_SHIFT) & 0x8000)) return;
        if ((ptt.mods & MOD_WIN) && !((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000)) return;
        bool expected = false;
        if (pttDown_.compare_exchange_strong(expected, true)) {
            if (pttHandler_) pttHandler_(true);
        }
    } else if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
        bool expected = true;
        if (pttDown_.compare_exchange_strong(expected, false)) {
            if (pttHandler_) pttHandler_(false);
        }
    }
}

LRESULT CALLBACK HotkeyManager::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* self = static_cast<HotkeyManager*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        g_activeHotkeyManager = self;
        return TRUE;
    }
    auto* self = reinterpret_cast<HotkeyManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self && msg == WM_HOTKEY) {
        self->HandleHotkeyMessage(wParam);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace sr

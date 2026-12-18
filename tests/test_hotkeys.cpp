#include "test_framework.h"

#include "common/Common.h"
#include "hotkeys/HotkeyManager.h"

#include <vector>

using namespace sr;

TEST_CASE(hotkey_parse_defaults) {
    Hotkey hk;
    std::string err;
    CHECK(ParseHotkey("Alt+F9", hk, &err));
    CHECK_EQ(hk.mods, static_cast<UINT>(MOD_ALT));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_F9));
    CHECK(ParseHotkey("Alt+F10", hk));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_F10));
    CHECK(ParseHotkey("Alt+F8", hk));
    CHECK(ParseHotkey("Alt+F7", hk));
    CHECK(ParseHotkey("Alt+F6", hk));
    CHECK(ParseHotkey("Alt+F12", hk));
    CHECK(ParseHotkey("Alt+`", hk));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_OEM_3));
    CHECK_EQ(HotkeyToString(hk), std::string("Alt+Backtick"));
}

TEST_CASE(hotkey_parse_combinations) {
    Hotkey hk;
    CHECK(ParseHotkey("ctrl+shift+s", hk));
    CHECK_EQ(hk.mods, static_cast<UINT>(MOD_CONTROL | MOD_SHIFT));
    CHECK_EQ(hk.vk, static_cast<UINT>('S'));
    CHECK_EQ(HotkeyToString(hk), std::string("Ctrl+Shift+S"));

    CHECK(ParseHotkey("Win+Alt+Ctrl+F24", hk));
    CHECK_EQ(hk.mods, static_cast<UINT>(MOD_WIN | MOD_ALT | MOD_CONTROL));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_F24));
    CHECK_EQ(HotkeyToString(hk), std::string("Ctrl+Alt+Win+F24"));

    CHECK(ParseHotkey("F10", hk));
    CHECK_EQ(hk.mods, static_cast<UINT>(0));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_F10));

    CHECK(ParseHotkey("Ctrl+Alt+Space", hk));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_SPACE));
    CHECK(ParseHotkey("Ctrl+Numpad5", hk));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_NUMPAD5));
    CHECK_EQ(HotkeyToString(hk), std::string("Ctrl+Numpad5"));
    CHECK(ParseHotkey("  Alt + F9  ", hk));
    CHECK_EQ(hk.vk, static_cast<UINT>(VK_F9));

    CHECK_EQ(NormalizeHotkey("shift+ctrl+s"), std::string("Ctrl+Shift+S"));
    CHECK_EQ(NormalizeHotkey("alt+f9"), std::string("Alt+F9"));
}

TEST_CASE(hotkey_parse_invalid) {
    Hotkey hk;
    std::string err;
    CHECK(!ParseHotkey("", hk, &err));
    CHECK(!err.empty());
    err.clear();
    CHECK(!ParseHotkey("Alt+", hk, &err));
    CHECK(!ParseHotkey("+", hk, &err));
    CHECK(!ParseHotkey("Alt+UnknownKey", hk, &err));
    CHECK(!ParseHotkey("Hyper+F9", hk, &err));
    CHECK(!ParseHotkey("A", hk, &err));
    CHECK(!ParseHotkey("Ctrl", hk, &err));
    CHECK(!ParseHotkey("Ctrl+Alt+Shift", hk, &err));
    CHECK(!ParseHotkey("F25", hk, &err));
    CHECK(!ParseHotkey("Ctrl++A", hk, &err));
    CHECK(!hk.valid());
}

TEST_CASE(hotkey_manager_register_and_conflicts) {
    HotkeyManager hm;
    CHECK(hm.Init());
    std::string err;

    // Use F-keys with unusual modifiers to avoid colliding with real applications on the test machine.
    CHECK(hm.Validate("Ctrl+Alt+Shift+F20", 1, &err));
    CHECK(hm.Register(kHotkeyRecord, "Ctrl+Alt+Shift+F20", &err));
    CHECK(err.empty());

    // Same combination for another action is rejected by both Validate and Register.
    CHECK(!hm.Validate("Ctrl+Alt+Shift+F20", kHotkeySaveReplay, &err));
    CHECK(err.find("назначена") != std::string::npos);
    err.clear();
    CHECK(!hm.Register(kHotkeySaveReplay, "ctrl+alt+shift+f20", &err));
    CHECK(!err.empty());

    // Re-validating the same id is allowed (it will replace its own binding).
    CHECK(hm.Validate("Ctrl+Alt+Shift+F20", kHotkeyRecord, &err));
    CHECK(hm.Register(kHotkeySaveReplay, "Ctrl+Alt+Shift+F21", &err));
    CHECK(err.empty());
    CHECK(!hm.Validate("Ctrl+Alt+Shift+F21", kHotkeyRecord, &err));
    CHECK(err.find("назначена") != std::string::npos);

    // Moving id 1 to a new combination frees the old one.
    CHECK(hm.Register(kHotkeyRecord, "Ctrl+Alt+Shift+F22", &err));
    CHECK(hm.Validate("Ctrl+Alt+Shift+F20", kHotkeySaveReplay, &err));

    // Invalid combination keeps no stale registration errors.
    CHECK(!hm.Register(kHotkeyRecord, "Definitely+Not+A+Key", &err));
    // Empty combination disables the hotkey without error.
    CHECK(hm.Register(kHotkeySaveReplay, "", &err));
    CHECK(hm.Validate("Ctrl+Alt+Shift+F21", kHotkeyRecord, &err));

    int fired = -1;
    hm.SetHandler([&](int id) { fired = id; });
    hm.HandleHotkeyMessage(kHotkeyRecord);
    CHECK_EQ(fired, static_cast<int>(kHotkeyRecord));
    hm.HandleHotkeyMessage(kHotkeySaveReplay);  // unregistered -> no call
    CHECK_EQ(fired, static_cast<int>(kHotkeyRecord));

    hm.UnregisterAll();
    CHECK(hm.Validate("Ctrl+Alt+Shift+F22", 1, &err));
    hm.Shutdown();
}

TEST_CASE(hotkey_manager_global_conflict_probe) {
    // Hold a combination with a foreign window, then make sure Validate detects it as taken by another app.
    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    const UINT vk = VK_F19;
    if (!RegisterHotKey(nullptr, 0x7ABC, mods, vk)) {
        // Someone else already owns F19 on this machine; nothing to verify exclusively.
        return;
    }
    HotkeyManager hm;
    CHECK(hm.Init());
    std::string err;
    CHECK(!hm.Validate("Ctrl+Alt+Shift+F19", 1, &err));
    CHECK(err.find("другой программой") != std::string::npos);
    CHECK(!hm.Register(kHotkeyRecord, "Ctrl+Alt+Shift+F19", &err));
    UnregisterHotKey(nullptr, 0x7ABC);
    CHECK(hm.Validate("Ctrl+Alt+Shift+F19", 1, &err));
    hm.Shutdown();
}

// System tray icon, context menu, balloon notifications and autostart registry helpers.
#pragma once

#include "common/Common.h"

#include <shellapi.h>

#include <string>

namespace sr {

class TrayManager {
public:
    static constexpr UINT kMsgTray = WM_APP + 0x50;
    enum MenuId {
        kMenuOpen = 1,
        kMenuToggleRecord = 2,
        kMenuSaveReplay = 3,
        kMenuToggleReplay = 4,
        kMenuToggleMic = 5,
        kMenuExit = 6,
    };

    TrayManager();
    ~TrayManager();

    bool Init(HWND hwnd, HINSTANCE hInst, const std::wstring& tooltip);
    void Shutdown();
    // Updates tooltip and icon state. recording = red dot icon if available.
    void Update(bool recording, bool replayEnabled, bool micMuted, const std::wstring& tooltip);
    void Notify(const std::wstring& title, const std::wstring& message, bool isError);
    // Shows the context menu and returns the chosen command id (or 0).
    UINT ShowMenu(HWND hwnd, bool recording, bool replayEnabled, bool micEnabled, bool micMuted);

    static bool SetAutoStart(bool enable, const std::wstring& exePath, const std::wstring& args = L"--minimized");
    static bool IsAutoStartEnabled();

private:
    NOTIFYICONDATAW nid_{};
    bool added_ = false;
    HWND hwnd_ = nullptr;
    HICON iconNormal_ = nullptr;
    HICON iconRecording_ = nullptr;
};

}  // namespace sr

#include "ui/TrayManager.h"

#include "common/Localization.h"

#include "common/Logger.h"

#include <vector>

namespace sr {

namespace {
constexpr UINT kIconIdNormal = 101;
constexpr UINT kIconIdRecording = 102;

// Creates a simple HICON at runtime (used for the recording state or if resources are missing).
HICON MakeDotIcon(bool recording) {
    const int size = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color || !bits) return nullptr;
    auto* px = static_cast<uint32_t*>(bits);
    const uint32_t bg = recording ? 0xFF2A2AE0u : 0xFFE0823Bu;  // BGRA: red / blue accent
    const uint32_t fg = 0xFFFFFFFFu;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float dx = x - 15.5f, dy = y - 15.5f;
            const float r2 = dx * dx + dy * dy;
            uint32_t c = 0;
            // Rounded square background.
            const float qx = std::max(std::abs(dx) - 10.0f, 0.0f), qy = std::max(std::abs(dy) - 10.0f, 0.0f);
            if (qx * qx + qy * qy <= 25.0f) c = bg;
            // White ring / recording dot.
            if (recording) {
                if (r2 <= 36.0f) c = fg;
            } else {
                if (r2 <= 64.0f && r2 >= 25.0f) c = fg;
            }
            px[y * size + x] = c;
        }
    }
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}
}  // namespace

TrayManager::TrayManager() = default;
TrayManager::~TrayManager() { Shutdown(); }

bool TrayManager::Init(HWND hwnd, HINSTANCE hInst, const std::wstring& tooltip) {
    hwnd_ = hwnd;
    iconNormal_ = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(kIconIdNormal), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    iconRecording_ = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(kIconIdRecording), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    if (!iconNormal_) iconNormal_ = MakeDotIcon(false);
    if (!iconRecording_) iconRecording_ = MakeDotIcon(true);

    nid_ = {};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid_.uCallbackMessage = kMsgTray;
    nid_.hIcon = iconNormal_;
    wcsncpy_s(nid_.szTip, tooltip.c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(NIM_ADD, &nid_)) return false;
    nid_.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid_);
    added_ = true;
    return true;
}

void TrayManager::Shutdown() {
    if (added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        added_ = false;
    }
    if (iconNormal_) {
        DestroyIcon(iconNormal_);
        iconNormal_ = nullptr;
    }
    if (iconRecording_) {
        DestroyIcon(iconRecording_);
        iconRecording_ = nullptr;
    }
}

void TrayManager::Update(bool recording, bool replayEnabled, bool micMuted, const std::wstring& tooltip) {
    if (!added_) return;
    nid_.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid_.hIcon = (recording && iconRecording_) ? iconRecording_ : iconNormal_;
    wcsncpy_s(nid_.szTip, tooltip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
    (void)replayEnabled;
    (void)micMuted;
}

void TrayManager::Notify(const std::wstring& title, const std::wstring& message, bool isError) {
    if (!added_) return;
    NOTIFYICONDATAW n = nid_;
    n.uFlags = NIF_INFO;
    wcsncpy_s(n.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(n.szInfo, message.c_str(), _TRUNCATE);
    n.dwInfoFlags = (isError ? NIIF_ERROR : NIIF_INFO) | NIIF_RESPECT_QUIET_TIME;
    n.uTimeout = 5000;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

UINT TrayManager::ShowMenu(HWND hwnd, bool recording, bool replayEnabled, bool micEnabled, bool micMuted) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return 0;
    AppendMenuW(menu, MF_STRING, kMenuOpen, Tr(L"Открыть ScreenReplay").c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuToggleRecord, recording ? Tr(L"Остановить запись").c_str() : Tr(L"Начать запись").c_str());
    AppendMenuW(menu, MF_STRING | (replayEnabled ? 0 : MF_GRAYED), kMenuSaveReplay, Tr(L"Сохранить мгновенный повтор").c_str());
    AppendMenuW(menu, MF_STRING | (replayEnabled ? MF_CHECKED : 0), kMenuToggleReplay, Tr(L"Мгновенные повторы").c_str());
    AppendMenuW(menu, MF_STRING | (micEnabled ? 0 : MF_GRAYED) | (micMuted ? MF_CHECKED : 0), kMenuToggleMic, Tr(L"Микрофон выключен").c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, Tr(L"Выход").c_str());
    SetForegroundWindow(hwnd);
    POINT pt{};
    GetCursorPos(&pt);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    return cmd;
}

bool TrayManager::SetAutoStart(bool enable, const std::wstring& exePath, const std::wstring& args) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS)
        return false;
    bool ok = false;
    if (enable) {
        const std::wstring value = L"\"" + exePath + L"\" " + args;
        ok = RegSetValueExW(key, L"ScreenReplay", 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    } else {
        const LONG r = RegDeleteValueW(key, L"ScreenReplay");
        ok = (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(key);
    return ok;
}

bool TrayManager::IsAutoStartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    const bool exists = RegQueryValueExW(key, L"ScreenReplay", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(key);
    return exists;
}

}  // namespace sr

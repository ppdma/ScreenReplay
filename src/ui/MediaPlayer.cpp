#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "ui/MediaPlayer.h"

#include "common/Localization.h"
#include "common/Logger.h"

#include <mfapi.h>
#include <mfplay.h>
#include <wrl/client.h>

#include <string>

namespace sr::ui {

using Microsoft::WRL::ComPtr;

namespace {
constexpr wchar_t kPlayerClass[] = L"ScreenReplayPlayerWindow";
constexpr UINT_PTR kPlayerTimer = 31;

struct Player {
    HWND hwnd = nullptr;
    ComPtr<IMFPMediaPlayer> player;
    bool paused = false;
    bool mfStarted = false;

    ~Player() { Close(); }

    void Close() {
        if (player) {
            player->Stop();
            player->Shutdown();
            player.Reset();
        }
        if (mfStarted) {
            MFShutdown();
            mfStarted = false;
        }
    }
};

Player* g_player = nullptr;

HRESULT BeginPlayback(Player& p, const std::wstring& path) {
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) return hr;
    p.mfStarted = true;
    // MFPlay builds the playback topology (EVR video + default audio renderer) and handles A/V sync.
    hr = MFPCreateMediaPlayer(path.c_str(), TRUE, MFP_OPTION_NONE, nullptr, p.hwnd, &p.player);
    return hr;
}

void TogglePause(Player& p) {
    if (!p.player) return;
    if (p.paused) {
        p.player->Play();
        p.paused = false;
    } else {
        p.player->Pause();
        p.paused = true;
    }
}

bool QueryPosition(IMFPMediaPlayer* player, bool duration, LONGLONG& ticks) {
    ticks = 0;
    if (!player) return false;
    PROPVARIANT var;
    PropVariantInit(&var);
    const HRESULT hr = duration ? player->GetDuration(GUID_NULL, &var) : player->GetPosition(GUID_NULL, &var);
    if (SUCCEEDED(hr) && var.vt == VT_I8) ticks = var.hVal.QuadPart;
    PropVariantClear(&var);
    return SUCCEEDED(hr);
}

void RestartPlayback(Player& p) {
    if (!p.player) return;
    PROPVARIANT var;
    PropVariantInit(&var);
    var.vt = VT_I8;
    var.hVal.QuadPart = 0;
    p.player->SetPosition(GUID_NULL, &var);
    PropVariantClear(&var);
    p.player->Play();
}

void PollPlayback(Player& p) {
    if (!p.player || p.paused) return;
    LONGLONG dur = 0, pos = 0;
    if (QueryPosition(p.player.Get(), true, dur) && QueryPosition(p.player.Get(), false, pos) && dur > 500000 && pos >= dur - 600000) {
        // Loop clips automatically (positions are in 100 ns units).
        RestartPlayback(p);
    }
}

LRESULT CALLBACK PlayerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g_player = new Player();
            g_player->hwnd = hwnd;
            return 0;
        case WM_TIMER:
            if (g_player && wParam == kPlayerTimer) {
                PollPlayback(*g_player);
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (g_player) {
                if (wParam == VK_ESCAPE) {
                    DestroyWindow(hwnd);
                    return 0;
                }
                if (wParam == VK_SPACE) {
                    TogglePause(*g_player);
                    return 0;
                }
                if (wParam == 'R' || wParam == VK_HOME) {
                    g_player->paused = false;
                    RestartPlayback(*g_player);
                    return 0;
                }
            }
            break;
        case WM_LBUTTONUP:
            if (g_player) TogglePause(*g_player);
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (g_player && g_player->hwnd == hwnd) {
                KillTimer(hwnd, kPlayerTimer);
                Player* p = g_player;
                g_player = nullptr;
                delete p;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}  // namespace

bool OpenMediaPlayer(HWND owner, const std::wstring& path, const std::wstring& displayName, std::wstring* err) {
    if (err) err->clear();
    if (path.empty()) {
        if (err) *err = L"Не указан файл";
        return false;
    }
    if (g_player && g_player->hwnd) DestroyWindow(g_player->hwnd);  // synchronous WM_DESTROY clears g_player
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PlayerProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kPlayerClass;
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            if (err) *err = L"Не удалось зарегистрировать окно плеера";
            return false;
        }
        registered = true;
    }
    RECT rc{0, 0, 960, 600};
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    const std::wstring title = Tr(L"Просмотр") + L" — ScreenReplay — " + displayName;
    HWND hwnd = CreateWindowExW(0, kPlayerClass, title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, owner,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd || !g_player) {
        if (err) *err = L"Не удалось создать окно плеера";
        if (hwnd) DestroyWindow(hwnd);
        return false;
    }
    const HRESULT hr = BeginPlayback(*g_player, path);
    if (FAILED(hr)) {
        SR_WARN("media player: MFPCreateMediaPlayer failed: 0x%08X", static_cast<unsigned>(hr));
        if (err) *err = FormatStrW(L"Не удалось воспроизвести файл (0x%08X)", static_cast<unsigned>(hr));
        DestroyWindow(hwnd);
        return false;
    }
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    SetTimer(hwnd, kPlayerTimer, 80, nullptr);
    SetFocus(hwnd);
    return true;
}

void CloseMediaPlayer() {
    if (g_player && g_player->hwnd) DestroyWindow(g_player->hwnd);
}

bool IsMediaPlayerOpen() { return g_player != nullptr && g_player->hwnd != nullptr; }

}  // namespace sr::ui

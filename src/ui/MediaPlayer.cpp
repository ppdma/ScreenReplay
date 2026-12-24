#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "ui/MediaPlayer.h"

#include "common/Localization.h"
#include "common/Logger.h"

#include <mfapi.h>
#include <mfplay.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <string>

namespace sr::ui {

using Microsoft::WRL::ComPtr;

namespace {
constexpr wchar_t kPlayerClass[] = L"ScreenReplayPlayerWindow";
constexpr UINT kPlaybackEnded = WM_APP + 31;

class PlayerEvents final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFPMediaPlayerCallback> {
public:
    PlayerEvents(HWND hwnd, UINT_PTR token) : hwnd_(hwnd), token_(token) {}

    IFACEMETHODIMP_(void) OnMediaPlayerEvent(MFP_EVENT_HEADER* event) override {
        if (event && SUCCEEDED(event->hrEvent) && event->eEventType == MFP_EVENT_TYPE_PLAYBACK_ENDED) {
            PostMessageW(hwnd_, kPlaybackEnded, token_, 0);
        }
    }

private:
    HWND hwnd_;
    UINT_PTR token_;
};

struct Player {
    HWND hwnd = nullptr;
    UINT_PTR token = 0;
    ComPtr<PlayerEvents> events;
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
    p.events = Microsoft::WRL::Make<PlayerEvents>(p.hwnd, p.token);
    if (!p.events) return E_OUTOFMEMORY;
    hr = MFPCreateMediaPlayer(path.c_str(), TRUE, MFP_OPTION_NONE, p.events.Get(), p.hwnd, &p.player);
    return hr;
}

void TogglePause(Player& p) {
    if (!p.player) return;
    if (p.paused) {
        if (SUCCEEDED(p.player->Play())) p.paused = false;
    } else {
        if (SUCCEEDED(p.player->Pause())) p.paused = true;
    }
}

void RestartPlayback(Player& p) {
    if (!p.player) return;
    PROPVARIANT var;
    PropVariantInit(&var);
    var.vt = VT_I8;
    var.hVal.QuadPart = 0;
    p.player->SetPosition(GUID_NULL, &var);
    PropVariantClear(&var);
    if (SUCCEEDED(p.player->Play())) p.paused = false;
}

LRESULT CALLBACK PlayerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            static UINT_PTR nextToken = 0;
            g_player = new Player();
            g_player->hwnd = hwnd;
            g_player->token = ++nextToken;
            return 0;
        }
        case kPlaybackEnded:
            if (g_player && g_player->hwnd == hwnd && wParam == g_player->token && !g_player->paused) {
                RestartPlayback(*g_player);
            }
            return 0;
        case WM_PAINT:
            if (g_player && g_player->player) {
                PAINTSTRUCT paint{};
                BeginPaint(hwnd, &paint);
                g_player->player->UpdateVideo();
                EndPaint(hwnd, &paint);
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
    SetFocus(hwnd);
    return true;
}

void CloseMediaPlayer() {
    if (g_player && g_player->hwnd) DestroyWindow(g_player->hwnd);
}

bool IsMediaPlayerOpen() { return g_player != nullptr && g_player->hwnd != nullptr; }

}  // namespace sr::ui

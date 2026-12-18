// Win32 + Direct2D main window application (declaration).
#pragma once

#include "app/AppCore.h"
#include "ui/TrayManager.h"
#include "ui/Ui.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace sr::ui {

enum class Page {
    Home = 0,
    Record,
    Replay,
    Triggers,
    AutoStart,
    Gallery,
    Video,
    Audio,
    Hotkeys,
    Performance,
    Settings,
    About,
    Count
};

struct NotifyPayload {
    std::wstring title;
    std::wstring message;
    bool isError = false;
};

class App {
public:
    App();
    ~App();

    int Run(HINSTANCE hInst, int nCmdShow, const std::wstring& settingsPath, bool startMinimized);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
    // Window / rendering.
    bool CreateMainWindow(HINSTANCE hInst, bool startMinimized);
    bool EnsureDeviceResources();
    void DiscardDeviceResources();
    void ResizeRenderTarget();
    void Draw();
    void DrawSidebar();
    void DrawStatusBar();
    void RequestRedraw();
    void UpdateWindowTitle();
    void UpdateTray();

    // Pages (Pages.cpp).
    void DrawHome(float x, float y, float w);
    void DrawRecordPage(float x, float y, float w);
    void DrawReplayPage(float x, float y, float w);
    void DrawTriggersPage(float x, float y, float w);
    void DrawAutoStartPage(float x, float y, float w);
    void DrawGalleryPage(float x, float y, float w);
    void DrawVideoPage(float x, float y, float w);
    void DrawAudioPage(float x, float y, float w);
    void DrawHotkeysPage(float x, float y, float w);
    void DrawPerformancePage(float x, float y, float w);
    void DrawSettingsPage(float x, float y, float w);
    void DrawAboutPage(float x, float y, float w);

    // Helpers used by pages.
    void PageHeader(float x, float& y, float w, const std::wstring& title, const std::wstring& subtitle);
    void Tile(float x, float y, float w, float h, const std::wstring& label, const std::wstring& value, const std::wstring& sub = L"",
              uint32_t valueColor = kText);
    void Meter(float x, float y, float w, float db);
    float Right(float x, float w, float cw, float extra = 12.0f) { return x + cw - w - extra; }
    void Track(float bottom) { if (bottom > contentBottom_) contentBottom_ = bottom; }

    // Actions.
    void ApplyCurrentSettings();
    void SyncEditableFromCore();
    void SetPage(Page p);
    void ShowWindowAndActivate();
    void HideToTray();
    void ExitApp();
    void HandleNotify(std::unique_ptr<NotifyPayload> payload);
    void HandleTrayCommand(UINT cmd);
    void HandleHotkeyCapture(WPARAM vk);
    void RefreshGallery();
    void SetStatus(const std::wstring& msg, bool isError);
    void SyncTextBuffersFromSettings();
    void CommitTextBuffers();
    ID2D1Bitmap* ThumbBitmap(const std::wstring& thumbPath);
    void OnMouseMove(float px, float py);
    float PxToDipX(int px) const;
    float PxToDipY(int py) const;

    HWND hwnd_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    AppCore core_;
    TrayManager tray_;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> rt_;
    std::unique_ptr<Ui> ui_;
    std::map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> thumbCache_;

    Input input_;
    UiState uiState_;
    bool mouseTracking_ = false;
    float dpi_ = 96.0f;
    float clientW_ = 1200.0f;
    float clientH_ = 800.0f;
    float contentBottom_ = 0.0f;
    float contentBottomLimit_ = 0.0f;
    float maxScroll_[static_cast<int>(Page::Count)] = {};
    float pageScroll_[static_cast<int>(Page::Count)] = {};

    Settings s_;
    RecordingState state_;
    PerfSample perf_;
    Page page_ = Page::Home;
    bool minimizedStart_ = false;
    bool reallyExiting_ = false;
    bool coreInitialized_ = false;
    bool timerRunning_ = false;
    bool autoStartApplied_ = false;
    bool trayVisible_ = false;
    std::wstring exePath_;
    std::wstring statusMessage_;
    bool statusIsError_ = false;
    int64_t statusSetMs_ = 0;

    // Page-specific persistent state.
    std::wstring editSaveDir_;
    std::wstring editAppProcess_;
    std::wstring editExternalName_;
    std::wstring editWatchFile_;
    std::wstring editWatchPattern_;
    std::vector<std::pair<std::wstring, std::wstring>> editCustomTriggers_;  // name, hotkey
    std::vector<std::wstring> editAutoRules_;       // process name per auto-start rule
    std::wstring editNewAutoRule_;                  // "add rule" text field
    int replayCustomEditOpen_ = 0;  // 0 = hidden, 1 = shown (custom duration editor)
    std::wstring replayCustomText_;
    int capturingHotkey_ = -1;      // index in HotkeyBindings order, -1 = none

    // Gallery state.
    std::vector<GalleryItem> galleryItems_;
    bool galleryLoaded_ = false;
    int gallerySelected_ = -1;
    std::wstring gallerySelectedPath_;
    int gallerySort_ = 0;
    float galleryScroll_ = 0.0f;
    D2D1_RECT_F galleryListRect_ = D2D1::RectF(0, 0, 0, 0);
    std::wstring galleryRename_;
    std::wstring galleryTrimStart_ = L"0";
    std::wstring galleryTrimEnd_;
    std::wstring galleryRenameForPath_;
};

}  // namespace sr::ui

// Win32 + Direct2D main window application (declaration).
#pragma once

#include "app/AppCore.h"
#include "editor/ClipEditor.h"
#include "ui/TrayManager.h"
#include "ui/Ui.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sr::ui {

// Native "select folder" dialog (IFileOpenDialog with FOS_PICKFOLDERS). Returns true and fills `out` on success.
bool BrowseForFolderDialog(HWND owner, const std::wstring& initial, std::wstring& out);

enum class Page {
    Home = 0,
    Record,
    Replay,
    Triggers,
    AutoStart,
    Gallery,
    Editor,
    Video,
    Audio,
    Hotkeys,
    Performance,
    Settings,
    About,
    Count
};

inline constexpr UINT WM_APP_EXIT = WM_APP + 5;

struct NotifyPayload {
    std::wstring title;
    std::wstring message;
    bool isError = false;
};

// Background clip export state shared between the worker thread and the UI.
struct ClipExportJob {
    ClipExportProgress progress;
    std::mutex mu;
    bool finished = false;
    bool ok = false;
    std::wstring message;
    std::wstring outputPath;
    std::thread thread;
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
    void DrawEditorPage(float x, float y, float w);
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
    void OpenEditor(const std::wstring& videoPath);
    void SaveEditorProject();
    void EnsureEditorFrame();
    void StartEditorExport();
    void PollEditorExport();
    void PushEditorUndo();
    void EditorUndo();
    void EditorRedo();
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

    // Clip editor state.
    std::wstring editorSourcePath_;
    std::wstring editorSourceName_;
    ClipEditProject editorProject_;
    double editorDurationSec_ = 0.0;
    int editorWidth_ = 0;
    int editorHeight_ = 0;
    int editorFps_ = 60;
    double editorPlayheadSec_ = 0.0;
    int editorSelected_ = -1;
    int editorTool_ = -1;             // -1 = select/move, otherwise AnnotationType
    uint32_t editorDefaultColor_ = 0xE53935;
    int editorDragMode_ = 0;          // 0 none, 1 create shape, 2 move annotation, 3 scrub timeline
    int editorDragIndex_ = -1;
    double editorDragStartNx_ = 0.0, editorDragStartNy_ = 0.0;
    double editorDragOrigX1_ = 0.0, editorDragOrigY1_ = 0.0, editorDragOrigX2_ = 0.0, editorDragOrigY2_ = 0.0;
    D2D1_RECT_F editorPreviewRect_ = D2D1::RectF(0, 0, 960, 540);
    std::wstring editorFrameBmpPath_;
    std::wstring editorFrameBmpSource_;
    double editorFrameBmpTime_ = -1.0;
    uint64_t editorFrameSerial_ = 0;
    std::vector<std::wstring> editorStripBmps_;   // filmstrip thumbnails (cache files)
    std::wstring editorStripSource_;
    std::wstring editorWatermarkText_;
    std::wstring editorSlowStartText_, editorSlowEndText_;
    std::vector<ClipEditProject> editorUndo_;
    std::vector<ClipEditProject> editorRedo_;
    std::vector<float> perfHistFps_, perfHistLatency_, perfHistGpu_, perfHistCpu_;
    std::wstring editorTextValue_;
    std::wstring editorStartText_;
    std::wstring editorEndText_;
    std::wstring editorTrimStartText_;
    std::wstring editorTrimEndText_;
    int editorFieldsLoadedFor_ = -2;
    std::wstring editorFieldsSource_;
    bool editorProjectDirty_ = false;
    std::shared_ptr<ClipExportJob> editorJob_;
    bool editorExportHandled_ = true;
    bool editorExportWasCancelled_ = false;
};

}  // namespace sr::ui

// Win32 + Direct2D main window: lifecycle, message handling, tray integration, rendering orchestration.
#include "ui/App.h"

#include "common/Common.h"
#include "common/Localization.h"
#include "common/Logger.h"
#include "storage/StorageManager.h"
#include "ui/Theme.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>

namespace sr::ui {

namespace {
constexpr UINT WM_APP_NOTIFY = WM_APP + 1;
constexpr UINT WM_APP_STATE = WM_APP + 2;
constexpr UINT WM_APP_OPEN = WM_APP + 3;
constexpr UINT WM_APP_REDRAW = WM_APP + 4;
constexpr UINT_PTR kTimerPerf = 1;
constexpr const wchar_t* kWindowClass = L"ScreenReplayMainWindow";

const wchar_t* const kPageNames[] = {L"Главная",       L"Запись экрана",       L"Мгновенные повторы", L"Автоматические повторы",
                                     L"Автозапуск приложений", L"Галерея записей", L"Редактор клипа", L"Видео",          L"Аудио",
                                     L"Горячие клавиши", L"Производительность", L"Настройки",      L"О программе"};
}  // namespace

App::App() = default;
App::~App() {
    if (editorJob_) {
        editorJob_->progress.cancel.store(true);
        if (editorJob_->thread.joinable()) editorJob_->thread.join();
        editorJob_.reset();
    }
    for (const std::wstring& p : editorStripBmps_) {
        thumbCache_.erase(p);
        if (!p.empty()) DeleteFileW(p.c_str());
    }
    editorStripBmps_.clear();
}

LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* app = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    } else {
        app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!app) return DefWindowProcW(hwnd, msg, wParam, lParam);
    return app->WndProc(hwnd, msg, wParam, lParam);
}

bool App::CreateMainWindow(HINSTANCE hInst, bool /*startMinimized*/) {
    hInst_ = hInst;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &StaticWndProc;
    wc.hInstance = hInst;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);  // ok if already registered

    const UINT sysDpi = GetDpiForSystem();
    const float scale = static_cast<float>(sysDpi) / 96.0f;
    RECT rc{0, 0, static_cast<LONG>(1200 * scale), static_cast<LONG>(800 * scale)};
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    hwnd_ = CreateWindowExW(0, kWindowClass, L"ScreenReplay", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                            rc.bottom - rc.top, nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, 20, &dark, sizeof(dark));  // DWMWA_USE_IMMERSIVE_DARK_MODE
    DwmSetWindowAttribute(hwnd_, 19, &dark, sizeof(dark));  // older Win10 builds
    return true;
}

int App::Run(HINSTANCE hInst, int /*nCmdShow*/, const std::wstring& settingsPath, bool startMinimized) {
    minimizedStart_ = startMinimized;
    if (!CreateMainWindow(hInst, startMinimized)) return 1;

    core_.OnNotify = [this](const std::wstring& title, const std::wstring& message, bool isError) {
        if (!hwnd_) return;
        auto* p = new NotifyPayload{title, message, isError};
        if (!PostMessageW(hwnd_, WM_APP_NOTIFY, 0, reinterpret_cast<LPARAM>(p))) delete p;
    };
    core_.OnStateChanged = [this]() {
        if (hwnd_) PostMessageW(hwnd_, WM_APP_STATE, 0, 0);
    };
    core_.OnOpenUi = [this]() {
        if (hwnd_) PostMessageW(hwnd_, WM_APP_OPEN, 0, 0);
    };
    core_.Initialize(settingsPath);
    coreInitialized_ = true;
    s_ = core_.SnapshotSettings();
    SetUiLanguage(s_.general.uiLanguage);
    SyncTextBuffersFromSettings();
    state_ = core_.State();
    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, _countof(exeBuf));
    exePath_ = exeBuf;
    autoStartApplied_ = s_.general.autoStart;
    TrayManager::SetAutoStart(autoStartApplied_, exePath_);

    trayVisible_ = tray_.Init(hwnd_, hInst, L"ScreenReplay");
    UpdateTray();
    EnsureDeviceResources();
    const bool hidden = minimizedStart_ || s_.general.startMinimized;
    if (hidden) {
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        UpdateWindow(hwnd_);
        SetTimer(hwnd_, kTimerPerf, 1000, nullptr);
        timerRunning_ = true;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (timerRunning_) {
        KillTimer(hwnd_, kTimerPerf);
        timerRunning_ = false;
    }
    tray_.Shutdown();
    trayVisible_ = false;
    DiscardDeviceResources();
    if (coreInitialized_) {
        core_.Shutdown();
        coreInitialized_ = false;
    }
    d2d_.Reset();
    dwrite_.Reset();
    return static_cast<int>(msg.wParam);
}

void App::RequestRedraw() {
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::UpdateWindowTitle() {
    if (!hwnd_) return;
    SetWindowTextW(hwnd_, state_.recording ? Tr(L"ScreenReplay — запись").c_str() : L"ScreenReplay");
}

void App::UpdateTray() {
    if (!trayVisible_) return;
    std::wstring tip = L"ScreenReplay";
    if (state_.recording) tip += L" — запись " + FormatDurationHms(static_cast<int64_t>(state_.recordingSec * 1000.0));
    else tip += L" — запись выключена";
    tip += state_.replayEnabled ? L" · повторы вкл" : L" · повторы выкл";
    if (state_.micMuted) tip += L" · микрофон выкл";
    tray_.Update(state_.recording, state_.replayEnabled, state_.micMuted, Tr(tip));
    UpdateWindowTitle();
}

float App::PxToDipX(int px) const { return static_cast<float>(px) * 96.0f / dpi_; }
float App::PxToDipY(int py) const { return static_cast<float>(py) * 96.0f / dpi_; }

void App::OnMouseMove(float px, float py) {
    input_.mx = px * 96.0f / dpi_;
    input_.my = py * 96.0f / dpi_;
}

bool App::EnsureDeviceResources() {
    if (!hwnd_) return false;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const UINT w = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    const UINT h = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
    if (rt_) {
        rt_->Resize(D2D1::SizeU(w, h));
        return true;
    }
    if (!d2d_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d_)))) return false;
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) return false;
    }
    dpi_ = static_cast<float>(GetDpiForWindow(hwnd_));
    if (dpi_ < 96.0f) dpi_ = 96.0f;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
    const D2D1_HWND_RENDER_TARGET_PROPERTIES hprops = D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_NONE);
    if (FAILED(d2d_->CreateHwndRenderTarget(props, hprops, &rt_))) return false;
    rt_->SetDpi(dpi_, dpi_);
    clientW_ = static_cast<float>(w) * 96.0f / dpi_;
    clientH_ = static_cast<float>(h) * 96.0f / dpi_;
    ui_ = std::make_unique<Ui>(rt_.Get(), dwrite_.Get(), input_, uiState_);
    return true;
}

void App::DiscardDeviceResources() {
    rt_.Reset();
    ui_.reset();
    thumbCache_.clear();
    if (uiState_.activeEdit != -1 || uiState_.activeSlider != -1) {
        uiState_.activeEdit = -1;
        uiState_.activeSlider = -1;
        uiState_.editTarget = nullptr;
    }
}

void App::ResizeRenderTarget() {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const float w = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
    const float h = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
    const float newDpi = static_cast<float>(GetDpiForWindow(hwnd_));
    if (newDpi >= 96.0f) dpi_ = newDpi;
    clientW_ = w * 96.0f / dpi_;
    clientH_ = h * 96.0f / dpi_;
    if (rt_) rt_->Resize(D2D1::SizeU(static_cast<UINT>(w), static_cast<UINT>(h)));
}

void App::DrawSidebar() {
    const float H = clientH_;
    ui_->FillRect(0, 0, kSidebarWidth, H, kSidebar);
    ui_->FillRect(kSidebarWidth - 1, 0, 1, H, kBorder);
    // Logo.
    ui_->FillRect(20, 22, 34, 34, kAccent, 9.0f);
    ui_->Dot(37, 39, 8.0f, Rgb(255, 255, 255));
    ui_->Dot(37, 39, 4.0f, kAccent);
    ui_->Text(64, 20, 150, 24, L"ScreenReplay", 17.0f, DWRITE_FONT_WEIGHT_BOLD, kText);
    ui_->Text(64, 42, 150, 16, L"версия " SR_VERSION_W, 11.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);

    float y = 78.0f;
    for (int i = 0; i < static_cast<int>(Page::Count); ++i) {
        if (ui_->NavItem(100 + i, 12, y, kSidebarWidth - 24, 36.0f, kPageNames[i], page_ == static_cast<Page>(i))) {
            SetPage(static_cast<Page>(i));
        }
        y += 39.0f;
    }

    // Bottom status block.
    const float by = H - 118.0f;
    ui_->FillRect(16, by, kSidebarWidth - 32, 1, kBorder);
    ui_->Dot(28, by + 24, 5.0f, state_.recording ? kDanger : kTextMuted);
    if (state_.recording) {
        ui_->Text(42, by + 13, 170, 22, L"Запись " + FormatDurationHms(static_cast<int64_t>(state_.recordingSec * 1000.0)), 13.0f,
                  DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
    } else {
        ui_->Text(42, by + 13, 170, 22, L"Запись не активна", 13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    }
    ui_->Dot(28, by + 52, 5.0f, state_.replayEnabled ? kSuccess : kTextMuted);
    ui_->Text(42, by + 41, 175, 22, state_.replayEnabled ? L"Повторы: " + FormatDurationHms(state_.replaySpanUs / 1000) : L"Повторы выключены",
              13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    if (state_.micMuted && s_.audio.micEnabled) {
        ui_->Dot(28, by + 80, 5.0f, kWarning);
        ui_->Text(42, by + 69, 175, 22, L"Микрофон выключен", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    } else if (state_.pttActive) {
        ui_->Text(42, by + 69, 175, 22, state_.audio.micGated ? L"PTT: удерживайте клавишу" : L"PTT: передача", 12.5f, DWRITE_FONT_WEIGHT_NORMAL,
                  state_.audio.micGated ? kTextMuted : kSuccess);
    }
    ui_->Text(20, H - 30, kSidebarWidth - 40, 18, L"Локально · без телеметрии", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
}

void App::DrawStatusBar() {
    const float y = clientH_ - kStatusBarHeight;
    ui_->FillRect(kSidebarWidth, y, clientW_ - kSidebarWidth, kStatusBarHeight, kSidebar);
    ui_->FillRect(kSidebarWidth, y, clientW_ - kSidebarWidth, 1, kBorder);
    const std::wstring msg = statusMessage_.empty() ? L"Готово" : statusMessage_;
    const float rightW = 410.0f;
    const float msgW = std::max(120.0f, clientW_ - kSidebarWidth - 2 * kPad - rightW - 16.0f);
    ui_->Text(kSidebarWidth + kPad, y, msgW, kStatusBarHeight, msg, 12.0f, DWRITE_FONT_WEIGHT_NORMAL,
              statusIsError_ ? kDanger : (statusMessage_.empty() ? kTextMuted : kTextSecondary), DWRITE_TEXT_ALIGNMENT_LEADING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const std::wstring right = L"CPU процесса " + FormatStrW(L"%.1f%%", perf_.cpuProcessPercent) + L" · RAM " +
                               FormatStrW(L"%.0f МБ", perf_.processRamMB) + L" · GPU enc " + FormatStrW(L"%.1f%%", perf_.gpuEncodePercent);
    ui_->Text(clientW_ - kPad - rightW, y, rightW, kStatusBarHeight, right, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_TRAILING, false,
              DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void App::Draw() {
    if (!rt_ || !ui_) return;
    rt_->BeginDraw();
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->Clear(D2D1::ColorF(static_cast<float>((kBg >> 16) & 0xFF) / 255.0f, static_cast<float>((kBg >> 8) & 0xFF) / 255.0f,
                            static_cast<float>(kBg & 0xFF) / 255.0f));
    ui_->BeginFrame();

    // Wheel scrolling (uses rectangles from the previous frame).
    if (input_.wheel != 0 && uiState_.openCombo == -1) {
        const int steps = input_.wheel / WHEEL_DELTA;
        if (page_ == Page::Gallery && input_.mx >= galleryListRect_.left && input_.mx <= galleryListRect_.right && input_.my >= galleryListRect_.top &&
            input_.my <= galleryListRect_.bottom) {
            galleryScroll_ -= static_cast<float>(steps) * 54.0f;
        } else {
            pageScroll_[static_cast<int>(page_)] -= static_cast<float>(steps) * 64.0f;
        }
    }

    PollEditorExport();
    DrawSidebar();

    const float left = kSidebarWidth;
    const float cx = kSidebarWidth + kPad;
    const float cw = clientW_ - kSidebarWidth - 2.0f * kPad;
    const float top = 22.0f;
    const float bottom = clientH_ - kStatusBarHeight;
    contentBottom_ = top;
    contentBottomLimit_ = bottom - 10.0f;

    float& scroll = pageScroll_[static_cast<int>(page_)];
    scroll = std::clamp(scroll, 0.0f, std::max(0.0f, maxScroll_[static_cast<int>(page_)]));
    const float savedMy = input_.my;
    input_.my = savedMy + scroll;  // widgets are hit-tested in content coordinates

    ui_->PushClip(left, 0, clientW_ - left, bottom);
    rt_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scroll));
    switch (page_) {
        case Page::Home: DrawHome(cx, top, cw); break;
        case Page::Record: DrawRecordPage(cx, top, cw); break;
        case Page::Replay: DrawReplayPage(cx, top, cw); break;
        case Page::Triggers: DrawTriggersPage(cx, top, cw); break;
        case Page::AutoStart: DrawAutoStartPage(cx, top, cw); break;
        case Page::Gallery: DrawGalleryPage(cx, top, cw); break;
        case Page::Editor: DrawEditorPage(cx, top, cw); break;
        case Page::Video: DrawVideoPage(cx, top, cw); break;
        case Page::Audio: DrawAudioPage(cx, top, cw); break;
        case Page::Hotkeys: DrawHotkeysPage(cx, top, cw); break;
        case Page::Performance: DrawPerformancePage(cx, top, cw); break;
        case Page::Settings: DrawSettingsPage(cx, top, cw); break;
        case Page::About: DrawAboutPage(cx, top, cw); break;
        default: break;
    }
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    ui_->PopClip();
    input_.my = savedMy;

    maxScroll_[static_cast<int>(page_)] = std::max(0.0f, contentBottom_ - contentBottomLimit_ + 8.0f);
    scroll = std::clamp(scroll, 0.0f, maxScroll_[static_cast<int>(page_)]);

    DrawStatusBar();
    ui_->EndFrame();
    if (ui_->TakeEditCommitted() && page_ != Page::Editor) {
        CommitTextBuffers();
        ApplyCurrentSettings();
    }
    if (ui_->TakeRedrawRequest()) RequestRedraw();
    input_.ClearPerFrame();

    const HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
        RequestRedraw();
    }
}

void App::SetStatus(const std::wstring& msg, bool isError) {
    statusMessage_ = msg;
    statusIsError_ = isError;
    statusSetMs_ = UptimeMs();
    RequestRedraw();
}

void App::ApplyCurrentSettings() {
    std::wstring err;
    if (!core_.ApplySettings(s_, &err)) {
        SetStatus(L"Настройки не применены: " + err, true);
        SyncEditableFromCore();
        return;
    }
    SetUiLanguage(s_.general.uiLanguage);
    if (!err.empty()) {
        SetStatus(L"Настройки сохранены, но: " + err, true);
    } else {
        SetStatus(L"Настройки применены", false);
    }
    if (s_.general.autoStart != autoStartApplied_) {
        if (TrayManager::SetAutoStart(s_.general.autoStart, exePath_)) autoStartApplied_ = s_.general.autoStart;
        else SetStatus(L"Не удалось изменить параметр автозапуска", true);
    }
    state_ = core_.State();
    UpdateTray();
    RequestRedraw();
}

void App::SyncEditableFromCore() {
    s_ = core_.SnapshotSettings();
    s_.replay.enabled = state_.replayEnabled;
    state_.micMuted = core_.Recorder().IsMicMuted();
    s_.audio.micMuted = state_.micMuted;
    if (uiState_.activeEdit != -1) {
        uiState_.activeEdit = -1;
        uiState_.editTarget = nullptr;
    }
    capturingHotkey_ = -1;
    SyncTextBuffersFromSettings();
}

void App::SetPage(Page p) {
    page_ = p;
    capturingHotkey_ = -1;
    uiState_.openCombo = -1;
    if (p == Page::Gallery) RefreshGallery();
    RequestRedraw();
}

void App::RefreshGallery() {
    static const GallerySort kSorts[] = {GallerySort::DateDesc, GallerySort::SizeDesc, GallerySort::GameAsc, GallerySort::NameAsc};
    const int sortIdx = std::clamp(gallerySort_, 0, 3);
    galleryItems_ = core_.Gallery().List(kSorts[sortIdx]);
    galleryLoaded_ = true;
    gallerySelected_ = -1;
    if (!gallerySelectedPath_.empty()) {
        for (size_t i = 0; i < galleryItems_.size(); ++i) {
            if (_wcsicmp(galleryItems_[i].path.c_str(), gallerySelectedPath_.c_str()) == 0) {
                gallerySelected_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (gallerySelected_ < 0) gallerySelectedPath_.clear();
    galleryScroll_ = 0.0f;
    RequestRedraw();
}

ID2D1Bitmap* App::ThumbBitmap(const std::wstring& thumbPath) {
    if (thumbPath.empty() || !rt_) return nullptr;
    auto it = thumbCache_.find(thumbPath);
    if (it != thumbCache_.end()) return it->second.Get();
    static Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    if (!factory) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return nullptr;
    }
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(thumbPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder))) return nullptr;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv))) return nullptr;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return nullptr;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt_->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp))) return nullptr;
    thumbCache_[thumbPath] = bmp;
    return bmp.Get();
}

void App::ShowWindowAndActivate() {
    if (!hwnd_) return;
    ShowWindow(hwnd_, SW_SHOW);
    ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
    if (!timerRunning_) {
        SetTimer(hwnd_, kTimerPerf, 1000, nullptr);
        timerRunning_ = true;
    }
    state_ = core_.State();
    perf_ = core_.SamplePerf();
    UpdateTray();
    RequestRedraw();
}

void App::HideToTray() {
    if (!trayVisible_) trayVisible_ = tray_.Init(hwnd_, hInst_, L"ScreenReplay");
    if (timerRunning_) {
        KillTimer(hwnd_, kTimerPerf);
        timerRunning_ = false;
    }
    ShowWindow(hwnd_, SW_HIDE);
}

void App::ExitApp() {
    reallyExiting_ = true;
    if (hwnd_) DestroyWindow(hwnd_);
}

void App::HandleNotify(std::unique_ptr<NotifyPayload> payload) {
    if (!payload) return;
    SetStatus(payload->message, payload->isError);
    if (trayVisible_ && s_.recording.notifications) tray_.Notify(payload->title, payload->message, payload->isError);
    state_ = core_.State();
    if (!payload->isError) galleryLoaded_ = false;  // refresh gallery next time it is opened
    UpdateTray();
    RequestRedraw();
}

void App::HandleTrayCommand(UINT cmd) {
    switch (cmd) {
        case TrayManager::kMenuOpen: ShowWindowAndActivate(); break;
        case TrayManager::kMenuToggleRecord: core_.ToggleRecording(); break;
        case TrayManager::kMenuSaveReplay: core_.SaveReplay(); break;
        case TrayManager::kMenuToggleReplay: core_.SetReplayEnabled(!core_.Recorder().IsReplayEnabled()); break;
        case TrayManager::kMenuToggleMic: core_.ToggleMicMuted(); break;
        case TrayManager::kMenuExit: ExitApp(); break;
        default: break;
    }
    if (cmd != 0 && cmd != TrayManager::kMenuExit) {
        state_ = core_.State();
        UpdateTray();
        RequestRedraw();
    }
}

void App::HandleHotkeyCapture(WPARAM vk) {
    if (capturingHotkey_ < 0) return;
    const UINT key = static_cast<UINT>(vk);
    const bool pureModifier = key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU || key == VK_LWIN || key == VK_RWIN || key == VK_LSHIFT ||
                              key == VK_RSHIFT || key == VK_LCONTROL || key == VK_RCONTROL || key == VK_LMENU || key == VK_RMENU;
    if (pureModifier) return;
    if (key == VK_ESCAPE) {
        capturingHotkey_ = -1;
        SetStatus(L"Назначение клавиши отменено", false);
        return;
    }
    UINT mods = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
    if (GetKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
    if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
    if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;
    Hotkey hk{mods, key};
    const std::string combo = HotkeyToString(hk);
    auto bindings = HotkeyBindings(s_);
    if (capturingHotkey_ >= static_cast<int>(bindings.size())) {
        capturingHotkey_ = -1;
        return;
    }
    *bindings[capturingHotkey_].target = combo;
    capturingHotkey_ = -1;
    ApplyCurrentSettings();
}

LRESULT App::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCCREATE:
            hwnd_ = hwnd;
            return TRUE;
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) {
                ResizeRenderTarget();
                RequestRedraw();
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            const float scale = dpi_ / 96.0f;
            mmi->ptMinTrackSize.x = static_cast<LONG>(980 * scale);
            mmi->ptMinTrackSize.y = static_cast<LONG>(640 * scale);
            return 0;
        }
        case WM_DPICHANGED: {
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left, suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            if (EnsureDeviceResources()) Draw();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE: {
            OnMouseMove(static_cast<float>(GET_X_LPARAM(lParam)), static_cast<float>(GET_Y_LPARAM(lParam)));
            if (!mouseTracking_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                mouseTracking_ = true;
            }
            RequestRedraw();
            return 0;
        }
        case WM_MOUSELEAVE:
            mouseTracking_ = false;
            if (!input_.down) input_.mx = input_.my = -1.0f;  // keep the drag position while the button is held
            RequestRedraw();
            return 0;
        case WM_LBUTTONDOWN:
            SetCapture(hwnd);
            OnMouseMove(static_cast<float>(GET_X_LPARAM(lParam)), static_cast<float>(GET_Y_LPARAM(lParam)));
            input_.down = true;
            input_.clicked = true;
            SetFocus(hwnd);
            RequestRedraw();
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() == hwnd) ReleaseCapture();
            OnMouseMove(static_cast<float>(GET_X_LPARAM(lParam)), static_cast<float>(GET_Y_LPARAM(lParam)));
            input_.down = false;
            input_.released = true;
            RequestRedraw();
            return 0;
        case WM_CAPTURECHANGED:
            input_.down = false;
            return 0;
        case WM_MOUSEWHEEL:
            input_.wheel += GET_WHEEL_DELTA_WPARAM(wParam);
            RequestRedraw();
            return 0;
        case WM_CHAR:
            if (uiState_.activeEdit != -1) {
                const wchar_t c = static_cast<wchar_t>(wParam);
                if (c >= 32 && c != 127) {
                    input_.chars.push_back(c);
                    RequestRedraw();
                }
                return 0;
            }
            return 0;
        case WM_KEYDOWN:
            if (capturingHotkey_ >= 0) {
                HandleHotkeyCapture(wParam);
                return 0;
            }
            if (page_ == Page::Editor && uiState_.activeEdit == -1 && (GetKeyState(VK_CONTROL) & 0x8000)) {
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const UINT vk = static_cast<UINT>(wParam);
                if (vk == 'Z') {
                    if (shift) EditorRedo(); else EditorUndo();
                    return 0;
                }
                if (vk == 'Y') {
                    EditorRedo();
                    return 0;
                }
            }
            if (uiState_.activeEdit != -1) {
                input_.keys.push_back(static_cast<UINT>(wParam));
                RequestRedraw();
                return 0;
            }
            return 0;
        case WM_SYSKEYDOWN:
            if (capturingHotkey_ >= 0) {
                HandleHotkeyCapture(wParam);
                return 0;
            }
            if (uiState_.activeEdit != -1) {
                input_.keys.push_back(static_cast<UINT>(wParam));
                RequestRedraw();
                return 0;
            }
            break;  // let DefWindowProc handle Alt+F4 and the system menu
        case WM_TIMER:
            if (wParam == kTimerPerf) {
                state_ = core_.State();
                perf_ = core_.SamplePerf();
                auto pushHist = [](std::vector<float>& h, float v) {
                    h.push_back(v);
                    if (h.size() > 120) h.erase(h.begin());
                };
                pushHist(perfHistFps_, static_cast<float>(state_.encodeFps));
                pushHist(perfHistLatency_, static_cast<float>(state_.encodeLatencyMs));
                pushHist(perfHistGpu_, static_cast<float>(perf_.gpuEncodePercent));
                pushHist(perfHistCpu_, static_cast<float>(perf_.cpuProcessPercent));
                PollEditorExport();
                UpdateTray();
                RequestRedraw();
            }
            return 0;
        case WM_APP_NOTIFY: {
            std::unique_ptr<NotifyPayload> p(reinterpret_cast<NotifyPayload*>(lParam));
            HandleNotify(std::move(p));
            return 0;
        }
        case WM_APP_STATE:
            state_ = core_.State();
            s_.replay.enabled = state_.replayEnabled;
            s_.audio.micMuted = state_.micMuted;
            UpdateTray();
            RequestRedraw();
            return 0;
        case WM_APP_OPEN:
            ShowWindowAndActivate();
            return 0;
        case WM_APP_REDRAW:
            RequestRedraw();
            return 0;
        case WM_APP_EXIT:
            ExitApp();
            return 0;
        case TrayManager::kMsgTray: {
            const UINT ev = LOWORD(lParam);
            if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                const UINT cmd = tray_.ShowMenu(hwnd, state_.recording, state_.replayEnabled, s_.audio.micEnabled, state_.micMuted);
                HandleTrayCommand(cmd);
            } else if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
                ShowWindowAndActivate();
            }
            return 0;
        }
        case WM_CLOSE:
            if (!reallyExiting_ && s_.general.closeToTray && trayVisible_) {
                HideToTray();
                return 0;
            }
            reallyExiting_ = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam) reallyExiting_ = true;
            return 0;
        case WM_DESTROY:
            reallyExiting_ = true;
            hwnd_ = nullptr;
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace sr::ui

// ---------------------------------------------------------------------------------------------
// Entry point

int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
    using namespace sr;
    using namespace sr::ui;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::wstring settingsPath;
    bool startMinimized = false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a == L"--minimized" || a == L"-m") startMinimized = true;
            else if (a == L"--settings" && i + 1 < argc) settingsPath = argv[++i];
        }
        LocalFree(argv);
    }
    (void)lpCmdLine;

    // Single instance: signal the running window to show itself.
    if (HWND existing = FindWindowW(L"ScreenReplayMainWindow", nullptr)) {
        PostMessageW(existing, WM_APP_OPEN, 0, 0);
        CoUninitialize();
        return 0;
    }

    int rc = 0;
    {
        App app;
        rc = app.Run(hInst, nCmdShow, settingsPath, startMinimized);
    }
    CoUninitialize();
    return rc;
}

// Page rendering, part 1: Home, Record, Replay, Triggers, Video, Audio.
#include "ui/App.h"

#include "capture/CaptureEngine.h"
#include "common/Common.h"
#include "common/Logger.h"
#include "media/MediaTypes.h"
#include "storage/StorageManager.h"

#include <algorithm>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

namespace sr::ui {

bool BrowseForFolderDialog(HWND owner, const std::wstring& initial, std::wstring& out) {
    out.clear();
    Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dlg->SetTitle(L"Выберите папку для записей и повторов ScreenReplay");
    if (!initial.empty()) {
        Microsoft::WRL::ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&folder)))) dlg->SetFolder(folder.Get());
    }
    if (FAILED(dlg->Show(owner))) return false;
    Microsoft::WRL::ComPtr<IShellItem> result;
    if (FAILED(dlg->GetResult(&result))) return false;
    PWSTR path = nullptr;
    if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return false;
    out = path;
    CoTaskMemFree(path);
    return !out.empty();
}

namespace {
const wchar_t* const kProfileKeys[] = {L"economy", L"balanced", L"high", L"max", L"custom"};
const wchar_t* const kProfileNames[] = {L"Экономный", L"Сбалансированный", L"Высокое", L"Максимальное", L"Пользовательский"};
const int kReplayPresets[] = {15, 30, 60, 120, 180, 300, 600, 900, 1200, 1800};
const wchar_t* const kReplayLabels[] = {L"15 сек", L"30 сек", L"1 мин", L"2 мин", L"3 мин", L"5 мин", L"10 мин", L"15 мин", L"20 мин", L"30 мин"};

int ProfileIndex(const std::string& profile) {
    for (int i = 0; i < 4; ++i) {
        if (profile == WideToUtf8(kProfileKeys[i])) return i;
    }
    return 4;
}

std::wstring ReplayLengthText(int seconds) {
    if (seconds < 60) return std::to_wstring(seconds) + L" сек";
    if (seconds % 60 == 0) return std::to_wstring(seconds / 60) + L" мин";
    return FormatStrW(L"%d мин %d сек", seconds / 60, seconds % 60);
}

std::wstring CodecDisplay(const std::string& codec, const NvencInfo& nv) {
    std::string c = ToLowerAscii(codec);
    if (c == "av1" && !nv.av1) c = nv.hevc ? "hevc" : "h264";
    if (c == "hevc" && !nv.hevc) c = "h264";
    if (c == "av1") return L"AV1 (NVENC)";
    if (c == "hevc") return L"H.265 / HEVC (NVENC)";
    return L"H.264 (NVENC)";
}

void OpenFolder(const std::wstring& path) {
    EnsureDir(path);
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

struct CaptureWindowInfo {
    HWND hwnd = nullptr;
    std::wstring title;
    std::string exe;
};

// Visible top-level windows in Z-order (most recently active first), excluding our own process.
std::vector<CaptureWindowInfo> ListCaptureWindows() {
    std::vector<CaptureWindowInfo> out;
    struct Ctx {
        std::vector<CaptureWindowInfo>* out;
        DWORD selfPid;
    } ctx{&out, GetCurrentProcessId()};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            auto* v = c->out;
            if (!IsWindowVisible(h) || GetWindowTextLengthW(h) == 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!pid || pid == c->selfPid) return TRUE;
            wchar_t title[256]{};
            GetWindowTextW(h, title, 256);
            HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!proc) return TRUE;
            wchar_t path[MAX_PATH * 2]{};
            DWORD sz = _countof(path);
            std::string exe;
            if (QueryFullProcessImageNameW(proc, 0, path, &sz)) exe = WideToUtf8(FileNameOf(std::wstring(path, sz)));
            CloseHandle(proc);
            if (exe.empty()) return TRUE;
            v->push_back({h, title, exe});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    if (out.size() > 24) out.resize(24);
    return out;
}
}  // namespace

void App::PageHeader(float x, float& y, float w, const std::wstring& title, const std::wstring& subtitle) {
    ui_->Text(x, y, w, 34, title, 24.0f, DWRITE_FONT_WEIGHT_BOLD, kText);
    y += 36.0f;
    ui_->Text(x, y, w, 20, subtitle, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    y += 36.0f;
}

void App::Tile(float x, float y, float w, float h, const std::wstring& label, const std::wstring& value, const std::wstring& sub, uint32_t valueColor) {
    ui_->Panel(x, y, w, h, kPanel, kBorder, 10.0f);
    ui_->Text(x + 16, y + 11, w - 32, 18, label, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    ui_->Text(x + 16, y + 32, w - 32, 30, value, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, valueColor);
    if (!sub.empty()) ui_->Text(x + 16, y + h - 25, w - 32, 18, sub, 11.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
}

void App::Meter(float x, float y, float w, float db) {
    const float f = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
    const uint32_t col = f > 0.9f ? kDanger : (f > 0.72f ? kWarning : kSuccess);
    ui_->Progress(x, y, w, 8.0f, f, col, kTrack);
}

// ---------------------------------------------------------------------------------------------
// Home

void App::DrawHome(float x, float y, float w) {
    PageHeader(x, y, w, L"Главная", L"Состояние записи, мгновенных повторов и производительности");
    if (!state_.lastError.empty()) {
        ui_->Panel(x, y, w, 42, kDangerSoft, Rgba(239, 68, 68, 110), 8.0f);
        ui_->Text(x + 14, y, w - 28, 42, L"Внимание: " + state_.lastError, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, Rgb(255, 190, 190), DWRITE_TEXT_ALIGNMENT_LEADING, false,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        y += 52.0f;
    }

    const float gap = 16.0f;
    const float cardW = (w - gap) * 0.5f;
    const float cardH = 172.0f;
    const bool rec = state_.recording;
    const bool rep = state_.replayEnabled;

    // Recording card.
    ui_->Panel(x, y, cardW, cardH, kPanel, kBorder, 12.0f);
    ui_->Text(x + 20, y + 14, cardW - 40, 20, L"ЗАПИСЬ ЭКРАНА", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kTextMuted);
    ui_->Dot(x + 28, y + 58, 5.5f, rec ? kDanger : kTextMuted);
    ui_->Text(x + 42, y + 42, cardW - 60, 34, rec ? L"Идёт запись " + FormatDurationHms(static_cast<int64_t>(state_.recordingSec * 1000.0)) : L"Запись не активна", 22.0f,
              DWRITE_FONT_WEIGHT_BOLD, rec ? kText : kTextSecondary);
    {
        const std::wstring res = s_.video.sourceResolution ? std::wstring(L"исходное") : std::to_wstring(s_.video.width) + L"×" + std::to_wstring(s_.video.height);
        ui_->Text(x + 20, y + 86, cardW - 40, 20,
                  CodecDisplay(s_.video.codec, core_.Hardware().nvenc) + L" · " + res + L" · " + std::to_wstring(s_.video.fps) + L" кадр/с · " +
                      std::to_wstring(s_.video.bitrateMbps) + L" Мбит/с",
                  13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        if (rec) {
            const std::wstring file = state_.recordingFile.empty() ? L"подготовка файла…" : FileNameOf(state_.recordingFile);
            ui_->Text(x + 20, y + 108, cardW - 40, 18, file + L" · " + FormatStrW(L"%.1f МБ", state_.recordingBytes / 1048576.0), 12.0f, DWRITE_FONT_WEIGHT_NORMAL,
                      kTextMuted);
        }
    }
    if (ui_->Button(1, x + 20, y + cardH - 52, 220, 38, rec ? L"Остановить запись" : L"Начать запись", rec ? ButtonStyle::Danger : ButtonStyle::Primary)) {
        core_.ToggleRecording();
        state_ = core_.State();
        UpdateTray();
    }

    // Replay card.
    const float rx = x + cardW + gap;
    ui_->Panel(rx, y, cardW, cardH, kPanel, kBorder, 12.0f);
    ui_->Text(rx + 20, y + 14, cardW - 40, 20, L"МГНОВЕННЫЙ ПОВТОР", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kTextMuted);
    ui_->Dot(rx + 28, y + 58, 5.5f, rep ? kSuccess : kTextMuted);
    ui_->Text(rx + 42, y + 42, cardW - 60, 34, rep ? L"Мгновенные повторы включены" : L"Мгновенные повторы выключены", 22.0f, DWRITE_FONT_WEIGHT_BOLD,
              rep ? kText : kTextSecondary);
    if (rep) {
        const std::wstring mode = state_.replayMode == ReplayStorageMode::Ram ? L"RAM" : L"SSD";
        ui_->Text(rx + 20, y + 86, cardW - 40, 20,
                  L"Буфер: " + FormatDurationHms(state_.replaySpanUs / 1000) + L" из " + ReplayLengthText(s_.replay.durationSec) + L" · " +
                      FormatStrW(L"%.1f МБ", state_.replayBytes / 1048576.0) + L" · " + mode,
                  13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    } else {
        ui_->Text(rx + 20, y + 86, cardW - 40, 20, L"Последние " + ReplayLengthText(s_.replay.durationSec) + L" сохраняются по горячей клавише без перекодирования", 13.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    }
    const bool saveBusy = state_.replaySaveBusy;
    if (ui_->Button(2, rx + 20, y + cardH - 52, 200, 38, saveBusy ? L"Сохранение…" : L"Сохранить повтор", ButtonStyle::Primary, rep)) {
        core_.SaveReplay();
        state_ = core_.State();
    }
    if (ui_->Button(3, rx + 232, y + cardH - 52, 150, 38, rep ? L"Выключить" : L"Включить", ButtonStyle::Secondary)) {
        core_.SetReplayEnabled(!rep);
        s_.replay.enabled = core_.Recorder().IsReplayEnabled();
        s_.audio.micMuted = core_.Recorder().IsMicMuted();
        state_ = core_.State();
        UpdateTray();
    }
    y += cardH + gap;

    // Stream parameters panel.
    {
        const float ph = 112.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, w - 40, 20, L"Параметры потока", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const float tw = (w - 40.0f) / 5.0f;
        const std::wstring res = state_.encWidth > 0 ? std::to_wstring(state_.encWidth) + L"×" + std::to_wstring(state_.encHeight)
                                                      : (s_.video.sourceResolution ? std::wstring(L"исходное") : std::to_wstring(s_.video.width) + L"×" + std::to_wstring(s_.video.height));
        const wchar_t* labels[5] = {L"Кодек", L"Разрешение", L"Частота кадров", L"Битрейт", L"Контроль битрейта"};
        const std::wstring values[5] = {CodecDisplay(s_.video.codec, core_.Hardware().nvenc), res, std::to_wstring(s_.video.fps) + L" кадр/с",
                                        std::to_wstring(s_.video.bitrateMbps) + L" Мбит/с",
                                        s_.video.rateControl == "vbr" ? L"VBR" : (s_.video.rateControl == "cqp" ? L"CQP" : L"CBR")};
        for (int i = 0; i < 5; ++i) {
            const float tx = x + 20 + tw * i;
            ui_->Text(tx, y + 42, tw - 10, 18, labels[i], 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
            ui_->Text(tx, y + 64, tw - 10, 24, values[i], 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        }
        y += ph + gap;
    }

    // Performance panel.
    {
        const float ph = 246.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, w - 40, 20, L"Производительность", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const float tg = 12.0f;
        const float tw = (w - 40.0f - 3.0f * tg) / 4.0f;
        const float th = 86.0f;
        const float ty0 = y + 40.0f;
        const std::wstring diskFree = FormatStrW(L"%.1f ГБ", perf_.diskFreeBytes / 1073741824.0);
        const std::wstring cpuVal = FormatStrW(L"%.1f%%", perf_.cpuSystemPercent);
        const std::wstring procVal = FormatStrW(L"%.1f%% · %.0f МБ", perf_.cpuProcessPercent, perf_.processRamMB);
        const std::wstring gpuVal = FormatStrW(L"%.1f%%", perf_.gpuEncodePercent);
        const std::wstring fpsVal = FormatStrW(L"%.1f FPS", state_.encodeFps);
        const std::wstring brVal = FormatStrW(L"%.1f Мбит/с", state_.bitrateKbps / 1000.0);
        const std::wstring dropVal = std::to_wstring(state_.droppedFrames + static_cast<int64_t>(state_.recordingDropped));
        const std::wstring bufVal = state_.replayEnabled ? FormatDurationHms(state_.replaySpanUs / 1000) + L" · " + FormatStrW(L"%.0f МБ", state_.replayBytes / 1048576.0)
                                                          : std::wstring(L"выкл");
        const std::wstring modeName = state_.replayMode == ReplayStorageMode::Ram ? L"RAM" : L"SSD";
        Tile(x + 20 + (tw + tg) * 0, ty0, tw, th, L"Загрузка CPU (система)", cpuVal, FormatStrW(L"Процесс: %.1f%%", perf_.cpuProcessPercent));
        Tile(x + 20 + (tw + tg) * 1, ty0, tw, th, L"Память процесса", FormatStrW(L"%.0f МБ", perf_.processRamMB), FormatStrW(L"RAM занято: %.1f ГБ из %.0f ГБ", perf_.ramUsedMB / 1024.0, perf_.ramTotalMB / 1024.0));
        Tile(x + 20 + (tw + tg) * 2, ty0, tw, th, L"Видеокодировщик (GPU)", gpuVal, L"NVENC VideoEncode");
        Tile(x + 20 + (tw + tg) * 3, ty0, tw, th, L"Кодирование", fpsVal,
             FormatStrW(L"%s · QP %d%s", brVal.c_str(), state_.avgQp, state_.adaptiveLevel > 0 ? FormatStrW(L" · адапт. %s", Utf8ToWide(state_.activePreset).c_str()).c_str() : L""));
        Tile(x + 20 + (tw + tg) * 0, ty0 + th + tg, tw, th, L"Пропущенные кадры", dropVal, L"за текущий сеанс");
        Tile(x + 20 + (tw + tg) * 1, ty0 + th + tg, tw, th, L"Буфер повтора", bufVal, state_.replayEnabled ? (modeName + L" · " + std::to_wstring(state_.replayPackets) + L" пакетов") : L"мгновенные повторы выключены");
        Tile(x + 20 + (tw + tg) * 2, ty0 + th + tg, tw, th, L"Свободно на диске", diskFree, FormatStrW(L"%.1f%% тома", perf_.diskFreePercent));
        Tile(x + 20 + (tw + tg) * 3, ty0 + th + tg, tw, th, L"Сохранено повторов", std::to_wstring(state_.savesOk), state_.savesFailed > 0 ? (L"ошибок: " + std::to_wstring(state_.savesFailed)) : L"ошибок нет");
        y += ph + gap;
    }
    Track(y);
}

// ---------------------------------------------------------------------------------------------
// Record page

void App::DrawRecordPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Запись экрана", L"Источник захвата, формат файла, папка сохранения и профили качества");
    bool changed = false;
    const float inner = w - 40.0f;

    // Source panel: monitor (DXGI) or window (Windows Graphics Capture).
    {
        const bool winMode = ToLowerAscii(s_.video.captureMode) == "window";
        const bool wgcSupported = CaptureEngine::IsWindowCaptureSupported();
        const float ph = winMode ? 214.0f : 190.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Источник", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const std::vector<std::wstring> modes = {L"Монитор — DXGI Desktop Duplication", L"Окно приложения — Windows Graphics Capture"};
        const int mcur = winMode ? 1 : 0;
        const int msel = ui_->Combo(2013, x + 20, y + 38, 380, L"Режим захвата", modes, mcur);
        if (msel != mcur) {
            s_.video.captureMode = msel == 1 ? "window" : "monitor";
            changed = true;
        }
        if (!winMode) {
            const auto& displays = core_.Displays();
            std::vector<std::wstring> opts;
            for (const auto& d : displays) {
                opts.push_back(d.deviceName + FormatStrW(L" — %dx%d, %d Гц", d.width, d.height, d.refreshHz) + (d.primary ? L" (основной)" : L""));
            }
            if (opts.empty()) opts.push_back(L"Мониторы не найдены");
            const int cur = std::clamp(s_.video.monitorIndex, 0, static_cast<int>(opts.size()) - 1);
            const int sel = ui_->Combo(2001, x + 20, y + 92, 420, L"Монитор", opts, cur);
            if (sel != cur) {
                s_.video.monitorIndex = sel;
                changed = true;
            }
            ui_->Text(x + 460, y + 44, w - 480, 84, L"Захват рабочего стола через DXGI Desktop Duplication: кадры остаются в видеопамяти и сразу передаются в GPU-конвертер и NVENC.", 12.0f,
                      DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
            if (ui_->Toggle(10, x + 20, y + 142, inner, L"Захватывать курсор", L"Курсор отрисовывается на GPU поверх кадра", s_.video.captureCursor)) {
                s_.video.captureCursor = !s_.video.captureCursor;
                changed = true;
            }
        } else {
            const auto wins = ListCaptureWindows();
            std::vector<std::wstring> opts;
            std::vector<int64_t> handles;
            opts.push_back(L"— выберите окно —");
            handles.push_back(0);
            int cur = 0;
            for (const auto& wn : wins) {
                std::wstring title = wn.title.size() > 56 ? wn.title.substr(0, 53) + L"…" : wn.title;
                opts.push_back(title + L"  —  " + Utf8ToWide(wn.exe));
                handles.push_back(static_cast<int64_t>(reinterpret_cast<intptr_t>(wn.hwnd)));
                if (static_cast<int64_t>(reinterpret_cast<intptr_t>(wn.hwnd)) == s_.video.windowHandle) cur = static_cast<int>(opts.size()) - 1;
            }
            if (s_.video.windowHandle != 0 && (cur == 0 || handles[static_cast<size_t>(cur)] != s_.video.windowHandle)) {
                opts.push_back(L"Выбранное окно (" + (s_.video.windowTitle.empty() ? std::wstring(L"закрыто или скрыто") : Utf8ToWide(s_.video.windowTitle)) + L")");
                handles.push_back(s_.video.windowHandle);
                cur = static_cast<int>(opts.size()) - 1;
            }
            const int sel = ui_->Combo(2014, x + 20, y + 92, 560, L"Окно для захвата", opts, cur);
            if (sel != cur && sel > 0 && sel < static_cast<int>(handles.size()) && handles[static_cast<size_t>(sel)] != 0) {
                s_.video.windowHandle = handles[static_cast<size_t>(sel)];
                for (const auto& wn : wins) {
                    if (static_cast<int64_t>(reinterpret_cast<intptr_t>(wn.hwnd)) == s_.video.windowHandle) s_.video.windowTitle = WideToUtf8(wn.title);
                }
                changed = true;
            }
            std::wstring note = L"Захват окна через Windows Graphics Capture; курсор добавляется системой. На Windows 10 вокруг окна показывается жёлтая рамка (ограничение ОС), в Windows 11 её можно скрыть. ";
            if (!wgcSupported) note += L"В этой системе или сборке Windows Graphics Capture недоступен. ";
            if (s_.video.windowHandle != 0) note += L"Выбрано: " + (s_.video.windowTitle.empty() ? std::wstring(L"—") : Utf8ToWide(s_.video.windowTitle)) + L".";
            ui_->Text(x + 600, y + 92, w - 620, 96, note, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, wgcSupported ? kTextMuted : kWarning,
                      DWRITE_TEXT_ALIGNMENT_LEADING, true);
        }
        y += ph + 16.0f;
    }

    // File & storage panel.
    {
        const float ph = 372.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Файл и хранение", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const std::vector<std::wstring> containers = {L"MP4 (fragmented во время записи, faststart после)", L"MKV (Matroska)"};
        const int ccur = s_.video.container == "mkv" ? 1 : 0;
        const int csel = ui_->Combo(2002, x + 20, y + 40, 330, L"Формат файла", containers, ccur);
        if (csel != ccur) {
            s_.video.container = csel == 1 ? "mkv" : "mp4";
            changed = true;
        }
        const int split = ui_->Stepper(5001, x + 380, y + 58, 330, L"Разделять длинные записи, мин (0 = выкл)", s_.video.splitMinutes, 0, 720, 5, L"");
        if (split != s_.video.splitMinutes) {
            s_.video.splitMinutes = split;
            changed = true;
        }
        ui_->Edit(3001, x + 20, y + 112, w - 412, L"Папка для записей и повторов (пусто = Видео\\ScreenReplay)", editSaveDir_, DefaultVideoDir());
        if (ui_->Button(20, x + w - 376, y + 132, 104, 32, L"Обзор…", ButtonStyle::Primary)) {
            if (uiState_.activeEdit == 3001) editSaveDir_ = uiState_.editBuffer;
            uiState_.activeEdit = -1;
            uiState_.editTarget = nullptr;
            std::wstring picked;
            if (BrowseForFolderDialog(hwnd_, StorageManager::ResolveSaveDir(s_), picked)) {
                editSaveDir_ = picked;
                s_.recording.saveDir = WideToUtf8(picked);
                changed = true;
            }
        }
        if (ui_->Button(21, x + w - 264, y + 132, 112, 32, L"Применить", ButtonStyle::Secondary)) {
            if (uiState_.activeEdit == 3001) editSaveDir_ = uiState_.editBuffer;
            uiState_.activeEdit = -1;
            uiState_.editTarget = nullptr;
            s_.recording.saveDir = Trim(WideToUtf8(editSaveDir_));
            changed = true;
        }
        if (ui_->Button(2003, x + w - 144, y + 132, 124, 32, L"Открыть папку", ButtonStyle::Secondary)) {
            OpenFolder(StorageManager::ResolveSaveDir(s_));
        }
        ui_->Text(x + 20, y + 150, w - 430, 18, L"Эта папка используется и для обычных записей, и для мгновенных/автоматических повторов; «Обзор…» сразу применяет выбор.", 11.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        if (ui_->Toggle(11, x + 20, y + 174, inner, L"Организовать записи по играм", L"Отдельная папка для каждого процесса игры (определяется по активному окну)", s_.recording.organizeByGame)) {
            s_.recording.organizeByGame = !s_.recording.organizeByGame;
            changed = true;
        }
        if (ui_->Toggle(12, x + 20, y + 224, inner, L"Показывать уведомления", L"Всплывающие уведомления о сохранении повторов и записи", s_.recording.notifications)) {
            s_.recording.notifications = !s_.recording.notifications;
            changed = true;
        }
        if (ui_->Toggle(13, x + 20, y + 274, inner, L"Автоматически удалять старые записи", L"При превышении лимита удаляются самые старые файлы (кроме текущей записи)", s_.recording.autoDeleteOld)) {
            s_.recording.autoDeleteOld = !s_.recording.autoDeleteOld;
            changed = true;
        }
        const int gb = ui_->Stepper(5007, x + 20, y + 330, 360, L"Лимит дискового пространства, ГБ", static_cast<int>(s_.recording.maxDiskGB), 5, 10000, 5, L" ГБ");
        if (gb != static_cast<int>(s_.recording.maxDiskGB)) {
            s_.recording.maxDiskGB = static_cast<double>(gb);
            changed = true;
        }
        ui_->Text(x + 420, y + 332, w - 440, 24, L"Занято записями: " + FormatStrW(L"%.2f ГБ", StorageManager::TotalVideoBytes(StorageManager::ResolveSaveDir(s_)) / 1073741824.0), 12.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        y += ph + 16.0f;
    }

    // Profiles panel.
    {
        const float ph = 150.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Профиль качества", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        int idx = ProfileIndex(s_.profile);
        std::vector<std::wstring> opts = {kProfileNames[0], kProfileNames[1], kProfileNames[2], kProfileNames[3], kProfileNames[4]};
        const int before = idx;
        ui_->Segment(6001, x + 20, y + 42, inner, 36, opts, idx);
        if (idx != before) {
            sr::ApplyProfile(s_, WideToUtf8(kProfileKeys[idx]));
            changed = true;
        }
        const wchar_t* desc = L"";
        switch (ProfileIndex(s_.profile)) {
            case 0: desc = L"720p · 30 кадр/с · H.264 · 8 Мбит/с · минимальная нагрузка"; break;
            case 1: desc = L"1080p · 60 кадр/с · NVENC H.264 · 20 Мбит/с · буфер повторов 5 минут · аппаратное масштабирование · Look-ahead выключен (рекомендуется для RTX 3070)"; break;
            case 2: desc = L"1440p · 60 кадр/с · H.265 (HEVC) · 45 Мбит/с · VBR · пресет P5"; break;
            case 3: desc = L"Исходное разрешение · 60 кадр/с · H.265 (HEVC) · 100 Мбит/с · VBR · пресет P6"; break;
            default: desc = L"Пользовательские параметры (изменяются на страницах «Видео» и «Аудио»)"; break;
        }
        ui_->Text(x + 20, y + 92, inner, 44, desc, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

// ---------------------------------------------------------------------------------------------
// Replay page

void App::DrawReplayPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Мгновенные повторы", L"Циклический буфер уже закодированных пакетов: сохранение без перекодирования и остановки записи");
    bool changed = false;
    const float inner = w - 40.0f;

    // Status panel.
    {
        const float ph = 176.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        const bool en = state_.replayEnabled;
        if (ui_->Toggle(30, x + 20, y + 14, inner - 230, L"Мгновенные повторы", L"Постоянно хранить последние секунды в буфере (пакеты, а не кадры)", en)) {
            core_.SetReplayEnabled(!en);
            s_.replay.enabled = core_.Recorder().IsReplayEnabled();
            state_ = core_.State();
            UpdateTray();
        }
        if (ui_->Button(31, x + w - 230, y + 22, 210, 38, state_.replaySaveBusy ? L"Сохранение…" : L"Сохранить повтор сейчас", ButtonStyle::Primary, en)) {
            core_.SaveReplay();
            state_ = core_.State();
        }
        const double durS = std::max(1, s_.replay.durationSec);
        const float frac = static_cast<float>(std::clamp(state_.replaySpanUs / 1e6 / durS, 0.0, 1.0));
        ui_->Text(x + 20, y + 82, inner, 20,
                  L"Буфер: " + FormatDurationHms(state_.replaySpanUs / 1000) + L" из " + ReplayLengthText(s_.replay.durationSec) + L" · " +
                      FormatStrW(L"%.1f МБ", state_.replayBytes / 1048576.0) + L" · " + std::to_wstring(state_.replayPackets) + L" пакетов · " +
                      std::to_wstring(state_.replayKeyframes) + L" ключевых кадров",
                  13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        ui_->Progress(x + 20, y + 110, inner, 10, frac, kAccent, kTrack);
        const std::wstring modeStr = state_.replayMode == ReplayStorageMode::Ram ? L"оперативная память (RAM)" : L"временные файлы на SSD";
        ui_->Text(x + 20, y + 130, inner, 20,
                  L"Режим хранения: " + modeStr + L" · сегментов: " + std::to_wstring(state_.replaySegments) + L" · нажмите " + Utf8ToWide(s_.hotkeys.saveReplay) +
                      L" для сохранения",
                  12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        y += ph + 16.0f;
    }

    // Duration panel.
    {
        const float ph = 236.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Длительность буфера", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const float bw = (inner - 4.0f * 10.0f) / 5.0f;
        bool isPreset = false;
        for (int i = 0; i < 10; ++i) {
            if (s_.replay.durationSec == kReplayPresets[i]) isPreset = true;
        }
        for (int i = 0; i < 10; ++i) {
            const int row = i / 5, col = i % 5;
            const float bx = x + 20 + col * (bw + 10.0f);
            const float by = y + 42 + row * 44.0f;
            const bool sel = s_.replay.durationSec == kReplayPresets[i];
            if (ui_->Button(7000 + i, bx, by, bw, 36, kReplayLabels[i], sel ? ButtonStyle::Primary : ButtonStyle::Secondary)) {
                s_.replay.durationSec = kReplayPresets[i];
                changed = true;
            }
        }
        const float cy = y + 138.0f;
        if (ui_->Button(7010, x + 20, cy, 180, 34, L"Другое значение…", ButtonStyle::Secondary)) {
            replayCustomEditOpen_ = 1;
            replayCustomText_ = std::to_wstring(s_.replay.durationSec);
            uiState_.activeEdit = -1;
        }
        if (replayCustomEditOpen_) {
            const std::wstring label = L"Своя длительность, секунд (5–3600)";
            if (ui_->Edit(3002, x + 212, cy - 20, 170, label, replayCustomText_, L"например, 240")) {
                const int v = std::clamp(std::atoi(WideToUtf8(replayCustomText_).c_str()), 5, 3600);
                s_.replay.durationSec = v;
                replayCustomEditOpen_ = 0;
                changed = true;
            }
            if (ui_->Button(7011, x + 392, cy, 100, 34, L"Применить", ButtonStyle::Primary)) {
                if (uiState_.activeEdit == 3002) {
                    replayCustomText_ = uiState_.editBuffer;
                    uiState_.activeEdit = -1;
                    uiState_.editTarget = nullptr;
                }
                const int v = std::clamp(std::atoi(WideToUtf8(replayCustomText_).c_str()), 5, 3600);
                s_.replay.durationSec = v;
                replayCustomEditOpen_ = 0;
                changed = true;
            }
        }
        ui_->Text(x + 20, y + 190, inner, 20,
                  L"Текущая длительность: " + ReplayLengthText(s_.replay.durationSec) + (isPreset ? L"" : L" (пользовательская)") +
                      L". Клип начинается с ближайшего ключевого кадра, поэтому может быть длиннее на интервал ключевых кадров.",
                  12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        y += ph + 16.0f;
    }

    // Storage panel.
    {
        const float ph = 238.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Хранение буфера", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const std::vector<std::wstring> modes = {L"Автоматически (RAM или SSD по доступной памяти)", L"Оперативная память (RAM)", L"Временные файлы на SSD"};
        const int mcur = s_.replay.storageMode == "ram" ? 1 : (s_.replay.storageMode == "disk" ? 2 : 0);
        const int msel = ui_->Combo(2003, x + 20, y + 40, 420, L"Режим хранения", modes, mcur);
        if (msel != mcur) {
            s_.replay.storageMode = msel == 1 ? "ram" : (msel == 2 ? "disk" : "auto");
            changed = true;
        }
        const int limit = ui_->Stepper(5005, x + 460, y + 58, 300, L"Лимит RAM, МБ", s_.replay.memoryLimitMB, 64, 32768, 128, L" МБ");
        if (limit != s_.replay.memoryLimitMB) {
            s_.replay.memoryLimitMB = limit;
            changed = true;
        }
        const int pct = ui_->Slider(1008, x + 20, y + 104, 420, L"Порог доступной RAM для авто-режима", s_.replay.ramPercentThreshold, 5, 60, L" %");
        if (pct != s_.replay.ramPercentThreshold) {
            s_.replay.ramPercentThreshold = pct;
            changed = true;
        }
        ui_->Text(x + 20, y + 166, inner, 60,
                  L"Авто: буфер в RAM, если расчётный объём (битрейт × длительность + аудио) не превышает лимит RAM и указанный процент свободной памяти; иначе данные пишутся во временные файлы на SSD и удаляются по мере устаревания.",
                  12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

// ---------------------------------------------------------------------------------------------
// Triggers page

void App::DrawTriggersPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Автоматические повторы", L"Сохранение моментов до и после события. Без внедрения DLL, чтения памяти игр и обхода античитов.");
    bool changed = false;
    std::vector<int> removeCustom;
    const float inner = w - 40.0f;

    // Window panel.
    {
        const float ph = 116.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Окно повтора для событий", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const int pre = ui_->Stepper(5002, x + 20, y + 52, 320, L"До события, секунд", s_.triggers.preSeconds, 0, 3600, 5, L" с");
        if (pre != s_.triggers.preSeconds) { s_.triggers.preSeconds = pre; changed = true; }
        const int post = ui_->Stepper(5003, x + 370, y + 52, 320, L"После события, секунд", s_.triggers.postSeconds, 0, 3600, 5, L" с");
        if (post != s_.triggers.postSeconds) { s_.triggers.postSeconds = post; changed = true; }
        ui_->Text(x + 710, y + 34, w - 730, 66, L"Например: 30 секунд до события и 15 секунд после. Длительность буфера должна покрывать сумму окон.", 12.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }

    // Interval + loudness panel.
    {
        const float ph = 224.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Интервал и громкость", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(40, x + 20, y + 38, inner, L"Сохранять повтор по интервалу времени", L"Встроенный таймер ожидания (без опроса)", s_.triggers.intervalEnabled)) {
            s_.triggers.intervalEnabled = !s_.triggers.intervalEnabled;
            changed = true;
        }
        const int mins = ui_->Stepper(5004, x + 20, y + 92, 340, L"Интервал, минут", s_.triggers.intervalMinutes, 1, 240, 1, L" мин");
        if (mins != s_.triggers.intervalMinutes) { s_.triggers.intervalMinutes = mins; changed = true; }
        if (ui_->Toggle(41, x + 20, y + 128, inner, L"Сохранять повтор при превышении уровня громкости", L"Срабатывает по системному звуку и звуку приложений; гистерезис 3 дБ и пауза 2 с", s_.triggers.loudnessEnabled)) {
            s_.triggers.loudnessEnabled = !s_.triggers.loudnessEnabled;
            changed = true;
        }
        const int th = ui_->Slider(1006, x + 20, y + 180, 420, L"Порог громкости", static_cast<int>(s_.triggers.loudnessThresholdDb), -40, -1, L" дБ");
        if (static_cast<double>(th) != s_.triggers.loudnessThresholdDb) {
            s_.triggers.loudnessThresholdDb = static_cast<double>(th);
            changed = true;
        }
        ui_->Text(x + 460, y + 184, w - 480, 24, FormatStrW(L"Текущий уровень: %.1f дБ", std::max(state_.audio.systemDb, state_.audio.appDb)), 12.5f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        y += ph + 16.0f;
    }

    // External event panel.
    {
        const float ph = 154.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Внешнее событие", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(42, x + 20, y + 38, 440, L"Принимать внешнее событие Win32", L"Любая программа может сигнализировать именованному событию", s_.triggers.externalEnabled)) {
            s_.triggers.externalEnabled = !s_.triggers.externalEnabled;
            changed = true;
        }
        ui_->Edit(3003, x + 480, y + 28, 280, L"Имя события", editExternalName_, L"ScreenReplaySave");
        const std::wstring objectName = EventTriggerEngine::ExternalEventObjectName(WideToUtf8(editExternalName_.empty() ? std::wstring(L"ScreenReplaySave") : editExternalName_));
        ui_->Text(x + 20, y + 98, inner, 44,
                  L"Объект события: " + objectName + L". Пример (PowerShell): [System.Threading.EventWaitHandle]::OpenExisting('" + objectName + L"').Set()",
                  12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }

    // Log watch panel.
    {
        const float ph = 176.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Событие из журнала игры", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(43, x + 20, y + 38, inner, L"Следить за файлом журнала", L"ReadDirectoryChangesW: без опроса; новые строки с шаблоном вызывают сохранение", s_.triggers.fileWatchEnabled)) {
            s_.triggers.fileWatchEnabled = !s_.triggers.fileWatchEnabled;
            changed = true;
        }
        ui_->Edit(3004, x + 20, y + 96, inner * 0.55f, L"Файл журнала (полный путь)", editWatchFile_, L"C:\\Games\\Game\\Logs\\combat.log");
        ui_->Edit(3005, x + 40 + inner * 0.55f, y + 96, inner - 40 - inner * 0.55f, L"Шаблон строки (подстрока, без учёта регистра)", editWatchPattern_, L"GAME EVENT");
        y += ph + 16.0f;
    }

    // Custom hotkey triggers panel.
    {
        const float rowH = 48.0f;
        const float ph = 64.0f + rowH * static_cast<float>(s_.triggers.customHotkeys.size()) + 54.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Свои горячие клавиши", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        for (size_t i = 0; i < s_.triggers.customHotkeys.size(); ++i) {
            const float ry = y + 42 + rowH * static_cast<float>(i);
            if (i < editCustomTriggers_.size()) {
                ui_->Edit(4000 + static_cast<int>(i) * 10, x + 20, ry, 230, L"Название", editCustomTriggers_[i].first, L"Момент");
                ui_->Edit(4001 + static_cast<int>(i) * 10, x + 270, ry, 190, L"Комбинация", editCustomTriggers_[i].second, L"Ctrl+Alt+F11");
            }
            const CustomTriggerHotkey& c = s_.triggers.customHotkeys[i];
            ui_->Text(x + 480, ry + 22, 170, 32, L"до " + std::to_wstring(c.preSeconds) + L" с / после " + std::to_wstring(c.postSeconds) + L" с", 12.0f,
                      DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (ui_->Button(7100 + static_cast<int>(i), x + w - 130, ry + 20, 110, 32, L"Удалить", ButtonStyle::Secondary)) removeCustom.push_back(static_cast<int>(i));
        }
        if (ui_->Button(7200, x + 20, y + ph - 48, 220, 34, L"Добавить триггер", ButtonStyle::Secondary)) {
            CustomTriggerHotkey c;
            c.name = "Момент";
            c.hotkey = "Ctrl+Alt+F11";
            c.preSeconds = s_.triggers.preSeconds;
            c.postSeconds = s_.triggers.postSeconds;
            c.enabled = true;
            s_.triggers.customHotkeys.push_back(c);
            SyncTextBuffersFromSettings();
            changed = true;
        }
        ui_->Text(x + 260, y + ph - 42, w - 280, 24, L"Комбинации проверяются на конфликты вместе с основными горячими клавишами.", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted,
                  DWRITE_TEXT_ALIGNMENT_LEADING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        y += ph + 16.0f;
    }

    if (!removeCustom.empty()) {
        for (auto it = removeCustom.rbegin(); it != removeCustom.rend(); ++it) {
            if (*it >= 0 && *it < static_cast<int>(s_.triggers.customHotkeys.size())) s_.triggers.customHotkeys.erase(s_.triggers.customHotkeys.begin() + *it);
        }
        SyncTextBuffersFromSettings();
        changed = true;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

// ---------------------------------------------------------------------------------------------
// Video page

void App::DrawVideoPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Видео", L"Кодек, разрешение, частота кадров, битрейт и параметры NVENC. Недоступные кодеки не предлагаются.");
    bool changed = false;
    const float inner = w - 40.0f;
    const NvencInfo& nv = core_.Hardware().nvenc;

    // Profile panel.
    {
        const float ph = 104.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Профиль", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        int idx = ProfileIndex(s_.profile);
        std::vector<std::wstring> opts = {kProfileNames[0], kProfileNames[1], kProfileNames[2], kProfileNames[3], kProfileNames[4]};
        const int before = idx;
        ui_->Segment(6002, x + 20, y + 42, inner, 36, opts, idx);
        if (idx != before) {
            sr::ApplyProfile(s_, WideToUtf8(kProfileKeys[idx]));
            changed = true;
        }
        y += ph + 16.0f;
    }

    // Codec panel (two columns).
    {
        const float ph = 388.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Параметры кодирования", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const float colW = (inner - 24.0f) * 0.5f;
        const float c1 = x + 20;
        const float c2 = x + 20 + colW + 24.0f;
        float row = y + 40.0f;

        // Codec.
        std::vector<VideoCodec> codecs;
        std::vector<std::wstring> codecNames;
        if (nv.h264) { codecs.push_back(VideoCodec::H264); codecNames.push_back(L"H.264 (AVC) — NVENC"); }
        if (nv.hevc) { codecs.push_back(VideoCodec::Hevc); codecNames.push_back(L"H.265 (HEVC) — NVENC"); }
        if (nv.av1) { codecs.push_back(VideoCodec::Av1); codecNames.push_back(L"AV1 — NVENC"); }
        if (codecNames.empty()) codecNames.push_back(L"NVENC недоступен");
        VideoCodec curCodec = VideoCodec::H264;
        VideoCodecFromString(s_.video.codec, curCodec);
        int cidx = 0;
        for (size_t i = 0; i < codecs.size(); ++i) {
            if (codecs[i] == curCodec) cidx = static_cast<int>(i);
        }
        if (!codecs.empty()) {
            s_.video.codec = VideoCodecName(codecs[cidx]);
            const int nsel = ui_->Combo(2004, c1, row, colW, L"Кодек", codecNames, cidx);
            if (nsel != cidx) {
                s_.video.codec = VideoCodecName(codecs[std::clamp(nsel, 0, static_cast<int>(codecs.size()) - 1)]);
                changed = true;
            }
        }
        // Rate control (right column).
        const std::vector<std::wstring> rcs = {L"CBR — постоянный битрейт", L"VBR — переменный битрейт", L"CQP — постоянное качество"};
        int rcur = s_.video.rateControl == "vbr" ? 1 : (s_.video.rateControl == "cqp" ? 2 : 0);
        const int rsel = ui_->Combo(2007, c2, row, colW, L"Управление битрейтом", rcs, rcur);
        if (rsel != rcur) {
            s_.video.rateControl = rsel == 1 ? "vbr" : (rsel == 2 ? "cqp" : "cbr");
            changed = true;
        }
        row += 66.0f;

        // Resolution.
        const std::vector<std::wstring> resOpts = {L"1280 × 720 (720p)", L"1920 × 1080 (1080p)", L"2560 × 1440 (1440p)", L"3840 × 2160 (2160p)",
                                                    L"Исходное разрешение экрана"};
        const int kRes[4][2] = {{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
        int resCur = 4;
        if (!s_.video.sourceResolution) {
            resCur = 1;
            for (int i = 0; i < 4; ++i) {
                if (s_.video.width == kRes[i][0] && s_.video.height == kRes[i][1]) resCur = i;
            }
        }
        const int resSel = ui_->Combo(2005, c1, row, colW, L"Разрешение", resOpts, resCur);
        if (resSel != resCur) {
            if (resSel >= 0 && resSel < 4) {
                s_.video.sourceResolution = false;
                s_.video.width = kRes[resSel][0];
                s_.video.height = kRes[resSel][1];
            } else {
                s_.video.sourceResolution = true;
            }
            changed = true;
        }
        // Preset.
        const std::vector<std::wstring> presets = {L"P1 — максимальная скорость", L"P2 — быстрый", L"P3 — выше скорости", L"P4 — сбалансированный",
                                                    L"P5 — выше качества", L"P6 — высокое качество", L"P7 — максимальное качество"};
        int pcur = 3;
        if (s_.video.encoderPreset.size() == 2 && s_.video.encoderPreset[0] == 'P' && s_.video.encoderPreset[1] >= '1' && s_.video.encoderPreset[1] <= '7')
            pcur = s_.video.encoderPreset[1] - '1';
        const int psel = ui_->Combo(2008, c2, row, colW, L"Пресет NVENC", presets, pcur);
        if (psel != pcur) {
            s_.video.encoderPreset = "P" + std::to_string(psel + 1);
            changed = true;
        }
        row += 66.0f;

        // FPS.
        const std::vector<std::wstring> fpsOpts = {L"24 кадр/с", L"30 кадр/с", L"60 кадр/с", L"90 кадр/с", L"120 кадр/с"};
        const int kFps[5] = {24, 30, 60, 90, 120};
        int fcur = 2;
        for (int i = 0; i < 5; ++i) {
            if (s_.video.fps == kFps[i]) fcur = i;
        }
        const int fsel = ui_->Combo(2006, c1, row, colW, L"Частота кадров", fpsOpts, fcur);
        if (fsel != fcur) {
            s_.video.fps = kFps[std::clamp(fsel, 0, 4)];
            changed = true;
        }
        // Keyframe interval.
        const std::vector<std::wstring> kiOpts = {L"1 секунда", L"2 секунды", L"3 секунды", L"5 секунд", L"10 секунд"};
        const int kKi[5] = {1, 2, 3, 5, 10};
        int kcur = 1;
        for (int i = 0; i < 5; ++i) {
            if (s_.video.keyframeIntervalSec == kKi[i]) kcur = i;
        }
        const int ksel = ui_->Combo(2009, c2, row, colW, L"Интервал ключевых кадров (GOP)", kiOpts, kcur);
        if (ksel != kcur) {
            s_.video.keyframeIntervalSec = kKi[std::clamp(ksel, 0, 4)];
            changed = true;
        }
        row += 66.0f;

        // Bitrate.
        const int br = ui_->Slider(1001, c1, row, colW, L"Битрейт видео", s_.video.bitrateMbps, 2, 150, L" Мбит/с");
        if (br != s_.video.bitrateMbps) {
            s_.video.bitrateMbps = br;
            changed = true;
        }
        if (s_.video.rateControl == "cqp") {
            const int cq = ui_->Slider(1002, c2, row, colW, L"Качество CQP (меньше = лучше)", s_.video.cq, 1, 51, L"");
            if (cq != s_.video.cq) {
                s_.video.cq = cq;
                changed = true;
            }
        }
        // Look-ahead row (below the two columns).
        const float ly = y + 40.0f + 66.0f * 3.0f + 54.0f;
        if (s_.video.rateControl == "cqp") {
            // CQ slider occupies the right column of row 4; look-ahead goes under it.
        }
        if (ui_->Toggle(14, x + 20, ly, inner, L"Look-ahead", L"Улучшает распределение битрейта, но повышает нагрузку и задержку. Для минимального влияния на игры оставьте выключенным.", s_.video.lookahead)) {
            s_.video.lookahead = !s_.video.lookahead;
            changed = true;
        }
        y += ph + 16.0f;
    }

    // Hardware info panel.
    {
        const float ph = 92.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Аппаратные возможности", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 44,
                  L"NVENC: " + std::wstring(nv.available ? L"доступен" : L"недоступен") + L" (API " + std::to_wstring(nv.apiMajor) + L"." + std::to_wstring(nv.apiMinor) +
                      L") · H.264: " + (nv.h264 ? L"да" : L"нет") + L" · H.265: " + (nv.hevc ? L"да" : L"нет") + L" · AV1: " + (nv.av1 ? L"да" : L"нет") +
                      L". Программное кодирование по умолчанию не используется; поддержка AMD AMF и Intel Quick Sync запланирована архитектурой.",
                  12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

// ---------------------------------------------------------------------------------------------
// Audio page

void App::DrawAudioPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Аудио", L"Системный звук, микрофон и звук отдельных приложений. Каждый источник — отдельная AAC-дорожка 48 кГц стерео.");
    bool changed = false;
    const float inner = w - 40.0f;

    // System audio.
    {
        const float ph = 148.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Системный звук", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(50, x + 20, y + 36, inner, L"Захватывать системный звук", L"WASAPI loopback устройства воспроизведения по умолчанию", s_.audio.systemEnabled)) {
            s_.audio.systemEnabled = !s_.audio.systemEnabled;
            changed = true;
        }
        const int g = ui_->Slider(1003, x + 20, y + 84, 420, L"Громкость", static_cast<int>(s_.audio.systemGain * 100.0f + 0.5f), 0, 200, L" %");
        if (g != static_cast<int>(s_.audio.systemGain * 100.0f + 0.5f)) {
            s_.audio.systemGain = static_cast<float>(g) / 100.0f;
            changed = true;
        }
        if (!state_.audio.systemActive && s_.audio.systemEnabled) {
            ui_->Text(x + 460, y + 90, w - 480, 20, L"Захват не активен (запустите запись или повторы)", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kWarning);
        } else {
            ui_->Text(x + 460, y + 90, w - 480, 20, state_.audio.systemActive ? L"Захват активен · -" + FormatStrW(L"%.1f дБ", -state_.audio.systemDb) : L"Выключено", 12.0f,
                      DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        }
        Meter(x + 20, y + 124, inner, state_.audio.systemDb);
        y += ph + 16.0f;
    }

    // Microphone.
    {
        const float ph = 226.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Микрофон", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(51, x + 20, y + 36, inner, L"Записывать микрофон", L"Отключение горячей клавишей; при смене устройства захват восстанавливается автоматически", s_.audio.micEnabled)) {
            s_.audio.micEnabled = !s_.audio.micEnabled;
            changed = true;
        }
        const auto& devs = core_.AudioDevices();
        std::vector<std::wstring> devOpts = {L"Устройство по умолчанию"};
        int dcur = 0;
        for (size_t i = 0; i < devs.size(); ++i) {
            devOpts.push_back(devs[i].name + (devs[i].isDefault ? L" (по умолчанию)" : L""));
        }
        const std::string curId = s_.audio.micDeviceId;
        if (!curId.empty()) {
            for (size_t i = 0; i < devs.size(); ++i) {
                if (WideToUtf8(devs[i].id) == curId) dcur = static_cast<int>(i) + 1;
            }
        }
        const int dsel = ui_->Combo(2010, x + 20, y + 88, 420, L"Устройство ввода", devOpts, dcur);
        if (dsel != dcur) {
            s_.audio.micDeviceId = dsel <= 0 ? std::string() : WideToUtf8(devs[std::min<size_t>(static_cast<size_t>(dsel - 1), devs.size() - 1)].id);
            changed = true;
        }
        const int g = ui_->Slider(1004, x + 460, y + 90, w - 480, L"Громкость микрофона", static_cast<int>(s_.audio.micGain * 100.0f + 0.5f), 0, 200, L" %");
        if (g != static_cast<int>(s_.audio.micGain * 100.0f + 0.5f)) {
            s_.audio.micGain = static_cast<float>(g) / 100.0f;
            changed = true;
        }
        if (ui_->Toggle(52, x + 20, y + 146, inner, L"Push-to-Talk", L"Микрофон передаёт звук только пока удерживается назначенная клавиша (настраивается на странице «Горячие клавиши»)", s_.audio.pushToTalk)) {
            s_.audio.pushToTalk = !s_.audio.pushToTalk;
            changed = true;
        }
        Meter(x + 20, y + 200, inner, state_.audio.micDb);
        y += ph + 16.0f;
    }

    // Application audio.
    {
        const float ph = 178.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Звук отдельных приложений", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(53, x + 20, y + 36, inner, L"Захватывать звук выбранного приложения", L"Windows 10 2004+ (process loopback). Если API недоступен, звук приложения остаётся в системной дорожке", s_.audio.appEnabled)) {
            s_.audio.appEnabled = !s_.audio.appEnabled;
            changed = true;
        }
        ui_->Edit(3006, x + 20, y + 92, 300, L"Имя процесса (например, chrome.exe)", editAppProcess_, L"chrome.exe");
        const int g = ui_->Slider(1005, x + 340, y + 90, w - 360, L"Громкость приложения", static_cast<int>(s_.audio.appGain * 100.0f + 0.5f), 0, 200, L" %");
        if (g != static_cast<int>(s_.audio.appGain * 100.0f + 0.5f)) {
            s_.audio.appGain = static_cast<float>(g) / 100.0f;
            changed = true;
        }
        Meter(x + 20, y + 152, inner, state_.audio.appDb);
        y += ph + 16.0f;
    }

    // Encoding.
    {
        const float ph = 110.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Кодирование звука", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const std::vector<std::wstring> brOpts = {L"128 кбит/с", L"160 кбит/с", L"192 кбит/с", L"256 кбит/с", L"320 кбит/с"};
        const int brVals[5] = {128, 160, 192, 256, 320};
        int bcur = 2;
        for (int i = 0; i < 5; ++i) {
            if (s_.audio.aacBitrateKbps == brVals[i]) bcur = i;
        }
        const int bsel = ui_->Combo(2011, x + 20, y + 44, 280, L"Битрейт AAC (на дорожку)", brOpts, bcur);
        if (bsel != bcur) {
            s_.audio.aacBitrateKbps = brVals[std::clamp(bsel, 0, 4)];
            changed = true;
        }
        ui_->Text(x + 330, y + 46, w - 350, 46,
                  L"AAC-LC (FFmpeg), 48 кГц, стерео. Дорожки: системный звук — №1, микрофон — №2, приложение — №3. Таймстемпы привязаны к общим часам QPC, синхронизация с видео сохраняется при паузах и смене устройств.",
                  12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

}  // namespace sr::ui

// Page rendering, part 2: Gallery, Hotkeys, Performance, Settings, About; text edit buffers.
#include "ui/App.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "storage/StorageManager.h"
#include "ui/MediaPlayer.h"
#include "triggers/ProcessWatcher.h"

#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <set>

namespace sr::ui {

void App::SyncTextBuffersFromSettings() {
    editSaveDir_ = Utf8ToWide(s_.recording.saveDir);
    editAppProcess_ = Utf8ToWide(s_.audio.appProcessName);
    editExternalName_ = Utf8ToWide(s_.triggers.externalEventName);
    editWatchFile_ = Utf8ToWide(s_.triggers.watchFile);
    editWatchPattern_ = Utf8ToWide(s_.triggers.watchPattern);
    editCustomTriggers_.clear();
    for (const auto& c : s_.triggers.customHotkeys) editCustomTriggers_.push_back({Utf8ToWide(c.name), Utf8ToWide(c.hotkey)});
    editAutoRules_.clear();
    for (const auto& r : s_.autoRules) editAutoRules_.push_back(Utf8ToWide(r.process));
    editNewAutoRule_.clear();
}

void App::CommitTextBuffers() {
    s_.recording.saveDir = WideToUtf8(editSaveDir_);
    s_.audio.appProcessName = WideToUtf8(editAppProcess_);
    s_.triggers.externalEventName = WideToUtf8(editExternalName_);
    if (Trim(s_.triggers.externalEventName).empty()) s_.triggers.externalEventName = "ScreenReplaySave";
    s_.triggers.watchFile = WideToUtf8(editWatchFile_);
    s_.triggers.watchPattern = WideToUtf8(editWatchPattern_);
    for (size_t i = 0; i < s_.triggers.customHotkeys.size() && i < editCustomTriggers_.size(); ++i) {
        s_.triggers.customHotkeys[i].name = WideToUtf8(editCustomTriggers_[i].first);
        if (Trim(s_.triggers.customHotkeys[i].name).empty()) s_.triggers.customHotkeys[i].name = "Момент";
        s_.triggers.customHotkeys[i].hotkey = WideToUtf8(editCustomTriggers_[i].second);
    }
    for (size_t i = 0; i < s_.autoRules.size() && i < editAutoRules_.size(); ++i) {
        s_.autoRules[i].process = Trim(WideToUtf8(editAutoRules_[i]));
    }
}

namespace {

void OpenFolderPath(const std::wstring& path) {
    EnsureDir(path);
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::wstring FormatClock(double seconds) {
    if (seconds < 0) seconds = 0;
    const int total = static_cast<int>(seconds + 0.5);
    return FormatStrW(L"%02d:%02d", total / 60, total % 60);
}

struct WindowProcess {
    std::string exe;     // lower-case executable name with .exe
    std::wstring title;  // first visible window title
};

// Collects distinct processes that own visible top-level windows (for the "add from running apps" picker).
std::vector<WindowProcess> ListWindowProcesses() {
    struct Collector {
        std::vector<WindowProcess> items;
        std::set<std::string> seen;
    } col;
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Collector*>(lp);
            if (!IsWindowVisible(h)) return TRUE;
            wchar_t title[256]{};
            if (GetWindowTextW(h, title, 256) == 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!pid) return TRUE;
            HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!proc) return TRUE;
            wchar_t path[MAX_PATH * 2]{};
            DWORD size = _countof(path);
            std::string exe;
            if (QueryFullProcessImageNameW(proc, 0, path, &size)) {
                exe = ToLowerAscii(WideToUtf8(FileNameOf(std::wstring(path, size))));
            }
            CloseHandle(proc);
            if (exe.empty() || exe == "screenreplay.exe" || exe == "explorer.exe" || exe == "applicationframehost.exe" || exe == "textinputhost.exe")
                return TRUE;
            if (c->seen.insert(exe).second) c->items.push_back({exe, title});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&col));
    std::sort(col.items.begin(), col.items.end(), [](const WindowProcess& a, const WindowProcess& b) { return _wcsicmp(a.title.c_str(), b.title.c_str()) < 0; });
    if (col.items.size() > 18) col.items.resize(18);
    return col.items;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Auto-start rules

void App::DrawAutoStartPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Автозапуск приложений", L"Автоматическое включение мгновенных повторов, когда запущена выбранная игра или программа");
    bool changed = false;
    std::vector<int> removeRules;
    const float inner = w - 40.0f;

    // Info / current status panel.
    {
        const float ph = 172.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Как это работает", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 92,
                  L"Когда процесс из списка запущен, ScreenReplay автоматически включает мгновенные повторы — сохраняйте моменты клавишей " +
                      Utf8ToWide(s_.hotkeys.saveReplay) +
                      L". После завершения процесса автоматика выключает буфер, но только если включала его сама: если вы включили или выключили "
                      L"повторы вручную, ваше решение имеет приоритет до завершения процесса. Процессы проверяются по списку Windows (Toolhelp32) "
                      L"раз в 2 секунды и только при наличии включённых правил; без внедрения в игру и без чтения её памяти.",
                  12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        const auto active = core_.ActiveAutoProcesses();
        std::wstring act = L"Сейчас по правилам запущено: ";
        if (active.empty()) {
            act += L"ничего";
        } else {
            for (size_t i = 0; i < active.size(); ++i) {
                if (i) act += L", ";
                act += Utf8ToWide(active[i]);
            }
        }
        act += state_.replayEnabled ? L" · буфер повторов включён" : L" · буфер повторов выключен";
        ui_->Text(x + 20, y + 138, inner, 22, act, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, active.empty() ? kTextMuted : kSuccess);
        y += ph + 16.0f;
    }

    // Rules list panel.
    {
        const float rowH = 52.0f;
        const float emptyGap = s_.autoRules.empty() ? 26.0f : 0.0f;
        const float ph = 76.0f + rowH * static_cast<float>(s_.autoRules.size()) + emptyGap + 116.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Правила", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (s_.autoRules.empty()) {
            ui_->Text(x + 20, y + 44, inner, 24, L"Правил пока нет — добавьте игру или приложение ниже.", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        }
        for (size_t i = 0; i < s_.autoRules.size(); ++i) {
            const float ry = y + 44.0f + rowH * static_cast<float>(i);
            AppAutoRule& r = s_.autoRules[i];
            if (i < editAutoRules_.size()) {
                if (ui_->Edit(4200 + static_cast<int>(i) * 10, x + 20, ry, 240, L"Процесс (имя .exe)", editAutoRules_[i], L"Cyberpunk2077.exe")) changed = true;
            }
            if (ui_->Toggle(4201 + static_cast<int>(i) * 10, x + 272, ry + 14, 160, L"Повторы", L"", r.enableReplay)) {
                r.enableReplay = !r.enableReplay;
                changed = true;
            }
            if (ui_->Toggle(4202 + static_cast<int>(i) * 10, x + 440, ry + 14, 150, L"Запись", L"", r.startRecording)) {
                r.startRecording = !r.startRecording;
                changed = true;
            }
            if (ui_->Toggle(4203 + static_cast<int>(i) * 10, x + 598, ry + 14, 150, L"Включено", L"", r.enabled)) {
                r.enabled = !r.enabled;
                changed = true;
            }
            if (ui_->Button(7800 + static_cast<int>(i), x + w - 140, ry + 12, 120, 32, L"Удалить", ButtonStyle::Secondary)) removeRules.push_back(static_cast<int>(i));
        }
        // Add controls.
        const float ay = y + 56.0f + rowH * static_cast<float>(s_.autoRules.size()) + emptyGap;
        ui_->Edit(3900, x + 20, ay, 300, L"Добавить процесс вручную (имя .exe)", editNewAutoRule_, L"Cyberpunk2077.exe");
        if (ui_->Button(7810, x + 332, ay + 20, 160, 32, L"Добавить правило", ButtonStyle::Primary)) {
            // The edit field may still have keyboard focus: take its current text and close editing so the
            // field is not repopulated after the rule is added.
            if (uiState_.activeEdit == 3900) {
                editNewAutoRule_ = uiState_.editBuffer;
                uiState_.activeEdit = -1;
                uiState_.editTarget = nullptr;
            }
            const std::wstring proc = Utf8ToWide(Trim(WideToUtf8(editNewAutoRule_)));
            if (!proc.empty()) {
                AppAutoRule r;
                r.process = WideToUtf8(proc);
                r.enableReplay = true;
                r.startRecording = false;
                r.enabled = true;
                s_.autoRules.push_back(r);
                SyncTextBuffersFromSettings();
                changed = true;
            }
        }
        // Picker from running windowed applications.
        const auto running = ListWindowProcesses();
        std::vector<std::wstring> opts;
        opts.push_back(L"— выберите запущенное приложение —");
        for (const auto& wp : running) opts.push_back(Utf8ToWide(wp.exe) + L"  ·  " + wp.title);
        const float ay2 = ay + 58.0f;
        const int sel = ui_->Combo(2900, x + 20, ay2, 464, L"…или добавить из запущенных приложений с окном", opts, 0);
        if (sel > 0 && sel <= static_cast<int>(running.size())) {
            AppAutoRule r;
            r.process = running[static_cast<size_t>(sel - 1)].exe;
            r.enableReplay = true;
            r.startRecording = false;
            r.enabled = true;
            s_.autoRules.push_back(r);
            SyncTextBuffersFromSettings();
            changed = true;
        }
        ui_->Text(x + 500, ay2 + 18, w - 520, 56,
                  L"Проверка идёт по имени процесса: указывайте .exe самой игры (лаунчеры Steam/Epic не нужны). Если запущено несколько правил, "
                  L"буфер выключится только после завершения последнего.",
                  11.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    if (!removeRules.empty()) {
        for (auto it = removeRules.rbegin(); it != removeRules.rend(); ++it) {
            if (*it >= 0 && *it < static_cast<int>(s_.autoRules.size())) s_.autoRules.erase(s_.autoRules.begin() + *it);
        }
        SyncTextBuffersFromSettings();
        changed = true;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

// ---------------------------------------------------------------------------------------------
// Gallery

void App::DrawGalleryPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Галерея записей", L"Сохранённые записи: просмотр, редактор клипа (обрезка и аннотации), быстрая обрезка, переименование и удаление");
    bool rescan = false;

    // Toolbar.
    {
        const float ph = 62.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        std::vector<std::wstring> sorts = {L"По дате", L"По размеру", L"По игре", L"По имени"};
        int sortIdx = std::clamp(gallerySort_, 0, 3);
        if (ui_->Segment(6100, x + 20, y + 13, 380, 36, sorts, sortIdx)) {
            gallerySort_ = sortIdx;
            rescan = true;
        }
        if (ui_->Button(7400, x + 412, y + 13, 110, 36, L"Обновить", ButtonStyle::Secondary)) rescan = true;
        uint64_t totalBytes = 0;
        for (const auto& it : galleryItems_) totalBytes += it.sizeBytes;
        ui_->Text(x + 540, y + 13, w - 560, 36, L"Найдено: " + std::to_wstring(galleryItems_.size()) + L" · " + FormatStrW(L"%.2f ГБ", totalBytes / 1073741824.0),
                  12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_TRAILING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        y += ph + 14.0f;
    }

    const float gap = 16.0f;
    const float listW = (w - gap) * 0.52f;
    const float detW = w - listW - gap;
    const float listH = 640.0f;
    const float rowH = 76.0f;
    const float detX = x + listW + gap;

    // List.
    ui_->Panel(x, y, listW, listH, kPanel, kBorder, 12.0f);
    const float contentH = static_cast<float>(galleryItems_.size()) * rowH + 16.0f;
    galleryScroll_ = std::clamp(galleryScroll_, 0.0f, std::max(0.0f, contentH - listH));
    galleryListRect_ = D2D1::RectF(x, y - pageScroll_[static_cast<int>(Page::Gallery)], x + listW, y + listH - pageScroll_[static_cast<int>(Page::Gallery)]);
    ui_->PushClip(x + 2, y + 2, listW - 4, listH - 4);
    if (galleryItems_.empty()) {
        ui_->Text(x + 20, y + 40, listW - 40, 60, L"Записей пока нет. Нажмите «Начать запись» на главной странице или сохраните мгновенный повтор (Alt+F10).", 13.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    }
    for (size_t i = 0; i < galleryItems_.size(); ++i) {
        const GalleryItem& it = galleryItems_[i];
        const float ry = y + 8.0f - galleryScroll_ + rowH * static_cast<float>(i);
        if (ry + rowH < y || ry > y + listH) continue;  // cull off-screen rows (and avoid generating hidden thumbnails)
        const bool sel = static_cast<int>(i) == gallerySelected_;
        const bool hov = ui_->Hover(x + 6, ry, listW - 12, rowH - 4);
        if (sel) ui_->FillRect(x + 6, ry, listW - 12, rowH - 4, kNavActive, 8.0f);
        else if (hov) ui_->FillRect(x + 6, ry, listW - 12, rowH - 4, kPanelAlt, 8.0f);
        // Thumbnail (generated on demand and cached).
        const float tw = 96.0f, th = 54.0f;
        const float tx = x + 14, ty = ry + (rowH - 4 - th) * 0.5f;
        ui_->FillRect(tx, ty, tw, th, Rgb(10, 12, 16), 5.0f);
        if (const std::wstring thumb = core_.Gallery().Thumbnail(it, 320); !thumb.empty()) {
            if (ID2D1Bitmap* bmp = ThumbBitmap(thumb)) ui_->DrawImage(bmp, tx, ty, tw, th);
        }
        ui_->Text(tx + tw + 12, ry + 10, listW - (tx - x) - tw - 24, 22, it.fileName, 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        std::wstring meta = (it.game.empty() ? std::wstring(L"Без игры") : it.game) + L" · " + FormatClock(it.durationSec) + L" · " + FormatStrW(L"%.1f МБ", it.sizeBytes / 1048576.0);
        if (it.width > 0) meta += FormatStrW(L" · %dx%d", it.width, it.height);
        ui_->Text(tx + tw + 12, ry + 34, listW - (tx - x) - tw - 24, 20, meta, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        if (ui_->ClickRect(x + 6, ry, listW - 12, rowH - 4)) {
            gallerySelected_ = static_cast<int>(i);
            if (gallerySelectedPath_ != it.path) {
                gallerySelectedPath_ = it.path;
                std::wstring stem = it.fileName;
                const size_t dot = stem.find_last_of(L'.');
                if (dot != std::wstring::npos) stem = stem.substr(0, dot);
                galleryRename_ = stem;
                galleryTrimStart_ = L"0";
                galleryTrimEnd_ = FormatStrW(L"%.1f", std::max(0.0, it.durationSec - 0.1));
            }
        }
    }
    ui_->PopClip();

    // Details.
    ui_->Panel(detX, y, detW, listH, kPanel, kBorder, 12.0f);
    if (gallerySelected_ >= 0 && gallerySelected_ < static_cast<int>(galleryItems_.size())) {
        const GalleryItem& it = galleryItems_[gallerySelected_];
        const float ix = detX + 18, iw = detW - 36;
        float dy = y + 16;
        const float tw = iw, th = iw * 9.0f / 16.0f;
        ui_->FillRect(ix, dy, tw, th, Rgb(10, 12, 16), 8.0f);
        if (const std::wstring thumb = core_.Gallery().Thumbnail(it, 480); !thumb.empty()) {
            if (ID2D1Bitmap* bmp = ThumbBitmap(thumb)) ui_->DrawImage(bmp, ix, dy, tw, th);
        }
        ui_->Text(ix, dy + th + 8, iw, 40, it.fileName, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        dy += th + 52;
        std::wstring meta = L"Игра: " + (it.game.empty() ? std::wstring(L"—") : it.game) + L" · " + FormatClock(it.durationSec) + L" · " +
                            FormatStrW(L"%.2f МБ", it.sizeBytes / 1048576.0);
        if (it.width > 0) meta += FormatStrW(L" · %dx%d", it.width, it.height);
        if (!it.videoCodec.empty()) meta += L" · " + it.videoCodec;
        meta += L" · аудиодорожек: " + std::to_wstring(it.audioTracks);
        ui_->Text(ix, dy, iw, 20, meta, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        dy += 20;
        ui_->Text(ix, dy, iw, 18, it.path, 11.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        dy += 30;
        const float bw3 = (iw - 16) / 3.0f;
        if (ui_->Button(7410, ix, dy, bw3, 34, L"Воспроизвести", ButtonStyle::Primary)) {
            std::wstring err;
            if (!OpenMediaPlayer(hwnd_, it.path, it.fileName, &err)) {
                if (!GalleryManager::OpenInPlayer(it.path, &err)) SetStatus(err, true);
            }
        }
        if (ui_->Button(7411, ix + bw3 + 8, dy, bw3, 34, L"Показать в папке", ButtonStyle::Secondary)) GalleryManager::RevealInExplorer(it.path);
        bool deleted = false;
        if (ui_->Button(7412, ix + (bw3 + 8) * 2, dy, bw3, 34, L"Удалить", ButtonStyle::Danger)) {
            if (uiState_.activeEdit != -1) uiState_.activeEdit = -1;
            std::wstring err;
            if (core_.Gallery().Delete(it.path, &err)) {
                SetStatus(L"Удалено: " + it.fileName, false);
                gallerySelectedPath_.clear();
                deleted = true;
            } else {
                SetStatus(L"Удаление: " + err, true);
            }
        }
        if (!deleted) {
            dy += 46;
            if (ui_->Button(7409, ix, dy, iw, 34, L"Редактировать клип (точная обрезка и аннотации)", ButtonStyle::Primary)) {
                if (uiState_.activeEdit != -1) {
                    uiState_.activeEdit = -1;
                    uiState_.editTarget = nullptr;
                }
                OpenEditor(it.path);
                SetPage(Page::Editor);
                return;
            }
            dy += 48;
            ui_->Edit(3100, ix, dy, iw - 150, L"Новое имя файла (без расширения)", galleryRename_, L"имя");
            if (ui_->Button(7413, ix + iw - 140, dy + 20, 140, 32, L"Переименовать", ButtonStyle::Secondary)) {
                if (uiState_.activeEdit == 3100) galleryRename_ = uiState_.editBuffer;
                uiState_.activeEdit = -1;
                uiState_.editTarget = nullptr;
                std::wstring newPath, err;
                if (core_.Gallery().Rename(it.path, galleryRename_, &newPath, &err)) {
                    SetStatus(L"Переименовано: " + FileNameOf(newPath), false);
                    gallerySelectedPath_ = newPath;
                    rescan = true;
                } else {
                    SetStatus(L"Переименование: " + err, true);
                }
            }
            dy += 74;
            ui_->Text(ix, dy, iw, 18, L"Быстрая обрезка без перекодирования (по ключевым кадрам)", 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
            dy += 24;
            const float ew = 110.0f;
            ui_->Edit(3101, ix, dy, ew, L"Начало, с", galleryTrimStart_, L"0");
            ui_->Edit(3102, ix + ew + 12, dy, ew, L"Конец, с", galleryTrimEnd_, L"10");
            if (ui_->Button(7414, ix + (ew + 12) * 2, dy + 20, iw - (ew + 12) * 2, 32, L"Обрезать", ButtonStyle::Secondary)) {
                if (uiState_.activeEdit == 3101) galleryTrimStart_ = uiState_.editBuffer;
                if (uiState_.activeEdit == 3102) galleryTrimEnd_ = uiState_.editBuffer;
                uiState_.activeEdit = -1;
                uiState_.editTarget = nullptr;
                const double start = std::atof(WideToUtf8(galleryTrimStart_).c_str());
                const double end = std::atof(WideToUtf8(galleryTrimEnd_).c_str());
                std::wstring outPath, err;
                if (core_.Gallery().Trim(it.path, start, end, &outPath, &err)) {
                    SetStatus(L"Сохранена обрезанная копия: " + FileNameOf(outPath), false);
                    gallerySelectedPath_ = outPath;
                    rescan = true;
                } else {
                    SetStatus(L"Обрезка: " + err, true);
                }
            }
        }
    } else {
        ui_->Text(detX + 20, y + 60, detW - 40, 60, L"Выберите запись в списке, чтобы посмотреть детали, воспроизвести или обрезать её.", 13.0f, DWRITE_FONT_WEIGHT_NORMAL,
                  kTextMuted, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    }
    y += listH + 16.0f;
    Track(y);
    if (rescan) {
        const std::wstring keep = gallerySelectedPath_;
        RefreshGallery();
        if (!keep.empty()) {
            for (size_t i = 0; i < galleryItems_.size(); ++i) {
                if (_wcsicmp(galleryItems_[i].path.c_str(), keep.c_str()) == 0) {
                    gallerySelected_ = static_cast<int>(i);
                    gallerySelectedPath_ = galleryItems_[i].path;
                    std::wstring stem = galleryItems_[i].fileName;
                    const size_t dot = stem.find_last_of(L'.');
                    if (dot != std::wstring::npos) stem = stem.substr(0, dot);
                    galleryRename_ = stem;
                    galleryTrimStart_ = L"0";
                    galleryTrimEnd_ = FormatStrW(L"%.1f", std::max(0.0, galleryItems_[i].durationSec - 0.1));
                    break;
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Hotkeys

void App::DrawHotkeysPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Горячие клавиши", L"Глобальные комбинации работают в играх и на рабочем столе. Все комбинации можно изменить.");
    const float inner = w - 40.0f;
    auto bindings = HotkeyBindings(s_);
    const std::wstring hkWarn = core_.HotkeyWarnings();

    {
        const float rowH = 50.0f;
        const float ph = 66.0f + rowH * static_cast<float>(bindings.size()) + 56.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Комбинации", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        for (size_t i = 0; i < bindings.size(); ++i) {
            const float ry = y + 44.0f + rowH * static_cast<float>(i);
            const HotkeyBinding& b = bindings[i];
            ui_->Text(x + 20, ry, w - 380, 36, Utf8ToWide(b.label), 14.0f, DWRITE_FONT_WEIGHT_NORMAL, kText, DWRITE_TEXT_ALIGNMENT_LEADING, false,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const float bx = x + w - 340, bw = 200, bh = 34;
            const bool cap = capturingHotkey_ == static_cast<int>(i);
            ui_->FillRect(bx, ry + 1, bw, bh, cap ? Rgb(21, 26, 36) : kPanelAlt, 8.0f);
            ui_->StrokeRect(bx, ry + 1, bw, bh, cap ? kAccent : kBorderLight, 8.0f);
            const std::wstring shown = cap ? L"Нажмите клавиши…" : (b.combo.empty() ? std::wstring(L"не назначено") : Utf8ToWide(NormalizeHotkey(b.combo)));
            ui_->Text(bx, ry + 1, bw, bh, shown, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, cap ? Rgb(130, 175, 255) : (b.combo.empty() ? kTextMuted : kText),
                      DWRITE_TEXT_ALIGNMENT_CENTER, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (ui_->Button(7300 + static_cast<int>(i), x + w - 130, ry + 1, 110, bh, cap ? L"Отмена" : L"Изменить", ButtonStyle::Secondary)) {
                if (cap) {
                    capturingHotkey_ = -1;
                    SetStatus(L"Назначение комбинации отменено", false);
                } else {
                    capturingHotkey_ = static_cast<int>(i);
                    uiState_.activeEdit = -1;
                    uiState_.openCombo = -1;
                    SetStatus(L"Нажмите желаемую комбинацию клавиш. Esc — отмена.", false);
                }
            }
            if (cap) {
                ui_->Text(x + 20, ry + bh + 2, w - 380, 18, L"Ожидание ввода: нажмите клавишу (можно с Ctrl / Alt / Shift / Win)", 11.5f, DWRITE_FONT_WEIGHT_NORMAL,
                          Rgb(130, 175, 255));
            }
        }
        y += ph + 16.0f;
    }

    {
        const float ph = hkWarn.empty() ? 142.0f : 244.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Проверка конфликтов", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 74,
                  L"Ошибки синтаксиса и повторы среди действий ScreenReplay (включая пользовательские триггеры) отклоняют изменение целиком. "
                  L"Если комбинацию уже занимает другая программа (например, NVIDIA App / GeForce Experience: Alt+F9, Alt+F10), настройки всё равно сохраняются, а свободные комбинации продолжают работать; занятая комбинация не регистрируется — переназначьте её. "
                  L"Для обычных клавиш (A–Z, цифры) обязателен модификатор; функциональные клавиши F1–F12 можно назначать отдельно.",
                  11.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (!hkWarn.empty()) {
            ui_->Text(x + 20, y + 122, inner, 68,
                      L"Сейчас не работают (заняты другими программами): " + hkWarn + L". Переназначьте их вручную или нажмите кнопку ниже — свободные комбинации будут подобраны автоматически.",
                      12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kWarning, DWRITE_TEXT_ALIGNMENT_LEADING, true);
            if (ui_->Button(7360, x + 20, y + 198, 340, 34, L"Подобрать свободные комбинации", ButtonStyle::Primary)) {
                auto bs = HotkeyBindings(s_);
                static const wchar_t* kCandidates[] = {
                    L"Ctrl+Alt+F9", L"Ctrl+Alt+F10", L"Ctrl+Alt+F8", L"Ctrl+Alt+F7", L"Ctrl+Alt+F6", L"Ctrl+Alt+F12",
                    L"Ctrl+Shift+F9", L"Ctrl+Shift+F10", L"Ctrl+Shift+F8", L"Ctrl+Shift+F7", L"Ctrl+Shift+F6", L"Ctrl+Shift+F12",
                    L"Alt+Shift+F9", L"Alt+Shift+F10", L"Alt+Shift+F8", L"Alt+Shift+F7", L"Alt+Shift+F6", L"Alt+Shift+F12",
                };
                std::set<std::string> used;
                for (const auto& b : bs) if (!b.combo.empty()) used.insert(NormalizeHotkey(b.combo));
                for (size_t i = 0; i < bs.size() && i < 6; ++i) {
                    auto& b = bs[i];
                    if (b.combo.empty()) continue;
                    std::string e;
                    if (core_.Hotkeys().Validate(b.combo, static_cast<int>(i) + 1, &e)) continue;  // already registered or free
                    for (const wchar_t* candW : kCandidates) {
                        const std::string cand = NormalizeHotkey(WideToUtf8(candW));
                        if (used.count(cand) != 0) continue;
                        if (core_.Hotkeys().Validate(cand, 1000 + static_cast<int>(i), &e)) {
                            *b.target = cand;
                            used.insert(cand);
                            break;
                        }
                    }
                }
                ApplyCurrentSettings();
            }
        }
        y += ph + 16.0f;
    }
    Track(y);
}

// ---------------------------------------------------------------------------------------------
// Performance

void App::DrawPerformancePage(float x, float y, float w) {
    PageHeader(x, y, w, L"Производительность", L"Показатели обновляются раз в секунду и только при открытом окне; в трее фоновые измерения не выполняются.");
    bool changed = false;
    const float inner = w - 40.0f;

    {
        const float ph = 348.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Текущие показатели", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const float tg = 12.0f;
        const float tw = (w - 40.0f - 3.0f * tg) / 4.0f;
        const float th = 86.0f;
        const float ty0 = y + 40.0f;
        const std::wstring modeName = state_.replayMode == ReplayStorageMode::Ram ? L"RAM" : L"SSD";
        Tile(x + 20 + (tw + tg) * 0, ty0, tw, th, L"CPU (система)", FormatStrW(L"%.1f%%", perf_.cpuSystemPercent), FormatStrW(L"Процесс: %.1f%%", perf_.cpuProcessPercent));
        Tile(x + 20 + (tw + tg) * 1, ty0, tw, th, L"Память процесса", FormatStrW(L"%.0f МБ", perf_.processRamMB), FormatStrW(L"Всего RAM: %.1f ГБ", perf_.ramTotalMB / 1024.0));
        Tile(x + 20 + (tw + tg) * 2, ty0, tw, th, L"GPU VideoEncode (процесс)", FormatStrW(L"%.1f%%", perf_.gpuEncodePercent), FormatStrW(L"Все движки GPU: %.1f%%", perf_.gpuTotalPercent));
        Tile(x + 20 + (tw + tg) * 3, ty0, tw, th, L"Кодирование", FormatStrW(L"%.1f кадр/с", state_.encodeFps), FormatStrW(L"%.1f Мбит/с", state_.bitrateKbps / 1000.0));
        Tile(x + 20 + (tw + tg) * 0, ty0 + th + tg, tw, th, L"Пропущенные кадры", std::to_wstring(state_.droppedFrames + static_cast<int64_t>(state_.recordingDropped)),
             L"кодировщик: " + std::to_wstring(state_.droppedFrames));
        Tile(x + 20 + (tw + tg) * 1, ty0 + th + tg, tw, th, L"Буфер мгновенных повторов",
             state_.replayEnabled ? FormatStrW(L"%.1f МБ", state_.replayBytes / 1048576.0) : std::wstring(L"выкл"),
             state_.replayEnabled ? (modeName + L" · " + FormatDurationHms(state_.replaySpanUs / 1000)) : L"");
        Tile(x + 20 + (tw + tg) * 2, ty0 + th + tg, tw, th, L"Свободно на диске", FormatStrW(L"%.1f ГБ", perf_.diskFreeBytes / 1073741824.0),
             FormatStrW(L"%.1f%% тома", perf_.diskFreePercent));
        Tile(x + 20 + (tw + tg) * 3, ty0 + th + tg, tw, th, L"Пресет NVENC · средний QP",
             state_.activePreset.empty() ? std::wstring(Utf8ToWide(s_.video.encoderPreset)) : Utf8ToWide(state_.activePreset),
             (state_.adaptiveLevel > 0 ? FormatStrW(L"адаптивно ускорен (+%d) · QP %d", state_.adaptiveLevel, state_.avgQp)
                                       : FormatStrW(L"QP %d · очередь %d", state_.avgQp, s_.performance.maxQueuePackets)));
        const float ty2 = ty0 + (th + tg) * 2;
        Tile(x + 20 + (tw + tg) * 0, ty2, tw, th, L"GPU (NVML)",
             perf_.gpuTempC > 0.0 ? FormatStrW(L"%.0f °C", perf_.gpuTempC) : std::wstring(L"нет данных"),
             perf_.gpuClockMHz > 0.0 ? FormatStrW(L"%d МГц · загрузка %.0f%%", static_cast<int>(perf_.gpuClockMHz), perf_.gpuBusyPercent) : L"nvml.dll недоступен");
        Tile(x + 20 + (tw + tg) * 1, ty2, tw, th, L"Задержка кодирования",
             state_.pipelineRunning ? FormatStrW(L"%.2f мс", state_.encodeLatencyMs) : std::wstring(L"—"),
             L"курсор + конвертация + NVENC");
        Tile(x + 20 + (tw + tg) * 2, ty2, tw, th, L"Потоков GPU-кодирования", state_.pipelineRunning ? L"активно" : L"нет",
             L"среднее за 1 с");
        Tile(x + 20 + (tw + tg) * 3, ty2, tw, th, L"RAM процесса / система", FormatStrW(L"%.1f ГБ", perf_.ramUsedMB / 1024.0),
             FormatStrW(L"процесс: %.0f МБ", perf_.processRamMB));
        y += ph + 16.0f;
    }

    {
        const float ph = 166.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Графики за последние 2 минуты", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const float gw = (w - 40.0f - 3.0f * 12.0f) / 4.0f;
        const float gh = 98.0f;
        auto graph = [&](int idx, const wchar_t* title, const std::vector<float>& hist, const std::wstring& cur, uint32_t color, float minMax) {
            const float gx = x + 20.0f + (gw + 12.0f) * idx, gy = y + 42.0f;
            ui_->FillRect(gx, gy, gw, gh, Rgb(18, 21, 28), 8.0f);
            ui_->Text(gx + 10, gy + 6, gw - 20, 16, title, 11.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
            ui_->Text(gx + 10, gy + 6, gw - 20, 16, cur, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText, DWRITE_TEXT_ALIGNMENT_TRAILING);
            float maxV = minMax;
            for (float v : hist) maxV = std::max(maxV, v);
            const float baseY = gy + gh - 8.0f, topY = gy + 26.0f, hgt = baseY - topY;
            ui_->FillRect(gx + 8, baseY, gw - 16, 1.0f, kBorder);
            if (hist.size() < 2) return;
            const float dx = (gw - 16.0f) / 119.0f;
            for (size_t i = 1; i < hist.size(); ++i) {
                const float x0 = gx + 8.0f + dx * static_cast<float>(i - 1 + (120 - hist.size()));
                const float x1 = x0 + dx;
                const float y0 = baseY - hgt * std::clamp(hist[i - 1] / maxV, 0.0f, 1.0f);
                const float y1 = baseY - hgt * std::clamp(hist[i] / maxV, 0.0f, 1.0f);
                ui_->Line(x0, y0, x1, y1, color, 1.6f);
            }
        };
        graph(0, L"FPS кодирования", perfHistFps_, FormatStrW(L"%.1f", state_.encodeFps), kSuccess, 60.0f);
        graph(1, L"Задержка кодирования, мс", perfHistLatency_, FormatStrW(L"%.2f", state_.encodeLatencyMs), kAccentHover, 5.0f);
        graph(2, L"GPU VideoEncode (процесс), %", perfHistGpu_, FormatStrW(L"%.1f%%", perf_.gpuEncodePercent), kWarning, 10.0f);
        graph(3, L"CPU процесса, %", perfHistCpu_, FormatStrW(L"%.1f%%", perf_.cpuProcessPercent), kAccent, 10.0f);
        y += ph + 16.0f;
    }

    {
        const float ph = 158.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Целевые показатели (RTX 3070, 1080p 60 кадр/с, H.264 20 Мбит/с)", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 104,
                  L"Простой (в трее): CPU < 0,5 %, RAM до 50 МБ. Запись: CPU желательно до 2 % (один поток захвата/кодирования и один поток аудио), RAM без буфера повторов до 100 МБ, "
                  L"снижение FPS в играх 1–3 %, без заметного ухудшения 1% Low. Кадры не копируются в оперативную память на пути захват → конвертация → NVENC; буфер повтора хранит "
                  L"уже закодированные пакеты. Фактические замеры на конкретной машине приведены в docs/PERFORMANCE.md.",
                  12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }

    {
        const float ph = 170.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Настройки производительности", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(60, x + 20, y + 38, inner - 320, L"Автоматически снижать нагрузку при перегрузке системы",
                        L"Адаптивный режим: если за 5 с пропущено ≥ 3 % кадров (минимум 3), пресет NVENC временно ускоряется на шаг (например, P4 → P3), до трёх шагов; после 30 с без пропусков восстанавливается. Запись и повторы не прерываются", s_.performance.adaptive)) {
            s_.performance.adaptive = !s_.performance.adaptive;
            changed = true;
        }
        const std::vector<std::wstring> qOpts = {L"128 пакетов", L"256 пакетов", L"512 пакетов (по умолчанию)", L"1024 пакета"};
        const int qVals[4] = {128, 256, 512, 1024};
        int qcur = 2;
        for (int i = 0; i < 4; ++i) {
            if (s_.performance.maxQueuePackets == qVals[i]) qcur = i;
        }
        const int qsel = ui_->Combo(2012, x + w - 300, y + 44, 280, L"Ограниченная очередь пакетов записи", qOpts, qcur);
        if (qsel != qcur) {
            s_.performance.maxQueuePackets = qVals[std::clamp(qsel, 0, 3)];
            changed = true;
        }
        ui_->Text(x + 20, y + 116, inner, 40, L"При переполнении очереди записи видео кадры пропускаются до следующего ключевого кадра (без «догоняющей» нагрузки на игру); аудио и буфер повторов продолжают работать.", 12.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    Track(y);
    if (changed) ApplyCurrentSettings();
}

// ---------------------------------------------------------------------------------------------
// Settings

void App::DrawSettingsPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Настройки", L"Общие параметры приложения, автозапуск, папки и сброс настроек");
    bool changed = false;
    bool resetRequested = false;
    const float inner = w - 40.0f;

    {
        const float ph = 318.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Общие", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Toggle(70, x + 20, y + 38, inner, L"Запускать вместе с Windows", L"Автозапуск через HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run (--minimized)", s_.general.autoStart)) {
            s_.general.autoStart = !s_.general.autoStart;
            changed = true;
        }
        if (ui_->Toggle(71, x + 20, y + 88, inner, L"Запускать свёрнутым в системный трей", L"Окно не показывается при старте, запись и горячие клавиши работают", s_.general.startMinimized)) {
            s_.general.startMinimized = !s_.general.startMinimized;
            changed = true;
        }
        if (ui_->Toggle(72, x + 20, y + 138, inner, L"Закрытие окна сворачивает в трей", L"Полное завершение фоновых процессов — только через «Выход» в меню трея", s_.general.closeToTray)) {
            s_.general.closeToTray = !s_.general.closeToTray;
            changed = true;
        }
        if (ui_->Toggle(73, x + 20, y + 188, inner, L"Включать мгновенные повторы при запуске", L"Буфер начнёт заполняться сразу после старта приложения", s_.general.startReplayOnLaunch)) {
            s_.general.startReplayOnLaunch = !s_.general.startReplayOnLaunch;
            changed = true;
        }
        const int langCur = s_.general.uiLanguage == "en" ? 1 : 0;
        const int langNew = ui_->Combo(75, x + 20, y + 244, 320, L"Язык интерфейса", {L"Русский", L"English"}, langCur);
        if (langNew != langCur && (langNew == 0 || langNew == 1)) {
            s_.general.uiLanguage = langNew == 1 ? "en" : "ru";
            changed = true;
        }
        y += ph + 16.0f;
    }

    {
        const float ph = 182.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Папки", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 20, L"Записи и повторы: " + StorageManager::ResolveSaveDir(s_), 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        ui_->Text(x + 20, y + 62, inner, 20, L"Настройки и журналы: " + DefaultDataDir(), 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        const float bw = (inner - 24.0f) / 3.0f;
        if (ui_->Button(7501, x + 20, y + 92, bw, 32, L"Открыть записи", ButtonStyle::Secondary)) OpenFolderPath(StorageManager::ResolveSaveDir(s_));
        if (ui_->Button(7502, x + 20 + bw + 12, y + 92, bw, 32, L"Открыть логи", ButtonStyle::Secondary)) OpenFolderPath(JoinPath(DefaultDataDir(), L"logs"));
        if (ui_->Button(7503, x + 20 + (bw + 12) * 2, y + 92, bw, 32, L"Открыть папку настроек", ButtonStyle::Secondary)) OpenFolderPath(DefaultDataDir());
        if (ui_->Button(7504, x + 20, y + 136, 360, 32, L"Изменить папку записей и повторов…", ButtonStyle::Primary)) {
            if (uiState_.activeEdit != -1) {
                uiState_.activeEdit = -1;
                uiState_.editTarget = nullptr;
            }
            std::wstring picked;
            if (BrowseForFolderDialog(hwnd_, StorageManager::ResolveSaveDir(s_), picked)) {
                editSaveDir_ = picked;
                s_.recording.saveDir = WideToUtf8(picked);
                ApplyCurrentSettings();
                SetStatus(L"Папка записей и повторов изменена: " + StorageManager::ResolveSaveDir(s_), false);
            }
        }
        ui_->Text(x + 396, y + 136, inner - 396, 34, L"Одна папка для обычных записей и всех повторов. Если поле пустое — используется Videos\\ScreenReplay.", 11.5f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }

    {
        const float ph = 206.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        const UpdateStatus ust = core_.Updates().Status();
        const bool portable = FileExists(JoinPath(ExeDir(), L"portable.flag"));
        const bool busy = ust.phase == UpdatePhase::Checking || ust.phase == UpdatePhase::Downloading;
        ui_->Text(x + 20, y + 12, inner - 300, 20, L"Обновления", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + w - 320, y + 12, 300, 20, L"Текущая версия: " SR_VERSION_W, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted,
                  DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (ui_->Toggle(74, x + 20, y + 38, inner, L"Проверять обновления автоматически",
                        L"Раз в сутки проверять GitHub Releases и заранее скачивать обновление (SHA-256 проверяется, установка — по кнопке)", s_.general.autoUpdate)) {
            s_.general.autoUpdate = !s_.general.autoUpdate;
            changed = true;
        }
        std::wstring status = ust.message;
        if (status.empty()) {
            status = s_.general.autoUpdate ? L"Автопроверка включена: первая проверка примерно через 15 секунд после запуска, затем раз в 24 часа."
                                           : L"Автопроверка выключена. Можно проверить обновления вручную.";
        }
        if (ust.phase == UpdatePhase::ReadyToInstall && !ust.info.notes.empty()) {
            std::wstring notes = Utf8ToWide(ust.info.notes);
            const size_t nl = notes.find(L'\n');
            if (nl != std::wstring::npos) notes.resize(nl);
            if (!notes.empty()) status += L" " + notes;
        }
        const uint32_t statusColor = ust.phase == UpdatePhase::Error ? kWarning : (ust.phase == UpdatePhase::UpToDate ? kSuccess : kTextSecondary);
        ui_->Text(x + 20, y + 92, inner - 390, 56, status, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, statusColor, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (ust.phase == UpdatePhase::Downloading) {
            ui_->Progress(x + 20, y + 156, 280, 8, static_cast<float>(std::clamp(ust.progress, 0.0, 1.0)), kAccent);
        }
        float bx = x + w - 380;
        if (ui_->Button(7520, bx, y + 104, 172, 34, ust.phase == UpdatePhase::Checking ? L"Проверка…" : L"Проверить обновления", ButtonStyle::Secondary,
                        !busy)) {
            core_.Updates().CheckNow(portable);
        }
        bx += 180;
        if (ust.phase == UpdatePhase::ReadyToInstall) {
            if (!portable && !ust.portableAsset) {
                if (ui_->Button(7521, bx, y + 104, 196, 34, L"Установить и перезапустить", ButtonStyle::Primary)) {
                    std::wstring reason;
                    if (core_.Updates().InstallAndRestart(&reason)) {
                        if (hwnd_) PostMessageW(hwnd_, WM_APP_EXIT, 0, 0);
                    } else {
                        SetStatus(reason.empty() ? L"Не удалось запустить установщик обновления" : reason, true);
                    }
                }
            } else {
                if (ui_->Button(7521, bx, y + 104, 196, 34, L"Открыть папку с обновлением", ButtonStyle::Primary)) {
                    if (!ust.downloadedPath.empty()) GalleryManager::RevealInExplorer(ust.downloadedPath);
                }
            }
        } else if (ust.phase == UpdatePhase::Downloading) {
            if (ui_->Button(7522, bx, y + 104, 196, 34, L"Отменить загрузку", ButtonStyle::Secondary)) core_.Updates().CancelDownload();
        } else if (ust.phase == UpdatePhase::Available) {
            if (ui_->Button(7521, bx, y + 104, 196, 34, L"Скачать обновление", ButtonStyle::Primary)) core_.Updates().DownloadAsync(portable);
        } else if (ust.phase == UpdatePhase::Error && !ust.info.assetUrl.empty()) {
            if (ui_->Button(7521, bx, y + 104, 196, 34, L"Повторить загрузку", ButtonStyle::Secondary)) core_.Updates().DownloadAsync(portable);
        }
        if (ust.phase == UpdatePhase::ReadyToInstall && portable) {
            ui_->Text(x + 20, y + 176, inner, 20, L"Портативная версия: распакуйте скачанный архив и замените файлы программы вручную.", 11.5f,
                      DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        } else if (ust.phase == UpdatePhase::ReadyToInstall && !ust.portableAsset) {
            ui_->Text(x + 20, y + 176, inner, 20, L"Установщик запустится после выхода ScreenReplay и перезапустит новую версию.", 11.5f,
                      DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        }
        y += ph + 16.0f;
    }

    {
        const float ph = 112.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Сброс", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Button(7510, x + 20, y + 46, 240, 36, L"Сбросить настройки", ButtonStyle::Danger)) resetRequested = true;
        ui_->Text(x + 280, y + 44, w - 300, 42, L"Будут восстановлены значения по умолчанию (профиль «Сбалансированный» для RTX 3070). Сохранённые видеофайлы не затрагиваются.", 12.0f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    Track(y);

    if (resetRequested) {
        uiState_.activeEdit = -1;
        s_ = Settings{};
        sr::ApplyProfile(s_, "balanced");
        SyncTextBuffersFromSettings();
        ApplyCurrentSettings();
        if (core_.Recorder().IsReplayEnabled() != s_.replay.enabled) core_.SetReplayEnabled(s_.replay.enabled);
        state_ = core_.State();
        SetStatus(L"Настройки сброшены к значениям по умолчанию", false);
    } else if (changed) {
        ApplyCurrentSettings();
    }
}

// ---------------------------------------------------------------------------------------------
// About

void App::DrawAboutPage(float x, float y, float w) {
    PageHeader(x, y, w, L"О программе", L"ScreenReplay " SR_VERSION_W L" — лёгкая запись экрана и мгновенные повторы для Windows 10/11");
    const float inner = w - 40.0f;
    const HardwareInfo& hw = core_.Hardware();
    {
        const float ph = 262.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 16, inner, 26, L"ScreenReplay", 22.0f, DWRITE_FONT_WEIGHT_BOLD, kText);
        ui_->Text(x + 20, y + 46, inner, 18, L"Версия " SR_VERSION_W L" · запись экрана, звук, мгновенные повторы, WGC, редактор клипов и автообновление", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        ui_->Text(x + 20, y + 78, inner, 150,
                  L"Автономная программа без регистрации, рекламы и телеметрии. Единственное сетевое обращение — необязательная проверка обновлений на GitHub Releases (отключается в настройках). "
                  L"Захват — DXGI Desktop Duplication и Windows Graphics Capture, кодирование — NVIDIA NVENC (H.264 / H.265 / AV1 при поддержке GPU), "
                  L"конвертация и масштабирование кадров — D3D11 VideoProcessor на GPU, звук — WASAPI + AAC (FFmpeg), контейнеры — MP4 (fragmented во время записи) и MKV (FFmpeg libavformat). "
                  L"Редактор клипов выполняет точную обрезку, наносит текст, стрелки, фигуры и метки с экспортом через NVENC. "
                  L"Интерфейс — нативный Win32 + Direct2D, без браузерных компонентов.\n"
                  L"Буфер мгновенного повтора хранит уже закодированные пакеты в RAM или временных файлах на SSD и сохраняет клип без повторного кодирования, начиная с ближайшего ключевого кадра. "
                  L"Автоматические повторы работают через таймер, порог громкости, внешнее событие Win32, журнал игры и пользовательские горячие клавиши — без внедрения DLL и обхода античитов.",
                  13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    {
        const float ph = 150.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Система", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        const std::wstring sys = L"CPU: " + Utf8ToWide(hw.cpuName) + L" (" + std::to_wstring(hw.cpuThreads) + L" потоков) · RAM: " + std::to_wstring(hw.ramTotalMB) + L" МБ\n" +
                                 L"GPU: " + (hw.nvenc.gpuName.empty() ? std::wstring(L"не определена") : Utf8ToWide(hw.nvenc.gpuName)) + L" · NVENC API " +
                                 std::to_wstring(hw.nvenc.apiMajor) + L"." + std::to_wstring(hw.nvenc.apiMinor) + L" · H.264: " + (hw.nvenc.h264 ? L"да" : L"нет") +
                                 L", H.265: " + (hw.nvenc.hevc ? L"да" : L"нет") + L", AV1: " + (hw.nvenc.av1 ? L"да" : L"нет") + L"\n" +
                                 L"Мониторов: " + std::to_wstring(core_.Displays().size()) + L" · устройств ввода звука: " + std::to_wstring(core_.AudioDevices().size());
        ui_->Text(x + 20, y + 40, inner, 92, sys, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    {
        const float ph = 112.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Компоненты и лицензии", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 60,
                  L"FFmpeg (libavformat, libavcodec, libavutil, libswresample, libswscale) — динамически подключаемые библиотеки GPL v3. NVIDIA NVENC через nvEncodeAPI (nvEncodeAPI64.dll драйвера NVIDIA). "
                  L"DirectX 11, DXGI, Direct2D, DirectWrite, WASAPI, WIC — компоненты Windows. Исходный код и лицензии: каталог third_party в репозитории проекта.",
                  12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        y += ph + 16.0f;
    }
    {
        const float bw = 240.0f;
        if (ui_->Button(7601, x, y, bw, 36, L"Открыть папку логов", ButtonStyle::Secondary)) OpenFolderPath(JoinPath(DefaultDataDir(), L"logs"));
        if (ui_->Button(7602, x + bw + 12, y, bw, 36, L"Открыть папку записей", ButtonStyle::Secondary)) OpenFolderPath(StorageManager::ResolveSaveDir(s_));
        y += 36 + 16;
    }
    Track(y);
}

}  // namespace sr::ui

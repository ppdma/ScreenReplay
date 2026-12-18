// Page rendering, part 2: Gallery, Hotkeys, Performance, Settings, About; text edit buffers.
#include "ui/App.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "storage/StorageManager.h"

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>

namespace sr::ui {

void App::SyncTextBuffersFromSettings() {
    editSaveDir_ = Utf8ToWide(s_.recording.saveDir);
    editAppProcess_ = Utf8ToWide(s_.audio.appProcessName);
    editExternalName_ = Utf8ToWide(s_.triggers.externalEventName);
    editWatchFile_ = Utf8ToWide(s_.triggers.watchFile);
    editWatchPattern_ = Utf8ToWide(s_.triggers.watchPattern);
    editCustomTriggers_.clear();
    for (const auto& c : s_.triggers.customHotkeys) editCustomTriggers_.push_back({Utf8ToWide(c.name), Utf8ToWide(c.hotkey)});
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

}  // namespace

// ---------------------------------------------------------------------------------------------
// Gallery

void App::DrawGalleryPage(float x, float y, float w) {
    PageHeader(x, y, w, L"Галерея записей", L"Сохранённые записи: просмотр, обрезка без перекодирования, переименование и удаление");
    const float inner = w - 40.0f;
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
    const float listH = 452.0f;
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
            if (!GalleryManager::OpenInPlayer(it.path, &err)) SetStatus(err, true);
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
            dy += 48;
            ui_->Edit(3100, ix, dy, iw - 150, L"Новое имя файла (без расширения)", galleryRename_, L"имя");
            if (ui_->Button(7413, ix + iw - 140, dy + 20, 140, 32, L"Переименовать", ButtonStyle::Secondary)) {
                uiState_.activeEdit = -1;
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
                uiState_.activeEdit = -1;
                if (uiState_.activeEdit != -1) uiState_.activeEdit = -1;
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
        const float ph = 150.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Проверка конфликтов", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 40, inner, 74,
                  L"При применении проверяются: корректность синтаксиса, отсутствие повторов среди действий ScreenReplay, включая пользовательские триггеры, и занятость комбинации другими программами (пробная регистрация Win32 RegisterHotKey). "
                  L"Если комбинация отклонена, настройки не применяются, а в строке состояния показывается причина. Для обычных клавиш (A–Z, цифры) обязателен модификатор; клавиши F1–F24 можно назначать отдельно. "
                  L"Push-to-Talk использует низкоуровневую клавишу только для чтения состояния назначенной клавиши и не перехватывает ввод.",
                  12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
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
        const float ph = 250.0f;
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
        Tile(x + 20 + (tw + tg) * 3, ty0 + th + tg, tw, th, L"Размер очереди записи", state_.recording ? L"активна" : L"нет записи", L"лимит: " + std::to_wstring(s_.performance.maxQueuePackets) + L" пакетов");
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
        if (ui_->Toggle(60, x + 20, y + 38, inner - 320, L"Автоматически снижать нагрузку при перегрузке системы", L"Адаптивный режим: при нехватке ресурсов приоритет отдаётся игре, пропуски кадров не приводят к зависанию", s_.performance.adaptive)) {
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
        const float ph = 256.0f;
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
        y += ph + 16.0f;
    }

    {
        const float ph = 132.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 20, y + 12, inner, 20, L"Папки", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 20, y + 44, inner, 20, L"Записи: " + StorageManager::ResolveSaveDir(s_), 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        ui_->Text(x + 20, y + 66, inner, 20, L"Настройки и журналы: " + DefaultDataDir(), 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
        const float bw = (inner - 24.0f) / 3.0f;
        if (ui_->Button(7501, x + 20, y + 92, bw, 32, L"Открыть записи", ButtonStyle::Secondary)) OpenFolderPath(StorageManager::ResolveSaveDir(s_));
        if (ui_->Button(7502, x + 20 + bw + 12, y + 92, bw, 32, L"Открыть логи", ButtonStyle::Secondary)) OpenFolderPath(JoinPath(DefaultDataDir(), L"logs"));
        if (ui_->Button(7503, x + 20 + (bw + 12) * 2, y + 92, bw, 32, L"Открыть папку настроек", ButtonStyle::Secondary)) OpenFolderPath(DefaultDataDir());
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
        ui_->Text(x + 20, y + 46, inner, 18, L"Версия 0.1.0 · MVP: запись экрана, звук, мгновенные повторы, горячие клавиши", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        ui_->Text(x + 20, y + 78, inner, 150,
                  L"Автономная программа без регистрации, рекламы, телеметрии и облачных сервисов. Захват — DXGI Desktop Duplication, кодирование — NVIDIA NVENC (H.264 / H.265 / AV1 при поддержке GPU), "
                  L"конвертация и масштабирование кадров — D3D11 VideoProcessor на GPU, звук — WASAPI + AAC (FFmpeg), контейнеры — MP4 (fragmented во время записи) и MKV (FFmpeg libavformat). "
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

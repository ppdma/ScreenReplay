// Clip editor page: exact trim with preview, on-frame annotations (text, arrow, rect, ellipse, marker),
// project persistence next to the source clip and background export via NVENC.
#include "ui/App.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "editor/ClipEditor.h"
#include "media/MediaRemuxer.h"
#include "ui/MediaPlayer.h"

#include <algorithm>
#include <cmath>

namespace sr::ui {

namespace {

const uint32_t kEditorColors[] = {0xE53935, 0xFFD54F, 0x22C55E, 0x3B82F6, 0xF59E0B, 0xF5F5F5};
const wchar_t* const kEditorColorNames[] = {L"красный", L"жёлтый", L"зелёный", L"синий", L"оранжевый", L"белый"};

struct ToolDef {
    const wchar_t* name;
    int tool;
};
const ToolDef kTools[] = {{L"Выбор", -1}, {L"Текст", 0}, {L"Стрелка", 1}, {L"Прямоугольник", 2},
                          {L"Овал", 3}, {L"Метка", 4}, {L"Размытие", 5}, {L"Зум", 6}};
const double kEditorSpeeds[] = {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0, 4.0};

struct BoxPx {
    float x = 0, y = 0, w = 0, h = 0;
};

BoxPx AnnotationBBoxPx(const ClipAnnotation& a, const D2D1_RECT_F& pr) {
    const float W = pr.right - pr.left, H = pr.bottom - pr.top;
    const float aspect = W / std::max(1.0f, H);
    const double sizeN = static_cast<double>(a.size) / 1080.0;
    BoxPx b;
    switch (a.type) {
        case AnnotationType::Text: {
            const size_t len = std::max<size_t>(1, Utf8ToWide(a.text).size());
            const double nw = std::max(0.06, len * sizeN * 0.62) + 0.03;
            const double nh = sizeN * 1.5 + 0.01;
            b.x = pr.left + static_cast<float>((a.x1 - 0.02) * W);
            b.y = pr.top + static_cast<float>((a.y1 - 0.02) * H);
            b.w = static_cast<float>(nw * W);
            b.h = static_cast<float>(nh * H);
            break;
        }
        case AnnotationType::Marker: {
            const float r = static_cast<float>(std::max(0.012, sizeN * 0.9)) * H;
            const float cx = pr.left + static_cast<float>(a.x1) * W, cy = pr.top + static_cast<float>(a.y1) * H;
            b.x = cx - r; b.y = cy - r; b.w = r * 2; b.h = r * 2;
            break;
        }
        case AnnotationType::Rect:
        case AnnotationType::Ellipse:
        case AnnotationType::Blur: {
            b.x = pr.left + static_cast<float>(std::min(a.x1, a.x2)) * W;
            b.y = pr.top + static_cast<float>(std::min(a.y1, a.y2)) * H;
            b.w = static_cast<float>(std::fabs(a.x2 - a.x1)) * W;
            b.h = static_cast<float>(std::fabs(a.y2 - a.y1)) * H;
            break;
        }
        case AnnotationType::Zoom: {
            const float r = 0.05f * H;
            const float cx = pr.left + static_cast<float>(a.x1) * W, cy = pr.top + static_cast<float>(a.y1) * H;
            b.x = cx - r; b.y = cy - r; b.w = r * 2; b.h = r * 2;
            break;
        }
        case AnnotationType::Arrow: {
            const float m = static_cast<float>(std::max(0.025, sizeN * 0.55)) * H;
            const float x1 = pr.left + static_cast<float>(a.x1) * W, y1 = pr.top + static_cast<float>(a.y1) * H;
            const float x2 = pr.left + static_cast<float>(a.x2) * W, y2 = pr.top + static_cast<float>(a.y2) * H;
            b.x = std::min(x1, x2) - m; b.y = std::min(y1, y2) - m;
            b.w = std::fabs(x2 - x1) + m * 2; b.h = std::fabs(y2 - y1) + m * 2;
            break;
        }
    }
    (void)aspect;
    return b;
}

void DrawPreviewAnnotations(Ui& ui, const D2D1_RECT_F& pr, const ClipEditProject& proj, double clipTime, int selected) {
    const float W = pr.right - pr.left, H = pr.bottom - pr.top;
    const float scale = H / 1080.0f;
    // Privacy blurs are drawn under vector annotations as a dark mosaic grid (export performs real pixelation).
    for (const ClipAnnotation& a : proj.annotations) {
        if (a.type != AnnotationType::Blur || !proj.IsActive(a, clipTime)) continue;
        const float bx = std::min(pr.left + static_cast<float>(a.x1) * W, pr.left + static_cast<float>(a.x2) * W);
        const float by = std::min(pr.top + static_cast<float>(a.y1) * H, pr.top + static_cast<float>(a.y2) * H);
        const float bw = std::fabs(static_cast<float>(a.x2 - a.x1)) * W;
        const float bh = std::fabs(static_cast<float>(a.y2 - a.y1)) * H;
        if (bw < 1.0f || bh < 1.0f) continue;
        const float block = std::max(4.0f, static_cast<float>(std::clamp(a.size, 8, 200)) * scale);
        ui.FillRect(bx, by, bw, bh, Rgba(18, 22, 30, 170), 2.0f);
        for (float gy = by + block; gy < by + bh; gy += block) ui.Line(bx, gy, bx + bw, gy, Rgba(255, 255, 255, 55), 1.0f);
        for (float gx = bx + block; gx < bx + bw; gx += block) ui.Line(gx, by, gx, by + bh, Rgba(255, 255, 255, 55), 1.0f);
        ui.StrokeRect(bx, by, bw, bh, Rgba(255, 255, 255, 140), 0.0f, 1.0f);
        if (bw >= 58.0f) {
            ui.Text(bx, by, bw, bh, L"Размытие", 10.0f, DWRITE_FONT_WEIGHT_NORMAL, Rgba(255, 255, 255, 215), DWRITE_TEXT_ALIGNMENT_CENTER, false,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    int markerIndex = 0;
    for (size_t i = 0; i < proj.annotations.size(); ++i) {
        const ClipAnnotation& a = proj.annotations[i];
        const bool isMarker = a.type == AnnotationType::Marker;
        const int thisMarker = markerIndex;
        if (isMarker) ++markerIndex;
        if (!proj.IsActive(a, clipTime)) continue;
        const uint32_t col = 0xFF000000u | (a.color & 0xFFFFFFu);
        const float sizePx = std::max(6.0f, static_cast<float>(std::clamp(a.size, 8, 200)) * scale);
        const float x1 = pr.left + static_cast<float>(a.x1) * W, y1 = pr.top + static_cast<float>(a.y1) * H;
        const float x2 = pr.left + static_cast<float>(a.x2) * W, y2 = pr.top + static_cast<float>(a.y2) * H;
        if (a.type == AnnotationType::Blur) continue;
        switch (a.type) {
            case AnnotationType::Zoom: {
                const float r = std::max(8.0f, 0.05f * H);
                ui.StrokeEllipse(x1, y1, r, r, Rgba(255, 255, 255, 220), 1.5f);
                ui.StrokeEllipse(x1, y1, r + 3.0f, r + 3.0f, kAccent, 2.0f);
                ui.Line(x1 - r * 0.6f, y1, x1 + r * 0.6f, y1, Rgba(255, 255, 255, 220), 1.5f);
                ui.Line(x1, y1 - r * 0.6f, x1, y1 + r * 0.6f, Rgba(255, 255, 255, 220), 1.5f);
                const std::wstring lbl = FormatStrW(L"Зум %d%%", a.size);
                ui.FillRect(x1 - 36.0f, y1 - r - 26.0f, 72.0f, 18.0f, Rgba(10, 12, 16, 175), 4.0f);
                ui.Text(x1 - 36.0f, y1 - r - 26.0f, 72.0f, 18.0f, lbl, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kAccentHover, DWRITE_TEXT_ALIGNMENT_CENTER,
                        false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                break;
            }
            case AnnotationType::Text: {
                const std::wstring text = Utf8ToWide(a.text);
                if (text.empty()) break;
                const float tw = static_cast<float>(text.size()) * sizePx * 0.6f;
                const float pad = sizePx * 0.28f;
                ui.FillRect(x1 - pad + 1.5f, y1 - pad + 2.0f, tw + pad * 2, sizePx * 1.35f + pad * 2, Rgba(0, 0, 0, 100), sizePx * 0.22f);
                ui.FillRect(x1 - pad, y1 - pad, tw + pad * 2, sizePx * 1.35f + pad * 2, Rgba(10, 12, 16, 165), sizePx * 0.22f);
                ui.Text(x1, y1 - sizePx * 0.10f, tw + pad * 2, sizePx * 1.5f, text, sizePx, DWRITE_FONT_WEIGHT_BOLD, col);
                break;
            }
            case AnnotationType::Rect: {
                const float bx = std::min(x1, x2), by = std::min(y1, y2);
                const float bw = std::fabs(x2 - x1), bh = std::fabs(y2 - y1);
                if (bw < 1.0f || bh < 1.0f) break;
                const float th = std::max(1.5f, sizePx * 0.11f);
                ui.StrokeRect(bx, by, bw, bh, Rgba(0, 0, 0, 130), 0.0f, th + 2.0f);
                ui.StrokeRect(bx, by, bw, bh, col, 0.0f, th);
                break;
            }
            case AnnotationType::Ellipse: {
                const float bx = std::min(x1, x2), by = std::min(y1, y2);
                const float bw = std::fabs(x2 - x1), bh = std::fabs(y2 - y1);
                if (bw < 1.0f || bh < 1.0f) break;
                const float th = std::max(1.5f, sizePx * 0.11f);
                const float cx = bx + bw * 0.5f, cy = by + bh * 0.5f;
                ui.StrokeEllipse(cx, cy, bw * 0.5f, bh * 0.5f, Rgba(0, 0, 0, 130), th + 2.0f);
                ui.StrokeEllipse(cx, cy, bw * 0.5f, bh * 0.5f, col, th);
                break;
            }
            case AnnotationType::Arrow: {
                const float dx = x2 - x1, dy = y2 - y1;
                const float len = std::sqrt(dx * dx + dy * dy);
                if (len < 1.5f) break;
                const float th = std::max(1.5f, sizePx * 0.16f);
                const float ux = dx / len, uy = dy / len;
                const float headLen = std::max(th * 3.2f, 9.0f), headHalf = headLen * 0.52f;
                const float bx = x2 - ux * headLen, by = y2 - uy * headLen;
                const float px = -uy, py = ux;
                ui.Line(x1, y1, bx, by, Rgba(0, 0, 0, 120), th + 2.5f);
                ui.FillTriangle(x2, y2, bx + px * headHalf * 1.15f, by + py * headHalf * 1.15f, bx - px * headHalf * 1.15f, by - py * headHalf * 1.15f,
                                Rgba(0, 0, 0, 120));
                ui.Line(x1, y1, bx, by, col, th);
                ui.FillTriangle(x2, y2, bx + px * headHalf, by + py * headHalf, bx - px * headHalf, by - py * headHalf, col);
                break;
            }
            case AnnotationType::Marker: {
                const float r = std::max(6.0f * scale, sizePx * 0.75f);
                const float cx = pr.left + static_cast<float>(a.x1) * W, cy = pr.top + static_cast<float>(a.y1) * H;
                ui.FillEllipse(cx + 1.5f, cy + 2.0f, r, r, Rgba(0, 0, 0, 110));
                ui.FillEllipse(cx, cy, r, r, col);
                ui.StrokeEllipse(cx, cy, r, r, Rgb(255, 255, 255), std::max(1.0f, r * 0.09f));
                std::wstring label = Utf8ToWide(a.text);
                if (label.empty()) label = std::to_wstring(thisMarker + 1);
                const float fs = r * (label.size() <= 1 ? 1.15f : (label.size() == 2 ? 0.95f : 0.62f));
                ui.Text(cx - r, cy - r, r * 2, r * 2, label, std::max(6.0f, fs), DWRITE_FONT_WEIGHT_BOLD, Rgb(255, 255, 255),
                        DWRITE_TEXT_ALIGNMENT_CENTER, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                break;
            }
        }
    }
    if (selected >= 0 && selected < static_cast<int>(proj.annotations.size())) {
        const ClipAnnotation& a = proj.annotations[selected];
        if (proj.IsActive(a, clipTime)) {
            const BoxPx b = AnnotationBBoxPx(a, pr);
            ui.StrokeRect(b.x - 2, b.y - 2, b.w + 4, b.h + 4, kAccentHover, 4.0f, 1.5f);
        }
    }
    // Watermark preview (export renders it on top of all annotations with GDI+).
    if (proj.watermarkEnabled) {
        const std::wstring wm = Utf8ToWide(proj.watermarkText);
        if (!wm.empty()) {
            const float fs = std::max(6.0f, static_cast<float>(std::clamp(proj.watermarkSize, 10, 120)) * scale);
            const float tw = static_cast<float>(wm.size()) * fs * 0.6f;
            const float margin = std::max(4.0f, 24.0f * scale);
            const float x = (proj.watermarkCorner == 1 || proj.watermarkCorner == 3) ? pr.right - margin - tw : pr.left + margin;
            const float y = (proj.watermarkCorner == 2 || proj.watermarkCorner == 3) ? pr.bottom - margin - fs * 1.35f : pr.top + margin;
            const int op = std::clamp(proj.watermarkOpacity, 0, 100);
            const uint8_t alpha = static_cast<uint8_t>(op * 255 / 100);
            ui.Text(x + 1.5f, y + 1.5f, tw + 8.0f, fs * 1.5f, wm, fs, DWRITE_FONT_WEIGHT_BOLD, Rgba(0, 0, 0, static_cast<uint8_t>(alpha / 2)));
            ui.Text(x, y, tw + 8.0f, fs * 1.5f, wm, fs, DWRITE_FONT_WEIGHT_BOLD, Rgba(255, 255, 255, alpha));
        }
    }
}

}  // namespace

void App::OpenEditor(const std::wstring& videoPath) {
    if (editorJob_) {
        editorJob_->progress.cancel.store(true);
        if (editorJob_->thread.joinable()) editorJob_->thread.join();
        editorJob_.reset();
        editorExportHandled_ = true;
    }
    editorSourcePath_ = videoPath;
    editorSourceName_ = FileNameOf(videoPath);
    editorProject_ = ClipEditProject{};
    editorDurationSec_ = 0.1;
    editorWidth_ = editorHeight_ = 0;
    editorFps_ = 60;
    std::wstring message;
    bool isError = false;

    MediaRemuxer::MediaInfo info;
    std::string perr;
    if (!MediaRemuxer::Probe(videoPath, info, &perr)) {
        message = L"Не удалось прочитать видео: " + Utf8ToWide(perr);
        isError = true;
    } else {
        editorDurationSec_ = std::max(0.1, info.durationSec);
        editorWidth_ = info.width;
        editorHeight_ = info.height;
        editorFps_ = info.fps > 0.0 ? std::clamp(static_cast<int>(std::lround(info.fps)), 1, 240) : 60;
    }

    std::wstring lerr;
    const bool loaded = LoadClipProject(videoPath, editorProject_, &lerr);
    if (!lerr.empty()) {
        message = L"Проект не загружен: " + lerr;
        isError = true;
        editorProject_ = ClipEditProject{};
    }
    const double dur = editorDurationSec_;
    editorProject_.trimStartSec = std::clamp(editorProject_.trimStartSec, 0.0, std::max(0.0, dur - 0.05));
    if (editorProject_.trimEndSec <= 0.0) editorProject_.trimEndSec = dur;
    editorProject_.trimEndSec = std::clamp(editorProject_.trimEndSec, 0.0, dur);
    if (editorProject_.trimEndSec <= editorProject_.trimStartSec + 0.05) {
        editorProject_.trimStartSec = 0.0;
        editorProject_.trimEndSec = dur;
    }
    editorProject_.speed = std::clamp(editorProject_.speed, 0.25, 4.0);
    editorProject_.aspect = std::clamp(editorProject_.aspect, 0, 3);
    editorProject_.watermarkCorner = std::clamp(editorProject_.watermarkCorner, 0, 3);
    editorProject_.watermarkSize = std::clamp(editorProject_.watermarkSize, 10, 120);
    editorProject_.watermarkOpacity = std::clamp(editorProject_.watermarkOpacity, 0, 100);
    editorProject_.slowmoSpeed = std::clamp(editorProject_.slowmoSpeed, 0.1, 0.99);
    editorProject_.slowmoStartSec = std::clamp(editorProject_.slowmoStartSec, editorProject_.trimStartSec, editorProject_.trimEndSec);
    editorProject_.slowmoEndSec = std::clamp(editorProject_.slowmoEndSec, editorProject_.slowmoStartSec, editorProject_.trimEndSec);
    if (editorProject_.slowmoEndSec <= editorProject_.slowmoStartSec + 0.05) {
        editorProject_.slowmoStartSec = editorProject_.trimStartSec;
        editorProject_.slowmoEndSec = std::min(editorProject_.trimEndSec, editorProject_.trimStartSec + 2.0);
    }
    for (auto& a : editorProject_.annotations) {
        if (a.type == AnnotationType::Zoom) {
            a.size = std::clamp(a.size, 110, 400);
            if (a.endSec <= a.startSec + 0.05) a.endSec = std::min(dur, a.startSec + 2.0);
        } else {
            a.size = std::clamp(a.size, 8, 200);
        }
    }
    editorWatermarkText_ = Utf8ToWide(editorProject_.watermarkText);
    editorSlowStartText_ = FormatStrW(L"%.2f", editorProject_.slowmoStartSec);
    editorSlowEndText_ = FormatStrW(L"%.2f", editorProject_.slowmoEndSec);
    editorUndo_.clear();
    editorRedo_.clear();

    editorTrimStartText_ = FormatStrW(L"%.2f", editorProject_.trimStartSec);
    editorTrimEndText_ = FormatStrW(L"%.2f", editorProject_.trimEndSec);
    editorPlayheadSec_ = 0.0;  // output-timeline position relative to the trimmed clip
    editorSelected_ = -1;
    editorTool_ = -1;
    editorDragMode_ = 0;
    editorDragIndex_ = -1;
    editorFieldsLoadedFor_ = -2;
    editorFieldsSource_ = videoPath;
    editorFrameBmpSource_.clear();
    editorFrameBmpTime_ = -1.0;
    if (!editorFrameBmpPath_.empty()) {
        const std::wstring old = editorFrameBmpPath_;
        editorFrameBmpPath_.clear();
        thumbCache_.erase(old);
        DeleteFileW(old.c_str());
    }
    if (editorStripSource_ != videoPath || editorStripBmps_.empty()) {
        for (const std::wstring& sp : editorStripBmps_) {
            thumbCache_.erase(sp);
            if (!sp.empty()) DeleteFileW(sp.c_str());
        }
        editorStripBmps_.clear();
        editorStripSource_ = videoPath;
        const std::wstring stripDir = JoinPath(DefaultDataDir(), L"cache\\editor");
        EnsureDir(stripDir);
        const int stripCount = 12;
        for (int i = 0; i < stripCount; ++i) {
            const double t = (i + 0.5) * dur / stripCount;
            const std::wstring path = JoinPath(stripDir, FormatStrW(L"strip_%lu_%llu_%d.bmp", static_cast<unsigned long>(GetCurrentProcessId()),
                                                                  static_cast<unsigned long long>(editorFrameSerial_++), i));
            std::string serr;
            if (MediaRemuxer::ExtractThumbnail(videoPath, path, 160, t, &serr)) editorStripBmps_.push_back(path);
            else {
                DeleteFileW(path.c_str());
                editorStripBmps_.push_back(std::wstring());
            }
        }
    }
    editorProjectDirty_ = false;
    editorExportHandled_ = true;
    if (message.empty()) message = loaded ? L"Редактор: проект загружен" : L"Редактор: новый проект";
    SetStatus(message, isError);
    RequestRedraw();
}

void App::SaveEditorProject() {
    if (editorSourcePath_.empty()) return;
    std::wstring err;
    if (SaveClipProject(editorSourcePath_, editorProject_, &err)) {
        editorProjectDirty_ = false;
    } else {
        SetStatus(err.empty() ? L"Не удалось сохранить проект" : err, true);
    }
}

void App::PushEditorUndo() {
    if (editorSourcePath_.empty()) return;
    editorUndo_.push_back(editorProject_);
    if (editorUndo_.size() > 64) editorUndo_.erase(editorUndo_.begin());
    editorRedo_.clear();
}

void App::EditorUndo() {
    if (editorUndo_.empty()) return;
    if (uiState_.activeEdit != -1) {
        uiState_.activeEdit = -1;
        uiState_.editTarget = nullptr;
    }
    editorRedo_.push_back(editorProject_);
    editorProject_ = editorUndo_.back();
    editorUndo_.pop_back();
    editorSelected_ = -1;
    editorFieldsLoadedFor_ = -2;
    editorDragMode_ = 0;
    editorDragIndex_ = -1;
    editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
    editorWatermarkText_ = Utf8ToWide(editorProject_.watermarkText);
    editorSlowStartText_ = FormatStrW(L"%.2f", editorProject_.slowmoStartSec);
    editorSlowEndText_ = FormatStrW(L"%.2f", editorProject_.slowmoEndSec);
    editorFrameBmpTime_ = -1.0;
    editorStripSource_.clear();
    editorProjectDirty_ = true;
    SaveEditorProject();
    SetStatus(L"Действие отменено", false);
    RequestRedraw();
}

void App::EditorRedo() {
    if (editorRedo_.empty()) return;
    if (uiState_.activeEdit != -1) {
        uiState_.activeEdit = -1;
        uiState_.editTarget = nullptr;
    }
    editorUndo_.push_back(editorProject_);
    editorProject_ = editorRedo_.back();
    editorRedo_.pop_back();
    editorSelected_ = -1;
    editorFieldsLoadedFor_ = -2;
    editorDragMode_ = 0;
    editorDragIndex_ = -1;
    editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
    editorWatermarkText_ = Utf8ToWide(editorProject_.watermarkText);
    editorSlowStartText_ = FormatStrW(L"%.2f", editorProject_.slowmoStartSec);
    editorSlowEndText_ = FormatStrW(L"%.2f", editorProject_.slowmoEndSec);
    editorFrameBmpTime_ = -1.0;
    editorStripSource_.clear();
    editorProjectDirty_ = true;
    SaveEditorProject();
    SetStatus(L"Действие повторено", false);
    RequestRedraw();
}

void App::EnsureEditorFrame() {
    if (editorSourcePath_.empty()) return;
    const ClipTimeMap tm = BuildClipTimeMap(editorProject_);
    const double outDur = std::max(0.0, tm.TotalOutputSec());
    const double ct = std::clamp(editorPlayheadSec_, 0.0, outDur);
    const double t = std::clamp(tm.SourceFromOutput(ct), 0.0, std::max(0.0, editorDurationSec_ - 0.01));
    if (editorFrameBmpSource_ == editorSourcePath_ && editorFrameBmpTime_ >= 0.0 && std::fabs(editorFrameBmpTime_ - t) < 0.03 && !editorFrameBmpPath_.empty()) return;
    const std::wstring dir = JoinPath(DefaultDataDir(), L"cache\\editor");
    EnsureDir(dir);
    const std::wstring path = JoinPath(dir, FormatStrW(L"preview_%lu_%llu.bmp", static_cast<unsigned long>(GetCurrentProcessId()),
                                                      static_cast<unsigned long long>(editorFrameSerial_++)));
    std::string err;
    if (!MediaRemuxer::ExtractThumbnail(editorSourcePath_, path, 960, t, &err)) {
        SR_WARN("editor: preview frame extraction failed: %s", err.c_str());
        return;
    }
    const std::wstring oldPath = editorFrameBmpPath_;
    editorFrameBmpPath_ = path;
    editorFrameBmpSource_ = editorSourcePath_;
    editorFrameBmpTime_ = t;
    ThumbBitmap(path);  // decode and cache the bitmap before deleting the previous preview file
    if (!oldPath.empty() && oldPath != path) {
        thumbCache_.erase(oldPath);
        DeleteFileW(oldPath.c_str());
    }
}

void App::StartEditorExport() {
    if (editorSourcePath_.empty()) return;
    if (editorJob_ && !editorExportHandled_) return;
    if (editorJob_) {
        if (editorJob_->thread.joinable()) editorJob_->thread.join();
        editorJob_.reset();
    }
    ClipExportRequest req;
    req.inputPath = editorSourcePath_;
    req.outputPath = ClipEditSuggestedOutputPath(editorSourcePath_);
    req.project = editorProject_;
    VideoCodecFromString(ToLowerAscii(s_.video.codec), req.codec);
    req.bitrateMbps = std::clamp(s_.video.bitrateMbps, 2, 150);
    req.preset = s_.video.encoderPreset.empty() ? "P4" : s_.video.encoderPreset;
    req.fpsOverride = 0;
    SaveEditorProject();

    auto job = std::make_shared<ClipExportJob>();
    job->outputPath = req.outputPath;
    editorJob_ = job;
    editorExportHandled_ = false;
    editorExportWasCancelled_ = false;
    job->thread = std::thread([job, req]() {
        std::wstring err;
        const bool ok = ExportClip(req, job->progress, &err);
        std::lock_guard<std::mutex> lk(job->mu);
        job->finished = true;
        job->ok = ok;
        job->message = err;
    });
    SetStatus(L"Экспорт клипа запущен…", false);
    RequestRedraw();
}

void App::PollEditorExport() {
    if (!editorJob_ || editorExportHandled_) return;
    bool finished = false, ok = false;
    std::wstring message, out;
    {
        std::lock_guard<std::mutex> lk(editorJob_->mu);
        finished = editorJob_->finished;
        ok = editorJob_->ok;
        message = editorJob_->message;
        out = editorJob_->outputPath;
    }
    if (!finished) return;
    if (editorJob_->thread.joinable()) editorJob_->thread.join();
    editorExportHandled_ = true;
    if (ok) {
        SetStatus(L"Клип сохранён: " + FileNameOf(out), false);
        gallerySelectedPath_ = out;
        galleryLoaded_ = false;
    } else if (editorExportWasCancelled_ || message.find(L"отменён") != std::wstring::npos) {
        SetStatus(L"Экспорт отменён", false);
    } else {
        SetStatus(L"Ошибка экспорта: " + message, true);
    }
    RequestRedraw();
}

void App::DrawEditorPage(float x, float y, float w) {
    PollEditorExport();
    PageHeader(x, y, w, L"Редактор клипа",
               L"Точная обрезка с перекодированием NVENC, аннотации поверх видео и сохранение проекта рядом с клипом");
    if (editorSourcePath_.empty()) {
        const float ph = 150.0f;
        ui_->Panel(x, y, w, ph, kPanel, kBorder, 12.0f);
        ui_->Text(x + 24, y + 26, w - 48, 44, L"Клип не выбран. Откройте галерею и нажмите «Редактировать клип» на нужной записи.", 13.5f,
                  DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (ui_->Button(7701, x + 24, y + 88, 220, 36, L"Перейти в галерею", ButtonStyle::Primary)) SetPage(Page::Gallery);
        y += ph;
        Track(y);
        return;
    }

    auto markDirty = [&]() {
        editorProjectDirty_ = true;
    };
    auto commitEditorField = [&]() {
        const int ae = uiState_.activeEdit;
        if (ae == 7801 || ae == 7803 || ae == 7804 || ae == 7805 || ae == 7806 || ae == 7830 || ae == 7840 || ae == 7841) {
            if (uiState_.editTarget) *uiState_.editTarget = uiState_.editBuffer;
            uiState_.activeEdit = -1;
            uiState_.editTarget = nullptr;
        }
    };
    const double dur = std::max(0.1, editorDurationSec_);
    auto loadSelectionFields = [&]() {
        if (editorFieldsSource_ == editorSourcePath_ && editorFieldsLoadedFor_ == editorSelected_) return;
        editorFieldsSource_ = editorSourcePath_;
        editorFieldsLoadedFor_ = editorSelected_;
        if (editorSelected_ >= 0 && editorSelected_ < static_cast<int>(editorProject_.annotations.size())) {
            const ClipAnnotation& a = editorProject_.annotations[editorSelected_];
            editorTextValue_ = Utf8ToWide(a.text);
            editorStartText_ = FormatStrW(L"%.2f", a.startSec);
            editorEndText_ = FormatStrW(L"%.2f", a.endSec);
        } else {
            editorTextValue_.clear();
            editorStartText_.clear();
            editorEndText_.clear();
        }
    };
    auto syncTrim = [&]() {
        if (uiState_.activeEdit == 7805 || uiState_.activeEdit == 7806) return;
        double s = std::atof(WideToUtf8(editorTrimStartText_).c_str());
        double e = std::atof(WideToUtf8(editorTrimEndText_).c_str());
        if (!std::isfinite(s)) s = 0.0;
        if (!std::isfinite(e)) e = dur;
        s = std::clamp(s, 0.0, dur);
        e = std::clamp(e, 0.0, dur);
        if (e <= s + 0.05) {
            if (s < dur - 0.05) e = std::min(dur, s + 0.1);
            else s = std::max(0.0, e - 0.1);
        }
        if (std::fabs(s - editorProject_.trimStartSec) > 1e-4 || std::fabs(e - editorProject_.trimEndSec) > 1e-4) {
            PushEditorUndo();
            editorProject_.trimStartSec = s;
            editorProject_.trimEndSec = e;
            editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
            markDirty();
        }
        editorTrimStartText_ = FormatStrW(L"%.2f", editorProject_.trimStartSec);
        editorTrimEndText_ = FormatStrW(L"%.2f", editorProject_.trimEndSec);
    };
    auto syncSelected = [&]() {
        if (editorSelected_ < 0 || editorSelected_ >= static_cast<int>(editorProject_.annotations.size())) return;
        ClipAnnotation& a = editorProject_.annotations[editorSelected_];
        const double clipDur = std::max(0.05, editorProject_.OutputDurationSec());
        if (uiState_.activeEdit != 7801) {
            const std::string t = WideToUtf8(editorTextValue_);
            if (t != a.text) {
                PushEditorUndo();
                a.text = t;
                markDirty();
            }
        }
        if (uiState_.activeEdit != 7803) {
            double st = std::atof(WideToUtf8(editorStartText_).c_str());
            if (!std::isfinite(st)) st = 0.0;
            st = std::clamp(st, 0.0, clipDur);
            if (std::fabs(st - a.startSec) > 1e-3) {
                PushEditorUndo();
                a.startSec = st;
                markDirty();
            }
            editorStartText_ = FormatStrW(L"%.2f", a.startSec);
        }
        if (uiState_.activeEdit != 7804) {
            double en = std::atof(WideToUtf8(editorEndText_).c_str());
            if (!std::isfinite(en)) en = 0.0;
            en = std::clamp(en, 0.0, clipDur);
            if (en > 0.0 && en < a.startSec) en = a.startSec;
            if (std::fabs(en - a.endSec) > 1e-3) {
                PushEditorUndo();
                a.endSec = en;
                markDirty();
            }
            editorEndText_ = FormatStrW(L"%.2f", a.endSec);
        }
    };
    auto syncWatermark = [&]() {
        if (uiState_.activeEdit == 7830) return;
        const std::string wt = WideToUtf8(editorWatermarkText_);
        if (wt != editorProject_.watermarkText) {
            PushEditorUndo();
            editorProject_.watermarkText = wt;
            markDirty();
        }
    };
    auto syncSlowmo = [&]() {
        if (uiState_.activeEdit == 7840 || uiState_.activeEdit == 7841) return;
        double a = std::atof(WideToUtf8(editorSlowStartText_).c_str());
        double b = std::atof(WideToUtf8(editorSlowEndText_).c_str());
        if (!std::isfinite(a)) a = editorProject_.slowmoStartSec;
        if (!std::isfinite(b)) b = editorProject_.slowmoEndSec;
        a = std::clamp(a, 0.0, dur);
        b = std::clamp(b, 0.0, dur);
        if (b < a + 0.05) b = std::min(dur, a + 0.1);
        if (std::fabs(a - editorProject_.slowmoStartSec) > 1e-4 || std::fabs(b - editorProject_.slowmoEndSec) > 1e-4) {
            PushEditorUndo();
            editorProject_.slowmoStartSec = a;
            editorProject_.slowmoEndSec = b;
            editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
            markDirty();
        }
        editorSlowStartText_ = FormatStrW(L"%.2f", editorProject_.slowmoStartSec);
        editorSlowEndText_ = FormatStrW(L"%.2f", editorProject_.slowmoEndSec);
    };

    // ----- Toolbar ---------------------------------------------------------------------------
    ui_->Panel(x, y, w, 70.0f, kPanel, kBorder, 12.0f);
    if (ui_->Button(7702, x + 16, y + 17, 116, 36, L"← Галерея", ButtonStyle::Secondary)) {
        commitEditorField();
        SetPage(Page::Gallery);
        return;
    }
    {
        int subW = editorWidth_, subH = editorHeight_;
        ClipCropGeometry(editorProject_.aspect, editorWidth_, editorHeight_, subW, subH);
        std::wstring leftSub = FormatStrW(L"%dx%d → %dx%d · %.2f с · %.2f× · %d FPS", editorWidth_, editorHeight_, subW, subH,
                                         std::max(0.0, editorProject_.OutputDurationSec()), std::clamp(editorProject_.speed, 0.25, 4.0), editorFps_);
        ui_->Text(x + 148, y + 10, w - 148 - 440, 22, editorSourceName_, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        ui_->Text(x + 148, y + 34, w - 148 - 440, 20, leftSub, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    }
    const bool exportActive = editorJob_ && !editorExportHandled_;
    if (exportActive) {
        const int pct = std::clamp(editorJob_->progress.percent.load(), 0, 100);
        ui_->Text(x + w - 430, y + 10, 250, 20, FormatStrW(L"Экспорт клипа: %d %%", pct), 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText,
                  DWRITE_TEXT_ALIGNMENT_TRAILING);
        ui_->Progress(x + w - 420, y + 36, 240, 8, static_cast<float>(pct) / 100.0f, kAccent);
        if (ui_->Button(7705, x + w - 168, y + 17, 152, 36, L"Отменить экспорт", ButtonStyle::Danger)) {
            if (editorJob_) editorJob_->progress.cancel.store(true);
            editorExportWasCancelled_ = true;
            SetStatus(L"Отмена экспорта…", false);
        }
    } else {
        if (ui_->Button(7703, x + w - 168, y + 17, 152, 36, L"Экспортировать", ButtonStyle::Primary)) {
            commitEditorField();
            loadSelectionFields();
            syncTrim();
            syncSelected();
            syncWatermark();
            syncSlowmo();
            StartEditorExport();
        }
        if (ui_->Button(7708, x + w - 432, y + 17, 114, 36, L"Просмотр", ButtonStyle::Secondary)) {
            std::wstring perr;
            if (!OpenMediaPlayer(hwnd_, editorSourcePath_, editorSourceName_, &perr)) SetStatus(perr.empty() ? L"Не удалось открыть плеер" : perr, true);
        }
        if (ui_->Button(7704, x + w - 310, y + 17, 132, 36, L"Сохранить проект", ButtonStyle::Secondary)) {
            commitEditorField();
            loadSelectionFields();
            syncTrim();
            syncSelected();
            syncWatermark();
            syncSlowmo();
            SaveEditorProject();
            SetStatus(L"Проект сохранён: " + FileNameOf(ClipProjectPath(editorSourcePath_)), false);
        }
    }
    y += 70.0f + 14.0f;

    // ----- Layout ----------------------------------------------------------------------------
    const float leftW = std::min(560.0f, std::max(340.0f, w * 0.58f));
    const float inspX = x + leftW + 16.0f;
    const float inspW = std::max(220.0f, w - leftW - 16.0f);
    const float contentX = x + 12.0f, contentW = leftW - 24.0f;
    int outW = editorWidth_, outH = editorHeight_;
    double cropNX = 0.0, cropNY = 0.0, cropNW = 1.0, cropNH = 1.0;
    ClipCropGeometry(editorProject_.aspect, editorWidth_, editorHeight_, outW, outH, &cropNX, &cropNY, &cropNW, &cropNH);
    const float dispAspect = (outW > 0 && outH > 0) ? static_cast<float>(outW) / static_cast<float>(outH) : 16.0f / 9.0f;
    const float ph = std::min(300.0f, contentW / std::max(0.2f, dispAspect));
    const float pw = ph * dispAspect;
    const float px = contentX + (contentW - pw) * 0.5f, py = y + 12.0f;
    const float timelineLabelY = py + ph + 10.0f;
    const float trackTop = timelineLabelY + 26.0f;
    const float trackH = 40.0f;
    const float trimY = trackTop + trackH + 30.0f;
    const float trimButtonsY = trimY + 64.0f;
    const float optionsY = trimButtonsY + 46.0f;
    const float smBaseY = optionsY + 98.0f;
    const float leftPanelH = (optionsY + 104.0f + (editorProject_.slowmoEnabled ? 100.0f : 0.0f)) - y;
    editorPreviewRect_ = D2D1::RectF(px, py, px + pw, py + ph);

    loadSelectionFields();
    syncTrim();
    syncSelected();
    syncWatermark();
    syncSlowmo();
    const double clipDur = std::max(0.05, editorProject_.OutputDurationSec());
    auto clipTimeNow = [&]() { return std::clamp(editorPlayheadSec_, 0.0, clipDur); };
    auto currentSourceTime = [&]() {
        return std::clamp(BuildClipTimeMap(editorProject_).SourceFromOutput(clipTimeNow()), 0.0, dur);
    };

    // ----- Left: preview panel ----------------------------------------------------------------
    ui_->Panel(x, y, leftW, leftPanelH, kPanel, kBorder, 12.0f);
    // Preview pointer interaction (before drawing the frame so the frame reflects a scrubbed playhead).
    {
        const float aspect = pw / std::max(1.0f, ph);
        const bool inPreview = ui_->Hover(px, py, pw, ph);
        if (input_.clicked && inPreview) {
            ui_->SetConsumeClick();
            commitEditorField();
            loadSelectionFields();
            syncSelected();
            const double nx = std::clamp<double>((input_.mx - px) / pw, 0.0, 1.0);
            const double ny = std::clamp<double>((input_.my - py) / ph, 0.0, 1.0);
            if (editorTool_ >= 0) {
                const AnnotationType t = static_cast<AnnotationType>(editorTool_);
                ClipAnnotation a;
                a.type = t;
                a.startSec = 0.0;
                a.endSec = 0.0;
                a.color = editorDefaultColor_ & 0xFFFFFFu;
                a.x1 = nx;
                a.y1 = ny;
                a.x2 = nx;
                a.y2 = ny;
                if (t == AnnotationType::Text) {
                    a.size = 40;
                    a.text = WideToUtf8(L"Текст");
                } else if (t == AnnotationType::Marker) {
                    int count = 0;
                    for (const auto& x : editorProject_.annotations) if (x.type == AnnotationType::Marker) ++count;
                    a.size = 48;
                    a.text = std::to_string(count + 1);
                } else if (t == AnnotationType::Arrow) {
                    a.size = 40;
                } else if (t == AnnotationType::Blur) {
                    a.size = 28;
                } else if (t == AnnotationType::Zoom) {
                    const double outDur = editorProject_.OutputDurationSec();
                    const double now = clipTimeNow();
                    a.size = 150;
                    a.startSec = std::clamp(now, 0.0, std::max(0.0, outDur - 2.0));
                    a.endSec = std::min(outDur, a.startSec + 2.0);
                    if (a.endSec <= a.startSec + 0.1) {
                        a.startSec = 0.0;
                        a.endSec = std::max(0.5, outDur);
                    }
                } else {
                    a.size = 36;
                }
                PushEditorUndo();
                editorProject_.annotations.push_back(a);
                editorSelected_ = static_cast<int>(editorProject_.annotations.size()) - 1;
                editorFieldsLoadedFor_ = -2;
                editorDragIndex_ = editorSelected_;
                editorDragStartNx_ = nx;
                editorDragStartNy_ = ny;
                editorDragOrigX1_ = nx;
                editorDragOrigY1_ = ny;
                editorDragOrigX2_ = nx;
                editorDragOrigY2_ = ny;
                if (t == AnnotationType::Text || t == AnnotationType::Marker || t == AnnotationType::Zoom) {
                    editorTool_ = -1;
                    editorDragMode_ = 0;
                } else {
                    editorDragMode_ = 1;
                }
                markDirty();
            } else {
                int hit = -1;
                const double ct = clipTimeNow();
                for (int i = static_cast<int>(editorProject_.annotations.size()) - 1; i >= 0; --i) {
                    const ClipAnnotation& a = editorProject_.annotations[i];
                    if (editorProject_.IsActive(a, ct) && AnnotationContainsPoint(a, nx, ny, aspect)) {
                        hit = i;
                        break;
                    }
                }
                if (hit >= 0) {
                    PushEditorUndo();
                    editorSelected_ = hit;
                    editorFieldsLoadedFor_ = -2;
                    editorDragMode_ = 2;
                    editorDragIndex_ = hit;
                    editorDragStartNx_ = nx;
                    editorDragStartNy_ = ny;
                    editorDragOrigX1_ = editorProject_.annotations[hit].x1;
                    editorDragOrigY1_ = editorProject_.annotations[hit].y1;
                    editorDragOrigX2_ = editorProject_.annotations[hit].x2;
                    editorDragOrigY2_ = editorProject_.annotations[hit].y2;
                } else {
                    editorSelected_ = -1;
                    editorFieldsLoadedFor_ = -2;
                    editorDragIndex_ = -1;
                    editorDragMode_ = 6;  // scrubbing started in the preview (maps across the trimmed clip)
                    editorPlayheadSec_ = nx * clipDur;
                }
                RequestRedraw();
            }
            loadSelectionFields();
            RequestRedraw();
        }
        if (input_.down && input_.mx >= 0.0f && input_.my >= 0.0f) {
            const double nx = std::clamp<double>((input_.mx - px) / pw, 0.0, 1.0);
            const double ny = std::clamp<double>((input_.my - py) / ph, 0.0, 1.0);
            if (editorDragMode_ == 1 && editorDragIndex_ >= 0 && editorDragIndex_ < static_cast<int>(editorProject_.annotations.size())) {
                ClipAnnotation& a = editorProject_.annotations[editorDragIndex_];
                a.x2 = nx;
                a.y2 = ny;
                RequestRedraw();
            } else if (editorDragMode_ == 2 && editorDragIndex_ >= 0 && editorDragIndex_ < static_cast<int>(editorProject_.annotations.size())) {
                ClipAnnotation& a = editorProject_.annotations[editorDragIndex_];
                const double dx = nx - editorDragStartNx_, dy = ny - editorDragStartNy_;
                const double loX = std::min(editorDragOrigX1_, editorDragOrigX2_), hiX = std::max(editorDragOrigX1_, editorDragOrigX2_);
                double ddx = dx;
                if (loX + ddx < 0.0) ddx = -loX;
                if (hiX + ddx > 1.0) ddx = 1.0 - hiX;
                const double loY = std::min(editorDragOrigY1_, editorDragOrigY2_), hiY = std::max(editorDragOrigY1_, editorDragOrigY2_);
                double ddy = dy;
                if (loY + ddy < 0.0) ddy = -loY;
                if (hiY + ddy > 1.0) ddy = 1.0 - hiY;
                const double n1x = editorDragOrigX1_ + ddx, n1y = editorDragOrigY1_ + ddy;
                const double n2x = editorDragOrigX2_ + ddx, n2y = editorDragOrigY2_ + ddy;
                if (std::fabs(n1x - a.x1) > 1e-5 || std::fabs(n1y - a.y1) > 1e-5 || std::fabs(n2x - a.x2) > 1e-5 || std::fabs(n2y - a.y2) > 1e-5) {
                    a.x1 = n1x; a.y1 = n1y; a.x2 = n2x; a.y2 = n2y;
                    markDirty();
                    RequestRedraw();
                }
            } else if (editorDragMode_ == 6) {
                editorPlayheadSec_ = nx * clipDur;
                RequestRedraw();
            }
        }
        if (!input_.down && (editorDragMode_ == 1 || editorDragMode_ == 2)) {
            const int idx = editorDragIndex_;
            if (idx >= 0 && idx < static_cast<int>(editorProject_.annotations.size())) {
                ClipAnnotation& a = editorProject_.annotations[idx];
                if (editorDragMode_ == 1) {
                    const float dxPx = static_cast<float>(std::fabs(a.x2 - a.x1)) * pw;
                    const float dyPx = static_cast<float>(std::fabs(a.y2 - a.y1)) * ph;
                    if (dxPx < 6.0f && dyPx < 6.0f) {
                        editorProject_.annotations.erase(editorProject_.annotations.begin() + idx);
                        if (!editorUndo_.empty()) editorUndo_.pop_back();  // discard the no-op creation snapshot
                        editorSelected_ = -1;
                        editorFieldsLoadedFor_ = -2;
                        editorDragIndex_ = -1;
                    } else {
                        markDirty();
                    }
                } else {
                    markDirty();
                }
            }
            editorDragMode_ = 0;
            RequestRedraw();
        }
        if (editorDragMode_ == 6 && !input_.down) editorDragMode_ = 0;
    }

    EnsureEditorFrame();
    ui_->FillRect(px, py, pw, ph, Rgb(8, 10, 14), 6.0f);
    if (ID2D1Bitmap* bmp = ThumbBitmap(editorFrameBmpPath_)) {
        const ClipViewRect zview = ComputeClipView(editorProject_, clipTimeNow(), cropNX, cropNY, cropNW, cropNH);
        ui_->DrawImageRect(bmp, static_cast<float>(zview.x), static_cast<float>(zview.y), static_cast<float>(zview.w), static_cast<float>(zview.h), px, py,
                           pw, ph);
    } else {
        ui_->Text(px + 12, py + ph * 0.5f - 12, pw - 24, 24, L"Кадр предпросмотра недоступен", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted,
                  DWRITE_TEXT_ALIGNMENT_CENTER, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    ui_->StrokeRect(px, py, pw, ph, kBorderLight, 6.0f, 1.0f);
    ui_->PushClip(px, py, pw, ph);
    DrawPreviewAnnotations(*ui_, editorPreviewRect_, editorProject_, clipTimeNow(), editorSelected_);
    ui_->PopClip();

    // Timeline: filmstrip of the source with a blue trim-range band and two draggable handles.
    {
        const float labelY = timelineLabelY;
        const double ct = clipTimeNow();
        ui_->Text(contentX, labelY, contentW * 0.5f, 20, L"Позиция в клипе (клик по шкале или перетаскивание)", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        ui_->Text(contentX + contentW * 0.5f, labelY, contentW * 0.5f, 20, FormatStrW(L"%.2f / %.2f с", ct, clipDur), 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText,
                  DWRITE_TEXT_ALIGNMENT_TRAILING);
        const float trackX = contentX, trackW = contentW;
        const double speedNow = std::clamp(editorProject_.speed, 0.25, 4.0);
        const float selX0 = trackX + static_cast<float>(editorProject_.trimStartSec / dur) * trackW;
        const float selX1 = trackX + static_cast<float>(editorProject_.trimEndSec / dur) * trackW;
        auto trimFromX = [&](bool left, float mx) {
            if (!(uiState_.activeEdit == 7805 || uiState_.activeEdit == 7806)) {
                const double t = std::clamp(static_cast<double>((mx - trackX) / std::max(1.0f, trackW)), 0.0, 1.0) * dur;
                if (left) {
                    const double ns = std::clamp(t, 0.0, editorProject_.trimEndSec - 0.10);
                    if (std::fabs(ns - editorProject_.trimStartSec) > 1e-4) {
                        editorProject_.trimStartSec = ns;
                        editorTrimStartText_ = FormatStrW(L"%.2f", ns);
                        editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
                        markDirty();
                    }
                } else {
                    const double ne = std::clamp(t, editorProject_.trimStartSec + 0.10, dur);
                    if (std::fabs(ne - editorProject_.trimEndSec) > 1e-4) {
                        editorProject_.trimEndSec = ne;
                        editorTrimEndText_ = FormatStrW(L"%.2f", ne);
                        editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
                        markDirty();
                    }
                }
            }
            RequestRedraw();
        };
        auto scrubFromX = [&](float mx) {
            const double srcT = std::clamp(static_cast<double>((mx - trackX) / std::max(1.0f, trackW)), 0.0, 1.0) * dur;
            editorPlayheadSec_ = std::clamp((srcT - editorProject_.trimStartSec) / speedNow, 0.0, clipDur);
            RequestRedraw();
        };
        const bool inTrackZone = ui_->Hover(trackX, trackTop - 8.0f, trackW, trackH + 16.0f);
        if (input_.clicked && inTrackZone) {
            const float mx = input_.mx;
            const float d0 = std::fabs(mx - selX0), d1 = std::fabs(mx - selX1);
            if (d0 <= 11.0f || d1 <= 11.0f) {
                ui_->SetConsumeClick();
                commitEditorField();
                syncTrim();
                PushEditorUndo();
                editorDragMode_ = (d0 <= d1) ? 4 : 5;
                trimFromX(editorDragMode_ == 4, mx);
            } else {
                ui_->SetConsumeClick();
                commitEditorField();
                syncTrim();
                editorDragMode_ = 3;
                scrubFromX(mx);
            }
        } else if ((editorDragMode_ == 3 || editorDragMode_ == 4 || editorDragMode_ == 5) && input_.down) {
            if (editorDragMode_ == 3) scrubFromX(input_.mx);
            else trimFromX(editorDragMode_ == 4, input_.mx);
        }
        if (!input_.down && (editorDragMode_ == 3 || editorDragMode_ == 4 || editorDragMode_ == 5)) {
            if (editorDragMode_ == 4 || editorDragMode_ == 5) SaveEditorProject();
            editorDragMode_ = 0;
            RequestRedraw();
        }

        // Filmstrip thumbnails across the whole source duration.
        ui_->PushClip(trackX, trackTop, trackW, trackH);
        ui_->FillRect(trackX, trackTop, trackW, trackH, Rgb(10, 12, 18), 0.0f);
        const float tileH = trackH - 8.0f;
        const float srcAspect = (editorWidth_ > 0 && editorHeight_ > 0) ? static_cast<float>(editorWidth_) / static_cast<float>(editorHeight_) : 16.0f / 9.0f;
        const float tileW = std::max(28.0f, tileH * srcAspect);
        const int tiles = std::max(1, static_cast<int>(std::ceil(trackW / tileW)));
        const int stripCount = static_cast<int>(editorStripBmps_.size());
        for (int ti = 0; ti < tiles; ++ti) {
            const float tx = trackX + static_cast<float>(ti) * tileW;
            const float tw = std::min(tileW, trackX + trackW - tx);
            if (tw <= 0.5f) break;
            ID2D1Bitmap* bmp = nullptr;
            if (stripCount > 0) {
                const int si = std::clamp(ti * stripCount / tiles, 0, stripCount - 1);
                if (!editorStripBmps_[si].empty()) bmp = ThumbBitmap(editorStripBmps_[si]);
            }
            if (bmp) ui_->DrawImageRect(bmp, 0.0f, 0.0f, 1.0f, 1.0f, tx, trackTop + 4.0f, tw, tileH);
            else ui_->FillRect(tx, trackTop + 4.0f, tw, tileH, kPanelAlt, 0.0f);
        }
        ui_->PopClip();
        // Dim the parts outside [start, end].
        if (selX0 > trackX) ui_->FillRect(trackX, trackTop, selX0 - trackX, trackH, Rgba(8, 10, 14, 165));
        if (selX1 < trackX + trackW) ui_->FillRect(selX1, trackTop, trackX + trackW - selX1, trackH, Rgba(8, 10, 14, 165));
        const float bandW = std::max(2.0f, selX1 - selX0);
        ui_->FillRect(selX0, trackTop, bandW, trackH, Rgba(59, 130, 246, 48));
        ui_->StrokeRect(selX0 - 1.0f, trackTop - 1.0f, bandW + 2.0f, trackH + 2.0f, kAccent, 4.0f, 2.0f);
        ui_->StrokeRect(trackX, trackTop, trackW, trackH, kBorderLight, 5.0f, 1.0f);
        // Current playhead inside the selected range.
        const double playSrc = BuildClipTimeMap(editorProject_).SourceFromOutput(ct);
        const float playX = std::clamp(trackX + static_cast<float>(playSrc / dur) * trackW, trackX + 1.0f, trackX + trackW - 1.0f);
        ui_->Line(playX, trackTop + 3.0f, playX, trackTop + trackH - 3.0f, Rgb(245, 247, 250), 2.0f);
        // Handles.
        auto drawHandle = [&](float hx, bool active) {
            ui_->FillRect(hx - 6.0f, trackTop - 5.0f, 12.0f, trackH + 10.0f, active ? kAccentHover : kAccent, 4.0f);
            ui_->FillRect(hx - 1.5f, trackTop + 7.0f, 3.0f, trackH - 14.0f, Rgb(255, 255, 255), 1.5f);
        };
        const bool hoverLeft = inTrackZone && std::fabs(input_.mx - selX0) <= 11.0f && (std::fabs(input_.mx - selX0) <= std::fabs(input_.mx - selX1) || std::fabs(input_.mx - selX1) > 11.0f);
        const bool hoverRight = inTrackZone && std::fabs(input_.mx - selX1) <= 11.0f && !hoverLeft;
        drawHandle(selX0, editorDragMode_ == 4 || hoverLeft);
        drawHandle(selX1, editorDragMode_ == 5 || hoverRight);
        // Timestamps under the handles (same style as desktop editors).
        auto fmtTime = [](double sec) {
            if (sec < 0.0) sec = 0.0;
            const int minutes = static_cast<int>(sec) / 60;
            const double secs = sec - minutes * 60.0;
            return FormatStrW(L"%02d:%05.2f", minutes, secs);
        };
        const float tsW = 92.0f;
        const float tsY = trackTop + trackH + 4.0f;
        const float stX = std::clamp(selX0 - 8.0f, contentX, contentX + contentW - tsW);
        const float enX = std::clamp(selX1 - tsW + 8.0f, contentX, contentX + contentW - tsW);
        ui_->Text(stX, tsY, tsW, 18, fmtTime(editorProject_.trimStartSec), 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kAccentHover);
        ui_->Text(enX, tsY, tsW, 18, fmtTime(editorProject_.trimEndSec), 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kAccentHover, DWRITE_TEXT_ALIGNMENT_TRAILING);

        // Exact trim fields and quick buttons (synced with the handles).
        ui_->Edit(7805, contentX, trimY, 105, L"Обрезка: начало, с", editorTrimStartText_, L"0");
        ui_->Edit(7806, contentX + 113, trimY, 105, L"Обрезка: конец, с", editorTrimEndText_, L"0");
        ui_->Text(contentX + 230, trimY + 22, contentW - 232, 34,
                  FormatStrW(L"Длительность после обработки: %.2f с (%.2f×)", clipDur, speedNow), 11.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary,
                  DWRITE_TEXT_ALIGNMENT_LEADING, true);
        const float bw = (contentW - 8.0f) * 0.5f;
        if (ui_->Button(7706, contentX, trimButtonsY, bw, 32, L"Начало здесь", ButtonStyle::Secondary)) {
            commitEditorField();
            syncTrim();
            const double newStart = std::clamp(currentSourceTime(), 0.0, dur - 0.05);
            if (newStart < editorProject_.trimEndSec - 0.05) {
                PushEditorUndo();
                editorProject_.trimStartSec = newStart;
                editorTrimStartText_ = FormatStrW(L"%.2f", newStart);
                editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
                markDirty();
            }
        }
        if (ui_->Button(7707, contentX + bw + 8.0f, trimButtonsY, bw, 32, L"Конец здесь", ButtonStyle::Secondary)) {
            commitEditorField();
            syncTrim();
            const double newEnd = std::clamp(currentSourceTime(), editorProject_.trimStartSec + 0.05, dur);
            if (newEnd > editorProject_.trimStartSec + 0.05) {
                PushEditorUndo();
                editorProject_.trimEndSec = newEnd;
                editorTrimEndText_ = FormatStrW(L"%.2f", newEnd);
                editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
                markDirty();
            }
        }
        // Speed and output framing.
        const float optW = (contentW - 10.0f) * 0.5f;
        const std::vector<std::wstring> speedOpts = {L"0.25×", L"0.5×", L"0.75×", L"1×", L"1.25×", L"1.5×", L"2×", L"3×", L"4×"};
        int speedIdx = 3;
        for (int i = 0; i < 9; ++i) if (std::fabs(kEditorSpeeds[i] - editorProject_.speed) < 0.02) speedIdx = i;
        const int newSpeedIdx = ui_->Combo(7820, contentX, optionsY, optW, L"Скорость", speedOpts, speedIdx);
        if (newSpeedIdx != speedIdx && newSpeedIdx >= 0 && newSpeedIdx < 9) {
            commitEditorField();
            syncSelected();
            syncWatermark();
            PushEditorUndo();
            editorProject_.speed = kEditorSpeeds[newSpeedIdx];
            editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
            markDirty();
            RequestRedraw();
        }
        const std::vector<std::wstring> aspectOpts = {L"Исходный", L"9:16 вертикальный", L"1:1 квадрат", L"4:5 вертикальный"};
        const int aspectIdx = std::clamp(editorProject_.aspect, 0, 3);
        const int newAspectIdx = ui_->Combo(7821, contentX + optW + 10.0f, optionsY, optW, L"Формат кадра", aspectOpts, aspectIdx);
        if (newAspectIdx != aspectIdx && newAspectIdx >= 0 && newAspectIdx < 4) {
            commitEditorField();
            syncSelected();
            syncWatermark();
            PushEditorUndo();
            editorProject_.aspect = newAspectIdx;
            markDirty();
            RequestRedraw();
        }
        if (ui_->Toggle(7822, contentX, optionsY + 58.0f, contentW, L"Сохранять тон звука при смене скорости", L"", editorProject_.preservePitch)) {
            PushEditorUndo();
            editorProject_.preservePitch = !editorProject_.preservePitch;
            markDirty();
        }
        if (ui_->Toggle(7843, contentX, smBaseY, contentW, L"Замедление участка", L"", editorProject_.slowmoEnabled)) {
            PushEditorUndo();
            commitEditorField();
            syncSlowmo();
            editorProject_.slowmoEnabled = !editorProject_.slowmoEnabled;
            if (editorProject_.slowmoEnabled) {
                if (editorProject_.slowmoEndSec <= editorProject_.slowmoStartSec + 0.05) {
                    editorProject_.slowmoStartSec = editorProject_.trimStartSec;
                    editorProject_.slowmoEndSec = std::min(editorProject_.trimEndSec, editorProject_.trimStartSec + 2.0);
                    editorSlowStartText_ = FormatStrW(L"%.2f", editorProject_.slowmoStartSec);
                    editorSlowEndText_ = FormatStrW(L"%.2f", editorProject_.slowmoEndSec);
                }
            }
            editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
            markDirty();
        }
        if (editorProject_.slowmoEnabled) {
            const float sfY = smBaseY + 42.0f;
            ui_->Edit(7840, contentX, sfY, 105, L"Слоу-мо: с", editorSlowStartText_, L"0");
            ui_->Edit(7841, contentX + 113, sfY, 105, L"Слоу-мо: по, с", editorSlowEndText_, L"0");
            const std::vector<std::wstring> slowOpts = {L"0.25×", L"0.5×", L"0.75×"};
            double sl = editorProject_.slowmoSpeed;
            int slIdx = std::fabs(sl - 0.25) < 0.02 ? 0 : (std::fabs(sl - 0.75) < 0.02 ? 2 : 1);
            const int newSl = ui_->Combo(7842, contentX + 230.0f, sfY, std::max(120.0f, contentW - 230.0f), L"Скорость участка", slowOpts, slIdx);
            if (newSl != slIdx && newSl >= 0 && newSl < 3) {
                PushEditorUndo();
                editorProject_.slowmoSpeed = newSl == 0 ? 0.25 : (newSl == 2 ? 0.75 : 0.5);
                editorPlayheadSec_ = std::clamp(editorPlayheadSec_, 0.0, editorProject_.OutputDurationSec());
                markDirty();
            }
        }
    }

    // ----- Right: inspector --------------------------------------------------------------------
    const float inspH = editorProject_.watermarkEnabled ? 880.0f : 660.0f;
    ui_->Panel(inspX, y, inspW, inspH, kPanel, kBorder, 12.0f);
    {
        const float ix = inspX + 16.0f, iw = inspW - 32.0f;
        float iy = y + 14.0f;
        ui_->Text(ix, iy, iw, 20, L"Аннотации", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
        if (ui_->Button(7713, inspX + inspW - 84.0f, y + 9.0f, 34.0f, 28.0f, L"↶", ButtonStyle::Secondary, !editorUndo_.empty())) {
            EditorUndo();
            return;
        }
        if (ui_->Button(7714, inspX + inspW - 44.0f, y + 9.0f, 34.0f, 28.0f, L"↷", ButtonStyle::Secondary, !editorRedo_.empty())) {
            EditorRedo();
            return;
        }
        iy += 28.0f;
        ui_->Text(ix, iy, iw, 18, L"Инструмент", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        iy += 22.0f;
        const float tbw = (iw - 8.0f) * 0.5f;
        for (int i = 0; i < 8; ++i) {
            const float bx = ix + (i % 2) * (tbw + 8.0f);
            const float by = iy + (i / 2) * 34.0f;
            const bool active = editorTool_ == kTools[i].tool;
            if (ui_->Button(7710 + i, bx, by, tbw, 30, kTools[i].name, active ? ButtonStyle::Primary : ButtonStyle::Secondary, true, 12.5f)) {
                commitEditorField();
                editorTool_ = kTools[i].tool;
                editorDragMode_ = 0;
            }
        }
        iy += 4 * 34.0f + 4.0f;
        ui_->Text(ix, iy, iw, 68,
                  L"Выберите инструмент и кликните или протяните по кадру. В режиме «Выбор» аннотации перетаскиваются, а клик по пустому месту перематывает клип. Отмена/повтор — Ctrl+Z / Ctrl+Y или кнопки ↶ ↷.",
                  11.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        iy += 72.0f;
        // Colour palette.
        ui_->Text(ix, iy + 1, 44, 20, L"Цвет:", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        const uint32_t curColor = (editorSelected_ >= 0 && editorSelected_ < static_cast<int>(editorProject_.annotations.size()))
                                      ? (editorProject_.annotations[editorSelected_].color & 0xFFFFFFu)
                                      : (editorDefaultColor_ & 0xFFFFFFu);
        for (int c = 0; c < 6; ++c) {
            const float cx = ix + 54.0f + c * 27.0f, cy = iy + 11.0f;
            const bool selCol = (curColor == kEditorColors[c]);
            ui_->Dot(cx, cy, 8.0f, 0xFF000000u | kEditorColors[c]);
            if (selCol) ui_->StrokeEllipse(cx, cy, 10.5f, 10.5f, kText, 1.6f);
            if (ui_->Hover(cx - 13.0f, cy - 13.0f, 26.0f, 26.0f)) {
                ui_->Text(cx - 40.0f, cy + 12.0f, 80.0f, 16.0f, kEditorColorNames[c], 10.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted,
                          DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            if (ui_->ClickRect(cx - 13.0f, cy - 13.0f, 26.0f, 26.0f)) {
                editorDefaultColor_ = kEditorColors[c];
                if (editorSelected_ >= 0 && editorSelected_ < static_cast<int>(editorProject_.annotations.size())) {
                    PushEditorUndo();
                    editorProject_.annotations[editorSelected_].color = kEditorColors[c];
                    markDirty();
                }
            }
        }
        iy += 30.0f;
        ui_->FillRect(ix, iy, iw, 1.0f, kBorder);
        iy += 10.0f;

        if (editorSelected_ >= 0 && editorSelected_ < static_cast<int>(editorProject_.annotations.size())) {
            ClipAnnotation& a = editorProject_.annotations[editorSelected_];
            ui_->Text(ix, iy, iw, 20, L"Выбрано: " + AnnotationTypeLabel(a.type), 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText);
            iy += 24.0f;
            if (a.type == AnnotationType::Text || a.type == AnnotationType::Marker) {
                ui_->Edit(7801, ix, iy, iw, L"Текст / подпись", editorTextValue_, L"текст");
                iy += 58.0f;
            }
            int newSize = a.size;
            if (a.type == AnnotationType::Zoom) {
                newSize = ui_->Stepper(7810, ix, iy + 3.0f, iw, L"Зум", a.size, 110, 400, 10, L" %");
            } else {
                newSize = ui_->Stepper(7810, ix, iy + 3.0f, iw, a.type == AnnotationType::Blur ? L"Размер блока" : L"Размер", a.size, 8, 120, 4, L" px");
            }
            if (newSize != a.size) {
                PushEditorUndo();
                a.size = newSize;
                markDirty();
            }
            iy += 38.0f;
            const float ew = (iw - 10.0f) * 0.5f;
            ui_->Edit(7803, ix, iy, ew, L"Начало, с", editorStartText_, L"0");
            ui_->Edit(7804, ix + ew + 10.0f, iy, ew, L"Конец, с (0 = конец)", editorEndText_, L"0");
            iy += 60.0f;
            if (ui_->Button(7711, ix, iy, iw, 32, L"Удалить аннотацию", ButtonStyle::Danger)) {
                PushEditorUndo();
                editorProject_.annotations.erase(editorProject_.annotations.begin() + editorSelected_);
                editorSelected_ = -1;
                editorFieldsLoadedFor_ = -2;
                editorDragMode_ = 0;
                editorDragIndex_ = -1;
                markDirty();
            }
            iy += 44.0f;
        } else {
            ui_->Text(ix, iy, iw, 44, L"Аннотация не выбрана. Добавьте новую с помощью инструментов выше или выберите существующую на превью.", 11.5f,
                      DWRITE_FONT_WEIGHT_NORMAL, kTextMuted, DWRITE_TEXT_ALIGNMENT_LEADING, true);
            iy += 52.0f;
        }
        int activeInFrame = 0;
        const double ct = clipTimeNow();
        for (const auto& a : editorProject_.annotations) if (editorProject_.IsActive(a, ct)) ++activeInFrame;
        ui_->Text(ix, iy, iw, 20, FormatStrW(L"Всего аннотаций: %d · в текущем кадре: %d", static_cast<int>(editorProject_.annotations.size()), activeInFrame),
                  11.5f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
        iy += 24.0f;
        if (!editorProject_.annotations.empty()) {
            if (ui_->Button(7712, ix, iy, iw, 30, L"Удалить все аннотации", ButtonStyle::Secondary, true, 12.5f)) {
                PushEditorUndo();
                editorProject_.annotations.clear();
                editorSelected_ = -1;
                editorFieldsLoadedFor_ = -2;
                editorDragMode_ = 0;
                editorDragIndex_ = -1;
                markDirty();
            }
        }
        // Watermark controls.
        iy += 10.0f;
        ui_->FillRect(ix, iy, iw, 1.0f, kBorder);
        iy += 10.0f;
        if (ui_->Toggle(7835, ix, iy, iw, L"Водяной знак", L"Текст поверх видео во всех кадрах", editorProject_.watermarkEnabled)) {
            PushEditorUndo();
            editorProject_.watermarkEnabled = !editorProject_.watermarkEnabled;
            markDirty();
        }
        iy += 54.0f;
        if (editorProject_.watermarkEnabled) {
            ui_->Edit(7830, ix, iy, iw, L"Текст водяного знака", editorWatermarkText_, L"ScreenReplay");
            iy += 58.0f;
            static const wchar_t* kCorners[] = {L"Сверху слева", L"Сверху справа", L"Снизу слева", L"Снизу справа"};
            const std::vector<std::wstring> cornerOpts = {kCorners[0], kCorners[1], kCorners[2], kCorners[3]};
            const int oldCorner = std::clamp(editorProject_.watermarkCorner, 0, 3);
            const int newCorner = ui_->Combo(7831, ix, iy, iw, L"Положение", cornerOpts, oldCorner);
            if (newCorner != oldCorner) {
                PushEditorUndo();
                editorProject_.watermarkCorner = newCorner;
                markDirty();
            }
            iy += 58.0f;
            const int newWmSize = ui_->Stepper(7832, ix, iy + 3.0f, iw, L"Размер", editorProject_.watermarkSize, 12, 96, 4, L" px");
            if (newWmSize != editorProject_.watermarkSize) {
                PushEditorUndo();
                editorProject_.watermarkSize = newWmSize;
                markDirty();
            }
            iy += 38.0f;
            const int newWmOpacity = ui_->Stepper(7833, ix, iy + 3.0f, iw, L"Прозрачность", editorProject_.watermarkOpacity, 10, 100, 10, L" %");
            if (newWmOpacity != editorProject_.watermarkOpacity) {
                PushEditorUndo();
                editorProject_.watermarkOpacity = newWmOpacity;
                markDirty();
            }
            iy += 38.0f;
        }
    }

    Track(y + std::max(leftPanelH, inspH));
    if (editorProjectDirty_ && !input_.down) SaveEditorProject();
}

}  // namespace sr::ui

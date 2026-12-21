#include "ui/Ui.h"

#include "common/Localization.h"

#include <algorithm>
#include <cmath>

namespace sr::ui {

using Microsoft::WRL::ComPtr;

Ui::Ui(ID2D1RenderTarget* rt, IDWriteFactory* dw, Input& in, UiState& st) : rt_(rt), dw_(dw), in_(in), st_(st) {}

void Ui::OnDeviceLost() {
    brushes_.clear();
}

ID2D1SolidColorBrush* Ui::Brush(uint32_t color) {
    auto it = brushes_.find(color);
    if (it != brushes_.end()) return it->second.Get();
    ComPtr<ID2D1SolidColorBrush> b;
    const D2D1_COLOR_F c = D2D1::ColorF(static_cast<float>((color >> 16) & 0xFF) / 255.0f, static_cast<float>((color >> 8) & 0xFF) / 255.0f,
                                        static_cast<float>(color & 0xFF) / 255.0f, static_cast<float>((color >> 24) & 0xFF) / 255.0f);
    if (FAILED(rt_->CreateSolidColorBrush(c, &b))) return nullptr;
    brushes_[color] = b;
    return b.Get();
}

IDWriteTextFormat* Ui::Format(float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align, DWRITE_WORD_WRAPPING wrap) {
    const auto key = std::make_tuple(static_cast<int>(size * 10.0f + 0.5f), static_cast<int>(weight), static_cast<int>(align), static_cast<int>(wrap));
    auto it = formats_.find(key);
    if (it != formats_.end()) return it->second.Get();
    ComPtr<IDWriteTextFormat> f;
    if (FAILED(dw_->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"ru-RU", &f))) return nullptr;
    f->SetTextAlignment(align);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    f->SetWordWrapping(wrap);
    formats_[key] = f;
    return f.Get();
}

void Ui::BeginFrame() {
    clickHandled_ = false;
    beginEdit_ = false;
    clipDepth_ = 0;
    blockClicks_ = st_.openCombo != -1;  // popup opened in an earlier frame is modal for clicks
    popup_ = Popup{};
}

void Ui::FillRect(float x, float y, float w, float h, uint32_t color, float radius) {
    if (w <= 0 || h <= 0) return;
    ID2D1SolidColorBrush* b = Brush(color);
    if (!b) return;
    const D2D1_RECT_F r = D2D1::RectF(x, y, x + w, y + h);
    if (radius > 0.01f) rt_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), b);
    else rt_->FillRectangle(r, b);
}

void Ui::StrokeRect(float x, float y, float w, float h, uint32_t color, float radius, float thickness) {
    if (w <= 0 || h <= 0) return;
    ID2D1SolidColorBrush* b = Brush(color);
    if (!b) return;
    const D2D1_RECT_F r = D2D1::RectF(x + thickness * 0.5f, y + thickness * 0.5f, x + w - thickness * 0.5f, y + h - thickness * 0.5f);
    if (radius > 0.01f) rt_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), b, thickness);
    else rt_->DrawRectangle(r, b, thickness);
}

void Ui::Text(float x, float y, float w, float h, const std::wstring& text, float size, DWRITE_FONT_WEIGHT weight, uint32_t color,
              DWRITE_TEXT_ALIGNMENT align, bool wrap, DWRITE_PARAGRAPH_ALIGNMENT valign, DWRITE_WORD_WRAPPING wrapping) {
    if (text.empty()) return;
    const std::wstring trText = Tr(text);
    IDWriteTextFormat* f = Format(size, weight, align, wrap ? DWRITE_WORD_WRAPPING_WRAP : wrapping);
    ID2D1SolidColorBrush* b = Brush(color);
    if (!f || !b) return;
    float ty = y;
    if (valign == DWRITE_PARAGRAPH_ALIGNMENT_CENTER) ty = y + (h - size * 1.32f) * 0.5f;
    else if (valign == DWRITE_PARAGRAPH_ALIGNMENT_FAR) ty = y + h - size * 1.32f;
    const D2D1_RECT_F r = D2D1::RectF(x, ty, x + w, ty + h + (wrap ? 2.0f : size * 0.4f));
    rt_->DrawTextW(trText.c_str(), static_cast<UINT32>(trText.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Ui::Panel(float x, float y, float w, float h, uint32_t fill, uint32_t border, float radius) {
    // Soft drop shadow.
    FillRect(x + 1, y + 2, w, h, Rgba(0, 0, 0, 40), radius);
    FillRect(x, y, w, h, fill, radius);
    if ((border >> 24) != 0) StrokeRect(x, y, w, h, border, radius, 1.0f);
}

void Ui::Progress(float x, float y, float w, float h, float fraction, uint32_t fill, uint32_t bg) {
    fraction = std::clamp(fraction, 0.0f, 1.0f);
    FillRect(x, y, w, h, bg, h * 0.5f);
    if (fraction > 0.0f) FillRect(x, y, std::max(h, w * fraction), h, fill, h * 0.5f);
}

void Ui::Dot(float cx, float cy, float r, uint32_t color) {
    ID2D1SolidColorBrush* b = Brush(color);
    if (b) rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), b);
}

void Ui::FillEllipse(float cx, float cy, float rx, float ry, uint32_t color) {
    if (rx <= 0 || ry <= 0) return;
    ID2D1SolidColorBrush* b = Brush(color);
    if (b) rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), b);
}

void Ui::StrokeEllipse(float cx, float cy, float rx, float ry, uint32_t color, float thickness) {
    if (rx <= 0 || ry <= 0) return;
    ID2D1SolidColorBrush* b = Brush(color);
    if (b) rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), b, thickness);
}

void Ui::Line(float x1, float y1, float x2, float y2, uint32_t color, float thickness) {
    ID2D1SolidColorBrush* b = Brush(color);
    if (b) rt_->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), b, thickness);
}

void Ui::FillTriangle(float x1, float y1, float x2, float y2, float x3, float y3, uint32_t color) {
    ID2D1SolidColorBrush* b = Brush(color);
    if (!b) return;
    Microsoft::WRL::ComPtr<ID2D1Factory> factory;
    rt_->GetFactory(&factory);
    if (!factory) return;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo)) || !geo) return;
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink)) || !sink) return;
    sink->BeginFigure(D2D1::Point2F(x1, y1), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(x2, y2));
    sink->AddLine(D2D1::Point2F(x3, y3));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (SUCCEEDED(sink->Close())) rt_->FillGeometry(geo.Get(), b);
}

void Ui::PushClip(float x, float y, float w, float h) {
    rt_->PushAxisAlignedClip(D2D1::RectF(x, y, x + w, y + h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ++clipDepth_;
}

void Ui::PopClip() {
    if (clipDepth_ > 0) {
        rt_->PopAxisAlignedClip();
        --clipDepth_;
    }
}

bool Ui::Hover(float x, float y, float w, float h) const {
    return in_.mx >= x && in_.mx < x + w && in_.my >= y && in_.my < y + h;
}

void Ui::DrawImage(ID2D1Bitmap* bmp, float x, float y, float w, float h) {
    if (bmp) rt_->DrawBitmap(bmp, D2D1::RectF(x, y, x + w, y + h), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void Ui::DrawImageRect(ID2D1Bitmap* bmp, float sx, float sy, float sw, float sh, float dx, float dy, float dw, float dh) {
    if (!bmp) return;
    const D2D1_SIZE_F sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;
    const D2D1_RECT_F src = D2D1::RectF(sx * sz.width, sy * sz.height, (sx + sw) * sz.width, (sy + sh) * sz.height);
    const D2D1_RECT_F dst = D2D1::RectF(dx, dy, dx + dw, dy + dh);
    rt_->DrawBitmap(bmp, &dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
}

bool Ui::TakeClick(float x, float y, float w, float h) {
    if (!in_.clicked || clickHandled_ || blockClicks_) return false;
    if (!Hover(x, y, w, h)) return false;
    clickHandled_ = true;
    return true;
}

bool Ui::Button(int id, float x, float y, float w, float h, const std::wstring& label, ButtonStyle style, bool enabled, float fontSize) {
    (void)id;
    const bool hover = enabled && Hover(x, y, w, h);
    uint32_t bg = kPanelAlt, border = kBorderLight, fg = kText;
    switch (style) {
        case ButtonStyle::Primary: bg = hover ? kAccentHover : kAccent; border = 0; fg = Rgb(255, 255, 255); break;
        case ButtonStyle::Danger: bg = hover ? Rgb(220, 60, 60) : kDanger; border = 0; fg = Rgb(255, 255, 255); break;
        case ButtonStyle::Success: bg = hover ? Rgb(40, 210, 105) : kSuccess; border = 0; fg = Rgb(8, 25, 14); break;
        case ButtonStyle::Ghost: bg = hover ? kPanelHover : 0; border = 0; fg = hover ? kText : kTextSecondary; break;
        case ButtonStyle::Secondary: bg = hover ? kPanelHover : kPanelAlt; break;
    }
    if (!enabled) {
        bg = kPanel;
        border = kBorder;
        fg = kTextMuted;
    }
    if (bg) FillRect(x, y, w, h, bg, 8.0f);
    if (border) StrokeRect(x, y, w, h, border, 8.0f);
    Text(x, y, w, h, label, fontSize, DWRITE_FONT_WEIGHT_SEMI_BOLD, fg, DWRITE_TEXT_ALIGNMENT_CENTER, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    return enabled && TakeClick(x, y, w, h);
}

bool Ui::Toggle(int id, float x, float y, float w, const std::wstring& label, const std::wstring& description, bool value, bool enabled) {
    (void)id;
    const float rowH = description.empty() ? 36.0f : 48.0f;
    const bool hover = enabled && Hover(x, y, w, rowH);
    Text(x, y + (description.empty() ? 7.0f : 2.0f), w - 60.0f, 22.0f, label, 14.0f, DWRITE_FONT_WEIGHT_NORMAL, enabled ? kText : kTextMuted);
    if (!description.empty()) Text(x, y + 23.0f, w - 60.0f, 18.0f, description, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextMuted);
    const float sw = 44.0f, sh = 24.0f;
    const float sx = x + w - sw, sy = y + (rowH - sh) * 0.5f;
    const uint32_t track = !enabled ? kTrack : (value ? (hover ? kAccentHover : kAccent) : (hover ? Rgb(58, 66, 82) : kTrack));
    FillRect(sx, sy, sw, sh, track, sh * 0.5f);
    const float kx = value ? sx + sw - sh * 0.5f : sx + sh * 0.5f;
    Dot(kx, sy + sh * 0.5f, sh * 0.5f - 3.0f, enabled ? Rgb(245, 247, 250) : kTextMuted);
    if (enabled && TakeClick(x, y, w, rowH)) return true;
    return false;
}

int Ui::Slider(int id, float x, float y, float w, const std::wstring& label, int value, int minValue, int maxValue, const std::wstring& suffix) {
    if (maxValue <= minValue) return value;
    Text(x, y, w - 120.0f, 20.0f, label, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    const std::wstring valText = std::to_wstring(value) + suffix;
    Text(x + w - 150.0f, y, 150.0f, 20.0f, valText, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText, DWRITE_TEXT_ALIGNMENT_TRAILING);
    const float trackX = x + 8.0f, trackW = w - 16.0f, ty = y + 34.0f;
    const float t = static_cast<float>(value - minValue) / static_cast<float>(maxValue - minValue);
    const bool hover = Hover(x, y + 22.0f, w, 28.0f);
    if (in_.clicked && hover && !clickHandled_ && st_.activeSlider == -1) {
        st_.activeSlider = id;
        clickHandled_ = true;
    }
    if (st_.activeSlider == id) {
        if (!in_.down) {
            st_.activeSlider = -1;
        } else {
            const float nt = std::clamp((in_.mx - trackX) / trackW, 0.0f, 1.0f);
            const int nv = static_cast<int>(std::lround(minValue + nt * (maxValue - minValue)));
            if (nv != value) value = nv;
        }
    }
    const float curT = static_cast<float>(value - minValue) / static_cast<float>(maxValue - minValue);
    FillRect(trackX, ty - 2.0f, trackW, 4.0f, kTrack, 2.0f);
    FillRect(trackX, ty - 2.0f, trackW * curT, 4.0f, kAccent, 2.0f);
    Dot(trackX + trackW * curT, ty, (st_.activeSlider == id || hover) ? 8.0f : 7.0f, Rgb(245, 247, 250));
    return value;
}

int Ui::Stepper(int id, float x, float y, float w, const std::wstring& label, int value, int minValue, int maxValue, int step,
                const std::wstring& suffix) {
    Text(x, y, w - 170.0f, 20.0f, label, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    const float by = y - 3.0f, bh = 28.0f, bw = 28.0f;
    const float plusX = x + w - bw, valX = plusX - 86.0f, minusX = valX - bw;
    if (Button(id * 3 + 1, minusX, by, bw, bh, L"−", ButtonStyle::Secondary, value > minValue, 15.0f)) value = std::max(minValue, value - step);
    FillRect(valX, by, 86.0f, bh, kPanelAlt, 6.0f);
    Text(valX, by, 86.0f, bh, std::to_wstring(value) + suffix, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, kText, DWRITE_TEXT_ALIGNMENT_CENTER, false,
         DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (Button(id * 3 + 2, plusX, by, bw, bh, L"+", ButtonStyle::Secondary, value < maxValue, 15.0f)) value = std::min(maxValue, value + step);
    return value;
}

int Ui::Combo(int id, float x, float y, float w, const std::wstring& label, const std::vector<std::wstring>& options, int current) {
    auto pit = st_.pendingCombo.find(id);
    if (pit != st_.pendingCombo.end()) {
        current = pit->second;
        st_.pendingCombo.erase(pit);
    }
    if (!label.empty()) Text(x, y, w, 20.0f, label, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    const float by = label.empty() ? y : y + 20.0f, bh = 32.0f;
    const bool hover = Hover(x, by, w, bh);
    const bool open = st_.openCombo == id;
    FillRect(x, by, w, bh, hover ? kPanelHover : kPanelAlt, 8.0f);
    StrokeRect(x, by, w, bh, open ? kAccent : kBorderLight, 8.0f);
    const std::wstring cur = (current >= 0 && current < static_cast<int>(options.size())) ? options[current] : L"";
    Text(x + 12.0f, by, w - 36.0f, bh, cur, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, kText, DWRITE_TEXT_ALIGNMENT_LEADING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    Text(x + w - 26.0f, by, 18.0f, bh, open ? L"▴" : L"▾", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary, DWRITE_TEXT_ALIGNMENT_CENTER, false,
         DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const bool clickedNow = TakeClick(x, by, w, bh);
    if (clickedNow) {
        st_.openCombo = open ? -1 : id;
        st_.activeEdit = -1;  // close text editing focus
    }
    if (st_.openCombo == id) {
        popup_.active = true;
        popup_.id = id;
        popup_.x = x;
        popup_.y = by + bh + 4.0f;
        popup_.w = w;
        popup_.items = options;
        popup_.selected = current;
        popup_.openedThisFrame = clickedNow;
    }
    return current;
}

bool Ui::Segment(int id, float x, float y, float w, float h, const std::vector<std::wstring>& options, int& current) {
    (void)id;
    if (options.empty()) return false;
    FillRect(x, y, w, h, kPanelAlt, 8.0f);
    const float sw = w / static_cast<float>(options.size());
    bool changed = false;
    for (size_t i = 0; i < options.size(); ++i) {
        const float sx = x + sw * static_cast<float>(i);
        const bool sel = static_cast<int>(i) == current;
        const bool hover = Hover(sx, y, sw, h);
        if (sel) FillRect(sx + 2, y + 2, sw - 4, h - 4, kAccent, 6.0f);
        else if (hover) FillRect(sx + 2, y + 2, sw - 4, h - 4, kPanelHover, 6.0f);
        Text(sx, y, sw, h, options[i], 13.0f, sel ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, sel ? Rgb(255, 255, 255) : kTextSecondary,
             DWRITE_TEXT_ALIGNMENT_CENTER, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (TakeClick(sx, y, sw, h) && !sel) {
            current = static_cast<int>(i);
            changed = true;
        }
    }
    return changed;
}

bool Ui::NavItem(int id, float x, float y, float w, float h, const std::wstring& label, bool active) {
    (void)id;
    const bool hover = Hover(x, y, w, h);
    if (active) FillRect(x, y, w, h, kNavActive, 8.0f);
    else if (hover) FillRect(x, y, w, h, kPanelAlt, 8.0f);
    if (active) FillRect(x, y + 9.0f, 3.0f, h - 18.0f, kAccent, 1.5f);
    Text(x + 18.0f, y, w - 24.0f, h, label, 14.0f, active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, active ? kText : (hover ? kText : kTextSecondary),
         DWRITE_TEXT_ALIGNMENT_LEADING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    return TakeClick(x, y, w, h);
}

bool Ui::Edit(int id, float x, float y, float w, const std::wstring& label, std::wstring& value, const std::wstring& placeholder) {
    const float fy = label.empty() ? y : y + 20.0f;
    const float fh = 32.0f;
    if (!label.empty()) Text(x, y, w, 20.0f, label, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, kTextSecondary);
    const bool hover = Hover(x, fy, w, fh);
    const bool editing = st_.activeEdit == id;
    bool committed = false;

    if (TakeClick(x, fy, w, fh)) {
        if (st_.activeEdit != -1 && st_.activeEdit != id && st_.editTarget) {
            *st_.editTarget = st_.editBuffer;
            committedAny_ = true;
        }
        st_.activeEdit = id;
        st_.editBuffer = value;
        st_.editTarget = &value;
        beginEdit_ = true;
        beginEdit_ = true;
    }
    if (editing) {
        for (wchar_t c : in_.chars) {
            if (c >= 32 && c != 127 && st_.editBuffer.size() < 300) st_.editBuffer.push_back(c);
        }
        for (UINT k : in_.keys) {
            if (k == VK_BACK && !st_.editBuffer.empty()) st_.editBuffer.pop_back();
            else if (k == VK_RETURN) {
                value = st_.editBuffer;
                st_.activeEdit = -1;
                st_.editTarget = nullptr;
                committed = true;
                committedAny_ = true;
            } else if (k == VK_ESCAPE) {
                st_.activeEdit = -1;
                st_.editTarget = nullptr;
            }
        }
    }
    FillRect(x, fy, w, fh, editing ? Rgb(21, 26, 36) : (hover ? kPanelHover : kPanelAlt), 8.0f);
    StrokeRect(x, fy, w, fh, editing ? kAccent : kBorderLight, 8.0f);
    PushClip(x + 2, fy, w - 4, fh);
    std::wstring shown;
    uint32_t color = kText;
    if (editing) {
        shown = st_.editBuffer + L"|";
    } else if (value.empty()) {
        shown = placeholder;
        color = kTextMuted;
    } else {
        shown = value;
    }
    if (shown.empty() && !editing) shown = L" ";
    Text(x + 10.0f, fy, w - 20.0f, fh, shown, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, color, DWRITE_TEXT_ALIGNMENT_LEADING, false,
         DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    PopClip();
    return committed;
}

void Ui::EndFrame() {
    // Commit text editing when clicking somewhere else.
    if (st_.activeEdit != -1 && in_.clicked && !beginEdit_) {
        if (st_.editTarget) {
            *st_.editTarget = st_.editBuffer;
            committedAny_ = true;
        }
        st_.activeEdit = -1;
        st_.editTarget = nullptr;
        redrawRequested_ = true;
    }
    if (st_.activeSlider != -1 && !in_.down) st_.activeSlider = -1;

    if (!popup_.active) {
        if (st_.openCombo != -1 && !in_.down) st_.openCombo = -1;
        return;
    }
    // Popup list drawn above everything else.
    const float itemH = 28.0f;
    const float ph = static_cast<float>(popup_.items.size()) * itemH + 8.0f;
    float py = popup_.y;
    if (py + ph > rt_->GetSize().height - 8.0f) py = popup_.y - ph - 44.0f;
    const float px = popup_.x, pw = popup_.w;
    FillRect(px + 2, py + 3, pw, ph, Rgba(0, 0, 0, 90), 8.0f);
    FillRect(px, py, pw, ph, kPanelAlt, 8.0f);
    StrokeRect(px, py, pw, ph, kBorderLight, 8.0f);
    for (size_t i = 0; i < popup_.items.size(); ++i) {
        const float iy = py + 4.0f + itemH * static_cast<float>(i);
        const bool hov = Hover(px, iy, pw, itemH);
        const bool sel = static_cast<int>(i) == popup_.selected;
        if (hov) FillRect(px + 4, iy, pw - 8, itemH, kPanelHover, 5.0f);
        Text(px + 12, iy, pw - 24, itemH, popup_.items[i], 13.0f, sel ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             sel ? Rgb(130, 175, 255) : kText, DWRITE_TEXT_ALIGNMENT_LEADING, false, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    if (in_.clicked && !popup_.openedThisFrame) {
        if (Hover(px, py, pw, ph)) {
            if (!clickHandled_) {
                clickHandled_ = true;
                const int idx = static_cast<int>((in_.my - (py + 4.0f)) / itemH);
                if (idx >= 0 && idx < static_cast<int>(popup_.items.size())) st_.pendingCombo[popup_.id] = idx;
                st_.openCombo = -1;
                redrawRequested_ = true;
            }
        } else {
            // Click outside closes the popup regardless of whether another widget consumed the click.
            st_.openCombo = -1;
            redrawRequested_ = true;
        }
    }
}

}  // namespace sr::ui

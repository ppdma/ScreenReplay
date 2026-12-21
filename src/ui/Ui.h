// Minimal immediate-mode Direct2D/DirectWrite widget toolkit (no animations, no background work).
#pragma once

#include "common/Common.h"
#include "ui/Theme.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace sr::ui {

struct Input {
    float mx = -1.0f;
    float my = -1.0f;
    bool down = false;      // left button currently held
    bool clicked = false;   // WM_LBUTTONDOWN since last frame
    bool released = false;  // WM_LBUTTONUP since last frame
    int wheel = 0;
    std::vector<UINT> keys;
    std::wstring chars;

    void ClearPerFrame() {
        clicked = false;
        released = false;
        wheel = 0;
        keys.clear();
        chars.clear();
    }
};

struct UiState {
    int openCombo = -1;
    std::map<int, int> pendingCombo;
    int activeSlider = -1;
    int activeEdit = -1;
    std::wstring editBuffer;
    std::wstring* editTarget = nullptr;
};

enum class ButtonStyle { Primary, Secondary, Danger, Success, Ghost };

class Ui {
public:
    Ui(ID2D1RenderTarget* rt, IDWriteFactory* dw, Input& in, UiState& st);
    void OnDeviceLost();
    void BeginFrame();

    // Primitives.
    void FillRect(float x, float y, float w, float h, uint32_t color, float radius = 0.0f);
    void StrokeRect(float x, float y, float w, float h, uint32_t color, float radius = 0.0f, float thickness = 1.0f);
    void Text(float x, float y, float w, float h, const std::wstring& text, float size = 14.0f, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
              uint32_t color = kText, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING, bool wrap = false,
              DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR, DWRITE_WORD_WRAPPING wrapping = DWRITE_WORD_WRAPPING_NO_WRAP);
    void Panel(float x, float y, float w, float h, uint32_t fill = kPanel, uint32_t border = kBorder, float radius = 10.0f);
    void Progress(float x, float y, float w, float h, float fraction, uint32_t fill, uint32_t bg = kTrack);
    void Dot(float cx, float cy, float r, uint32_t color);
    void FillEllipse(float cx, float cy, float rx, float ry, uint32_t color);
    void StrokeEllipse(float cx, float cy, float rx, float ry, uint32_t color, float thickness = 1.5f);
    void Line(float x1, float y1, float x2, float y2, uint32_t color, float thickness = 1.5f);
    void FillTriangle(float x1, float y1, float x2, float y2, float x3, float y3, uint32_t color);
    void PushClip(float x, float y, float w, float h);
    void PopClip();
    bool Hover(float x, float y, float w, float h) const;
    void DrawImage(ID2D1Bitmap* bmp, float x, float y, float w, float h);
    // Draws a normalized sub-rectangle (sx,sy,sw,sh in 0..1) of the bitmap scaled into the destination rectangle.
    void DrawImageRect(ID2D1Bitmap* bmp, float sx, float sy, float sw, float sh, float dx, float dy, float dw, float dh);
    // Raw clickable region (returns true once per click and marks the click as handled).
    bool ClickRect(float x, float y, float w, float h) { return TakeClick(x, y, w, h); }

    // Widgets.
    bool Button(int id, float x, float y, float w, float h, const std::wstring& label, ButtonStyle style = ButtonStyle::Secondary,
                bool enabled = true, float fontSize = 14.0f);
    bool Toggle(int id, float x, float y, float w, const std::wstring& label, const std::wstring& description, bool value, bool enabled = true);
    int Slider(int id, float x, float y, float w, const std::wstring& label, int value, int minValue, int maxValue, const std::wstring& suffix);
    int Stepper(int id, float x, float y, float w, const std::wstring& label, int value, int minValue, int maxValue, int step,
                const std::wstring& suffix);
    int Combo(int id, float x, float y, float w, const std::wstring& label, const std::vector<std::wstring>& options, int current);
    bool Edit(int id, float x, float y, float w, const std::wstring& label, std::wstring& value, const std::wstring& placeholder = L"");
    bool Segment(int id, float x, float y, float w, float h, const std::vector<std::wstring>& options, int& current);
    bool NavItem(int id, float x, float y, float w, float h, const std::wstring& label, bool active);
    void EndFrame();
    void SetConsumeClick() { clickHandled_ = true; }
    bool IsEditingText() const { return st_.activeEdit != -1 || beginEdit_; }
    // True once after a text edit was committed (Enter, focus loss or switching fields).
    bool TakeEditCommitted() {
        const bool v = committedAny_;
        committedAny_ = false;
        return v;
    }
    // True when the UI must be repainted again (popup selection applied on the next frame, etc.).
    bool TakeRedrawRequest() {
        const bool v = redrawRequested_;
        redrawRequested_ = false;
        return v;
    }

    float LineHeight(float fontSize) const { return fontSize * 1.45f; }

private:
    struct Popup {
        int id = -1;
        float x = 0, y = 0, w = 0, itemH = 28.0f;
        std::vector<std::wstring> items;
        int selected = 0;
        bool openedThisFrame = false;
        bool active = false;
    };

    ID2D1SolidColorBrush* Brush(uint32_t color);
    IDWriteTextFormat* Format(float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align, DWRITE_WORD_WRAPPING wrap);
    bool TakeClick(float x, float y, float w, float h);
    void ConsumeClick();

    ID2D1RenderTarget* rt_ = nullptr;
    IDWriteFactory* dw_ = nullptr;
    Input& in_;
    UiState& st_;
    std::map<uint32_t, Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>> brushes_;
    std::map<std::tuple<int, int, int, int>, Microsoft::WRL::ComPtr<IDWriteTextFormat>> formats_;
    Popup popup_;
    bool clickHandled_ = false;
    bool beginEdit_ = false;
    float editX_ = 0, editY_ = 0, editW_ = 0, editH_ = 0;
    int clipDepth_ = 0;
    bool committedAny_ = false;
    bool redrawRequested_ = false;
    bool blockClicks_ = false;  // a combo popup is open: underlying widgets must not consume clicks
};

}  // namespace sr::ui

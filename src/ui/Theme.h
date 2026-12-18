// Dark theme palette and layout constants for the Direct2D UI.
#pragma once

#include <cstdint>

namespace sr::ui {

inline constexpr uint32_t Rgb(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
}
inline constexpr uint32_t Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
}

inline constexpr uint32_t kBg = Rgb(15, 17, 21);
inline constexpr uint32_t kSidebar = Rgb(19, 22, 28);
inline constexpr uint32_t kPanel = Rgb(25, 29, 37);
inline constexpr uint32_t kPanelAlt = Rgb(30, 35, 45);
inline constexpr uint32_t kPanelHover = Rgb(37, 43, 55);
inline constexpr uint32_t kBorder = Rgb(40, 46, 59);
inline constexpr uint32_t kBorderLight = Rgb(55, 63, 80);
inline constexpr uint32_t kText = Rgb(231, 235, 242);
inline constexpr uint32_t kTextSecondary = Rgb(158, 168, 186);
inline constexpr uint32_t kTextMuted = Rgb(106, 116, 135);
inline constexpr uint32_t kAccent = Rgb(59, 130, 246);
inline constexpr uint32_t kAccentHover = Rgb(88, 152, 250);
inline constexpr uint32_t kAccentSoft = Rgba(59, 130, 246, 38);
inline constexpr uint32_t kSuccess = Rgb(34, 197, 94);
inline constexpr uint32_t kSuccessSoft = Rgba(34, 197, 94, 34);
inline constexpr uint32_t kDanger = Rgb(239, 68, 68);
inline constexpr uint32_t kDangerSoft = Rgba(239, 68, 68, 38);
inline constexpr uint32_t kWarning = Rgb(245, 158, 11);
inline constexpr uint32_t kWarningSoft = Rgba(245, 158, 11, 36);
inline constexpr uint32_t kNavActive = Rgb(32, 40, 56);
inline constexpr uint32_t kTrack = Rgb(45, 52, 66);

inline constexpr float kSidebarWidth = 224.0f;
inline constexpr float kPad = 24.0f;
inline constexpr float kStatusBarHeight = 30.0f;

}  // namespace sr::ui

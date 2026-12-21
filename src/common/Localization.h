// Lightweight runtime UI localization (Russian source strings -> English). Language is switched in Settings;
// all UI text passes through Ui::Text(), and notifications/window titles/tray use Tr() explicitly.
#pragma once

#include <string>

namespace sr {

void SetUiLanguage(const std::string& code);  // "ru" (default) or "en"
std::string UiLanguage();

std::wstring Tr(const std::wstring& ru);
inline std::wstring Tr(const wchar_t* ru) { return Tr(std::wstring(ru)); }
std::string TrUtf8(const std::string& ru);

}  // namespace sr

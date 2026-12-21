// Built-in video player window (Media Foundation media session + EVR).
// Opened from the gallery / clip editor instead of an external player. Space or click toggles pause, R restarts,
// Esc closes; playback loops until the window is closed.
#pragma once

#include "common/Common.h"

namespace sr::ui {

bool OpenMediaPlayer(HWND owner, const std::wstring& path, const std::wstring& displayName, std::wstring* err = nullptr);
void CloseMediaPlayer();
bool IsMediaPlayerOpen();

}  // namespace sr::ui

// Screenshot helper: BitBlt of the primary monitor to a PNG file (WIC).
#pragma once

#include <string>

namespace sr {

// Captures the primary monitor into a 32-bit PNG. Returns false and sets err on failure.
bool SavePrimaryScreenshotPng(const std::wstring& path, std::wstring* err = nullptr);

}  // namespace sr

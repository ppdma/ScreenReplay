// Screen capture engine: DXGI Desktop Duplication with GPU-side cursor overlay.
#pragma once

#include "common/Common.h"
#include "hardware/HardwareDetector.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <memory>
#include <string>

namespace sr {

class CaptureEngine {
public:
    // Return values of AcquireFrame().
    static constexpr int kFrame = 1;
    static constexpr int kTimeout = 0;
    static constexpr int kError = -1;
    static constexpr int kAccessLost = -2;
    static constexpr int kDeviceRemoved = -3;

    CaptureEngine();
    ~CaptureEngine();
    CaptureEngine(const CaptureEngine&) = delete;
    CaptureEngine& operator=(const CaptureEngine&) = delete;

    // monitorIndex refers to HardwareDetector::EnumerateDisplays() order.
    bool Open(int monitorIndex, bool captureCursor, std::string* err = nullptr);
    // Captures a single window via Windows Graphics Capture (Windows 10 1903+, cursor included by the OS).
    // hwndValue is the window handle stored as int64 (settings.video.windowHandle).
    bool OpenWindow(int64_t hwndValue, bool captureCursor, std::string* err = nullptr);
    bool IsWindowMode() const;
    int64_t WindowHandle() const;
    static bool IsWindowCaptureSupported();
    void Close();
    bool IsOpen() const;

    ID3D11Device* Device() const;
    ID3D11DeviceContext* Context() const;

    // Blocks up to timeoutMs for a new desktop frame. On success the frame is copied into an internal
    // GPU texture (FrameTexture()) and cursor state is updated. Returns kFrame/kTimeout/kAccessLost/kDeviceRemoved/kError.
    int AcquireFrame(uint32_t timeoutMs, std::string* err = nullptr);

    ID3D11Texture2D* FrameTexture() const;
    DXGI_FORMAT FrameFormat() const;
    int Width() const;
    int Height() const;
    int MonitorIndex() const;
    const DisplayInfo& Display() const;
    bool CursorVisible() const;

    // Copies the latest frame into target (same size/format) and alpha-blends the cursor on the GPU.
    bool RenderWithCursor(ID3D11Texture2D* target, std::string* err = nullptr);

    // Recovers after access loss, display mode change or device removal. Retries internally with backoff.
    bool Recover(std::string* err = nullptr);
    // True if the last Recover() had to recreate the D3D11 device (encoder and converter must be rebuilt).
    bool DeviceWasRecreated() const;
    // Returns true once after the captured frame size/format has changed; clears the flag.
    bool TakeSizeChanged(int& newWidth, int& newHeight, DXGI_FORMAT& newFormat);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

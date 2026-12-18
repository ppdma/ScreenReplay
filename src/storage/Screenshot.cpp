#include "storage/Screenshot.h"

#include "common/Common.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <cstring>
#include <vector>

namespace sr {

using Microsoft::WRL::ComPtr;

bool SavePrimaryScreenshotPng(const std::wstring& path, std::wstring* err) {
    // WIC needs COM; initialize it if the caller has not done so (e.g. the CLI).
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needUninit = SUCCEEDED(coHr);
    struct ComGuard {
        bool uninit;
        ~ComGuard() {
            if (uninit) CoUninitialize();
        }
    } comGuard{needUninit};

    // Primary monitor bounds.
    POINT origin{0, 0};
    int w = GetSystemMetrics(SM_CXSCREEN);
    int h = GetSystemMetrics(SM_CYSCREEN);
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        w = mi.rcMonitor.right - mi.rcMonitor.left;
        h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        origin.x = mi.rcMonitor.left;
        origin.y = mi.rcMonitor.top;
    }
    if (w <= 0 || h <= 0) {
        if (err) *err = L"Не удалось определить размер экрана";
        return false;
    }
    HDC screen = GetDC(nullptr);
    if (!screen) {
        if (err) *err = L"GetDC failed";
        return false;
    }
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    std::vector<uint8_t> pixels;  // kept alive for the WIC encoder after the GDI objects are released
    if (mem && bmp && bits) {
        const HGDIOBJ old = SelectObject(mem, bmp);
        ok = BitBlt(mem, 0, 0, w, h, screen, origin.x, origin.y, SRCCOPY | CAPTUREBLT) != 0;
        if (ok) {
            // GDI leaves the alpha channel undefined/zero; screenshots are opaque.
            auto* px = static_cast<uint8_t*>(bits);
            const size_t n = static_cast<size_t>(w) * h;
            for (size_t i = 0; i < n; ++i) px[i * 4 + 3] = 255;
            pixels.assign(px, px + n * 4);
        }
        SelectObject(mem, old);
    }
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!ok) {
        if (err) *err = L"BitBlt не удался (возможно, защищённый рабочий стол)";
        return false;
    }

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        if (err) *err = L"WIC factory недоступна";
        return false;
    }
    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    ComPtr<IWICBitmapEncoder> encoder;
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, &props);
    if (SUCCEEDED(hr)) hr = frame->Initialize(props.Get());
    if (SUCCEEDED(hr)) hr = frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr) && fmt == GUID_WICPixelFormat32bppBGRA) {
        hr = frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w) * 4, static_cast<UINT>(w) * h * 4, pixels.data());
    } else if (SUCCEEDED(hr)) {
        // WIC converted the requested format; not expected for PNG/BGRA.
        hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (FAILED(hr)) {
        DeleteFileW(path.c_str());
        if (err) *err = FormatStrW(L"Ошибка записи PNG (0x%08X)", static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

}  // namespace sr

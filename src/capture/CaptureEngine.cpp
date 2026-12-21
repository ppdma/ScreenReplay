#include "capture/CaptureEngine.h"

#include "common/Logger.h"

#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#ifdef SR_HAVE_WGC
#include <unknwn.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#endif

namespace sr {

using Microsoft::WRL::ComPtr;

namespace {

const char* kCursorShaderSrc = R"(
struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
PSIn VSMain(VSIn i) { PSIn o; o.pos = float4(i.pos, 0.0, 1.0); o.uv = i.uv; return o; }
Texture2D cursorTex : register(t0);
SamplerState cursorSampler : register(s0);
float4 PSMain(PSIn i) : SV_TARGET { return cursorTex.Sample(cursorSampler, i.uv); }
)";

// HDR/10-bit desktop formats are normalized to BGRA8 before VideoProcessor/NVENC. Some NVIDIA drivers reject
// R10G10B10A2 or R16G16B16A16_FLOAT textures in CreateVideoProcessorInputView (E_INVALIDARG), while BGRA8 is
// universally supported by the video processor and by the cursor overlay pass.
const char* kConvertShaderSrc = R"(
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
Texture2D srcTex : register(t0);
SamplerState srcSampler : register(s0);
float3 PqToLinear(float3 pq) {
    const float m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 128.0, c3 = 2392.0 / 4096.0 * 128.0;
    float3 e = pow(max(pq, 0.0), 1.0 / m2);
    return pow(max(e - c1, 0.0) / max(c2 - c3 * e, 1e-5), 1.0 / m1);
}
// R10G10B10A2_UNORM desktop frames are HDR10 (PQ, BT.2020). Map to SDR BT.709 with a soft shoulder so the
// recording looks natural on an SDR monitor/player instead of washed-out PQ code values.
float4 PSUnorm(PSIn i) : SV_TARGET {
    float4 c = srcTex.Sample(srcSampler, i.uv);
    float3 lin = PqToLinear(c.rgb) * (10000.0 / 203.0);  // 203 nits -> SDR reference white
    float3 r709 = float3(dot(lin, float3(1.6605, -0.5876, -0.0728)),
                         dot(lin, float3(-0.1246, 1.1329, -0.0083)),
                         dot(lin, float3(-0.0182, -0.1006, 1.1187)));
    r709 = max(r709, 0.0);
    float3 tm = saturate(r709 * (1.0 + r709 / 16.0) / (1.0 + r709));
    tm = pow(tm, 1.0 / 2.2);
    return float4(tm, 1.0);
}
float4 PSLinear(PSIn i) : SV_TARGET { float4 c = srcTex.Sample(srcSampler, i.uv); c.rgb = saturate(pow(max(c.rgb, 0.0), 1.0 / 2.2)); c.a = 1.0; return c; }
)";

const char* DxgiFormatName(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
        default: return "other";
    }
}

struct CursorVertex {
    float x, y, u, v;
};

bool IsSupportedFrameFormat(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

}  // namespace

struct CaptureEngine::Impl {
    int monitorIndex = 0;
    bool captureCursor = true;
    DisplayInfo display;
    int width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;          // format exposed to VideoPipeline (always BGRA8)
    DXGI_FORMAT cleanFormat = DXGI_FORMAT_B8G8R8A8_UNORM;    // native format of cleanTex (desktop/WGC format)
    DXGI_FORMAT desktopFormat = DXGI_FORMAT_B8G8R8A8_UNORM;  // last DuplicateOutput mode format (for diagnostics)

    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutputDuplication> dupl;
    ComPtr<ID3D11Texture2D> cleanTex;
    ComPtr<ID3D11ShaderResourceView> cleanSrv;
    D3D11_TEXTURE2D_DESC cleanDesc{};

    // Window capture (Windows Graphics Capture) state.
    bool windowMode = false;
    HWND windowHwnd = nullptr;
    int64_t windowHandleValue = 0;
#ifdef SR_HAVE_WGC
    struct WgcState {
        std::mutex mu;
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame pending{nullptr};
        std::atomic<bool> closed{false};
        HANDLE event = nullptr;
        ~WgcState() {
            if (event) CloseHandle(event);
        }
    };
    std::shared_ptr<WgcState> wgc;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem wgcItem{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool wgcPool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession wgcSession{nullptr};
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice wgcDevice{nullptr};
    winrt::event_token wgcFrameToken{};
    winrt::event_token wgcClosedToken{};
    bool wgcFrameHooked = false;
    bool wgcClosedHooked = false;
    bool wgcRunning = false;
    bool CreateDeviceForWindow(std::string* err);
    bool StartWgc(std::string* err);
    void StopWgc();
    int AcquireWindowFrame(uint32_t timeoutMs, std::string* err);
    bool RecoverWindow(std::string* err);
#endif

    bool open = false;
    bool deviceRecreated = false;
    bool sizeChanged = false;
    int sizeChangedW = 0, sizeChangedH = 0;
    DXGI_FORMAT sizeChangedFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    // Cursor state.
    std::vector<uint8_t> cursorShape;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursorInfo{};
    bool hasShape = false;
    bool shapeDirty = false;
    POINT cursorPos{0, 0};
    bool cursorVisible = false;

    // Cursor rendering resources.
    bool cursorPipelineTried = false;
    bool cursorPipelineOk = false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11PixelShader> convertPsUnorm;
    ComPtr<ID3D11PixelShader> convertPsLinear;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> vb;
    ComPtr<ID3D11Texture2D> cursorTex;
    ComPtr<ID3D11ShaderResourceView> cursorSrv;
    ComPtr<ID3D11RenderTargetView> cachedRtv;
    ComPtr<ID3D11Texture2D> cachedRtvTexture;
    int cursorTexW = 0, cursorTexH = 0;
    std::vector<uint8_t> cursorPixels;

    void ReleaseDeviceResources() {
#ifdef SR_HAVE_WGC
        StopWgc();
#endif
        cachedRtv.Reset();
        cachedRtvTexture.Reset();
        cursorSrv.Reset();
        cursorTex.Reset();
        vb.Reset();
        sampler.Reset();
        blend.Reset();
        layout.Reset();
        ps.Reset();
        convertPsUnorm.Reset();
        convertPsLinear.Reset();
        vs.Reset();
        cursorPipelineTried = false;
        cursorPipelineOk = false;
        cursorTexW = cursorTexH = 0;
        cursorPixels.clear();
        dupl.Reset();
        cleanTex.Reset();
        cleanSrv.Reset();
        cleanFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        desktopFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        context.Reset();
        device.Reset();
    }

    void ReleaseAll() {
        ReleaseDeviceResources();
        output.Reset();
        adapter.Reset();
        factory.Reset();
        open = false;
        hasShape = false;
        cursorShape.clear();
        cursorVisible = false;
        cursorPos = {0, 0};
        shapeDirty = false;
        windowMode = false;
        windowHwnd = nullptr;
        windowHandleValue = 0;
    }

    bool CreateDeviceAndDuplication(std::string* err) {
        const auto displays = HardwareDetector::EnumerateDisplays();
        if (monitorIndex < 0 || monitorIndex >= static_cast<int>(displays.size())) {
            if (err) *err = "Выбранный монитор не найден";
            return false;
        }
        display = displays[monitorIndex];
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            if (err) *err = "CreateDXGIFactory1 failed";
            return false;
        }
        if (FAILED(factory->EnumAdapters1(display.adapterIndex, &adapter))) {
            if (err) *err = "Адаптер монитора не найден";
            return false;
        }
        ComPtr<IDXGIOutput> out0;
        if (FAILED(adapter->EnumOutputs(display.outputIndex, &out0)) || FAILED(out0.As(&output))) {
            if (err) *err = "Не удалось получить DXGI output";
            return false;
        }
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, ARRAYSIZE(levels),
                                       D3D11_SDK_VERSION, &device, &fl, &context);
        if (FAILED(hr)) {
            if (err) *err = FormatStr("D3D11CreateDevice failed (0x%08X)", static_cast<unsigned>(hr));
            return false;
        }
        hr = output->DuplicateOutput(device.Get(), &dupl);
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
                if (err) *err = "Desktop Duplication недоступен (занят другими приложениями или заблокирован рабочий стол)";
            } else if (hr == DXGI_ERROR_UNSUPPORTED) {
                if (err) *err = "Desktop Duplication не поддерживается на этом адаптере";
            } else {
                if (err) *err = FormatStr("DuplicateOutput failed (0x%08X)", static_cast<unsigned>(hr));
            }
            return false;
        }
        DXGI_OUTDUPL_DESC dd{};
        dupl->GetDesc(&dd);
        width = static_cast<int>(dd.ModeDesc.Width);
        height = static_cast<int>(dd.ModeDesc.Height);
        const DXGI_FORMAT nativeFormat = IsSupportedFrameFormat(dd.ModeDesc.Format) ? dd.ModeDesc.Format : DXGI_FORMAT_B8G8R8A8_UNORM;
        desktopFormat = nativeFormat;
        cleanFormat = nativeFormat;
        format = DXGI_FORMAT_B8G8R8A8_UNORM;  // pipeline always receives normalized BGRA8
        return true;
    }

    void UpdateCursor(const DXGI_OUTDUPL_FRAME_INFO& fi) {
        if (!captureCursor) {
            cursorVisible = false;
            return;
        }
        if (fi.LastMouseUpdateTime.QuadPart != 0) {
            cursorPos = fi.PointerPosition.Position;  // relative to the top-left of the adapter output
            cursorVisible = fi.PointerPosition.Visible != FALSE;
        }
        if (fi.PointerShapeBufferSize > 0) {
            std::vector<uint8_t> buf(fi.PointerShapeBufferSize);
            UINT required = 0;
            DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
            const HRESULT hr = dupl->GetFramePointerShape(static_cast<UINT>(buf.size()), buf.data(), &required, &info);
            if (SUCCEEDED(hr) && info.Width > 0 && info.Height > 0 && info.Width <= 512 && info.Height <= 512) {
                buf.resize(required > 0 && required <= buf.size() ? required : buf.size());
                cursorShape = std::move(buf);
                cursorInfo = info;
                hasShape = true;
                shapeDirty = true;
            }
        }
    }

    bool EnsureCursorPipeline(std::string* err) {
        if (cursorPipelineTried) return cursorPipelineOk;
        cursorPipelineTried = true;
        cursorPipelineOk = false;
        ComPtr<ID3DBlob> vsBlob, psBlob, errors;
        HRESULT hr = D3DCompile(kCursorShaderSrc, std::strlen(kCursorShaderSrc), "cursor", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsBlob, &errors);
        if (FAILED(hr)) {
            if (err) *err = "Cursor VS compilation failed";
            return false;
        }
        hr = D3DCompile(kCursorShaderSrc, std::strlen(kCursorShaderSrc), "cursor", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, &errors);
        if (FAILED(hr)) {
            if (err) *err = "Cursor PS compilation failed";
            return false;
        }
        if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) ||
            FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) {
            if (err) *err = "Cursor shader creation failed";
            return false;
        }
        ComPtr<ID3DBlob> convBlob, convErrors;
        hr = D3DCompile(kConvertShaderSrc, std::strlen(kConvertShaderSrc), "convert", nullptr, nullptr, "PSUnorm", "ps_5_0", 0, 0, &convBlob, &convErrors);
        if (FAILED(hr) || FAILED(device->CreatePixelShader(convBlob->GetBufferPointer(), convBlob->GetBufferSize(), nullptr, &convertPsUnorm))) {
            if (err) *err = "Frame conversion shader (UNORM) creation failed";
            return false;
        }
        convBlob.Reset();
        convErrors.Reset();
        hr = D3DCompile(kConvertShaderSrc, std::strlen(kConvertShaderSrc), "convert", nullptr, nullptr, "PSLinear", "ps_5_0", 0, 0, &convBlob, &convErrors);
        if (FAILED(hr) || FAILED(device->CreatePixelShader(convBlob->GetBufferPointer(), convBlob->GetBufferSize(), nullptr, &convertPsLinear))) {
            if (err) *err = "Frame conversion shader (linear) creation failed";
            return false;
        }
        const D3D11_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        if (FAILED(device->CreateInputLayout(il, ARRAYSIZE(il), vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &layout))) {
            if (err) *err = "Cursor input layout creation failed";
            return false;
        }
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&bd, &blend))) {
            if (err) *err = "Cursor blend state creation failed";
            return false;
        }
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&sd, &sampler))) {
            if (err) *err = "Cursor sampler creation failed";
            return false;
        }
        D3D11_BUFFER_DESC vbd{};
        vbd.ByteWidth = sizeof(CursorVertex) * 4;
        vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&vbd, nullptr, &vb))) {
            if (err) *err = "Cursor vertex buffer creation failed";
            return false;
        }
        cursorPipelineOk = true;
        return true;
    }

    // Converts the DXGI pointer shape into straight-alpha BGRA pixels.
    bool BuildCursorPixels(int& outW, int& outH) {
        const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info = cursorInfo;
        const uint8_t* buf = cursorShape.data();
        if (cursorShape.empty() || info.Width == 0 || info.Width > 512) return false;
        if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
            outW = static_cast<int>(info.Width);
            outH = static_cast<int>(info.Height / 2);
            if (outH <= 0) return false;
            const int pitch = static_cast<int>(info.Pitch);
            if (static_cast<size_t>(pitch) * (static_cast<size_t>(outH) * 2) > cursorShape.size()) return false;
            cursorPixels.assign(static_cast<size_t>(outW) * outH * 4, 0);
            const uint8_t* andMask = buf;
            const uint8_t* xorMask = buf + static_cast<size_t>(pitch) * outH;
            for (int y = 0; y < outH; ++y) {
                const uint8_t* andRow = andMask + static_cast<size_t>(y) * pitch;
                const uint8_t* xorRow = xorMask + static_cast<size_t>(y) * pitch;
                uint8_t* dst = cursorPixels.data() + static_cast<size_t>(y) * outW * 4;
                for (int x = 0; x < outW; ++x) {
                    const int byte = x / 8;
                    const int bit = 7 - (x % 8);
                    const bool a = ((andRow[byte] >> bit) & 1) != 0;
                    const bool xr = ((xorRow[byte] >> bit) & 1) != 0;
                    uint8_t* px = dst + x * 4;
                    if (!a) {
                        // Screen bit = 0: XOR 0 -> black, XOR 1 -> white.
                        const uint8_t v = xr ? 255 : 0;
                        px[0] = px[1] = px[2] = v;
                        px[3] = 255;
                    } else if (xr) {
                        // XOR invert is approximated with opaque white (inversion cannot be expressed by alpha blending).
                        px[0] = px[1] = px[2] = 255;
                        px[3] = 255;
                    } else {
                        px[0] = px[1] = px[2] = px[3] = 0;  // transparent
                    }
                }
            }
            return true;
        }
        if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR || info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
            outW = static_cast<int>(info.Width);
            outH = static_cast<int>(info.Height);
            if (outH <= 0) return false;
            const int pitch = static_cast<int>(info.Pitch);
            if (static_cast<size_t>(pitch) * outH > cursorShape.size() || static_cast<size_t>(outW) * 4 > static_cast<size_t>(pitch)) return false;
            cursorPixels.resize(static_cast<size_t>(outW) * outH * 4);
            for (int y = 0; y < outH; ++y) {
                std::memcpy(cursorPixels.data() + static_cast<size_t>(y) * outW * 4, buf + static_cast<size_t>(y) * pitch,
                            static_cast<size_t>(outW) * 4);
            }
            return true;
        }
        return false;
    }
};


#ifdef SR_HAVE_WGC
namespace {
namespace WGC = winrt::Windows::Graphics::Capture;
namespace WGD = winrt::Windows::Graphics::DirectX;
namespace WGD3 = winrt::Windows::Graphics::DirectX::Direct3D11;

winrt::com_ptr<ID3D11Texture2D> TextureFromSurface(const WGD3::IDirect3DSurface& surface) {
    winrt::com_ptr<ID3D11Texture2D> tex;
    if (!surface) return tex;
    try {
        auto access = surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        if (FAILED(access->GetInterface(winrt::guid_of<ID3D11Texture2D>(), tex.put_void()))) return nullptr;
    } catch (...) {
        return nullptr;
    }
    return tex;
}
}  // namespace

bool CaptureEngine::Impl::CreateDeviceForWindow(std::string* err) {
    // Prefer the adapter driving the monitor that contains the window.
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        const HMONITOR mon = MonitorFromWindow(windowHwnd, MONITOR_DEFAULTTONEAREST);
        if (GetMonitorInfoW(mon, &mi)) {
            for (const auto& d : HardwareDetector::EnumerateDisplays()) {
                if (d.deviceName == mi.szDevice) {
                    display = d;
                    if (SUCCEEDED(factory->EnumAdapters1(d.adapterIndex, &adapter))) {
                        // use this adapter
                    }
                    break;
                }
            }
        }
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL fl{};
    const HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, ARRAYSIZE(levels),
                                         D3D11_SDK_VERSION, &device, &fl, &context);
    if (FAILED(hr)) {
        if (err) *err = FormatStr("D3D11CreateDevice failed (0x%08X)", static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

void CaptureEngine::Impl::StopWgc() {
    if (wgcPool && wgcFrameHooked) {
        try {
            wgcPool.FrameArrived(wgcFrameToken);
        } catch (...) {
        }
    }
    wgcFrameHooked = false;
    if (wgcItem && wgcClosedHooked) {
        try {
            wgcItem.Closed(wgcClosedToken);
        } catch (...) {
        }
    }
    wgcClosedHooked = false;
    if (wgcSession) {
        try {
            wgcSession.Close();
        } catch (...) {
        }
        wgcSession = nullptr;
    }
    if (wgcPool) {
        try {
            wgcPool.Close();
        } catch (...) {
        }
        wgcPool = nullptr;
    }
    wgcItem = nullptr;
    wgcDevice = nullptr;
    wgcRunning = false;
    if (wgc) {
        std::lock_guard<std::mutex> lk(wgc->mu);
        if (wgc->pending) {
            try {
                wgc->pending.Close();
            } catch (...) {
            }
            wgc->pending = nullptr;
        }
    }
    wgc.reset();
}

bool CaptureEngine::Impl::StartWgc(std::string* err) {
    try {
        if (!windowHwnd || !IsWindow(windowHwnd)) {
            if (err) *err = "Выбранное окно не существует";
            return false;
        }
        if (!device) {
            if (err) *err = "D3D11 device is not created";
            return false;
        }
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgcItem = nullptr;
        winrt::check_hresult(interop->CreateForWindow(windowHwnd, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(wgcItem)));

        winrt::com_ptr<IDXGIDevice> dxgiDev;
        winrt::check_hresult(device->QueryInterface(__uuidof(IDXGIDevice), dxgiDev.put_void()));
        WGD3::IDirect3DDevice winrtDevice{nullptr};
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.get(), reinterpret_cast<IInspectable**>(winrt::put_abi(winrtDevice))));
        wgcDevice = winrtDevice;

        const auto size = wgcItem.Size();
        if (size.Width < 1 || size.Height < 1) {
            if (err) *err = "Окно имеет нулевой размер (свёрнуто?)";
            StopWgc();
            return false;
        }
        auto st = std::make_shared<WgcState>();
        st->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!st->event) {
            if (err) *err = "CreateEvent failed";
            StopWgc();
            return false;
        }
        wgc = st;

        wgcPool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(winrtDevice, WGD::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size);
        wgcFrameToken = wgcPool.FrameArrived([st](const WGC::Direct3D11CaptureFramePool& sender, const winrt::Windows::Foundation::IInspectable&) {
            try {
                auto frame = sender.TryGetNextFrame();
                if (!frame) return;
                std::lock_guard<std::mutex> lk(st->mu);
                if (st->pending) {
                    try {
                        st->pending.Close();
                    } catch (...) {
                    }
                }
                st->pending = frame;
                SetEvent(st->event);
            } catch (...) {
            }
        });
        wgcFrameHooked = true;
        wgcClosedToken = wgcItem.Closed([st](const WGC::GraphicsCaptureItem&, const winrt::Windows::Foundation::IInspectable&) {
            st->closed.store(true);
            SetEvent(st->event);
        });
        wgcClosedHooked = true;

        wgcSession = wgcPool.CreateCaptureSession(wgcItem);
        try {
            wgcSession.IsCursorCaptureEnabled(captureCursor);
        } catch (const winrt::hresult_error&) {
        }
        try {
            wgcSession.IsBorderRequired(false);  // Windows 11 20348+; older Windows 10 shows the system border
        } catch (const winrt::hresult_error&) {
        }
        wgcSession.StartCapture();
        wgcRunning = true;
        width = static_cast<int>(size.Width);
        height = static_cast<int>(size.Height);
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cleanFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        desktopFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        return true;
    } catch (const winrt::hresult_error& e) {
        if (err) *err = "Windows Graphics Capture: " + WideToUtf8(std::wstring(e.message().c_str())) + FormatStr(" (0x%08X)", static_cast<unsigned>(e.code().value));
        StopWgc();
        return false;
    } catch (const std::exception& e) {
        if (err) *err = std::string("Windows Graphics Capture: ") + e.what();
        StopWgc();
        return false;
    }
}

int CaptureEngine::Impl::AcquireWindowFrame(uint32_t timeoutMs, std::string* err) {
    auto st = wgc;
    if (!open || !st) return kError;
    const DWORD w = WaitForSingleObject(st->event, timeoutMs);
    if (w == WAIT_TIMEOUT) return kTimeout;
    if (st->closed.load()) return kAccessLost;
    WGC::Direct3D11CaptureFrame frame{nullptr};
    {
        std::lock_guard<std::mutex> lk(st->mu);
        frame = st->pending;
        st->pending = nullptr;
    }
    if (!frame) return kTimeout;
    auto tex = TextureFromSurface(frame.Surface());
    try {
        frame.Close();
    } catch (...) {
    }
    if (!tex) {
        if (err) *err = "WGC frame has no D3D11 texture";
        return kError;
    }
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    bool needRecreate = !cleanTex;
    if (!needRecreate) {
        D3D11_TEXTURE2D_DESC cd{};
        cleanTex->GetDesc(&cd);
        needRecreate = cd.Width != td.Width || cd.Height != td.Height || cd.Format != td.Format;
    }
    if (needRecreate) {
        D3D11_TEXTURE2D_DESC nd = td;
        nd.MipLevels = 1;
        nd.ArraySize = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        nd.CPUAccessFlags = 0;
        nd.MiscFlags = 0;
        cleanTex.Reset();
        cleanSrv.Reset();
        const HRESULT chr = device->CreateTexture2D(&nd, nullptr, &cleanTex);
        if (FAILED(chr)) {
            if (err) *err = FormatStr("CreateTexture2D(clean frame) failed (0x%08X)", static_cast<unsigned>(chr));
            return kError;
        }
        if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            if (FAILED(device->CreateShaderResourceView(cleanTex.Get(), nullptr, &cleanSrv))) {
                if (err) *err = "CreateShaderResourceView(clean frame) failed";
                return kError;
            }
        }
        cleanDesc = nd;
        const bool changed = static_cast<int>(td.Width) != width || static_cast<int>(td.Height) != height || td.Format != cleanFormat;
        width = static_cast<int>(td.Width);
        height = static_cast<int>(td.Height);
        cleanFormat = td.Format;
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) SR_INFO("capture(window): frame format %s (%dx%d) -> BGRA8 via shader", DxgiFormatName(td.Format), width, height);
        if (changed) {
            sizeChanged = true;
            sizeChangedW = width;
            sizeChangedH = height;
            sizeChangedFormat = format;
        }
    }
    context->CopyResource(cleanTex.Get(), tex.get());
    return kFrame;
}

bool CaptureEngine::Impl::RecoverWindow(std::string* err) {
    const bool deviceLost = !device || device->GetDeviceRemovedReason() != S_OK;
    deviceRecreated = false;
    StopWgc();
    if (deviceLost) {
        SR_WARN("capture(window): D3D11 device lost, recreating device");
        ReleaseDeviceResources();
        std::string lerr;
        bool created = false;
        for (int attempt = 0; attempt < 5 && !created; ++attempt) {
            created = CreateDeviceForWindow(&lerr);
            if (!created) Sleep(static_cast<DWORD>(200 * (attempt + 1)));
        }
        if (!created) {
            if (err) *err = lerr;
            return false;
        }
        deviceRecreated = true;
    } else {
        cleanTex.Reset();
        cachedRtv.Reset();
        cachedRtvTexture.Reset();
    }
    std::string lerr;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (StartWgc(&lerr)) {
            open = true;
            return true;
        }
        if (StopWgc(), true) {
            // all attempts fail if window is gone; bounded retries cover temporary states
            if (!IsWindow(windowHwnd) || !windowHwnd) break;
        }
        Sleep(static_cast<DWORD>(150 + attempt * 60));
    }
    if (err) *err = lerr.empty() ? std::string("Не удалось восстановить захват окна") : lerr;
    return false;
}
#endif  // SR_HAVE_WGC

CaptureEngine::CaptureEngine() : impl_(std::make_unique<Impl>()) {}
CaptureEngine::~CaptureEngine() { Close(); }

bool CaptureEngine::Open(int monitorIndex, bool captureCursor, std::string* err) {
    Close();
    Impl& d = *impl_;
    d.monitorIndex = monitorIndex;
    d.captureCursor = captureCursor;
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::string lerr;
        if (d.CreateDeviceAndDuplication(&lerr)) {
            d.open = true;
            SR_INFO("Capture opened: monitor %d %dx%d (display %s, desktop format %s -> BGRA8%s)", monitorIndex, d.width, d.height,
                    WideToUtf8(d.display.deviceName).c_str(), DxgiFormatName(d.desktopFormat), d.desktopFormat == DXGI_FORMAT_B8G8R8A8_UNORM ? "" : " via shader");
            return true;
        }
        d.ReleaseAll();
        if (err) *err = lerr;
        if (attempt < 2) Sleep(150);
    }
    return false;
}

bool CaptureEngine::OpenWindow(int64_t hwndValue, bool captureCursor, std::string* err) {
    Close();
#ifndef SR_HAVE_WGC
    (void)hwndValue;
    (void)captureCursor;
    if (err) *err = "Захват окна не поддерживается в этой сборке (нужен Windows SDK с C++/WinRT)";
    return false;
#else
    Impl& d = *impl_;
    d.windowMode = true;
    d.windowHandleValue = hwndValue;
    d.windowHwnd = reinterpret_cast<HWND>(static_cast<intptr_t>(hwndValue));
    d.captureCursor = captureCursor;
    if (!d.windowHwnd || !IsWindow(d.windowHwnd)) {
        if (err) *err = "Выбранное окно не найдено";
        d.ReleaseAll();
        return false;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::string lerr;
        if (d.CreateDeviceForWindow(&lerr) && d.StartWgc(&lerr)) {
            d.open = true;
            SR_INFO("Capture opened (window mode): %dx%d", d.width, d.height);
            return true;
        }
        d.ReleaseDeviceResources();
        d.windowMode = true;
        d.windowHwnd = reinterpret_cast<HWND>(static_cast<intptr_t>(hwndValue));
        d.captureCursor = captureCursor;
        if (err) *err = lerr;
        if (attempt < 2) Sleep(150);
    }
    d.ReleaseAll();
    return false;
#endif
}

bool CaptureEngine::IsWindowMode() const { return impl_ && impl_->windowMode; }
int64_t CaptureEngine::WindowHandle() const { return impl_->windowHandleValue; }

bool CaptureEngine::IsWindowCaptureSupported() {
#ifdef SR_HAVE_WGC
    try {
        return WGC::GraphicsCaptureSession::IsSupported();
    } catch (...) {
        return false;
    }
#else
    return false;
#endif
}

void CaptureEngine::Close() {
    if (impl_) impl_->ReleaseAll();
}

bool CaptureEngine::IsOpen() const { return impl_ && impl_->open; }
ID3D11Device* CaptureEngine::Device() const { return impl_->device.Get(); }
ID3D11DeviceContext* CaptureEngine::Context() const { return impl_->context.Get(); }
ID3D11Texture2D* CaptureEngine::FrameTexture() const { return impl_->cleanTex.Get(); }
DXGI_FORMAT CaptureEngine::FrameFormat() const { return impl_->format; }
int CaptureEngine::Width() const { return impl_->width; }
int CaptureEngine::Height() const { return impl_->height; }
int CaptureEngine::MonitorIndex() const { return impl_->monitorIndex; }
const DisplayInfo& CaptureEngine::Display() const { return impl_->display; }
bool CaptureEngine::CursorVisible() const { return impl_->cursorVisible; }
bool CaptureEngine::DeviceWasRecreated() const { return impl_->deviceRecreated; }

bool CaptureEngine::TakeSizeChanged(int& newWidth, int& newHeight, DXGI_FORMAT& newFormat) {
    if (!impl_->sizeChanged) return false;
    impl_->sizeChanged = false;
    newWidth = impl_->sizeChangedW;
    newHeight = impl_->sizeChangedH;
    newFormat = impl_->sizeChangedFormat;
    return true;
}

int CaptureEngine::AcquireFrame(uint32_t timeoutMs, std::string* err) {
    Impl& d = *impl_;
    if (!d.open) return kError;
#ifdef SR_HAVE_WGC
    if (d.windowMode) return d.AcquireWindowFrame(timeoutMs, err);
#endif
    if (!d.dupl) return kError;
    DXGI_OUTDUPL_FRAME_INFO fi{};
    ComPtr<IDXGIResource> resource;
    const HRESULT hr = d.dupl->AcquireNextFrame(timeoutMs, &fi, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return kTimeout;
    if (hr == DXGI_ERROR_ACCESS_LOST) return kAccessLost;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) return kDeviceRemoved;
    if (FAILED(hr)) {
        if (err) *err = FormatStr("AcquireNextFrame failed (0x%08X)", static_cast<unsigned>(hr));
        return kError;
    }
    ComPtr<ID3D11Texture2D> frameTex;
    if (FAILED(resource.As(&frameTex))) {
        d.dupl->ReleaseFrame();
        if (err) *err = "Acquired frame is not a D3D11 texture";
        return kError;
    }
    D3D11_TEXTURE2D_DESC td{};
    frameTex->GetDesc(&td);
    bool needRecreate = !d.cleanTex;
    if (!needRecreate) {
        D3D11_TEXTURE2D_DESC cd{};
        d.cleanTex->GetDesc(&cd);
        needRecreate = cd.Width != td.Width || cd.Height != td.Height || cd.Format != td.Format;
    }
    if (needRecreate) {
        D3D11_TEXTURE2D_DESC nd = td;
        nd.MipLevels = 1;
        nd.ArraySize = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        nd.CPUAccessFlags = 0;
        nd.MiscFlags = 0;
        d.cleanTex.Reset();
        d.cleanSrv.Reset();
        const HRESULT chr = d.device->CreateTexture2D(&nd, nullptr, &d.cleanTex);
        if (FAILED(chr)) {
            d.dupl->ReleaseFrame();
            if (err) *err = FormatStr("CreateTexture2D(clean frame) failed (0x%08X)", static_cast<unsigned>(chr));
            return kError;
        }
        if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            if (FAILED(d.device->CreateShaderResourceView(d.cleanTex.Get(), nullptr, &d.cleanSrv))) {
                d.dupl->ReleaseFrame();
                if (err) *err = "CreateShaderResourceView(clean frame) failed";
                return kError;
            }
        }
        d.cleanDesc = nd;
        const bool changed = static_cast<int>(td.Width) != d.width || static_cast<int>(td.Height) != d.height || td.Format != d.cleanFormat;
        d.width = static_cast<int>(td.Width);
        d.height = static_cast<int>(td.Height);
        d.cleanFormat = td.Format;
        d.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.desktopFormat = td.Format;
        SR_INFO("capture: clean texture %dx%d format %s -> BGRA8%s", d.width, d.height, DxgiFormatName(td.Format),
                td.Format == DXGI_FORMAT_B8G8R8A8_UNORM ? "" : " via shader");
        if (changed) {
            d.sizeChanged = true;
            d.sizeChangedW = d.width;
            d.sizeChangedH = d.height;
            d.sizeChangedFormat = d.format;
        }
    }
    d.context->CopyResource(d.cleanTex.Get(), frameTex.Get());
    d.UpdateCursor(fi);
    d.dupl->ReleaseFrame();
    return kFrame;
}

bool CaptureEngine::RenderWithCursor(ID3D11Texture2D* target, std::string* err) {
    Impl& d = *impl_;
    if (!d.open || !d.cleanTex || !target) {
        if (err) *err = "Capture is not open";
        return false;
    }
    D3D11_TEXTURE2D_DESC tdesc{};
    target->GetDesc(&tdesc);
    // SDR BGRA8 frames take the plain GPU copy path. HDR/10-bit desktops (R10G10B10A2, R16G16B16A16_FLOAT)
    // are normalized to BGRA8 with a fullscreen shader first: VideoProcessor input views for those formats are
    // rejected by some NVIDIA drivers (CreateVideoProcessorInputView E_INVALIDARG), while BGRA8 always works.
    if (d.cleanFormat == DXGI_FORMAT_B8G8R8A8_UNORM) {
        d.context->CopyResource(target, d.cleanTex.Get());
    } else {
        if (!d.EnsureCursorPipeline(err)) return false;
        if (!d.cleanSrv) {
            if (err) *err = "Frame conversion: source texture view is unavailable";
            return false;
        }
        if (!d.cachedRtv || d.cachedRtvTexture.Get() != target) {
            d.cachedRtv.Reset();
            d.cachedRtvTexture = target;
            if (FAILED(d.device->CreateRenderTargetView(target, nullptr, &d.cachedRtv))) {
                if (err) *err = "Frame conversion: CreateRenderTargetView failed";
                return false;
            }
        }
        const CursorVertex verts[4] = {
            {-1.0f, 1.0f, 0.0f, 0.0f},
            {1.0f, 1.0f, 1.0f, 0.0f},
            {-1.0f, -1.0f, 0.0f, 1.0f},
            {1.0f, -1.0f, 1.0f, 1.0f},
        };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d.context->Map(d.vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            if (err) *err = "Frame conversion: Map vertex buffer failed";
            return false;
        }
        std::memcpy(mapped.pData, verts, sizeof(verts));
        d.context->Unmap(d.vb.Get(), 0);
        ID3D11DeviceContext* ctx = d.context.Get();
        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(tdesc.Width), static_cast<float>(tdesc.Height), 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(d.layout.Get());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const UINT stride = sizeof(CursorVertex);
        const UINT zero = 0;
        ID3D11Buffer* vb = d.vb.Get();
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &zero);
        ctx->VSSetShader(d.vs.Get(), nullptr, 0);
        ID3D11PixelShader* cps = (d.cleanFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) ? d.convertPsLinear.Get() : d.convertPsUnorm.Get();
        ctx->PSSetShader(cps, nullptr, 0);
        ID3D11ShaderResourceView* csrv = d.cleanSrv.Get();
        ctx->PSSetShaderResources(0, 1, &csrv);
        ID3D11SamplerState* csamp = d.sampler.Get();
        ctx->PSSetSamplers(0, 1, &csamp);
        ID3D11RenderTargetView* crtv = d.cachedRtv.Get();
        ctx->OMSetRenderTargets(1, &crtv, nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->Draw(4, 0);
        // Restore neutral pipeline state so the cursor pass and VideoProcessor start clean.
        ID3D11RenderTargetView* nullRtv = nullptr;
        ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->PSSetShaderResources(0, 1, &nullSrv);
        ID3D11Buffer* nullBuf = nullptr;
        ctx->IASetVertexBuffers(0, 1, &nullBuf, &stride, &zero);
    }
    if (d.windowMode || !d.captureCursor || !d.cursorVisible || !d.hasShape) return true;
    if (!d.EnsureCursorPipeline(err)) return false;
    if (d.shapeDirty || d.cursorTexW <= 0) {
        d.shapeDirty = false;
        int cw = 0, ch = 0;
        if (!d.BuildCursorPixels(cw, ch)) return true;  // unsupported shape: skip cursor, keep frame
        d.cursorTexW = cw;
        d.cursorTexH = ch;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(cw);
        td.Height = static_cast<UINT>(ch);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.cursorTex.Reset();
        d.cursorSrv.Reset();
        if (FAILED(d.device->CreateTexture2D(&td, nullptr, &d.cursorTex))) return true;
        if (FAILED(d.device->CreateShaderResourceView(d.cursorTex.Get(), nullptr, &d.cursorSrv))) return true;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d.context->Map(d.cursorTex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return true;
        for (int y = 0; y < ch; ++y) {
            std::memcpy(static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                        d.cursorPixels.data() + static_cast<size_t>(y) * cw * 4, static_cast<size_t>(cw) * 4);
        }
        d.context->Unmap(d.cursorTex.Get(), 0);
    }
    if (!d.cursorSrv) return true;

    if (!d.cachedRtv || d.cachedRtvTexture.Get() != target) {
        d.cachedRtv.Reset();
        d.cachedRtvTexture = target;
        if (FAILED(d.device->CreateRenderTargetView(target, nullptr, &d.cachedRtv))) return true;
    }

    const float W = static_cast<float>(tdesc.Width);
    const float H = static_cast<float>(tdesc.Height);
    const float x0 = static_cast<float>(d.cursorPos.x - static_cast<LONG>(d.cursorInfo.HotSpot.x));
    const float y0 = static_cast<float>(d.cursorPos.y - static_cast<LONG>(d.cursorInfo.HotSpot.y));
    const float x1 = x0 + static_cast<float>(d.cursorTexW);
    const float y1 = y0 + static_cast<float>(d.cursorTexH);
    const float nx0 = x0 * 2.0f / W - 1.0f;
    const float nx1 = x1 * 2.0f / W - 1.0f;
    const float ny0 = 1.0f - y0 * 2.0f / H;
    const float ny1 = 1.0f - y1 * 2.0f / H;
    const CursorVertex verts[4] = {
        {nx0, ny0, 0.0f, 0.0f},
        {nx1, ny0, 1.0f, 0.0f},
        {nx0, ny1, 0.0f, 1.0f},
        {nx1, ny1, 1.0f, 1.0f},
    };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d.context->Map(d.vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return true;
    std::memcpy(mapped.pData, verts, sizeof(verts));
    d.context->Unmap(d.vb.Get(), 0);

    ID3D11DeviceContext* ctx = d.context.Get();
    D3D11_VIEWPORT vp{0.0f, 0.0f, W, H, 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(d.layout.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    const UINT stride = sizeof(CursorVertex);
    const UINT offset = 0;
    ID3D11Buffer* vb = d.vb.Get();
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx->VSSetShader(d.vs.Get(), nullptr, 0);
    ctx->PSSetShader(d.ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = d.cursorSrv.Get();
    ctx->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* samp = d.sampler.Get();
    ctx->PSSetSamplers(0, 1, &samp);
    ID3D11RenderTargetView* rtv = d.cachedRtv.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    const float blendFactor[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(d.blend.Get(), blendFactor, 0xFFFFFFFF);
    ctx->Draw(4, 0);
    // Restore neutral state so other passes on this context are unaffected.
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11Buffer* nullBuf = nullptr;
    ctx->IASetVertexBuffers(0, 1, &nullBuf, &stride, &offset);
    return true;
}

bool CaptureEngine::Recover(std::string* err) {
    Impl& d = *impl_;
    d.deviceRecreated = false;
#ifdef SR_HAVE_WGC
    if (d.windowMode) return d.RecoverWindow(err);
#endif
    const bool deviceLost = !d.device || d.device->GetDeviceRemovedReason() != S_OK;
    if (deviceLost) {
        SR_WARN("capture: D3D11 device lost, recreating device");
        d.ReleaseAll();
        std::string lerr;
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (d.CreateDeviceAndDuplication(&lerr)) {
                d.open = true;
                d.deviceRecreated = true;
                d.sizeChanged = true;
                d.sizeChangedW = d.width;
                d.sizeChangedH = d.height;
                d.sizeChangedFormat = d.format;
                return true;
            }
            d.ReleaseAll();
            if (err) *err = lerr;
            Sleep(static_cast<DWORD>(200 * (attempt + 1)));
        }
        return false;
    }
    // Access lost (display mode change, lock screen, fullscreen transition): recreate the duplication only.
    SR_INFO("capture: access lost, recreating desktop duplication");
    d.dupl.Reset();
    d.cleanTex.Reset();
    d.cleanSrv.Reset();
    d.cachedRtv.Reset();
    d.cachedRtvTexture.Reset();
    std::string lerr;
    for (int attempt = 0; attempt < 8; ++attempt) {
        ComPtr<IDXGIOutput> out0;
        ComPtr<IDXGIOutput1> output1;
        if (SUCCEEDED(d.adapter->EnumOutputs(d.display.outputIndex, &out0)) && SUCCEEDED(out0.As(&output1))) {
            const HRESULT hr = output1->DuplicateOutput(d.device.Get(), &d.dupl);
            if (SUCCEEDED(hr)) {
                d.output = output1;
                DXGI_OUTDUPL_DESC dd{};
                d.dupl->GetDesc(&dd);
                const int nw = static_cast<int>(dd.ModeDesc.Width);
                const int nh = static_cast<int>(dd.ModeDesc.Height);
                const DXGI_FORMAT nf = IsSupportedFrameFormat(dd.ModeDesc.Format) ? dd.ModeDesc.Format : DXGI_FORMAT_B8G8R8A8_UNORM;
                d.desktopFormat = nf;
                d.cleanFormat = nf;
                if (nw != d.width || nh != d.height) {
                    d.width = nw;
                    d.height = nh;
                    d.sizeChanged = true;
                    d.sizeChangedW = nw;
                    d.sizeChangedH = nh;
                    d.sizeChangedFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
                }
                return true;
            }
            lerr = FormatStr("DuplicateOutput failed (0x%08X)", static_cast<unsigned>(hr));
        } else {
            lerr = "DXGI output is temporarily unavailable";
        }
        Sleep(static_cast<DWORD>(100 + attempt * 50));
    }
    if (err) *err = lerr;
    return false;
}

}  // namespace sr

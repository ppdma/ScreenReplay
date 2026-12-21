#include "encoder/GpuConverter.h"

#include <d3d11_1.h>
#include <wrl/client.h>

namespace sr {

using Microsoft::WRL::ComPtr;

struct GpuConverter::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoContext1> videoContext1;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;

    ComPtr<ID3D11Texture2D> pool[kPoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> outputViews[kPoolSize];

    ComPtr<ID3D11VideoProcessorInputView> cachedInputView;
    ID3D11Texture2D* cachedInputTexture = nullptr;

    int srcW = 0, srcH = 0, dstW = 0, dstH = 0;
    int next = 0;
    bool open = false;

    void Reset() {
        cachedInputView.Reset();
        cachedInputTexture = nullptr;
        for (int i = 0; i < kPoolSize; ++i) {
            outputViews[i].Reset();
            pool[i].Reset();
        }
        processor.Reset();
        enumerator.Reset();
        videoContext1.Reset();
        videoContext.Reset();
        videoDevice.Reset();
        context.Reset();
        device.Reset();
        open = false;
        next = 0;
    }
};

GpuConverter::GpuConverter() : impl_(std::make_unique<Impl>()) {}
GpuConverter::~GpuConverter() { Close(); }

bool GpuConverter::Open(ID3D11Device* device, int srcWidth, int srcHeight, int dstWidth, int dstHeight, DXGI_FORMAT srcFormat, std::string* err) {
    Close();
    Impl& d = *impl_;
    if (!device || srcWidth <= 0 || srcHeight <= 0 || dstWidth <= 0 || dstHeight <= 0) {
        if (err) *err = "GpuConverter: invalid parameters";
        return false;
    }
    d.device = device;
    device->GetImmediateContext(&d.context);
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d.videoDevice))) || FAILED(d.context.As(&d.videoContext))) {
        if (err) *err = "D3D11 video device/context is not available";
        d.Reset();
        return false;
    }
    d.context.As(&d.videoContext1);  // optional (color space control)

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = static_cast<UINT>(srcWidth);
    desc.InputHeight = static_cast<UINT>(srcHeight);
    desc.OutputWidth = static_cast<UINT>(dstWidth);
    desc.OutputHeight = static_cast<UINT>(dstHeight);
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = d.videoDevice->CreateVideoProcessorEnumerator(&desc, &d.enumerator);
    if (FAILED(hr)) {
        if (err) *err = FormatStr("CreateVideoProcessorEnumerator failed (0x%08X)", static_cast<unsigned>(hr));
        d.Reset();
        return false;
    }
    hr = d.videoDevice->CreateVideoProcessor(d.enumerator.Get(), 0, &d.processor);
    if (FAILED(hr)) {
        if (err) *err = FormatStr("CreateVideoProcessor failed (0x%08X)", static_cast<unsigned>(hr));
        d.Reset();
        return false;
    }

    for (int i = 0; i < kPoolSize; ++i) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(dstWidth);
        td.Height = static_cast<UINT>(dstHeight);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = device->CreateTexture2D(&td, nullptr, &d.pool[i]);
        if (FAILED(hr)) {
            if (err) *err = FormatStr("CreateTexture2D(NV12 %dx%d) failed (0x%08X)", dstWidth, dstHeight, static_cast<unsigned>(hr));
            d.Reset();
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ovd.Texture2D.MipSlice = 0;
        hr = d.videoDevice->CreateVideoProcessorOutputView(d.pool[i].Get(), d.enumerator.Get(), &ovd, &d.outputViews[i]);
        if (FAILED(hr)) {
            if (err) *err = FormatStr("CreateVideoProcessorOutputView failed (0x%08X)", static_cast<unsigned>(hr));
            d.Reset();
            return false;
        }
    }

    RECT srcRect{0, 0, srcWidth, srcHeight};
    RECT dstRect{0, 0, dstWidth, dstHeight};
    d.videoContext->VideoProcessorSetStreamSourceRect(d.processor.Get(), 0, TRUE, &srcRect);
    d.videoContext->VideoProcessorSetStreamDestRect(d.processor.Get(), 0, TRUE, &dstRect);
    d.videoContext->VideoProcessorSetOutputTargetRect(d.processor.Get(), TRUE, &dstRect);
    d.videoContext->VideoProcessorSetStreamAutoProcessingMode(d.processor.Get(), 0, FALSE);
    d.videoContext->VideoProcessorSetStreamFrameFormat(d.processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    if (d.videoContext1) {
        // SDR RGB (full range) -> BT.709 limited-range NV12. HDR10 desktop formats are converted to SDR BT.709.
        DXGI_COLOR_SPACE_TYPE inCs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (srcFormat == DXGI_FORMAT_R10G10B10A2_UNORM || srcFormat == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
            inCs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
        } else if (srcFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            inCs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        }
        d.videoContext1->VideoProcessorSetStreamColorSpace1(d.processor.Get(), 0, inCs);
        d.videoContext1->VideoProcessorSetOutputColorSpace1(d.processor.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    }

    d.srcW = srcWidth;
    d.srcH = srcHeight;
    d.dstW = dstWidth;
    d.dstH = dstHeight;
    d.next = 0;
    d.open = true;
    dstW_ = dstWidth;
    dstH_ = dstHeight;
    return true;
}

void GpuConverter::Close() {
    if (impl_) impl_->Reset();
    dstW_ = dstH_ = 0;
}

bool GpuConverter::IsOpen() const { return impl_ && impl_->open; }

ID3D11Texture2D* GpuConverter::PoolTexture(int index) const {
    if (index < 0 || index >= kPoolSize) return nullptr;
    return impl_->pool[index].Get();
}

int GpuConverter::Convert(ID3D11Texture2D* sourceTexture, std::string* err) {
    Impl& d = *impl_;
    if (!d.open || !sourceTexture) {
        if (err) *err = "GpuConverter is not open";
        return -1;
    }
    if (sourceTexture != d.cachedInputTexture) {
        d.cachedInputView.Reset();
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;
        const HRESULT hr = d.videoDevice->CreateVideoProcessorInputView(sourceTexture, d.enumerator.Get(), &ivd, &d.cachedInputView);
        if (FAILED(hr)) {
            D3D11_TEXTURE2D_DESC sd{};
            sourceTexture->GetDesc(&sd);
            if (err) *err = FormatStr("CreateVideoProcessorInputView failed (0x%08X, format %u, bind 0x%X, %ux%u)", static_cast<unsigned>(hr),
                                      static_cast<unsigned>(sd.Format), static_cast<unsigned>(sd.BindFlags), sd.Width, sd.Height);
            d.cachedInputTexture = nullptr;
            return -1;
        }
        d.cachedInputTexture = sourceTexture;
    }

    const int idx = d.next;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = d.cachedInputView.Get();
    const HRESULT hr = d.videoContext->VideoProcessorBlt(d.processor.Get(), d.outputViews[idx].Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        if (err) *err = FormatStr("VideoProcessorBlt failed (0x%08X)", static_cast<unsigned>(hr));
        return -1;
    }
    d.next = (d.next + 1) % kPoolSize;
    return idx;
}

}  // namespace sr

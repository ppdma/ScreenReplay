#include "recording/VideoPipeline.h"

#include "capture/CaptureEngine.h"
#include "common/Common.h"
#include "common/Logger.h"
#include "encoder/GpuConverter.h"
#include "encoder/NvEncoder.h"
#include "media/PacketPool.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <mutex>
#include <thread>

namespace sr {

using Microsoft::WRL::ComPtr;

struct VideoPipeline::Impl {
    VideoPipelineConfig cfg;
    PacketCallback cb;
    std::thread thread;
    HANDLE stopEvent = nullptr;
    std::atomic<bool> running{false};
    std::atomic<bool> stopReq{false};
    std::atomic<bool> keyframeRequested{false};
    AudioEngine audio;

    mutable std::mutex mu;
    PipelineStats stats;
    VideoStreamInfo streamInfo;
    std::wstring lastError;

    void SetError(const std::wstring& e, bool logIt = true) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            changed = (lastError != e);
            lastError = e;
            stats.lastError = e;
        }
        if (logIt && changed && !e.empty()) SR_WARN("pipeline: %s", WideToUtf8(e).c_str());
    }

    bool WaitInterruptible(DWORD ms) {
        if (!stopEvent) {
            Sleep(ms);
            return stopReq.load();
        }
        return WaitForSingleObject(stopEvent, ms) == WAIT_OBJECT_0;
    }

    void Run() {
        CaptureEngine capture;
        GpuConverter converter;
        NvEncoder encoder;
        ComPtr<ID3D11Texture2D> workTex;
        std::string err;

        bool captureOpen = false;
        bool chainReady = false;
        bool firstFrameAcquired = false;
        bool audioStarted = false;
        int64_t originUs = 0;
        int64_t nextDeadlineUs = 0;
        int64_t frameIndex = 0;
        int64_t totalEncoded = 0;
        int64_t totalDropped = 0;
        int64_t winStartUs = 0;
        int64_t winFrames = 0;
        int64_t winBytes = 0;
        DWORD backoffMs = 200;

        auto closeChain = [&]() {
            encoder.Close();
            converter.Close();
            workTex.Reset();
            chainReady = false;
        };
        auto closeAll = [&]() {
            if (audioStarted) {
                audio.Stop();
                audioStarted = false;
            }
            closeChain();
            if (captureOpen) {
                capture.Close();
                captureOpen = false;
            }
            firstFrameAcquired = false;
        };

        auto buildChain = [&]() -> bool {
            closeChain();
            err.clear();
            const int capW = capture.Width();
            const int capH = capture.Height();
            int encW = cfg.sourceResolution ? capW : cfg.width;
            int encH = cfg.sourceResolution ? capH : cfg.height;
            encW &= ~1;
            encH &= ~1;
            if (encW < 64 || encH < 64 || encW > 8192 || encH > 8192) {
                SetError(L"Некорректное разрешение кодирования: " + std::to_wstring(encW) + L"x" + std::to_wstring(encH));
                return false;
            }
            D3D11_TEXTURE2D_DESC wd{};
            wd.Width = static_cast<UINT>(capW);
            wd.Height = static_cast<UINT>(capH);
            wd.MipLevels = 1;
            wd.ArraySize = 1;
            wd.Format = capture.FrameFormat();
            wd.SampleDesc.Count = 1;
            wd.Usage = D3D11_USAGE_DEFAULT;
            wd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = capture.Device()->CreateTexture2D(&wd, nullptr, &workTex);
            if (FAILED(hr)) {
                SetError(FormatStrW(L"Не удалось создать рабочую текстуру (0x%08X)", static_cast<unsigned>(hr)));
                return false;
            }
            if (!converter.Open(capture.Device(), capW, capH, encW, encH, capture.FrameFormat(), &err)) {
                SetError(L"Преобразователь кадров: " + Utf8ToWide(err));
                closeChain();
                return false;
            }
            NvencConfig nc;
            nc.codec = cfg.codec;
            nc.width = encW;
            nc.height = encH;
            nc.fps = cfg.fps;
            nc.bitrateKbps = cfg.bitrateKbps;
            nc.rc = cfg.rc;
            nc.cqp = cfg.cqp;
            nc.gopLength = std::max(1, cfg.keyframeIntervalSec * cfg.fps);
            nc.preset = cfg.preset;
            nc.lookahead = cfg.lookahead;
            if (!encoder.Open(capture.Device(), nc, &err)) {
                SetError(L"NVENC: " + Utf8ToWide(err));
                closeChain();
                return false;
            }
            for (int i = 0; i < GpuConverter::kPoolSize; ++i) {
                if (encoder.RegisterInputTexture(converter.PoolTexture(i), &err) < 0) {
                    SetError(L"NVENC: " + Utf8ToWide(err));
                    closeChain();
                    return false;
                }
            }
            {
                std::lock_guard<std::mutex> lk(mu);
                streamInfo = VideoStreamInfo{};
                streamInfo.codec = cfg.codec;
                streamInfo.width = encW;
                streamInfo.height = encH;
                streamInfo.fps = cfg.fps;
                streamInfo.bitrateKbps = cfg.bitrateKbps;
                stats.srcWidth = capW;
                stats.srcHeight = capH;
                stats.encWidth = encW;
                stats.encHeight = encH;
                stats.haveVideoStream = false;
            }
            chainReady = true;
            SetError(L"");
            return true;
        };

        while (!stopReq.load()) {
            // 1) Capture device / duplication.
            if (!captureOpen) {
                err.clear();
                const bool opened = cfg.windowCapture ? capture.OpenWindow(cfg.windowHandle, true, &err) : capture.Open(cfg.monitorIndex, cfg.captureCursor, &err);
                if (opened) {
                    captureOpen = true;
                } else {
                    SetError((cfg.windowCapture ? L"Захват окна: " : L"Захват экрана: ") + Utf8ToWide(err));
                    if (WaitInterruptible(500)) break;
                    continue;
                }
            }
            // 2) Encoder chain (rebuilt after recovery / on first start).
            if (!chainReady) {
                if (!buildChain()) {
                    closeAll();
                    if (WaitInterruptible(backoffMs)) break;
                    backoffMs = std::min<DWORD>(backoffMs * 2, 3000);
                    continue;
                }
                backoffMs = 200;
            }
            // 3) Wait for the very first frame (the timeline starts when the first frame is ready).
            if (!firstFrameAcquired) {
                const int r = capture.AcquireFrame(50, &err);
                if (r == CaptureEngine::kTimeout) continue;
                if (r == CaptureEngine::kFrame) {
                    int nw = 0, nh = 0;
                    DXGI_FORMAT nf{};
                    if (capture.TakeSizeChanged(nw, nh, nf)) {
                        if (!buildChain()) {
                            closeAll();
                            if (WaitInterruptible(backoffMs)) break;
                            continue;
                        }
                    }
                    firstFrameAcquired = true;
                    originUs = NowUs();
                    frameIndex = 0;
                    nextDeadlineUs = originUs;
                    winStartUs = originUs;
                    winFrames = 0;
                    winBytes = 0;
                    totalEncoded = 0;
                    totalDropped = 0;
                    if (cfg.audio.AnyEnabled()) {
                        err.clear();
                        std::string aerr;
                        if (audio.Start(cfg.audio, originUs, [this](Packet&& p) {
                                if (cb) {
                                    auto pooled = PacketPool::Instance().Acquire();
                                    *pooled = std::move(p);  // moves the AAC payload into the pooled packet
                                    cb(std::move(pooled));
                                }
                            }, &aerr)) {
                            audioStarted = true;
                        } else {
                            SetError(L"Аудио: " + Utf8ToWide(aerr));
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        stats.running = true;
                        stats.encodedFrames = 0;
                        stats.droppedFrames = 0;
                        stats.encodeFps = 0.0;
                        stats.bitrateKbps = 0.0;
                    }
                    continue;
                }
                // Error while waiting for the first frame.
                SetError(L"Захват экрана: " + Utf8ToWide(err.empty() ? "ошибка кадра" : err));
                Sleep(100);
                if (capture.Recover(&err)) {
                    if (!buildChain()) {
                        closeAll();
                    }
                } else {
                    closeAll();
                    if (WaitInterruptible(backoffMs)) break;
                }
                continue;
            }

            // 3.5) Source size changed at runtime (window resized / display mode changed): rebuild the
            // conversion + encoder chain for the new source dimensions.
            {
                int nw2 = 0, nh2 = 0;
                DXGI_FORMAT nf2{};
                if (capture.TakeSizeChanged(nw2, nh2, nf2)) {
                    if (!buildChain()) {
                        closeAll();
                        if (WaitInterruptible(backoffMs)) break;
                        continue;
                    }
                }
            }

            // 4) Paced capture until the next frame deadline.
            int acqResult = CaptureEngine::kTimeout;
            while (!stopReq.load()) {
                const int64_t now = NowUs();
                const int64_t remainUs = nextDeadlineUs - now;
                if (remainUs <= 0) break;
                const uint32_t tmo = static_cast<uint32_t>(std::clamp<int64_t>((remainUs + 999) / 1000, 1, 20));
                const int r = capture.AcquireFrame(tmo, &err);
                if (r == CaptureEngine::kFrame) continue;  // newer frame copied; keep waiting for deadline
                if (r == CaptureEngine::kTimeout) continue;
                acqResult = r;
                break;
            }
            if (stopReq.load()) break;
            if (acqResult < 0) {
                SetError(L"Захват экрана: " + Utf8ToWide(err.empty() ? "потеря кадра" : err));
                Sleep(100);
                if (stopReq.load()) break;
                if (capture.Recover(&err)) {
                    firstFrameAcquired = false;
                    if (!buildChain()) {
                        closeAll();
                        if (WaitInterruptible(backoffMs)) break;
                    }
                } else {
                    SetError(L"Захват экрана: " + Utf8ToWide(err));
                    closeAll();
                    if (WaitInterruptible(backoffMs)) break;
                }
                continue;
            }

            // 5) Encode tick: cursor overlay -> GPU conversion -> NVENC.
            err.clear();
            if (!capture.RenderWithCursor(workTex.Get(), &err)) {
                SetError(L"Отрисовка курсора: " + Utf8ToWide(err));
                closeAll();
                if (WaitInterruptible(300)) break;
                continue;
            }
            const int texIdx = converter.Convert(workTex.Get(), &err);
            if (texIdx < 0) {
                SetError(L"Преобразование кадра: " + Utf8ToWide(err));
                closeAll();
                if (WaitInterruptible(300)) break;
                continue;
            }
            const int64_t ptsUs = frameIndex * 1000000LL / cfg.fps;
            auto pkt = PacketPool::Instance().Acquire();  // reuses a retained bitstream buffer (no per-frame allocation)
            const bool forceKey = keyframeRequested.exchange(false);
            if (!encoder.Encode(texIdx, ptsUs, NowUs() - originUs, forceKey, *pkt, &err)) {
                SetError(L"NVENC: " + Utf8ToWide(err));
                closeAll();
                if (WaitInterruptible(300)) break;
                continue;
            }
            if (pkt->IsKeyframe()) {
                auto extra = ExtractParameterSets(cfg.codec, pkt->data.data(), pkt->data.size());
                if (!extra.empty()) {
                    std::lock_guard<std::mutex> lk(mu);
                    streamInfo.extradata = std::move(extra);
                    stats.haveVideoStream = true;
                }
            }
            ++winFrames;
            winBytes += static_cast<int64_t>(pkt->data.size());
            ++totalEncoded;
            if (cb) cb(std::move(pkt));

            const int64_t now = NowUs();
            if (now - winStartUs >= 1000000) {
                const double sec = static_cast<double>(now - winStartUs) / 1e6;
                std::lock_guard<std::mutex> lk(mu);
                stats.encodeFps = static_cast<double>(winFrames) / sec;
                stats.bitrateKbps = static_cast<double>(winBytes) * 8.0 / 1000.0 / sec;
                stats.encodedFrames = totalEncoded;
                stats.audioRunning = audioStarted;
                stats.audio = audio.GetStats();
                winStartUs = now;
                winFrames = 0;
                winBytes = 0;
            }

            // Next CFR deadline. If we fell behind by more than one frame, skip ahead instead of bursting.
            const int64_t expected = (NowUs() - originUs) * static_cast<int64_t>(cfg.fps) / 1000000;
            int64_t nextFrame = frameIndex + 1;
            if (expected > nextFrame + 1) {
                totalDropped += (expected - nextFrame);
                nextFrame = expected;
                std::lock_guard<std::mutex> lk(mu);
                stats.droppedFrames = totalDropped;
            }
            frameIndex = nextFrame;
            nextDeadlineUs = originUs + frameIndex * 1000000LL / cfg.fps;
        }

        closeAll();
        std::lock_guard<std::mutex> lk(mu);
        stats.running = false;
        stats.audioRunning = false;
        stats.encodeFps = 0.0;
        running.store(false);
    }
};

VideoPipeline::VideoPipeline() : impl_(std::make_unique<Impl>()) {}
VideoPipeline::~VideoPipeline() { Stop(); }

bool VideoPipeline::Start(const VideoPipelineConfig& cfg, PacketCallback onPacket, std::string* err) {
    Stop();
    Impl& d = *impl_;
    if (cfg.fps < 1 || cfg.fps > 240 || cfg.width < 64 || cfg.height < 64) {
        if (err) *err = "Invalid pipeline configuration";
        return false;
    }
    d.cfg = cfg;
    d.cb = std::move(onPacket);
    d.stopReq.store(false);
    d.keyframeRequested.store(false);
    {
        std::lock_guard<std::mutex> lk(d.mu);
        d.stats = PipelineStats{};
        d.streamInfo = VideoStreamInfo{};
        d.streamInfo.codec = cfg.codec;
        d.streamInfo.width = cfg.width;
        d.streamInfo.height = cfg.height;
        d.streamInfo.fps = cfg.fps;
        d.streamInfo.bitrateKbps = cfg.bitrateKbps;
        d.lastError.clear();
    }
    d.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!d.stopEvent) {
        if (err) *err = "Cannot create pipeline stop event";
        return false;
    }
    d.running.store(true);
    d.thread = std::thread([&d] { d.Run(); });
    return true;
}

void VideoPipeline::Stop() {
    Impl& d = *impl_;
    if (!d.thread.joinable()) {
        d.running.store(false);
        return;
    }
    d.stopReq.store(true);
    if (d.stopEvent) SetEvent(d.stopEvent);
    d.thread.join();
    if (d.stopEvent) {
        CloseHandle(d.stopEvent);
        d.stopEvent = nullptr;
    }
    d.running.store(false);
    d.cb = nullptr;
}

bool VideoPipeline::IsRunning() const { return impl_->running.load(); }

PipelineStats VideoPipeline::Stats() const {
    Impl& d = *impl_;
    std::lock_guard<std::mutex> lk(d.mu);
    PipelineStats s = d.stats;
    s.running = d.running.load();
    return s;
}

VideoStreamInfo VideoPipeline::StreamInfo() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->streamInfo;
}

void VideoPipeline::RequestKeyframe() { impl_->keyframeRequested.store(true); }

AudioEngine& VideoPipeline::Audio() { return impl_->audio; }
const AudioEngine& VideoPipeline::Audio() const { return impl_->audio; }

}  // namespace sr

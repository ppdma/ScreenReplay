#include "media/AacEncoder.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "media/MediaMuxer.h"

#include <algorithm>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}

namespace sr {

namespace {
constexpr int kFrameSamples = 1024;
constexpr int64_t kGapToleranceUs = 4000;  // treat larger timestamp jumps as a discontinuity

std::string AvErr(int code) {
    char buf[128]{};
    av_strerror(code, buf, sizeof(buf));
    return buf;
}
}  // namespace

struct AacEncoder::Impl {
    AVCodecContext* ctx = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;

    int sampleRate = 48000;
    std::vector<float> pendingL;
    std::vector<float> pendingR;
    int64_t runStartPtsUs = 0;
    int64_t nextFrameSample = 0;  // sample index (relative to run start) of the first pending sample's frame
    bool runActive = false;
    int64_t lastFramePtsUs = 0;
    AVRational encTb{1, 48000};  // time base actually used by the encoder

    int PendingCount() const { return static_cast<int>(pendingL.size()); }

    void ResetRun(int64_t startPtsUs) {
        pendingL.clear();
        pendingR.clear();
        runStartPtsUs = startPtsUs;
        nextFrameSample = 0;
        runActive = true;
    }

    int64_t NextExpectedPtsUs() const {
        return runStartPtsUs + (nextFrameSample + PendingCount()) * 1000000LL / sampleRate;
    }

    // Emits one AAC frame (exactly 1024 samples) using the first 1024 samples of pending buffers.
    void EmitFrame(const std::function<void(Packet&&)>& cb) {
        // Pad a short tail with silence; never truncate samples that belong to the next frame.
        if (pendingL.size() < kFrameSamples) pendingL.resize(kFrameSamples, 0.0f);
        if (pendingR.size() < kFrameSamples) pendingR.resize(kFrameSamples, 0.0f);
        if (av_frame_make_writable(frame) < 0) return;
        auto* l = reinterpret_cast<float*>(frame->data[0]);
        auto* r = reinterpret_cast<float*>(frame->data[1]);
        std::copy_n(pendingL.data(), kFrameSamples, l);
        std::copy_n(pendingR.data(), kFrameSamples, r);
        const int64_t framePtsUs = runStartPtsUs + nextFrameSample * 1000000LL / sampleRate;
        // avcodec_open2 may have replaced time_base; always convert from microseconds.
        frame->pts = av_rescale_q(framePtsUs, AVRational{1, 1000000}, encTb);
        lastFramePtsUs = framePtsUs;

        int ret = avcodec_send_frame(ctx, frame);
        if (ret < 0) {
            SR_WARN("AAC send_frame failed: %s", AvErr(ret).c_str());
            return;
        }
        for (;;) {
            ret = avcodec_receive_packet(ctx, pkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) {
                SR_WARN("AAC receive_packet failed: %s", AvErr(ret).c_str());
                break;
            }
            if (pkt->size > 0) {
                // The AAC encoder may delay packets by a frame: trust the PTS returned with the packet.
                const int64_t outPts = (pkt->pts != AV_NOPTS_VALUE) ? av_rescale_q(pkt->pts, encTb, AVRational{1, 1000000}) : framePtsUs;
                if (outPts >= 0) {  // drop the negative-PTS priming packet emitted by FFmpeg's AAC encoder
                    Packet p;
                    p.track = 0;  // overwritten with the encoder track id by the caller
                    p.ptsUs = outPts;
                    p.dtsUs = outPts;
                    p.durationUs = static_cast<int64_t>(kFrameSamples) * 1000000LL / sampleRate;
                    p.wallUs = 0;
                    p.data.assign(pkt->data, pkt->data + pkt->size);
                    if (cb) cb(std::move(p));
                }
            }
            av_packet_unref(pkt);
        }
        pendingL.erase(pendingL.begin(), pendingL.begin() + kFrameSamples);
        pendingR.erase(pendingR.begin(), pendingR.begin() + kFrameSamples);
        nextFrameSample += kFrameSamples;
    }

    void PadAndFlushPending(const std::function<void(Packet&&)>& cb) {
        if (PendingCount() == 0) return;
        // Pad to a full frame with silence and emit it.
        EmitFrame(cb);
    }
};

AacEncoder::AacEncoder() : impl_(std::make_unique<Impl>()) {}
AacEncoder::~AacEncoder() { Close(); }

bool AacEncoder::Open(int sampleRate, int bitrateKbps, std::string* err) {
    MediaInit();
    Close();
    if (sampleRate < 8000 || sampleRate > 96000) {
        if (err) *err = "Unsupported sample rate";
        return false;
    }
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!codec) {
        if (err) *err = "FFmpeg AAC encoder not available";
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) {
        if (err) *err = "avcodec_alloc_context3 failed";
        return false;
    }
    ctx->sample_rate = sampleRate;
    ctx->bit_rate = static_cast<int64_t>(std::clamp(bitrateKbps, 64, 512)) * 1000;
    ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&ctx->ch_layout, 2);
    ctx->time_base = AVRational{1, sampleRate};
    ctx->thread_count = 1;
    ctx->thread_type = 0;
    const int ret = avcodec_open2(ctx, codec, nullptr);
    if (ret < 0) {
        if (err) *err = "avcodec_open2(AAC) failed: " + AvErr(ret);
        avcodec_free_context(&ctx);
        return false;
    }
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (!frame || !pkt) {
        if (err) *err = "Out of memory";
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        return false;
    }
    frame->nb_samples = kFrameSamples;
    frame->format = ctx->sample_fmt;
    frame->sample_rate = sampleRate;
    av_channel_layout_copy(&frame->ch_layout, &ctx->ch_layout);
    if (av_frame_get_buffer(frame, 0) < 0) {
        if (err) *err = "av_frame_get_buffer failed";
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        return false;
    }
    impl_->ctx = ctx;
    if (ctx->time_base.num > 0 && ctx->time_base.den > 0) {
        impl_->encTb = ctx->time_base;
    } else {
        ctx->time_base = AVRational{1, sampleRate};
        impl_->encTb = ctx->time_base;
    }
    impl_->frame = frame;
    impl_->pkt = pkt;
    impl_->sampleRate = sampleRate;
    impl_->pendingL.reserve(kFrameSamples * 2);
    impl_->pendingR.reserve(kFrameSamples * 2);
    impl_->runActive = false;
    sampleRate_ = sampleRate;
    open_ = true;
    return true;
}

void AacEncoder::Close() {
    if (impl_) {
        if (impl_->pkt) av_packet_free(&impl_->pkt);
        if (impl_->frame) av_frame_free(&impl_->frame);
        if (impl_->ctx) avcodec_free_context(&impl_->ctx);
        impl_->pendingL.clear();
        impl_->pendingR.clear();
        impl_->runActive = false;
    }
    open_ = false;
}

void AacEncoder::EncodeInterleaved(const float* samples, int frames, int64_t startPtsUs, const PacketCallback& cb) {
    if (!open_ || !samples || frames <= 0) return;
    Impl& d = *impl_;

    // Detect a discontinuity relative to the expected continuation of the current run.
    if (d.runActive) {
        const int64_t expected = d.NextExpectedPtsUs();
        const int64_t diff = startPtsUs - expected;
        if (diff > kGapToleranceUs || diff < -kGapToleranceUs) {
            d.PadAndFlushPending(cb);
            d.ResetRun(startPtsUs);
        }
    } else {
        d.ResetRun(startPtsUs);
    }

    // Deinterleave stereo and append.
    const size_t oldSize = d.pendingL.size();
    d.pendingL.resize(oldSize + static_cast<size_t>(frames));
    d.pendingR.resize(oldSize + static_cast<size_t>(frames));
    float* l = d.pendingL.data() + oldSize;
    float* r = d.pendingR.data() + oldSize;
    for (int i = 0; i < frames; ++i) {
        l[i] = samples[i * 2];
        r[i] = samples[i * 2 + 1];
    }

    while (d.PendingCount() >= kFrameSamples) {
        // Tag the emitted packets with our track id via a thin wrapper.
        d.EmitFrame([&](Packet&& p) {
            p.track = trackId_;
            if (cb) cb(std::move(p));
        });
    }
}

void AacEncoder::Flush(const PacketCallback& cb) {
    if (!open_) return;
    Impl& d = *impl_;
    if (d.runActive && d.PendingCount() > 0) {
        d.EmitFrame([&](Packet&& p) {
            p.track = trackId_;
            if (cb) cb(std::move(p));
        });
    }
    // Drain delayed packets.
    if (avcodec_send_frame(d.ctx, nullptr) >= 0) {
        for (;;) {
            const int ret = avcodec_receive_packet(d.ctx, d.pkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF || ret < 0) break;
            if (d.pkt->size > 0) {
                const int64_t ptsUs = (d.pkt->pts != AV_NOPTS_VALUE) ? av_rescale_q(d.pkt->pts, d.encTb, AVRational{1, 1000000}) : d.lastFramePtsUs;
                if (ptsUs >= 0) {
                    Packet p;
                    p.track = trackId_;
                    p.ptsUs = ptsUs;
                    p.dtsUs = ptsUs;
                    p.durationUs = static_cast<int64_t>(kFrameSamples) * 1000000LL / d.sampleRate;
                    p.data.assign(d.pkt->data, d.pkt->data + d.pkt->size);
                    if (cb) cb(std::move(p));
                }
            }
            av_packet_unref(d.pkt);
        }
    }
    d.pendingL.clear();
    d.pendingR.clear();
    d.runActive = false;
}

}  // namespace sr

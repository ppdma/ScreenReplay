#include "editor/ClipEditor.h"

#include "common/Json.h"
#include "common/Logger.h"
#include "encoder/GpuConverter.h"
#include "encoder/NvEncoder.h"
#include "media/AacEncoder.h"
#include "media/MediaMuxer.h"
#include "media/MediaRemuxer.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace sr {

using Microsoft::WRL::ComPtr;

namespace {

std::string AvErr(int code) {
    char buf[160]{};
    av_strerror(code, buf, sizeof(buf));
    return buf;
}

double Clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

struct InputGuard {
    AVFormatContext* ctx = nullptr;
    ~InputGuard() {
        if (ctx) avformat_close_input(&ctx);
    }
};

bool OpenInput(const std::wstring& path, AVFormatContext** out, std::string* err) {
    const std::string url = WideToUtf8(path);
    int ret = avformat_open_input(out, url.c_str(), nullptr, nullptr);
    if (ret < 0) {
        if (err) *err = "Не удалось открыть файл: " + AvErr(ret);
        return false;
    }
    if (avformat_find_stream_info(*out, nullptr) < 0) {
        if (err) *err = "avformat_find_stream_info failed";
        avformat_close_input(out);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// GDI+ layer (used by the software annotation renderer below).

ULONG_PTR GdiplusToken() {
    static ULONG_PTR token = [] {
        Gdiplus::GdiplusStartupInput input;
        ULONG_PTR t = 0;
        Gdiplus::GdiplusStartup(&t, &input, nullptr);
        return t;
    }();
    return token;
}

Gdiplus::Color GdiColor(uint32_t rgb, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, static_cast<BYTE>((rgb >> 16) & 0xFF), static_cast<BYTE>((rgb >> 8) & 0xFF), static_cast<BYTE>(rgb & 0xFF));
}

void DrawRoundedFill(Gdiplus::Graphics& g, Gdiplus::Brush& brush, float x, float y, float w, float h, float r) {
    if (w <= 0 || h <= 0) return;
    r = std::min(r, std::min(w, h) * 0.5f);
    Gdiplus::GraphicsPath path;
    const float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
    g.FillPath(&brush, &path);
}

void DrawArrow(Gdiplus::Graphics& g, float x1, float y1, float x2, float y2, float thickness, uint32_t color) {
    const float dx = x2 - x1, dy = y2 - y1;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 2.0f) return;
    const float ux = dx / len, uy = dy / len;
    const float headLen = std::max(thickness * 3.2f, 18.0f);
    const float headHalf = headLen * 0.52f;
    const float bx = x2 - ux * headLen, by = y2 - uy * headLen;
    const float px = -uy, py = ux;
    // Soft dark outline improves readability on any background.
    {
        Gdiplus::Pen shadow(Gdiplus::Color(130, 0, 0, 0), thickness + 4.0f);
        shadow.SetStartCap(Gdiplus::LineCapRound);
        shadow.SetEndCap(Gdiplus::LineCapRound);
        g.DrawLine(&shadow, x1, y1, bx, by);
        Gdiplus::PointF pts[3] = {{x2, y2}, {bx + px * headHalf, by + py * headHalf}, {bx - px * headHalf, by - py * headHalf}};
        Gdiplus::SolidBrush sb(Gdiplus::Color(130, 0, 0, 0));
        g.FillPolygon(&sb, pts, 3);
    }
    Gdiplus::Pen pen(GdiColor(color), thickness);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawLine(&pen, x1, y1, bx, by);
    Gdiplus::PointF pts[3] = {{x2, y2}, {bx + px * headHalf, by + py * headHalf}, {bx - px * headHalf, by - py * headHalf}};
    Gdiplus::SolidBrush brush(GdiColor(color));
    g.FillPolygon(&brush, pts, 3);
}

void DrawOneAnnotation(Gdiplus::Graphics& g, const ClipAnnotation& a, int width, int height, int markerIndex) {
    const float W = static_cast<float>(width), H = static_cast<float>(height);
    const float scale = H / 1080.0f;
    const float sizePx = std::max(8.0f, static_cast<float>(std::clamp(a.size, 8, 200)) * scale);
    const float x1 = static_cast<float>(a.x1) * W, y1 = static_cast<float>(a.y1) * H;
    const float x2 = static_cast<float>(a.x2) * W, y2 = static_cast<float>(a.y2) * H;
    switch (a.type) {
        case AnnotationType::Text: {
            const std::wstring text = Utf8ToWide(a.text);
            if (text.empty()) return;
            Gdiplus::Font font(L"Segoe UI", sizePx, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            if (font.GetLastStatus() != Gdiplus::Ok) return;
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentNear);
            sf.SetLineAlignment(Gdiplus::StringAlignmentNear);
            sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            Gdiplus::RectF bounds;
            g.MeasureString(text.c_str(), static_cast<INT>(text.size()), &font, Gdiplus::RectF(0, 0, W * 4, H * 4), &sf, &bounds);
            const float pad = sizePx * 0.28f;
            const float bx = x1 - pad, by = y1 - pad;
            {
                Gdiplus::SolidBrush shadow(Gdiplus::Color(110, 0, 0, 0));
                DrawRoundedFill(g, shadow, bx + 2.0f * scale, by + 3.0f * scale, bounds.Width + pad * 2, bounds.Height + pad * 2, sizePx * 0.22f);
            }
            Gdiplus::SolidBrush bg(Gdiplus::Color(165, 10, 12, 16));
            DrawRoundedFill(g, bg, bx, by, bounds.Width + pad * 2, bounds.Height + pad * 2, sizePx * 0.22f);
            Gdiplus::SolidBrush fg(GdiColor(a.color));
            g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, Gdiplus::PointF(x1, y1), &sf, &fg);
            return;
        }
        case AnnotationType::Rect: {
            const float x = std::min(x1, x2), y = std::min(y1, y2);
            const float w = std::fabs(x2 - x1), h = std::fabs(y2 - y1);
            if (w < 2.0f || h < 2.0f) return;
            const float th = std::max(2.0f, sizePx * 0.11f);
            Gdiplus::Pen shadow(Gdiplus::Color(130, 0, 0, 0), th + 4.0f * scale);
            shadow.SetLineJoin(Gdiplus::LineJoinRound);
            g.DrawRectangle(&shadow, x, y, w, h);
            Gdiplus::Pen pen(GdiColor(a.color), th);
            pen.SetLineJoin(Gdiplus::LineJoinRound);
            g.DrawRectangle(&pen, x, y, w, h);
            return;
        }
        case AnnotationType::Ellipse: {
            const float x = std::min(x1, x2), y = std::min(y1, y2);
            const float w = std::fabs(x2 - x1), h = std::fabs(y2 - y1);
            if (w < 2.0f || h < 2.0f) return;
            const float th = std::max(2.0f, sizePx * 0.11f);
            Gdiplus::Pen shadow(Gdiplus::Color(130, 0, 0, 0), th + 4.0f * scale);
            g.DrawEllipse(&shadow, x, y, w, h);
            Gdiplus::Pen pen(GdiColor(a.color), th);
            g.DrawEllipse(&pen, x, y, w, h);
            return;
        }
        case AnnotationType::Arrow: {
            DrawArrow(g, x1, y1, x2, y2, std::max(2.0f, sizePx * 0.16f), a.color);
            return;
        }
        case AnnotationType::Zoom:
            return;
        case AnnotationType::Marker: {
            const float radius = std::max(10.0f * scale, sizePx * 0.75f);
            Gdiplus::SolidBrush shadow(Gdiplus::Color(120, 0, 0, 0));
            g.FillEllipse(&shadow, x1 - radius + 2.0f * scale, y1 - radius + 3.0f * scale, radius * 2, radius * 2);
            Gdiplus::SolidBrush fill(GdiColor(a.color));
            g.FillEllipse(&fill, x1 - radius, y1 - radius, radius * 2, radius * 2);
            Gdiplus::Pen ring(Gdiplus::Color(255, 255, 255, 255), std::max(1.5f, radius * 0.09f));
            g.DrawEllipse(&ring, x1 - radius, y1 - radius, radius * 2, radius * 2);
            std::wstring label = Utf8ToWide(a.text);
            if (label.empty()) label = std::to_wstring(markerIndex + 1);
            const float fs = radius * (label.size() <= 1 ? 1.15f : (label.size() == 2 ? 0.95f : 0.62f));
            Gdiplus::FontFamily family(L"Segoe UI");
            Gdiplus::Font font(&family, fs, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            Gdiplus::SolidBrush fg(Gdiplus::Color(255, 255, 255, 255));
            g.DrawString(label.c_str(), static_cast<INT>(label.size()), &font, Gdiplus::RectF(x1 - radius, y1 - radius, radius * 2, radius * 2), &sf, &fg);
            return;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Audio decoding -> AAC (48 kHz stereo) via AacEncoder.

struct DecodedAudio {
    int trackId = 0;
    AudioStreamConfig cfg;
    std::vector<Packet> packets;
};

struct AudioTrackDecoder {
    int streamIndex = -1;
    int trackId = 0;
    AVCodecContext* dec = nullptr;
    SwrContext* swr = nullptr;
    std::unique_ptr<AacEncoder> enc;
    std::vector<Packet> packets;
    int64_t outSamples = 0;
    double timeBase = 1.0;
    double lastEndSec = 0.0;
    double speed = 1.0;
    bool preservePitch = false;
    std::vector<float> pcm;   // pending 48 kHz stereo float frames (varispeed fallback)
    double srcPos = 0.0;
    AVFilterGraph* fg = nullptr;
    AVFilterContext* fsrc = nullptr;
    AVFilterContext* fsink = nullptr;
    bool atempoTried = false;
    bool useAtempo = false;
    int64_t inSamples = 0;
    // Slow-mo zone support: collect trimmed 48 kHz stereo PCM for the clip and remap source time zones.
    bool slowmo = false;
    double slow0 = 0.0, slow1 = 0.0, slowSpeed = 0.5;
    std::vector<float>* rawOut = nullptr;
    std::vector<float> pcmAll;

    ~AudioTrackDecoder() {
        if (fg) avfilter_graph_free(&fg);
        if (swr) swr_free(&swr);
        if (dec) avcodec_free_context(&dec);
    }
};

void FeedAac(AudioTrackDecoder& t, const float* data, int frames) {
    if (frames <= 0) return;
    if (t.rawOut) {
        t.rawOut->insert(t.rawOut->end(), data, data + static_cast<size_t>(frames) * 2);
        return;
    }
    const int64_t startPtsUs = t.outSamples * 1000000LL / 48000;
    t.enc->EncodeInterleaved(data, frames, startPtsUs, [&t](Packet&& p) { t.packets.push_back(std::move(p)); });
    t.outSamples += frames;
}

// Varispeed resampling (linear interpolation): output frame k corresponds to source position k * speed,
// so speed=0.5 doubles the duration and lowers the pitch, speed=2 shortens and raises it.
void DrainSpeed(AudioTrackDecoder& t, bool flush) {
    if (t.pcm.empty()) return;
    const size_t total = t.pcm.size() / 2;
    std::vector<float> out;
    out.reserve(2048 * 2);
    for (;;) {
        const size_t i0 = static_cast<size_t>(std::floor(t.srcPos));
        if (i0 >= total) break;
        const double frac = t.srcPos - static_cast<double>(i0);
        size_t i1 = i0 + 1;
        if (i1 >= total) {
            if (!flush) break;
            i1 = i0;
        }
        const float l = static_cast<float>(t.pcm[2 * i0] + (t.pcm[2 * i1] - t.pcm[2 * i0]) * frac);
        const float r = static_cast<float>(t.pcm[2 * i0 + 1] + (t.pcm[2 * i1 + 1] - t.pcm[2 * i0 + 1]) * frac);
        out.push_back(l);
        out.push_back(r);
        t.srcPos += t.speed;
        if (out.size() >= 2048 * 2) {
            FeedAac(t, out.data(), static_cast<int>(out.size() / 2));
            out.clear();
        }
    }
    if (!out.empty()) FeedAac(t, out.data(), static_cast<int>(out.size() / 2));
    if (flush) {
        t.pcm.clear();
        t.srcPos = 0.0;
        return;
    }
    const size_t totalAfter = t.pcm.size() / 2;
    if (totalAfter > 1) {
        size_t keepFrom = static_cast<size_t>(std::floor(t.srcPos));
        if (keepFrom > totalAfter - 1) keepFrom = totalAfter - 1;
        if (keepFrom > 0) {
            t.pcm.erase(t.pcm.begin(), t.pcm.begin() + static_cast<ptrdiff_t>(keepFrom * 2));
            t.srcPos -= static_cast<double>(keepFrom);
        }
    }
}

void PullAtempo(AudioTrackDecoder& t) {
    if (!t.fsink) return;
    AVFrame* out = av_frame_alloc();
    if (!out) return;
    for (;;) {
        const int r = av_buffersink_get_frame(t.fsink, out);
        if (r < 0) break;
        if (out->nb_samples > 0 && out->format == AV_SAMPLE_FMT_FLT) FeedAac(t, reinterpret_cast<const float*>(out->data[0]), out->nb_samples);
        av_frame_unref(out);
    }
    av_frame_free(&out);
}

// Builds abuffer -> atempo... -> abuffersink chain. atempo preserves pitch; factors are chained to keep each in [0.5, 2].
bool InitAtempo(AudioTrackDecoder& t, double speed) {
    if (t.atempoTried) return t.useAtempo;
    t.atempoTried = true;
    if (!(speed >= 0.25 && speed <= 4.0) || std::fabs(speed - 1.0) < 1e-6) return false;
    std::vector<double> factors;
    double rem = speed;
    while (rem < 0.5 - 1e-9) {
        factors.push_back(0.5);
        rem /= 0.5;
    }
    while (rem > 2.0 + 1e-9) {
        factors.push_back(2.0);
        rem /= 2.0;
    }
    factors.push_back(rem);
    AVFilterGraph* fg = avfilter_graph_alloc();
    if (!fg) return false;
    const std::string srcArgs = "sample_rate=48000:sample_fmt=flt:channel_layout=stereo:time_base=1/48000";
    if (avfilter_graph_create_filter(&t.fsrc, avfilter_get_by_name("abuffer"), "in", srcArgs.c_str(), nullptr, fg) < 0 ||
        avfilter_graph_create_filter(&t.fsink, avfilter_get_by_name("abuffersink"), "out", nullptr, nullptr, fg) < 0) {
        avfilter_graph_free(&fg);
        return false;
    }
    AVFilterContext* prev = t.fsrc;
    for (double fac : factors) {
        AVFilterContext* f = avfilter_graph_alloc_filter(fg, avfilter_get_by_name("atempo"), nullptr);
        if (!f || av_opt_set_double(f->priv, "tempo", fac, 0) < 0 || avfilter_init_str(f, nullptr) < 0) {
            avfilter_graph_free(&fg);
            return false;
        }
        if (avfilter_link(prev, 0, f, 0) < 0) {
            avfilter_graph_free(&fg);
            return false;
        }
        prev = f;
    }
    if (avfilter_link(prev, 0, t.fsink, 0) < 0 || avfilter_graph_config(fg, nullptr) < 0) {
        avfilter_graph_free(&fg);
        return false;
    }
    t.fg = fg;
    t.useAtempo = true;
    SR_INFO("clip export: audio track %d uses atempo time-stretch (%.2fx, %zu stage(s))", t.trackId, speed, factors.size());
    return true;
}

void HandlePcm(AudioTrackDecoder& t, const float* data, int frames) {
    if (frames <= 0) return;
    if (t.speed == 1.0) {
        FeedAac(t, data, frames);
        return;
    }
    if (t.preservePitch && InitAtempo(t, t.speed)) {
        AVFrame* f = av_frame_alloc();
        if (!f) return;
        f->nb_samples = frames;
        f->format = AV_SAMPLE_FMT_FLT;
        f->sample_rate = 48000;
        av_channel_layout_default(&f->ch_layout, 2);
        f->pts = t.inSamples;
        if (av_frame_get_buffer(f, 0) < 0) {
            av_frame_free(&f);
            return;
        }
        std::memcpy(f->data[0], data, static_cast<size_t>(frames) * 2 * sizeof(float));
        t.inSamples += frames;
        const int r = av_buffersrc_add_frame_flags(t.fsrc, f, 0);
        av_frame_free(&f);
        if (r >= 0) PullAtempo(t);
        return;
    }
    t.pcm.insert(t.pcm.end(), data, data + static_cast<size_t>(frames) * 2);
    DrainSpeed(t, false);
}

void FlushAtempo(AudioTrackDecoder& t) {
    if (!t.useAtempo || !t.fsrc) return;
    av_buffersrc_add_frame_flags(t.fsrc, nullptr, 0);
    PullAtempo(t);
}

void EncodeAudioFrame(AudioTrackDecoder& t, AVFrame* frame, double startSec, double endSec) {
    if (!frame || frame->nb_samples <= 0 || frame->sample_rate <= 0) return;
    const int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
    const double ptsSec = ts != AV_NOPTS_VALUE ? static_cast<double>(ts) * t.timeBase : t.lastEndSec;
    const double frameDur = static_cast<double>(frame->nb_samples) / static_cast<double>(frame->sample_rate);
    const double fStart = ptsSec, fEnd = ptsSec + frameDur;
    t.lastEndSec = fEnd;
    if (fEnd <= startSec + 1e-6 || fStart >= endSec - 1e-6) return;
    const double ovStart = std::max(fStart, startSec);
    const double ovEnd = std::min(fEnd, endSec);
    int skip = static_cast<int>(std::llround((ovStart - fStart) * frame->sample_rate));
    int keep = static_cast<int>(std::llround((ovEnd - ovStart) * frame->sample_rate));
    skip = std::clamp(skip, 0, frame->nb_samples);
    keep = std::clamp(keep, 0, frame->nb_samples - skip);
    if (keep <= 0) return;

    if (!t.swr) {
        AVChannelLayout outLayout{};
        av_channel_layout_default(&outLayout, 2);
        if (swr_alloc_set_opts2(&t.swr, &outLayout, AV_SAMPLE_FMT_FLT, 48000, &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
                                frame->sample_rate, 0, nullptr) < 0 ||
            !t.swr || swr_init(t.swr) < 0) {
            SR_WARN("clip export: swr_init failed for audio track %d", t.trackId);
            return;
        }
    }
    const int channels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : 1;
    const int bps = av_get_bytes_per_sample(static_cast<AVSampleFormat>(frame->format));
    const bool planar = av_sample_fmt_is_planar(static_cast<AVSampleFormat>(frame->format)) != 0;
    const uint8_t* inPtrs[AV_NUM_DATA_POINTERS]{};
    if (planar) {
        for (int c = 0; c < channels && c < AV_NUM_DATA_POINTERS; ++c) inPtrs[c] = frame->extended_data[c] + static_cast<size_t>(skip) * bps;
    } else {
        inPtrs[0] = frame->extended_data[0] + static_cast<size_t>(skip) * bps * channels;
    }
    const int outCap = swr_get_out_samples(t.swr, keep) + 64;
    std::vector<float> out(static_cast<size_t>(std::max(1, outCap)) * 2);
    uint8_t* outPtrs[1] = {reinterpret_cast<uint8_t*>(out.data())};
    const int got = swr_convert(t.swr, outPtrs, outCap, inPtrs, keep);
    if (got > 0) {
        if (t.slowmo) t.pcmAll.insert(t.pcmAll.end(), out.data(), out.data() + static_cast<size_t>(got) * 2);
        else HandlePcm(t, out.data(), got);
    }
}

bool EncodeAllAudioTracks(const std::wstring& inputPath, double startSec, double endSec, double speed, bool preservePitch, bool slowmo,
                          double slowStart, double slowEnd, double slowSpeed, int bitrateKbps,
                          std::vector<DecodedAudio>& out, std::string* err) {
    AVFormatContext* fmt = nullptr;
    if (!OpenInput(inputPath, &fmt, err)) return false;
    std::vector<std::unique_ptr<AudioTrackDecoder>> tracks;
    int trackId = 1;
    for (unsigned i = 0; i < fmt->nb_streams && tracks.size() < 6; ++i) {
        AVStream* st = fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec) continue;
        auto t = std::make_unique<AudioTrackDecoder>();
        t->streamIndex = static_cast<int>(i);
        t->trackId = trackId++;
        t->speed = speed;
        t->preservePitch = preservePitch;
        t->slowmo = slowmo;
        t->slow0 = slowStart;
        t->slow1 = slowEnd;
        t->slowSpeed = slowSpeed;
        t->dec = avcodec_alloc_context3(codec);
        if (!t->dec || avcodec_parameters_to_context(t->dec, st->codecpar) < 0 || avcodec_open2(t->dec, codec, nullptr) < 0) {
            SR_WARN("clip export: cannot open audio decoder for stream %u", i);
            continue;
        }
        t->dec->thread_count = 1;
        t->timeBase = av_q2d(st->time_base);
        t->enc = std::make_unique<AacEncoder>();
        std::string aerr;
        if (!t->enc->Open(48000, bitrateKbps, &aerr)) {
            SR_WARN("clip export: AAC encoder failed: %s", aerr.c_str());
            continue;
        }
        t->enc->SetTrackId(static_cast<uint8_t>(t->trackId));
        tracks.push_back(std::move(t));
    }
    if (tracks.empty()) {
        avformat_close_input(&fmt);
        return true;  // video-only clip
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool ok = pkt && frame;
    while (ok && av_read_frame(fmt, pkt) >= 0) {
        for (auto& tr : tracks) {
            if (tr->streamIndex != pkt->stream_index) continue;
            if (avcodec_send_packet(tr->dec, pkt) >= 0) {
                for (;;) {
                    const int r = avcodec_receive_frame(tr->dec, frame);
                    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
                    if (r < 0) break;
                    EncodeAudioFrame(*tr, frame, startSec, endSec);
                    av_frame_unref(frame);
                }
            }
            break;
        }
        av_packet_unref(pkt);
    }
    // Drain decoders and resamplers.
    for (auto& tr : tracks) {
        avcodec_send_packet(tr->dec, nullptr);
        for (;;) {
            const int r = avcodec_receive_frame(tr->dec, frame);
            if (r != 0) break;
            EncodeAudioFrame(*tr, frame, startSec, endSec);
            av_frame_unref(frame);
        }
        if (tr->swr) {
            const int outCap = swr_get_out_samples(tr->swr, 0) + 64;
            std::vector<float> out(static_cast<size_t>(std::max(1, outCap)) * 2);
            uint8_t* outPtrs[1] = {reinterpret_cast<uint8_t*>(out.data())};
            const int got = swr_convert(tr->swr, outPtrs, outCap, nullptr, 0);
            if (got > 0) {
                if (tr->slowmo) tr->pcmAll.insert(tr->pcmAll.end(), out.data(), out.data() + static_cast<size_t>(got) * 2);
                else HandlePcm(*tr, out.data(), got);
            }
        }
        if (tr->slowmo) {
            // Split collected clip PCM into: global speed | slow-mo zone | global speed and time-stretch each zone.
            const double sr = 48000.0;
            const int totalFrames = static_cast<int>(tr->pcmAll.size() / 2);
            const int f0 = std::clamp(static_cast<int>(std::llround((tr->slow0 - startSec) * sr)), 0, totalFrames);
            const int f1 = std::clamp(static_cast<int>(std::llround((tr->slow1 - startSec) * sr)), 0, totalFrames);
            std::vector<float> processed;
            processed.reserve(tr->pcmAll.size() * 2);
            auto processZone = [&](int from, int to, double zoneSpeed) {
                if (to <= from) return;
                const float* data = tr->pcmAll.data() + static_cast<size_t>(from) * 2;
                const int frames = to - from;
                if (std::fabs(zoneSpeed - 1.0) < 1e-6) {
                    processed.insert(processed.end(), data, data + static_cast<size_t>(frames) * 2);
                    return;
                }
                AudioTrackDecoder tmp;
                tmp.speed = zoneSpeed;
                tmp.preservePitch = tr->preservePitch;
                tmp.trackId = tr->trackId;
                tmp.rawOut = &processed;
                HandlePcm(tmp, data, frames);
                if (tmp.useAtempo) FlushAtempo(tmp);
                else DrainSpeed(tmp, true);
            };
            processZone(0, f0, tr->speed);
            processZone(f0, f1, tr->slowSpeed);
            processZone(f1, totalFrames, tr->speed);
            for (size_t off = 0; off + 2 <= processed.size();) {
                const int n = static_cast<int>(std::min<size_t>(4800, (processed.size() - off) / 2));
                FeedAac(*tr, processed.data() + off, n);
                off += static_cast<size_t>(n) * 2;
            }
            tr->pcmAll.clear();
        } else if (tr->speed != 1.0) {
            if (tr->useAtempo) FlushAtempo(*tr);
            else DrainSpeed(*tr, true);
        }
        tr->enc->Flush([&tr](Packet&& p) { tr->packets.push_back(std::move(p)); });
    }
    if (pkt) av_packet_free(&pkt);
    if (frame) av_frame_free(&frame);
    avformat_close_input(&fmt);

    for (auto& tr : tracks) {
        if (tr->packets.empty()) continue;
        DecodedAudio da;
        da.trackId = tr->trackId;
        da.cfg.trackId = tr->trackId;
        da.cfg.sampleRate = 48000;
        da.cfg.channels = 2;
        da.cfg.bitrateKbps = bitrateKbps;
        da.cfg.extradata = BuildAacAudioSpecificConfig(48000, 2);
        da.packets = std::move(tr->packets);
        out.push_back(std::move(da));
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Sequential video decoder with frame-accurate selection.

struct VideoDecoder {
    AVFormatContext* fmt = nullptr;
    int vIdx = -1;
    AVCodecContext* dec = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* tmp = nullptr;
    AVRational tb{1, 1};
    bool inputEof = false;
    bool flushSent = false;
    bool failed = false;

    ~VideoDecoder() {
        if (tmp) av_frame_free(&tmp);
        if (pkt) av_packet_free(&pkt);
        if (dec) avcodec_free_context(&dec);
        if (fmt) avformat_close_input(&fmt);
    }

    bool Open(const std::wstring& path, double seekSec, std::string* err) {
        if (!OpenInput(path, &fmt, err)) return false;
        vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vIdx < 0) {
            if (err) *err = "В файле нет видеодорожки";
            return false;
        }
        AVStream* st = fmt->streams[vIdx];
        const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec) {
            if (err) *err = "Видеокодек не поддерживается декодером FFmpeg";
            return false;
        }
        dec = avcodec_alloc_context3(codec);
        if (!dec || avcodec_parameters_to_context(dec, st->codecpar) < 0 || avcodec_open2(dec, codec, nullptr) < 0) {
            if (err) *err = "Не удалось открыть видеодекодер";
            return false;
        }
        dec->thread_count = 0;  // automatic frame threading speeds up offline decoding
        tb = st->time_base;
        if (seekSec > 0.0) {
            const int64_t ts = av_rescale_q(static_cast<int64_t>(seekSec * 1000000.0), AVRational{1, 1000000}, tb);
            av_seek_frame(fmt, vIdx, ts, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(dec);
        }
        pkt = av_packet_alloc();
        tmp = av_frame_alloc();
        return pkt && tmp;
    }

    // Returns true and a timestamp in seconds for the next decoded video frame.
    bool ReadNext(AVFrame* out, double& ptsSec) {
        if (failed) return false;
        for (;;) {
            const int r = avcodec_receive_frame(dec, tmp);
            if (r == 0) {
                const int64_t ts = tmp->best_effort_timestamp != AV_NOPTS_VALUE ? tmp->best_effort_timestamp : tmp->pts;
                ptsSec = ts != AV_NOPTS_VALUE ? static_cast<double>(ts) * av_q2d(tb) : 0.0;
                av_frame_unref(out);
                av_frame_move_ref(out, tmp);
                return true;
            }
            if (r == AVERROR_EOF) return false;
            if (r != AVERROR(EAGAIN)) {
                failed = true;
                return false;
            }
            if (flushSent) return false;
            if (inputEof) {
                avcodec_send_packet(dec, nullptr);
                flushSent = true;
                continue;
            }
            int rr = 0;
            do {
                rr = av_read_frame(fmt, pkt);
            } while (rr >= 0 && pkt->stream_index != vIdx && (av_packet_unref(pkt), true));
            if (rr < 0) {
                inputEof = true;
                continue;
            }
            if (avcodec_send_packet(dec, pkt) < 0) failed = true;
            av_packet_unref(pkt);
        }
    }
};

}  // namespace

// ---------------------------------------------------------------------------------------------
// Project model.

const char* AnnotationTypeKey(AnnotationType t) {
    switch (t) {
        case AnnotationType::Text: return "text";
        case AnnotationType::Arrow: return "arrow";
        case AnnotationType::Rect: return "rect";
        case AnnotationType::Ellipse: return "ellipse";
        case AnnotationType::Marker: return "marker";
        case AnnotationType::Blur: return "blur";
        case AnnotationType::Zoom: return "zoom";
    }
    return "text";
}

std::wstring AnnotationTypeLabel(AnnotationType t) {
    switch (t) {
        case AnnotationType::Text: return L"Текст";
        case AnnotationType::Arrow: return L"Стрелка";
        case AnnotationType::Rect: return L"Прямоугольник";
        case AnnotationType::Ellipse: return L"Овал";
        case AnnotationType::Marker: return L"Метка с номером";
        case AnnotationType::Blur: return L"Размытие (пикселизация)";
        case AnnotationType::Zoom: return L"Плавный зум";
    }
    return L"Аннотация";
}

bool AnnotationTypeFromKey(const std::string& key, AnnotationType& out) {
    if (key == "text") out = AnnotationType::Text;
    else if (key == "arrow") out = AnnotationType::Arrow;
    else if (key == "rect") out = AnnotationType::Rect;
    else if (key == "ellipse") out = AnnotationType::Ellipse;
    else if (key == "marker") out = AnnotationType::Marker;
    else if (key == "blur") out = AnnotationType::Blur;
    else if (key == "zoom") out = AnnotationType::Zoom;
    else return false;
    return true;
}

bool ClipEditProject::IsActive(const ClipAnnotation& a, double clipTimeSec) const {
    if (clipTimeSec + 1e-4 < a.startSec) return false;
    if (a.endSec > 0.0 && clipTimeSec > a.endSec + 1e-4) return false;
    return true;
}

double ClipTimeMap::OutputFromSource(double srcSec) const {
    if (src.empty()) return 0.0;
    if (srcSec <= src.front()) return 0.0;
    for (size_t i = 1; i < src.size(); ++i) {
        if (srcSec <= src[i]) {
            const double ds = src[i] - src[i - 1];
            const double t = ds > 1e-9 ? (srcSec - src[i - 1]) / ds : 0.0;
            return out[i - 1] + t * (out[i] - out[i - 1]);
        }
    }
    return out.back();
}

double ClipTimeMap::SourceFromOutput(double outSec) const {
    if (out.empty()) return 0.0;
    if (outSec <= out.front()) return src.front();
    for (size_t i = 1; i < out.size(); ++i) {
        if (outSec <= out[i]) {
            const double dOut = out[i] - out[i - 1];
            const double t = dOut > 1e-9 ? (outSec - out[i - 1]) / dOut : 0.0;
            return src[i - 1] + t * (src[i] - src[i - 1]);
        }
    }
    return src.back();
}

ClipTimeMap BuildClipTimeMap(const ClipEditProject& p) {
    ClipTimeMap m;
    const double a = std::max(0.0, p.trimStartSec);
    const double b = std::max(a, p.trimEndSec);
    m.src.push_back(a);
    m.out.push_back(0.0);
    if (b <= a) return m;
    const double base = std::clamp(p.speed, 0.25, 4.0);
    double z0 = std::max(a, std::min(b, std::min(p.slowmoStartSec, p.slowmoEndSec)));
    double z1 = std::min(b, std::max(a, std::max(p.slowmoStartSec, p.slowmoEndSec)));
    if (!p.slowmoEnabled || z1 <= z0 + 0.01) {
        m.src.push_back(b);
        m.out.push_back((b - a) / base);
        return m;
    }
    const double slow = std::clamp(p.slowmoSpeed, 0.1, 0.99);
    m.src.push_back(z0);
    m.out.push_back((z0 - a) / base);
    m.src.push_back(z1);
    m.out.push_back(m.out.back() + (z1 - z0) / slow);
    m.src.push_back(b);
    m.out.push_back(m.out.back() + (b - z1) / base);
    return m;
}

double ClipEditProject::OutputDurationSec() const { return BuildClipTimeMap(*this).TotalOutputSec(); }

void ClipCropGeometry(int aspect, int srcWidth, int srcHeight, int& outWidth, int& outHeight, double* normX, double* normY, double* normW,
                      double* normH) {
    aspect = std::clamp(aspect, 0, 3);
    double target = 0.0;
    if (aspect == static_cast<int>(ClipAspect::Vertical9x16)) target = 9.0 / 16.0;
    else if (aspect == static_cast<int>(ClipAspect::Square1x1)) target = 1.0;
    else if (aspect == static_cast<int>(ClipAspect::Vertical4x5)) target = 4.0 / 5.0;
    double cw = 1.0, ch = 1.0;
    if (target > 0.0 && srcWidth > 0 && srcHeight > 0) {
        const double srcAspect = static_cast<double>(srcWidth) / static_cast<double>(srcHeight);
        if (srcAspect > target)
            cw = target / srcAspect;
        else
            ch = srcAspect / target;
    }
    const double nx = (1.0 - cw) * 0.5, ny = (1.0 - ch) * 0.5;
    int w = srcWidth > 0 ? static_cast<int>(std::lround(srcWidth * cw)) : 0;
    int h = srcHeight > 0 ? static_cast<int>(std::lround(srcHeight * ch)) : 0;
    w &= ~1;
    h &= ~1;
    w = std::max(2, w);
    h = std::max(2, h);
    if (srcWidth > 0) w = std::min(w, srcWidth & ~1);
    if (srcHeight > 0) h = std::min(h, srcHeight & ~1);
    outWidth = w;
    outHeight = h;
    if (normX) *normX = nx;
    if (normY) *normY = ny;
    if (normW) *normW = cw;
    if (normH) *normH = ch;
}

ClipViewRect ComputeClipView(const ClipEditProject& p, double clipTimeSec, double baseX, double baseY, double baseW, double baseH) {
    ClipViewRect v{baseX, baseY, baseW, baseH};
    if (baseW <= 0.0 || baseH <= 0.0) return v;
    double bestEnv = 0.0, bestFactor = 1.0, bestX = baseX + baseW * 0.5, bestY = baseY + baseH * 0.5;
    const double bcx = baseX + baseW * 0.5, bcy = baseY + baseH * 0.5;
    for (const ClipAnnotation& a : p.annotations) {
        if (a.type != AnnotationType::Zoom) continue;
        if (a.endSec <= a.startSec + 1e-3) continue;
        if (clipTimeSec < a.startSec || clipTimeSec > a.endSec) continue;
        const double t = (clipTimeSec - a.startSec) / (a.endSec - a.startSec);
        auto smooth = [](double u) { u = std::clamp(u, 0.0, 1.0); return u * u * (3.0 - 2.0 * u); };
        const double env = std::min(smooth(t / 0.25), smooth((1.0 - t) / 0.25));
        if (env <= 1e-5 || env <= bestEnv) continue;
        const double factor = std::clamp(a.size / 100.0, 1.05, 4.0);
        const double px = baseX + std::clamp(a.x1, 0.0, 1.0) * baseW;
        const double py = baseY + std::clamp(a.y1, 0.0, 1.0) * baseH;
        bestEnv = env;
        bestFactor = 1.0 + (factor - 1.0) * env;
        // The view moves from the frame centre towards the focus point as the zoom grows.
        const double k = (bestFactor - 1.0) / std::max(1e-6, factor - 1.0);
        bestX = bcx + (px - bcx) * k;
        bestY = bcy + (py - bcy) * k;
    }
    if (bestEnv <= 1e-5) return v;
    const double vw = baseW / bestFactor, vh = baseH / bestFactor;
    const double hx = vw * 0.5, hy = vh * 0.5;
    const double cx = std::clamp(bestX, baseX + hx, baseX + baseW - hx);
    const double cy = std::clamp(bestY, baseY + hy, baseY + baseH - hy);
    v.x = cx - hx;
    v.y = cy - hy;
    v.w = vw;
    v.h = vh;
    return v;
}

std::wstring ClipProjectPath(const std::wstring& videoPath) { return videoPath + L".sred.json"; }

std::string ClipProjectToJson(const ClipEditProject& p) {
    Json j = Json::Object();
    j.Set("version", 3);
    j.Set("trimStartSec", p.trimStartSec);
    j.Set("trimEndSec", p.trimEndSec);
    j.Set("speed", std::clamp(p.speed, 0.25, 4.0));
    j.Set("preservePitch", p.preservePitch);
    j.Set("slowmoEnabled", p.slowmoEnabled);
    j.Set("slowmoStartSec", p.slowmoStartSec);
    j.Set("slowmoEndSec", p.slowmoEndSec);
    j.Set("slowmoSpeed", p.slowmoSpeed);
    j.Set("aspect", std::clamp(p.aspect, 0, 3));
    j.Set("watermarkEnabled", p.watermarkEnabled);
    j.Set("watermarkText", p.watermarkText);
    j.Set("watermarkCorner", std::clamp(p.watermarkCorner, 0, 3));
    j.Set("watermarkSize", std::clamp(p.watermarkSize, 10, 120));
    j.Set("watermarkOpacity", std::clamp(p.watermarkOpacity, 0, 100));
    Json arr = Json::Array();
    for (const ClipAnnotation& a : p.annotations) {
        Json o = Json::Object();
        o.Set("type", AnnotationTypeKey(a.type));
        o.Set("startSec", a.startSec);
        o.Set("endSec", a.endSec);
        o.Set("x1", a.x1);
        o.Set("y1", a.y1);
        o.Set("x2", a.x2);
        o.Set("y2", a.y2);
        o.Set("text", a.text);
        o.Set("color", static_cast<int>(a.color & 0xFFFFFF));
        o.Set("size", a.size);
        arr.Push(o);
    }
    j.Set("annotations", arr);
    return j.Dump(2);
}

bool ClipProjectFromJson(const std::string& json, ClipEditProject& p, std::string* err) {
    std::string perr;
    Json j = Json::Parse(json, &perr);
    if (!j.IsObject()) {
        if (err) *err = "Некорректный JSON проекта: " + perr;
        return false;
    }
    ClipEditProject out;
    out.trimStartSec = std::max(0.0, j.GetDouble("trimStartSec", 0.0));
    out.trimEndSec = std::max(0.0, j.GetDouble("trimEndSec", 0.0));
    if (out.trimEndSec > 0.0 && out.trimEndSec < out.trimStartSec) std::swap(out.trimStartSec, out.trimEndSec);
    out.speed = std::clamp(j.GetDouble("speed", 1.0), 0.25, 4.0);
    out.preservePitch = j.GetBool("preservePitch", true);
    out.slowmoEnabled = j.GetBool("slowmoEnabled", false);
    out.slowmoStartSec = std::max(0.0, j.GetDouble("slowmoStartSec", 0.0));
    out.slowmoEndSec = std::max(0.0, j.GetDouble("slowmoEndSec", 0.0));
    out.slowmoSpeed = std::clamp(j.GetDouble("slowmoSpeed", 0.5), 0.1, 0.99);
    out.aspect = std::clamp(j.GetInt("aspect", 0), 0, 3);
    out.watermarkEnabled = j.GetBool("watermarkEnabled", false);
    out.watermarkText = j.GetString("watermarkText", "ScreenReplay");
    out.watermarkCorner = std::clamp(j.GetInt("watermarkCorner", 3), 0, 3);
    out.watermarkSize = std::clamp(j.GetInt("watermarkSize", 28), 10, 120);
    out.watermarkOpacity = std::clamp(j.GetInt("watermarkOpacity", 70), 0, 100);
    if (const Json* arr = j.Find("annotations")) {
        if (arr->IsArray()) {
            for (const Json& o : arr->Items()) {
                if (!o.IsObject()) continue;
                ClipAnnotation a;
                if (!AnnotationTypeFromKey(o.GetString("type", "text"), a.type)) continue;
                a.startSec = std::max(0.0, o.GetDouble("startSec", 0.0));
                a.endSec = std::max(0.0, o.GetDouble("endSec", 0.0));
                a.x1 = std::clamp(o.GetDouble("x1", 0.1), 0.0, 1.0);
                a.y1 = std::clamp(o.GetDouble("y1", 0.1), 0.0, 1.0);
                a.x2 = std::clamp(o.GetDouble("x2", 0.3), 0.0, 1.0);
                a.y2 = std::clamp(o.GetDouble("y2", 0.2), 0.0, 1.0);
                a.text = o.GetString("text", "");
                a.color = static_cast<uint32_t>(o.GetInt("color", static_cast<int>(a.color))) & 0xFFFFFFu;
                a.size = std::clamp(o.GetInt("size", 36), 8, 200);
                out.annotations.push_back(std::move(a));
            }
        }
    }
    for (auto& a : out.annotations) {
        if (a.type == AnnotationType::Zoom) {
            a.startSec = std::max(0.0, a.startSec);
            a.endSec = std::max(a.startSec + 0.1, a.endSec > 0.0 ? a.endSec : a.startSec + 2.0);
            a.size = std::clamp(a.size, 110, 400);
        }
    }
    p = std::move(out);
    if (err) err->clear();
    return true;
}

bool SaveClipProject(const std::wstring& videoPath, const ClipEditProject& p, std::wstring* err) {
    const std::wstring path = ClipProjectPath(videoPath);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) {
        if (err) *err = L"Не удалось записать файл проекта: " + path;
        return false;
    }
    const std::string json = ClipProjectToJson(p);
    const bool ok = std::fwrite(json.data(), 1, json.size(), f) == json.size();
    std::fclose(f);
    if (!ok && err) *err = L"Ошибка записи файла проекта";
    return ok;
}

bool LoadClipProject(const std::wstring& videoPath, ClipEditProject& p, std::wstring* err) {
    const std::wstring path = ClipProjectPath(videoPath);
    if (!FileExists(path)) {
        p = ClipEditProject{};
        if (err) err->clear();
        return false;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
        if (err) *err = L"Не удалось открыть файл проекта";
        return false;
    }
    std::string data;
    char buf[4096];
    size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, got);
    std::fclose(f);
    std::string perr;
    if (!ClipProjectFromJson(data, p, &perr)) {
        if (err) *err = Utf8ToWide(perr);
        return false;
    }
    if (err) err->clear();
    return true;
}

std::wstring ClipEditSuggestedOutputPath(const std::wstring& inputPath) {
    const std::wstring name = FileNameOf(inputPath);
    const size_t dot = name.find_last_of(L'.');
    std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
    const std::wstring dir = ParentDir(inputPath);
    return JoinPath(dir, stem + L"_edit_" + TimestampForFile() + L".mp4");
}

// ---------------------------------------------------------------------------------------------
// Software annotation renderer.

namespace {

void PixelateAnnotationBgra(uint8_t* bgra, int width, int height, int stride, const ClipAnnotation& a, float scale) {
    const int x0 = std::clamp(static_cast<int>(std::floor(std::min(a.x1, a.x2) * width)), 0, width);
    const int x1 = std::clamp(static_cast<int>(std::ceil(std::max(a.x1, a.x2) * width)), 0, width);
    const int y0 = std::clamp(static_cast<int>(std::floor(std::min(a.y1, a.y2) * height)), 0, height);
    const int y1 = std::clamp(static_cast<int>(std::ceil(std::max(a.y1, a.y2) * height)), 0, height);
    if (x1 <= x0 || y1 <= y0) return;
    const int block = std::clamp(static_cast<int>(std::lround(std::max(8, a.size) * scale)), 3, 256);
    for (int by = y0; by < y1; by += block) {
        const int bh = std::min(block, y1 - by);
        for (int bx = x0; bx < x1; bx += block) {
            const int bw = std::min(block, x1 - bx);
            uint64_t sb = 0, sg = 0, sr = 0;
            for (int y = by; y < by + bh; ++y) {
                const uint8_t* row = bgra + static_cast<size_t>(y) * stride + static_cast<size_t>(bx) * 4;
                for (int x = 0; x < bw; ++x) {
                    sb += row[x * 4 + 0];
                    sg += row[x * 4 + 1];
                    sr += row[x * 4 + 2];
                }
            }
            const uint64_t n = static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
            const uint8_t B = static_cast<uint8_t>(sb / n), G = static_cast<uint8_t>(sg / n), R = static_cast<uint8_t>(sr / n);
            for (int y = by; y < by + bh; ++y) {
                uint8_t* row = bgra + static_cast<size_t>(y) * stride + static_cast<size_t>(bx) * 4;
                for (int x = 0; x < bw; ++x) {
                    row[x * 4 + 0] = B;
                    row[x * 4 + 1] = G;
                    row[x * 4 + 2] = R;
                    row[x * 4 + 3] = 255;
                }
            }
        }
    }
}

}  // namespace

void DrawAnnotationsBgra(uint8_t* bgra, int width, int height, int stride, const ClipEditProject& p, double clipTimeSec) {
    if (!bgra || width <= 0 || height <= 0) return;
    // Privacy blurs/pixelation are applied first directly on the BGRA buffer, under vector annotations.
    for (const ClipAnnotation& a : p.annotations) {
        if (a.type == AnnotationType::Blur && p.IsActive(a, clipTimeSec)) PixelateAnnotationBgra(bgra, width, height, stride, a, static_cast<float>(height) / 1080.0f);
    }
    GdiplusToken();
    Gdiplus::Bitmap bmp(width, height, stride, PixelFormat32bppARGB, bgra);
    if (bmp.GetLastStatus() != Gdiplus::Ok) return;
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    int markerIndex = 0;
    for (const ClipAnnotation& a : p.annotations) {
        const bool isMarker = a.type == AnnotationType::Marker;
        if (!p.IsActive(a, clipTimeSec)) {
            if (isMarker) ++markerIndex;
            continue;
        }
        if (a.type == AnnotationType::Blur) continue;
        if (a.type == AnnotationType::Zoom) continue;
        if (isMarker) {
            DrawOneAnnotation(g, a, width, height, markerIndex);
            ++markerIndex;
        } else {
            DrawOneAnnotation(g, a, width, height, 0);
        }
    }
    // Watermark (always on top of annotations).
    if (p.watermarkEnabled) {
        const std::wstring wm = Utf8ToWide(p.watermarkText);
        if (!wm.empty()) {
            const float W = static_cast<float>(width), H = static_cast<float>(height);
            const float sc = H / 1080.0f;
            const float fs = std::max(8.0f, static_cast<float>(std::clamp(p.watermarkSize, 10, 120)) * sc);
            Gdiplus::Font font(L"Segoe UI", fs, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentNear);
            sf.SetLineAlignment(Gdiplus::StringAlignmentNear);
            sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            Gdiplus::RectF bounds;
            g.MeasureString(wm.c_str(), static_cast<INT>(wm.size()), &font, Gdiplus::RectF(0, 0, W * 4, H * 4), &sf, &bounds);
            const float margin = std::max(8.0f, 24.0f * sc);
            const float bx = (p.watermarkCorner == 1 || p.watermarkCorner == 3) ? W - margin - bounds.Width : margin;
            const float by = (p.watermarkCorner == 2 || p.watermarkCorner == 3) ? H - margin - bounds.Height : margin;
            const BYTE alpha = static_cast<BYTE>(static_cast<int>(std::clamp(p.watermarkOpacity, 0, 100)) * 255 / 100);
            Gdiplus::SolidBrush shadow(Gdiplus::Color(static_cast<BYTE>(alpha / 2), 0, 0, 0));
            g.DrawString(wm.c_str(), static_cast<INT>(wm.size()), &font, Gdiplus::PointF(bx + 2.0f * sc, by + 2.0f * sc), &sf, &shadow);
            Gdiplus::SolidBrush fg(Gdiplus::Color(alpha, 255, 255, 255));
            g.DrawString(wm.c_str(), static_cast<INT>(wm.size()), &font, Gdiplus::PointF(bx, by), &sf, &fg);
        }
    }
    g.Flush(Gdiplus::FlushIntentionSync);
}

bool AnnotationContainsPoint(const ClipAnnotation& a, double nx, double ny, double aspect) {
    if (aspect <= 0.01) aspect = 16.0 / 9.0;
    const double ax = nx * aspect, ay = ny;
    const double x1 = a.x1 * aspect, y1 = a.y1, x2 = a.x2 * aspect, y2 = a.y2;
    const double sizeN = static_cast<double>(a.size) / 1080.0;
    switch (a.type) {
        case AnnotationType::Text: {
            const double len = std::max<size_t>(1, Utf8ToWide(a.text).size());
            const double w = std::max(0.06, len * sizeN * 0.62) + 0.03;
            const double h = sizeN * 1.5 + 0.01;
            return ax >= x1 - 0.02 && ax <= x1 + w && ay >= y1 - 0.02 && ay <= y1 + h;
        }
        case AnnotationType::Marker: {
            const double r = std::max(0.012, sizeN * 0.9);
            const double dx = ax - x1, dy = ay - y1;
            return dx * dx + dy * dy <= r * r;
        }
        case AnnotationType::Rect:
        case AnnotationType::Blur: {
            return ax >= std::min(x1, x2) - 0.01 && ax <= std::max(x1, x2) + 0.01 && ay >= std::min(y1, y2) - 0.01 && ay <= std::max(y1, y2) + 0.01;
        }
        case AnnotationType::Ellipse: {
            const double cx = (x1 + x2) * 0.5, cy = (y1 + y2) * 0.5;
            const double rx = std::max(0.005, std::fabs(x2 - x1) * 0.5), ry = std::max(0.005, std::fabs(y2 - y1) * 0.5);
            // Generous hit area: inside the ellipse scaled by 1.25.
            const double dx = (ax - cx) / (rx * 1.25), dy = (ay - cy) / (ry * 1.25);
            return dx * dx + dy * dy <= 1.0;
        }
        case AnnotationType::Zoom: {
            const double dx = ax - x1, dy = ay - y1;
            return dx * dx + dy * dy <= 0.05 * 0.05;
        }
        case AnnotationType::Arrow: {
            const double dx = x2 - x1, dy = y2 - y1;
            const double len2 = dx * dx + dy * dy;
            double t = len2 > 1e-9 ? ((ax - x1) * dx + (ay - y1) * dy) / len2 : 0.0;
            t = std::clamp(t, 0.0, 1.0);
            const double px = x1 + dx * t, py = y1 + dy * t;
            const double dist = std::hypot(ax - px, ay - py);
            return dist <= std::max(0.025, sizeN * 0.55);
        }
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Export.

bool ExportClip(const ClipExportRequest& req, ClipExportProgress& progress, std::wstring* err) {
    progress.running.store(true);
    progress.percent.store(0);
    struct RunGuard {
        ClipExportProgress& p;
        ~RunGuard() { p.running.store(false); }
    } runGuard{progress};
    auto fail = [&](const std::wstring& msg) {
        SR_WARN("clip export failed: %s", WideToUtf8(msg).c_str());
        if (err) *err = msg;
        return false;
    };
    auto failA = [&](const std::string& msg) { return fail(Utf8ToWide(msg)); };

    if (err) err->clear();
    if (req.inputPath.empty() || req.outputPath.empty()) return fail(L"Не указан входной или выходной файл");
    MediaRemuxer::MediaInfo info;
    std::string perr;
    if (!MediaRemuxer::Probe(req.inputPath, info, &perr)) return fail(L"Не удалось прочитать видео: " + Utf8ToWide(perr));
    if (info.width <= 0 || info.height <= 0 || info.durationSec <= 0.0) return fail(L"Некорректные параметры исходного видео");

    ClipEditProject proj = req.project;
    proj.trimStartSec = std::clamp(proj.trimStartSec, 0.0, std::max(0.0, info.durationSec - 0.05));
    proj.trimEndSec = proj.trimEndSec <= 0.0 ? info.durationSec : std::clamp(proj.trimEndSec, 0.0, info.durationSec);
    if (proj.trimEndSec <= proj.trimStartSec + 0.05) return fail(L"Некорректный диапазон обрезки: конец должен быть больше начала");
    proj.speed = std::clamp(proj.speed, 0.25, 4.0);
    proj.aspect = std::clamp(proj.aspect, 0, 3);
    const bool hasSlowmo = proj.slowmoEnabled && proj.slowmoEndSec > proj.slowmoStartSec + 0.01;
    const ClipTimeMap timeMap = BuildClipTimeMap(proj);
    const double outDuration = timeMap.TotalOutputSec();
    const int srcW = info.width, srcH = info.height;
    int W = srcW, H = srcH;
    double cropX = 0.0, cropY = 0.0, cropW = 1.0, cropH = 1.0;
    ClipCropGeometry(proj.aspect, srcW, srcH, W, H, &cropX, &cropY, &cropW, &cropH);
    const bool cropped = (W != srcW || H != srcH);
    int fps = req.fpsOverride > 0 ? req.fpsOverride : static_cast<int>(std::lround(info.fps));
    fps = std::clamp(fps, 1, 240);
    const int totalFrames = std::max(1, static_cast<int>(std::lround(outDuration * fps)));

    // 1) Audio: decode all source audio streams and re-encode to AAC tracks (with varispeed when speed != 1).
    std::vector<DecodedAudio> audio;
    std::string aerr;
    if (!EncodeAllAudioTracks(req.inputPath, proj.trimStartSec, proj.trimEndSec, proj.speed, proj.preservePitch, hasSlowmo, proj.slowmoStartSec, proj.slowmoEndSec, proj.slowmoSpeed, 192, audio, &aerr)) return fail(L"Ошибка обработки звука: " + Utf8ToWide(aerr));
    size_t audioPacketsTotal = 0;
    for (const auto& a : audio) audioPacketsTotal += a.packets.size();
    SR_INFO("clip export: %dx%d (source %dx%d) @ %d fps, %.2f s out (%.2f s source, speed %.2fx, aspect %d), %d frames, %zu audio track(s), %zu audio packets",
            W, H, srcW, srcH, fps, outDuration, proj.trimEndSec - proj.trimStartSec, proj.speed, proj.aspect, totalFrames, audio.size(), audioPacketsTotal);

    // 2) Video decoder positioned at trimStart.
    VideoDecoder vd;
    std::string verr;
    if (!vd.Open(req.inputPath, proj.trimStartSec, &verr)) return fail(L"Ошибка открытия видео: " + Utf8ToWide(verr));

    // 3) GPU encoder chain: BGRA staging texture -> GpuConverter -> NVENC.
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                                   D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(hr)) return fail(FormatStrW(L"Не удалось создать D3D11-устройство (0x%08X)", static_cast<unsigned>(hr)));

    ComPtr<ID3D11Texture2D> srcTex;
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(W);
        td.Height = static_cast<UINT>(H);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        hr = device->CreateTexture2D(&td, nullptr, &srcTex);
        if (FAILED(hr)) return fail(FormatStrW(L"Не удалось создать текстуру кадра (0x%08X)", static_cast<unsigned>(hr)));
    }

    GpuConverter conv;
    std::string gerr;
    if (!conv.Open(device.Get(), W, H, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, &gerr)) return fail(L"GPU-конвертер: " + Utf8ToWide(gerr));

    NvencConfig nc;
    nc.codec = req.codec;
    nc.width = W;
    nc.height = H;
    nc.fps = fps;
    nc.bitrateKbps = std::clamp(req.bitrateMbps, 2, 150) * 1000;
    nc.rc = RateControlMode::Cbr;
    nc.gopLength = fps * 2;
    nc.preset = req.preset.empty() ? "P4" : req.preset;
    nc.lookahead = false;
    NvEncoder encoder;
    std::string nerr;
    if (!encoder.Open(device.Get(), nc, &nerr)) return fail(L"NVENC: " + Utf8ToWide(nerr));
    for (int i = 0; i < GpuConverter::kPoolSize; ++i) {
        if (encoder.RegisterInputTexture(conv.PoolTexture(i), &nerr) < 0) return fail(L"NVENC (регистрация текстуры): " + Utf8ToWide(nerr));
    }

    struct OutputGuard {
        std::wstring path;
        bool keep = false;
        ~OutputGuard() {
            if (!keep && !path.empty()) DeleteFileW(path.c_str());
        }
    } outputGuard{req.outputPath};

    MediaMuxer muxer;
    bool muxerOpen = false;
    MediaMuxerConfig mc;
    mc.path = req.outputPath;
    mc.mkv = false;
    mc.fragmented = false;
    mc.faststart = true;
    mc.video.codec = req.codec;
    mc.video.width = W;
    mc.video.height = H;
    mc.video.fps = fps;
    mc.video.bitrateKbps = nc.bitrateKbps;
    for (const auto& a : audio) mc.audio.push_back(a.cfg);

    const int srcRowPitch = (srcW * 4 + 255) & ~255;
    const int outRowPitch = (W * 4 + 255) & ~255;
    bool hasZoom = false;
    for (const auto& a : proj.annotations) if (a.type == AnnotationType::Zoom) hasZoom = true;
    std::vector<uint8_t> fullBgra(static_cast<size_t>(srcRowPitch) * srcH);
    std::vector<uint8_t> croppedBgra((cropped || hasZoom) ? static_cast<size_t>(outRowPitch) * H : 0);
    std::vector<size_t> audioNext(audio.size(), 0);

    struct FrameGuard {
        AVFrame* p = nullptr;
        ~FrameGuard() {
            if (p) av_frame_free(&p);
        }
    } cur, next;
    cur.p = av_frame_alloc();
    next.p = av_frame_alloc();
    struct SwsGuard {
        SwsContext* p = nullptr;
        ~SwsGuard() {
            if (p) sws_freeContext(p);
        }
    } sws;
    if (!cur.p || !next.p) return fail(L"Недостаточно памяти");

    const double frameDt = 1.0 / static_cast<double>(fps);
    double nextPts = 0.0;
    bool haveNext = vd.ReadNext(next.p, nextPts);
    bool haveCur = false;

    EnsureParentDir(req.outputPath);
    for (int i = 0; i < totalFrames; ++i) {
        if (progress.cancel.load()) {
            muxer.Abort();
            return fail(L"Экспорт отменён");
        }
        // Output timeline -> source time: slow motion (speed < 1) repeats frames, speed > 1 drops them.
        const double target = timeMap.SourceFromOutput(i * frameDt);
        // Pick the newest decoded frame whose PTS does not exceed the target time.
        while (haveNext && nextPts <= target + 1e-4) {
            av_frame_unref(cur.p);
            av_frame_move_ref(cur.p, next.p);
            haveCur = true;
            haveNext = vd.ReadNext(next.p, nextPts);
        }
        if (!haveCur) {
            if (!haveNext) break;  // no decodable video frames at all
            av_frame_unref(cur.p);
            av_frame_move_ref(cur.p, next.p);
            haveCur = true;
            haveNext = vd.ReadNext(next.p, nextPts);
        }
        if (cur.p->width != srcW || cur.p->height != srcH) return fail(L"Размер кадра изменился во время экспорта");

        if (!sws.p) {
            sws.p = sws_getContext(srcW, srcH, static_cast<AVPixelFormat>(cur.p->format), srcW, srcH, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws.p) return fail(L"Не удалось создать конвертер кадров (swscale)");
        }
        uint8_t* dstData[4] = {fullBgra.data(), nullptr, nullptr, nullptr};
        int dstLines[4] = {srcRowPitch, 0, 0, 0};
        sws_scale(sws.p, cur.p->data, cur.p->linesize, 0, srcH, dstData, dstLines);

        uint8_t* frameBgra = fullBgra.data();
        int frameStride = srcRowPitch;
        const ClipViewRect view = ComputeClipView(proj, i * frameDt, cropX, cropY, cropW, cropH);
        const bool zoomed = std::fabs(view.w - cropW) > 1e-6 || std::fabs(view.h - cropH) > 1e-6 || std::fabs(view.x - cropX) > 1e-6 ||
                            std::fabs(view.y - cropY) > 1e-6;
        if (zoomed) {
            // Smooth zoom: resample the visible source sub-rectangle into the output frame with GDI+.
            GdiplusToken();
            Gdiplus::Bitmap srcBmp(srcW, srcH, srcRowPitch, PixelFormat32bppARGB, fullBgra.data());
            Gdiplus::Bitmap dstBmp(W, H, outRowPitch, PixelFormat32bppARGB, croppedBgra.data());
            if (srcBmp.GetLastStatus() != Gdiplus::Ok || dstBmp.GetLastStatus() != Gdiplus::Ok) return fail(L"Не удалось подготовить буфер зума");
            Gdiplus::Graphics zg(&dstBmp);
            zg.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
            zg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            zg.DrawImage(&srcBmp, Gdiplus::RectF(0, 0, static_cast<float>(W), static_cast<float>(H)), static_cast<float>(view.x * srcW),
                         static_cast<float>(view.y * srcH), static_cast<float>(view.w * srcW), static_cast<float>(view.h * srcH), Gdiplus::UnitPixel);
            zg.Flush(Gdiplus::FlushIntentionSync);
            frameBgra = croppedBgra.data();
            frameStride = outRowPitch;
        } else if (cropped) {
            const int cx0 = std::clamp(static_cast<int>(std::lround(cropX * srcW)), 0, srcW - W);
            const int cy0 = std::clamp(static_cast<int>(std::lround(cropY * srcH)), 0, srcH - H);
            for (int y = 0; y < H; ++y) {
                std::memcpy(croppedBgra.data() + static_cast<size_t>(y) * outRowPitch,
                            fullBgra.data() + static_cast<size_t>(cy0 + y) * srcRowPitch + static_cast<size_t>(cx0) * 4, static_cast<size_t>(W) * 4);
            }
            frameBgra = croppedBgra.data();
            frameStride = outRowPitch;
        }

        DrawAnnotationsBgra(frameBgra, W, H, frameStride, proj, i * frameDt);

        context->UpdateSubresource(srcTex.Get(), 0, nullptr, frameBgra, static_cast<UINT>(frameStride), 0);
        const int poolIdx = conv.Convert(srcTex.Get(), &gerr);
        if (poolIdx < 0) return fail(L"GPU-преобразование кадра: " + Utf8ToWide(gerr));

        const int64_t ptsUs = static_cast<int64_t>(i) * 1000000LL / fps;
        Packet pkt;
        std::string eerr;
        if (!encoder.Encode(poolIdx, ptsUs, ptsUs, i == 0, pkt, &eerr)) return fail(L"NVENC: " + Utf8ToWide(eerr));

        if (!muxerOpen) {
            mc.video.extradata = ExtractParameterSets(req.codec, pkt.data.data(), pkt.data.size());
            if (mc.video.extradata.empty()) return fail(L"NVENC не вернул параметры кодирования (SPS/PPS)");
            std::string merr;
            if (!muxer.Open(mc, &merr)) return fail(L"Не удалось создать выходной файл: " + Utf8ToWide(merr));
            muxerOpen = true;
        }
        std::string werr;
        if (!muxer.Write(pkt, &werr)) return fail(L"Ошибка записи видео: " + Utf8ToWide(werr));
        for (size_t t = 0; t < audio.size(); ++t) {
            while (audioNext[t] < audio[t].packets.size() && audio[t].packets[audioNext[t]].ptsUs <= ptsUs) {
                if (!muxer.Write(audio[t].packets[audioNext[t]], &werr)) return fail(L"Ошибка записи звука: " + Utf8ToWide(werr));
                ++audioNext[t];
            }
        }
        const int pct = std::min(99, (i + 1) * 100 / totalFrames);
        if (pct != progress.percent.load()) progress.percent.store(pct);
    }

    if (!muxerOpen) return fail(L"Не удалось декодировать ни одного кадра видео");
    std::string werr;
    for (size_t t = 0; t < audio.size(); ++t) {
        while (audioNext[t] < audio[t].packets.size()) {
            if (!muxer.Write(audio[t].packets[audioNext[t]], &werr)) return fail(L"Ошибка записи звука: " + Utf8ToWide(werr));
            ++audioNext[t];
        }
    }
    std::string ferr;
    if (!muxer.Finish(&ferr)) return fail(L"Не удалось завершить MP4: " + Utf8ToWide(ferr));
    outputGuard.keep = true;
    progress.percent.store(100);
    SR_INFO("clip export finished: %s (%.2f s)", WideToUtf8(req.outputPath).c_str(), outDuration);
    return true;
}

}  // namespace sr

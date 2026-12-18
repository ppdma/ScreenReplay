#include "media/MediaRemuxer.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "media/MediaMuxer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace sr {

namespace {

std::string AvErr(int code) {
    char buf[160]{};
    av_strerror(code, buf, sizeof(buf));
    return buf;
}

struct InputGuard {
    AVFormatContext* ctx = nullptr;
    ~InputGuard() {
        if (ctx) avformat_close_input(&ctx);
    }
};

struct OutputGuard {
    AVFormatContext* ctx = nullptr;
    AVPacket* pkt = nullptr;
    bool headerWritten = false;
    bool ok = false;
    std::wstring path;
    ~OutputGuard() {
        if (pkt) av_packet_free(&pkt);
        if (ctx) {
            if (headerWritten) av_write_trailer(ctx);
            if (ctx->pb) avio_closep(&ctx->pb);
            avformat_free_context(ctx);
        }
        if (!ok && !path.empty()) DeleteFileW(path.c_str());
    }
};

bool OpenInput(const std::wstring& path, AVFormatContext** out, std::string* err) {
    const std::string url = WideToUtf8(path);
    const int ret = avformat_open_input(out, url.c_str(), nullptr, nullptr);
    if (ret < 0) {
        if (err) *err = "Cannot open '" + url + "': " + AvErr(ret);
        return false;
    }
    if (avformat_find_stream_info(*out, nullptr) < 0) {
        if (err) *err = "avformat_find_stream_info failed for '" + url + "'";
        avformat_close_input(out);
        return false;
    }
    return true;
}

bool OpenOutput(const std::wstring& path, bool mkv, bool faststart, AVFormatContext** out, std::string* err) {
    const std::string url = WideToUtf8(path);
    const int ret = avformat_alloc_output_context2(out, nullptr, mkv ? "matroska" : "mp4", url.c_str());
    if (ret < 0 || !*out) {
        if (err) *err = "avformat_alloc_output_context2 failed: " + AvErr(ret);
        return false;
    }
    if (!((*out)->oformat->flags & AVFMT_NOFILE)) {
        const int oret = avio_open(&(*out)->pb, url.c_str(), AVIO_FLAG_WRITE);
        if (oret < 0) {
            if (err) *err = "Cannot create '" + url + "': " + AvErr(oret);
            avformat_free_context(*out);
            *out = nullptr;
            return false;
        }
    }
    return true;
}

bool WriteHeader(AVFormatContext* fmt, bool mkv, bool faststart, std::string* err) {
    AVDictionary* opts = nullptr;
    if (!mkv && faststart) av_dict_set(&opts, "movflags", "+faststart", 0);
    const int ret = avformat_write_header(fmt, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        if (err) *err = "avformat_write_header failed: " + AvErr(ret);
        return false;
    }
    return true;
}

}  // namespace

bool MediaRemuxer::Remux(const std::wstring& inPath, const std::wstring& outPath, bool outMkv, bool faststart, std::string* err) {
    MediaInit();
    InputGuard in;
    if (!OpenInput(inPath, &in.ctx, err)) return false;
    AVFormatContext* ifmt = in.ctx;

    OutputGuard out;
    out.path = outPath;
    if (!OpenOutput(outPath, outMkv, faststart, &out.ctx, err)) return false;
    AVFormatContext* ofmt = out.ctx;

    std::vector<int> map(ifmt->nb_streams, -1);
    for (unsigned i = 0; i < ifmt->nb_streams; ++i) {
        AVStream* ist = ifmt->streams[i];
        const AVMediaType type = ist->codecpar->codec_type;
        if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) continue;
        AVStream* ost = avformat_new_stream(ofmt, nullptr);
        if (!ost) {
            if (err) *err = "avformat_new_stream failed";
            return false;
        }
        if (avcodec_parameters_copy(ost->codecpar, ist->codecpar) < 0) {
            if (err) *err = "avcodec_parameters_copy failed";
            return false;
        }
        ost->codecpar->codec_tag = 0;
        ost->time_base = ist->time_base;
        ost->avg_frame_rate = ist->avg_frame_rate;
        ost->r_frame_rate = ist->r_frame_rate;
        ost->sample_aspect_ratio = ist->sample_aspect_ratio;
        ost->disposition = ist->disposition;
        map[i] = ost->index;
    }
    if (ofmt->nb_streams == 0) {
        if (err) *err = "Input has no audio/video streams";
        return false;
    }
    av_dict_copy(&ofmt->metadata, ifmt->metadata, 0);
    if (!WriteHeader(ofmt, outMkv, faststart, err)) return false;
    out.headerWritten = true;

    out.pkt = av_packet_alloc();
    AVPacket* pkt = out.pkt;
    bool wroteAny = false;
    for (;;) {
        const int rret = av_read_frame(ifmt, pkt);
        if (rret < 0) break;
        if (pkt->stream_index < 0 || pkt->stream_index >= static_cast<int>(map.size()) || map[pkt->stream_index] < 0) {
            av_packet_unref(pkt);
            continue;
        }
        AVStream* ist = ifmt->streams[pkt->stream_index];
        AVStream* ost = ofmt->streams[map[pkt->stream_index]];
        pkt->stream_index = ost->index;
        av_packet_rescale_ts(pkt, ist->time_base, ost->time_base);
        pkt->pos = -1;
        const int wret = av_interleaved_write_frame(ofmt, pkt);
        if (wret < 0) {
            if (err) *err = "av_interleaved_write_frame failed: " + AvErr(wret);
            return false;
        }
        wroteAny = true;
    }
    if (!wroteAny) {
        if (err) *err = "Input contains no packets";
        return false;
    }
    if (av_write_trailer(ofmt) < 0) {
        if (err) *err = "av_write_trailer failed";
        return false;
    }
    out.headerWritten = false;
    out.ok = true;
    return true;
}

bool MediaRemuxer::Trim(const std::wstring& inPath, const std::wstring& outPath, double startSec, double endSec, bool outMkv, std::string* err) {
    MediaInit();
    InputGuard in;
    if (!OpenInput(inPath, &in.ctx, err)) return false;
    AVFormatContext* ifmt = in.ctx;

    const int vIdx = av_find_best_stream(ifmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        if (err) *err = "Input has no video stream";
        return false;
    }
    if (startSec < 0) startSec = 0;

    OutputGuard out;
    out.path = outPath;
    if (!OpenOutput(outPath, outMkv, true, &out.ctx, err)) return false;
    AVFormatContext* ofmt = out.ctx;

    std::vector<int> map(ifmt->nb_streams, -1);
    for (unsigned i = 0; i < ifmt->nb_streams; ++i) {
        AVStream* ist = ifmt->streams[i];
        const AVMediaType type = ist->codecpar->codec_type;
        if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) continue;
        // Only keep the primary video stream to avoid ambiguous multi-video outputs.
        if (type == AVMEDIA_TYPE_VIDEO && static_cast<int>(i) != vIdx) continue;
        AVStream* ost = avformat_new_stream(ofmt, nullptr);
        if (!ost) {
            if (err) *err = "avformat_new_stream failed";
            return false;
        }
        if (avcodec_parameters_copy(ost->codecpar, ist->codecpar) < 0) {
            if (err) *err = "avcodec_parameters_copy failed";
            return false;
        }
        ost->codecpar->codec_tag = 0;
        ost->time_base = ist->time_base;
        ost->avg_frame_rate = ist->avg_frame_rate;
        ost->r_frame_rate = ist->r_frame_rate;
        map[i] = ost->index;
    }
    if (!WriteHeader(ofmt, outMkv, true, err)) return false;
    out.headerWritten = true;

    AVStream* vIn = ifmt->streams[vIdx];
    const AVRational vTb = vIn->time_base;
    const int64_t startTs = av_rescale_q(static_cast<int64_t>(startSec * 1000000.0), AVRational{1, 1000000}, vTb);
    const bool haveEnd = endSec > 0.0;
    const int64_t endTs = haveEnd ? av_rescale_q(static_cast<int64_t>(endSec * 1000000.0), AVRational{1, 1000000}, vTb) : 0;

    if (startTs > 0) {
        av_seek_frame(ifmt, vIdx, startTs, AVSEEK_FLAG_BACKWARD);
        avformat_flush(ifmt);
    }

    out.pkt = av_packet_alloc();
    AVPacket* pkt = out.pkt;
    bool keyFound = false;
    bool wroteAny = false;
    int64_t keyPtsInVTb = 0;

    for (;;) {
        const int rret = av_read_frame(ifmt, pkt);
        if (rret < 0) break;
        if (pkt->stream_index < 0 || pkt->stream_index >= static_cast<int>(map.size()) || map[pkt->stream_index] < 0) {
            av_packet_unref(pkt);
            continue;
        }
        AVStream* ist = ifmt->streams[pkt->stream_index];
        AVStream* ost = ofmt->streams[map[pkt->stream_index]];
        const bool isVideo = pkt->stream_index == vIdx;

        if (!keyFound) {
            if (isVideo && (pkt->flags & AV_PKT_FLAG_KEY) && pkt->pts != AV_NOPTS_VALUE && pkt->pts >= startTs) {
                keyFound = true;
                keyPtsInVTb = static_cast<int64_t>(av_rescale_q(pkt->pts, ist->time_base, vTb));
            } else {
                av_packet_unref(pkt);
                continue;
            }
        }
        if (isVideo) {
            if (haveEnd && pkt->pts != AV_NOPTS_VALUE) {
                const int64_t ptsV = av_rescale_q(pkt->pts, ist->time_base, vTb);
                if (ptsV > endTs) {
                    av_packet_unref(pkt);
                    break;
                }
            }
        } else if (pkt->pts != AV_NOPTS_VALUE) {
            const int64_t ptsV = av_rescale_q(pkt->pts, ist->time_base, vTb);
            if (ptsV < keyPtsInVTb) {
                av_packet_unref(pkt);
                continue;
            }
            if (haveEnd && ptsV > endTs) {
                av_packet_unref(pkt);
                continue;
            }
        }

        // Shift all timestamps so the first video keyframe starts at zero.
        const int64_t deltaInStreamTb = av_rescale_q(keyPtsInVTb, vTb, ist->time_base);
        if (pkt->pts != AV_NOPTS_VALUE) pkt->pts -= deltaInStreamTb;
        if (pkt->dts != AV_NOPTS_VALUE) pkt->dts -= deltaInStreamTb;
        if (pkt->pts != AV_NOPTS_VALUE && pkt->pts < 0) pkt->pts = 0;
        if (pkt->dts != AV_NOPTS_VALUE && pkt->dts < 0) pkt->dts = 0;
        if (pkt->dts == AV_NOPTS_VALUE) pkt->dts = pkt->pts;
        pkt->stream_index = ost->index;
        av_packet_rescale_ts(pkt, ist->time_base, ost->time_base);
        pkt->pos = -1;

        const int wret = av_interleaved_write_frame(ofmt, pkt);
        if (wret < 0) {
            if (err) *err = "av_interleaved_write_frame failed: " + AvErr(wret);
            return false;
        }
        wroteAny = true;
    }
    if (!keyFound || !wroteAny) {
        if (err) *err = "No keyframe found at or after the requested start position";
        return false;
    }
    if (av_write_trailer(ofmt) < 0) {
        if (err) *err = "av_write_trailer failed";
        return false;
    }
    out.headerWritten = false;
    out.ok = true;
    return true;
}

bool MediaRemuxer::Probe(const std::wstring& inPath, MediaInfo& info, std::string* err) {
    MediaInit();
    info = MediaInfo{};
    InputGuard in;
    if (!OpenInput(inPath, &in.ctx, err)) return false;
    AVFormatContext* fmt = in.ctx;
    info.durationSec = fmt->duration != AV_NOPTS_VALUE ? static_cast<double>(fmt->duration) / AV_TIME_BASE : 0.0;
    info.sizeBytes = static_cast<int64_t>(FileSizeBytes(inPath));
    info.bitrateKbps = fmt->bit_rate > 0 ? fmt->bit_rate / 1000 : 0;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && info.width == 0) {
            info.width = st->codecpar->width;
            info.height = st->codecpar->height;
            info.videoCodec = avcodec_get_name(st->codecpar->codec_id);
            AVRational fr = st->avg_frame_rate;
            if (fr.num <= 0 || fr.den <= 0) fr = st->r_frame_rate;
            info.fps = (fr.num > 0 && fr.den > 0) ? av_q2d(fr) : 0.0;
            if (info.durationSec <= 0.0 && st->duration != AV_NOPTS_VALUE)
                info.durationSec = static_cast<double>(st->duration) * av_q2d(st->time_base);
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++info.audioTracks;
        }
    }
    return true;
}

double MediaRemuxer::DurationSec(const std::wstring& inPath) {
    MediaInfo info;
    if (!Probe(inPath, info)) return 0.0;
    return info.durationSec;
}

namespace {

#pragma pack(push, 1)
struct BmpFileHeader {
    uint16_t bfType;
    uint32_t bfSize;
    uint16_t bfReserved1;
    uint16_t bfReserved2;
    uint32_t bfOffBits;
};
struct BmpInfoHeader {
    uint32_t biSize;
    int32_t biWidth;
    int32_t biHeight;
    uint16_t biPlanes;
    uint16_t biBitCount;
    uint32_t biCompression;
    uint32_t biSizeImage;
    int32_t biXPelsPerMeter;
    int32_t biYPelsPerMeter;
    uint32_t biClrUsed;
    uint32_t biClrImportant;
};
#pragma pack(pop)

bool WriteBmp(const std::wstring& path, const AVFrame* frame, int maxWidth) {
    const int srcW = frame->width;
    const int srcH = frame->height;
    if (srcW <= 0 || srcH <= 0) return false;
    int outW = std::min(maxWidth > 0 ? maxWidth : srcW, srcW);
    if (outW < 16) outW = srcW;
    int outH = std::max(1, static_cast<int>(std::lround(static_cast<double>(srcH) * outW / srcW)));
    const int stride = (outW * 3 + 3) & ~3;
    std::vector<uint8_t> pixels(static_cast<size_t>(stride) * outH);
    SwsContext* sws = sws_getContext(srcW, srcH, static_cast<AVPixelFormat>(frame->format), outW, outH, AV_PIX_FMT_BGR24,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) return false;
    uint8_t* dstData[4] = {pixels.data(), nullptr, nullptr, nullptr};
    int dstLines[4] = {stride, 0, 0, 0};
    sws_scale(sws, frame->data, frame->linesize, 0, srcH, dstData, dstLines);
    sws_freeContext(sws);

    BmpFileHeader fh{};
    fh.bfType = 0x4D42;  // "BM"
    fh.bfOffBits = sizeof(BmpFileHeader) + sizeof(BmpInfoHeader);
    fh.bfSize = fh.bfOffBits + static_cast<uint32_t>(pixels.size());
    BmpInfoHeader ih{};
    ih.biSize = sizeof(BmpInfoHeader);
    ih.biWidth = outW;
    ih.biHeight = outH;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biCompression = 0;
    ih.biSizeImage = static_cast<uint32_t>(pixels.size());
    ih.biXPelsPerMeter = 2835;
    ih.biYPelsPerMeter = 2835;

    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    bool ok = std::fwrite(&fh, 1, sizeof(fh), f) == sizeof(fh) && std::fwrite(&ih, 1, sizeof(ih), f) == sizeof(ih);
    for (int y = outH - 1; y >= 0 && ok; --y) {
        ok = std::fwrite(pixels.data() + static_cast<size_t>(y) * stride, 1, static_cast<size_t>(stride), f) == static_cast<size_t>(stride);
    }
    std::fclose(f);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

}  // namespace

bool MediaRemuxer::ExtractThumbnail(const std::wstring& inPath, const std::wstring& outBmp, int maxWidth, double atSec, std::string* err) {
    MediaInit();
    InputGuard in;
    if (!OpenInput(inPath, &in.ctx, err)) return false;
    AVFormatContext* fmt = in.ctx;
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        if (err) *err = "Input has no video stream";
        return false;
    }
    AVStream* st = fmt->streams[vIdx];
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        if (err) *err = "No decoder for video stream";
        return false;
    }
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (!dec) {
        if (err) *err = "avcodec_alloc_context3 failed";
        return false;
    }
    if (avcodec_parameters_to_context(dec, st->codecpar) < 0 || avcodec_open2(dec, codec, nullptr) < 0) {
        if (err) *err = "Cannot open video decoder";
        avcodec_free_context(&dec);
        return false;
    }
    dec->thread_count = 1;

    const int64_t targetTs = atSec > 0.0 ? av_rescale_q(static_cast<int64_t>(atSec * AV_TIME_BASE), AVRational{1, AV_TIME_BASE}, st->time_base) : 0;
    if (targetTs > 0) {
        av_seek_frame(fmt, vIdx, targetTs, AVSEEK_FLAG_BACKWARD);
        avformat_flush(fmt);
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* stored = av_frame_alloc();
    bool rendered = false;
    bool ok = false;
    bool storeFirst = true;
    if (pkt && frame && stored) {
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index != vIdx) {
                av_packet_unref(pkt);
                continue;
            }
            const int sret = avcodec_send_packet(dec, pkt);
            av_packet_unref(pkt);
            if (sret < 0) continue;
            for (;;) {
                const int rret = avcodec_receive_frame(dec, frame);
                if (rret == AVERROR(EAGAIN) || rret == AVERROR_EOF) break;
                if (rret < 0) break;
                int64_t ts = frame->best_effort_timestamp;
                if (ts == AV_NOPTS_VALUE) ts = frame->pts;
                const bool reached = (atSec <= 0.0) || (ts != AV_NOPTS_VALUE && ts >= targetTs);
                if (reached) {
                    ok = WriteBmp(outBmp, frame, maxWidth);
                    rendered = true;
                    break;
                }
                // Keep the first decoded frame as a fallback in case the requested time is past the end.
                if (storeFirst) {
                    av_frame_unref(stored);
                    av_frame_move_ref(stored, frame);
                    storeFirst = false;
                }
            }
            if (rendered) break;
        }
        if (!rendered && !storeFirst) {
            // No frame reached the requested timestamp: fall back to the first decoded frame.
            ok = WriteBmp(outBmp, stored, maxWidth);
            rendered = true;
        }
    }
    if (pkt) av_packet_free(&pkt);
    if (frame) av_frame_free(&frame);
    if (stored) av_frame_free(&stored);
    avcodec_free_context(&dec);
    if (!rendered || !ok) {
        if (err && err->empty()) *err = "Failed to decode a thumbnail frame";
        return false;
    }
    return true;
}

}  // namespace sr

#include "media/MediaMuxer.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <cstring>
#include <mutex>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

namespace sr {

namespace {

std::string AvErr(int code) {
    char buf[160]{};
    av_strerror(code, buf, sizeof(buf));
    return buf;
}

void LogCallback(void* avcl, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_ERROR) return;
    char buf[1024]{};
    vsnprintf(buf, sizeof(buf), fmt, vl);
    std::string msg = buf;
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
    if (msg.rfind("Last message repeated", 0) == 0) return;
    if (msg.rfind("Qavg:", 0) == 0) return;  // periodic AAC encoder statistics
    SR_WARN("ffmpeg: %s", msg.c_str());
}

AVCodecID AvCodecIdFor(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return AV_CODEC_ID_H264;
        case VideoCodec::Hevc: return AV_CODEC_ID_HEVC;
        case VideoCodec::Av1: return AV_CODEC_ID_AV1;
    }
    return AV_CODEC_ID_H264;
}

bool SetExtradata(AVCodecParameters* par, const std::vector<uint8_t>& data) {
    if (data.empty()) return true;
    par->extradata = static_cast<uint8_t*>(av_mallocz(data.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!par->extradata) return false;
    std::memcpy(par->extradata, data.data(), data.size());
    par->extradata_size = static_cast<int>(data.size());
    return true;
}

}  // namespace

void MediaInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        av_log_set_level(AV_LOG_ERROR);
        av_log_set_callback(&LogCallback);
    });
}

struct MediaMuxer::Impl {
    AVFormatContext* fmt = nullptr;
    AVPacket* pkt = nullptr;
    int trackToStream[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    bool opened = false;
    bool finished = false;
    bool hasVideo = false;
    int audioTracks = 0;

    void Reset() {
        if (pkt) {
            av_packet_free(&pkt);
            pkt = nullptr;
        }
        if (fmt) {
            if (fmt->pb) avio_closep(&fmt->pb);
            avformat_free_context(fmt);
            fmt = nullptr;
        }
        opened = false;
        finished = false;
        hasVideo = false;
        audioTracks = 0;
        for (int& v : trackToStream) v = -1;
    }
};

MediaMuxer::MediaMuxer() : impl_(std::make_unique<Impl>()) {}
MediaMuxer::~MediaMuxer() { Abort(); }

bool MediaMuxer::Open(const MediaMuxerConfig& cfg, std::string* err) {
    MediaInit();
    impl_->Reset();

    const std::string url = WideToUtf8(cfg.path);
    const char* formatName = cfg.mkv ? "matroska" : "mp4";
    AVFormatContext* fmt = nullptr;
    int ret = avformat_alloc_output_context2(&fmt, nullptr, formatName, url.c_str());
    if (ret < 0 || !fmt) {
        if (err) *err = "avformat_alloc_output_context2 failed: " + AvErr(ret);
        return false;
    }
    impl_->fmt = fmt;
    impl_->pkt = av_packet_alloc();
    if (!impl_->pkt) {
        if (err) *err = "av_packet_alloc failed";
        impl_->Reset();
        return false;
    }

    // Video stream (optional for audio-only test files).
    if (cfg.video.width > 0 && cfg.video.height > 0) {
        AVStream* st = avformat_new_stream(fmt, nullptr);
        if (!st) {
            if (err) *err = "avformat_new_stream(video) failed";
            impl_->Reset();
            return false;
        }
        st->id = 0;
        st->time_base = AVRational{1, 1000000};
        st->avg_frame_rate = AVRational{cfg.video.fps > 0 ? cfg.video.fps : 60, 1};
        st->r_frame_rate = st->avg_frame_rate;
        AVCodecParameters* par = st->codecpar;
        par->codec_type = AVMEDIA_TYPE_VIDEO;
        par->codec_id = AvCodecIdFor(cfg.video.codec);
        par->width = cfg.video.width;
        par->height = cfg.video.height;
        par->format = AV_PIX_FMT_YUV420P;
        par->bit_rate = static_cast<int64_t>(cfg.video.bitrateKbps) * 1000;
        par->codec_tag = 0;
        if (!SetExtradata(par, cfg.video.extradata)) {
            if (err) *err = "av_mallocz(extradata) failed";
            impl_->Reset();
            return false;
        }
        impl_->trackToStream[kTrackVideo] = 0;
        impl_->hasVideo = true;
    }

    for (const AudioStreamConfig& a : cfg.audio) {
        AVStream* st = avformat_new_stream(fmt, nullptr);
        if (!st) {
            if (err) *err = "avformat_new_stream(audio) failed";
            impl_->Reset();
            return false;
        }
        const int idx = st->index;
        st->id = a.trackId;
        st->time_base = AVRational{1, 1000000};
        AVCodecParameters* par = st->codecpar;
        par->codec_type = AVMEDIA_TYPE_AUDIO;
        par->codec_id = AV_CODEC_ID_AAC;
        par->sample_rate = a.sampleRate;
        par->format = AV_SAMPLE_FMT_FLTP;
        par->bit_rate = static_cast<int64_t>(a.bitrateKbps) * 1000;
        par->codec_tag = 0;
        av_channel_layout_default(&par->ch_layout, a.channels > 0 ? a.channels : 2);
        std::vector<uint8_t> asc = a.extradata.empty() ? BuildAacAudioSpecificConfig(a.sampleRate, a.channels) : a.extradata;
        if (!SetExtradata(par, asc)) {
            if (err) *err = "av_mallocz(extradata) failed";
            impl_->Reset();
            return false;
        }
        if (a.trackId >= 0 && a.trackId < 8) impl_->trackToStream[a.trackId] = idx;
        ++impl_->audioTracks;
    }

    if (fmt->nb_streams == 0) {
        if (err) *err = "No streams configured";
        impl_->Reset();
        return false;
    }

    if (!(fmt->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&fmt->pb, url.c_str(), AVIO_FLAG_WRITE);
        if (ret < 0) {
            if (err) *err = "Cannot open output file '" + WideToUtf8(cfg.path) + "': " + AvErr(ret);
            impl_->Reset();
            return false;
        }
        // Flush after each packet so a crash leaves a playable fragmented file (and MKV stays current).
        fmt->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    }

    AVDictionary* opts = nullptr;
    if (!cfg.mkv) {
        if (cfg.fragmented) {
            av_dict_set(&opts, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
        } else if (cfg.faststart) {
            av_dict_set(&opts, "movflags", "+faststart", 0);
        }
    }
    ret = avformat_write_header(fmt, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        if (err) *err = "avformat_write_header failed: " + AvErr(ret);
        impl_->Reset();
        return false;
    }
    impl_->opened = true;
    return true;
}

bool MediaMuxer::Write(const Packet& p, std::string* err, int64_t overridePtsUs, int64_t overrideDtsUs) {
    if (!impl_->opened) return false;
    if (p.track >= 8 || impl_->trackToStream[p.track] < 0) return true;  // stream not present in this file
    if (p.data.empty()) return true;
    AVFormatContext* fmt = impl_->fmt;
    const int idx = impl_->trackToStream[p.track];
    AVStream* st = fmt->streams[idx];
    AVPacket* pkt = impl_->pkt;
    av_packet_unref(pkt);
    const int ret = av_new_packet(pkt, static_cast<int>(p.data.size()));
    if (ret < 0) {
        if (err) *err = "av_new_packet failed: " + AvErr(ret);
        return false;
    }
    std::memcpy(pkt->data, p.data.data(), p.data.size());
    pkt->stream_index = idx;
    pkt->pts = overridePtsUs != INT64_MIN ? overridePtsUs : p.ptsUs;
    pkt->dts = overrideDtsUs != INT64_MIN ? overrideDtsUs : p.dtsUs;
    pkt->duration = p.durationUs;
    pkt->flags = p.IsKeyframe() ? AV_PKT_FLAG_KEY : 0;
    if (pkt->dts > pkt->pts) pkt->dts = pkt->pts;  // never negative DTS delta
    av_packet_rescale_ts(pkt, AVRational{1, 1000000}, st->time_base);
    if (pkt->pts < 0) pkt->pts = 0;
    if (pkt->dts < 0) pkt->dts = 0;
    const int wret = av_write_frame(fmt, pkt);
    av_packet_unref(pkt);
    if (wret < 0) {
        if (err) *err = "av_write_frame failed: " + AvErr(wret);
        return false;
    }
    return true;
}

bool MediaMuxer::Finish(std::string* err) {
    if (!impl_->opened) return false;
    impl_->opened = false;
    impl_->finished = true;
    int ret = av_write_trailer(impl_->fmt);
    if (ret < 0 && err) *err = "av_write_trailer failed: " + AvErr(ret);
    impl_->Reset();
    return ret >= 0;
}

void MediaMuxer::Abort() {
    if (impl_) impl_->Reset();
}

bool MediaMuxer::IsOpen() const { return impl_->opened; }
bool MediaMuxer::HasVideo() const { return impl_->hasVideo; }
int MediaMuxer::AudioTrackCount() const { return impl_->audioTracks; }

}  // namespace sr

#include "test_framework.h"

#include "common/Common.h"
#include "media/AacEncoder.h"
#include "media/MediaMuxer.h"
#include "media/MediaRemuxer.h"
#include "media/PacketPool.h"
#include "media/MediaTypes.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace sr;

namespace {

std::wstring kMediaDir() {
    static std::wstring dir = JoinPath(DefaultDataDir(), L"test_tmp\\media");
    return dir;
}

std::vector<uint8_t> Bytes(std::initializer_list<int> l) {
    std::vector<uint8_t> v;
    for (int x : l) v.push_back(static_cast<uint8_t>(x));
    return v;
}

std::wstring FindFfmpeg() {
    const wchar_t* candidates[] = {
        L"..\\..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe",
        L"..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe",
    };
    for (const wchar_t* c : candidates) {
        std::wstring p = JoinPath(ExeDir(), c);
        if (FileExists(p)) return p;
    }
    return {};
}

std::wstring FindFfprobe() {
    std::wstring p = FindFfmpeg();
    if (p.empty()) return {};
    const size_t pos = p.find_last_of(L"\\/");
    return p.substr(0, pos + 1) + L"ffprobe.exe";
}

// Generates a real H.264 + AAC test clip with the FFmpeg CLI shipped in third_party.
bool MakeTestVideo(const std::wstring& out, int seconds, bool fragmented = false) {
    const std::wstring ff = FindFfmpeg();
    if (ff.empty()) return false;
    const std::wstring movflags = fragmented ? L"-movflags frag_keyframe+empty_moov+default_base_moof" : L"-movflags +faststart";
    const std::wstring cmd = L"\"" + ff + L"\" -y -hide_banner -loglevel error -f lavfi -i testsrc2=size=640x360:rate=30 "
                             L"-f lavfi -i sine=frequency=440:sample_rate=48000 -t " + std::to_wstring(seconds) +
                             L" -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 -bf 0 -c:a aac -b:a 128k -shortest " +
                             movflags + L" \"" + out + L"\"";
    return _wsystem((L"\"" + cmd + L"\"").c_str()) == 0 && FileExists(out);
}

// Independent verification of produced files using ffprobe (duration and streams).
double FfprobeDuration(const std::wstring& file) {
    const std::wstring fp = FindFfprobe();
    if (fp.empty()) return -1.0;
    const std::wstring txt = JoinPath(kMediaDir(), L"ffprobe_out.txt");
    const std::wstring cmd = L"\"" + fp + L"\" -v error -show_entries format=duration -of default=nw=1:nk=1 \"" + file + L"\" > \"" + txt + L"\" 2>nul";
    if (_wsystem((L"\"" + cmd + L"\"").c_str()) != 0) return -2.0;
    FILE* f = nullptr;
    if (_wfopen_s(&f, txt.c_str(), L"rb") != 0 || !f) return -2.0;
    char buf[64]{};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = 0;
    return std::atof(buf);
}

std::vector<Packet> EncodeSine(int seconds) {
    AacEncoder enc;
    std::string err;
    const int sr = 48000;
    CHECK(enc.Open(sr, 192, &err));
    enc.SetTrackId(kTrackSystemAudio);
    std::vector<Packet> packets;
    const int totalFrames = sr * seconds;
    const int chunk = 480;  // 10 ms
    std::vector<float> buf(static_cast<size_t>(chunk) * 2);
    for (int start = 0; start < totalFrames; start += chunk) {
        const int n = std::min(chunk, totalFrames - start);
        buf.resize(static_cast<size_t>(n) * 2);
        for (int i = 0; i < n; ++i) {
            const double t = static_cast<double>(start + i) / sr;
            const float v = static_cast<float>(0.4 * std::sin(2.0 * 3.14159265358979 * 440.0 * t));
            buf[static_cast<size_t>(i) * 2] = v;
            buf[static_cast<size_t>(i) * 2 + 1] = v;
        }
        const int64_t ptsUs = static_cast<int64_t>(start) * 1000000LL / sr;
        enc.EncodeInterleaved(buf.data(), n, ptsUs, [&](Packet&& p) { packets.push_back(std::move(p)); });
    }
    enc.Flush([&](Packet&& p) { packets.push_back(std::move(p)); });
    enc.Close();
    return packets;
}

}  // namespace

TEST_CASE(media_aac_config_and_annexb) {
    CHECK(BuildAacAudioSpecificConfig(48000, 2) == Bytes({0x11, 0x90}));
    CHECK(BuildAacAudioSpecificConfig(44100, 2) == Bytes({0x12, 0x10}));
    CHECK(BuildAacAudioSpecificConfig(48000, 1) == Bytes({0x11, 0x88}));
    CHECK(BuildAacAudioSpecificConfig(24000, 2) == Bytes({0x13, 0x10}));

    const std::vector<uint8_t> stream = Bytes({0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1F, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
                                               0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0xA0});
    CHECK(LooksLikeAnnexB(stream.data(), stream.size()));
    const auto nals = SplitAnnexB(stream.data(), stream.size());
    CHECK_EQ(nals.size(), static_cast<size_t>(3));
    CHECK_EQ(nals[0].size(), static_cast<size_t>(4));
    CHECK_EQ(nals[1].size(), static_cast<size_t>(4));
    CHECK_EQ(nals[2].size(), static_cast<size_t>(5));
    CHECK_EQ(nals[2][0], 0x65);

    const auto extra = ExtractParameterSets(VideoCodec::H264, stream.data(), stream.size());
    const std::vector<uint8_t> expected = Bytes({0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1F, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80});
    CHECK(extra == expected);

    // HEVC: VPS(32) = header 0x40, SPS(33) = 0x42, PPS(34) = 0x44, IDR(19) = 0x26 -> keep only 32/33/34
    const std::vector<uint8_t> hevc = Bytes({0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 0, 1, 0x42, 0x01, 0x01, 0, 0, 0, 1, 0x44, 0x01, 0xC1,
                                             0, 0, 0, 1, 0x26, 0x01, 0xAF});
    const auto hevcExtra = ExtractParameterSets(VideoCodec::Hevc, hevc.data(), hevc.size());
    CHECK_EQ(hevcExtra.size(), static_cast<size_t>(4 + 3 + 4 + 3 + 4 + 3));
    CHECK_EQ(hevcExtra[4], 0x40);
    CHECK_EQ(hevcExtra[4 + 3 + 4], 0x42);
    CHECK_EQ(hevcExtra[4 + 3 + 4 + 3 + 4], 0x44);
    CHECK(!LooksLikeAnnexB(hevc.data(), 2));
    CHECK(SplitAnnexB(nullptr, 0).empty());

    // AV1: temporal delimiter OBU (type 2, has_size) followed by sequence header OBU (type 1, has_size, size=3)
    const std::vector<uint8_t> av1 = Bytes({0x12, 0x00, 0x0A, 0x03, 0x0A, 0x0B, 0x00, 0x32, 0x05, 0x10});
    const auto av1Extra = ExtractParameterSets(VideoCodec::Av1, av1.data(), av1.size());
    CHECK(av1Extra == Bytes({0x0A, 0x03, 0x0A, 0x0B, 0x00}));
}

TEST_CASE(media_rms_meter) {
    std::vector<float> silence(2000, 0.0f);
    CHECK_NEAR(ComputeRmsDbfs(silence.data(), 1000, 2), -120.0, 0.01);
    std::vector<float> tone(2000);
    for (int i = 0; i < 1000; ++i) {
        const float v = static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1000.0 * i / 48000.0));
        tone[i * 2] = v;
        tone[i * 2 + 1] = v;
    }
    CHECK_NEAR(ComputeRmsDbfs(tone.data(), 1000, 2), -3.01, 0.05);
    for (float& v : tone) v *= 0.5f;
    CHECK_NEAR(ComputeRmsDbfs(tone.data(), 1000, 2), -9.03, 0.05);
    CHECK_NEAR(ComputeRmsDbfs(nullptr, 10, 2), -120.0, 0.01);
}

TEST_CASE(media_aac_encode_packets) {
    std::vector<Packet> packets = EncodeSine(2);
    for (size_t k = 0; k < packets.size() && k < 4; ++k) std::printf("AAC pkt[%zu] pts=%lld size=%zu\\n", k, packets[k].ptsUs, packets[k].data.size());
    CHECK(packets.size() >= 92);
    CHECK(packets.size() <= 97);
    CHECK_EQ(packets[0].track, kTrackSystemAudio);
    CHECK(packets[0].data.size() > 0);
    CHECK_EQ(packets[0].ptsUs, 0);
    for (size_t i = 1; i < packets.size(); ++i) {
        CHECK(packets[i].ptsUs > packets[i - 1].ptsUs);
        const int64_t d = packets[i].ptsUs - packets[i - 1].ptsUs;
        CHECK(d >= 21333 && d <= 21334);
        CHECK_EQ(packets[i].track, kTrackSystemAudio);
        CHECK(packets[i].data.size() > 0);
    }
    CHECK(packets.back().ptsUs >= 1900000);
    CHECK(packets.back().ptsUs <= 2100000);
}

TEST_CASE(media_aac_discontinuity_pads_and_resumes) {
    AacEncoder enc;
    std::string err;
    CHECK(enc.Open(48000, 128, &err));
    enc.SetTrackId(kTrackMicAudio);
    std::vector<Packet> packets;
    auto cb = [&](Packet&& p) { packets.push_back(std::move(p)); };
    std::vector<float> buf(960 * 2, 0.1f);  // 480 frames = 10 ms
    // 30 ms of audio, then a 1 second gap, then 50 ms.
    for (int i = 0; i < 3; ++i) enc.EncodeInterleaved(buf.data(), 480, i * 10000LL, cb);
    for (int i = 0; i < 5; ++i) enc.EncodeInterleaved(buf.data(), 480, 1000000LL + i * 10000LL, cb);
    enc.Flush(cb);
    // 30 ms = 1.4 AAC frames: packets at 0 and 21333 are emitted, the partial tail is padded.
    // After the 1 second gap a new run starts exactly at 1.0 s.
    CHECK(packets.size() >= 4);
    CHECK_EQ(packets[0].ptsUs, 0);
    CHECK_EQ(packets[0].track, kTrackMicAudio);
    CHECK_EQ(packets[1].ptsUs, 21333);
    CHECK_EQ(packets[2].ptsUs, 1000000);
    CHECK_EQ(packets[2].track, kTrackMicAudio);
    for (size_t i = 1; i < packets.size(); ++i) CHECK(packets[i].ptsUs > packets[i - 1].ptsUs);
    for (const Packet& p : packets) CHECK_EQ(p.track, kTrackMicAudio);
    enc.Close();
}

TEST_CASE(media_audio_only_mux_and_probe) {
    MediaInit();
    EnsureDir(kMediaDir());
    std::vector<Packet> audio = EncodeSine(3);
    for (Packet& p : audio) p.flags |= kPacketFlagKeyframe;  // audio packets are independently decodable

    MediaMuxerConfig cfg;
    cfg.path = JoinPath(kMediaDir(), L"audio_only.mp4");
    cfg.mkv = false;
    cfg.fragmented = false;
    cfg.faststart = true;
    cfg.video.width = 0;  // audio-only
    AudioStreamConfig a;
    a.trackId = kTrackSystemAudio;
    a.sampleRate = 48000;
    a.channels = 2;
    a.bitrateKbps = 192;
    a.extradata = BuildAacAudioSpecificConfig(48000, 2);
    cfg.audio.push_back(a);

    {
        MediaMuxer mux;
        std::string err;
        CHECK(mux.Open(cfg, &err));
        CHECK(mux.IsOpen());
        CHECK_EQ(mux.AudioTrackCount(), 1);
        for (const Packet& p : audio) CHECK(mux.Write(p, &err));
        CHECK(mux.Finish(&err));
    }
    MediaRemuxer::MediaInfo info;
    std::string err;
    CHECK(MediaRemuxer::Probe(cfg.path, info, &err));
    CHECK_NEAR(info.durationSec, 3.0, 0.15);
    CHECK_EQ(info.audioTracks, 1);
    CHECK_EQ(info.width, 0);
    CHECK(info.sizeBytes > 1000);
    CHECK(info.bitrateKbps > 0);
    if (!FindFfprobe().empty()) CHECK_NEAR(FfprobeDuration(cfg.path), 3.0, 0.2);

    // MP4 -> MKV without re-encoding.
    const std::wstring mkvPath = JoinPath(kMediaDir(), L"audio_only.mkv");
    CHECK(MediaRemuxer::Remux(cfg.path, mkvPath, true, false, &err));
    MediaRemuxer::MediaInfo mkvinfo;
    CHECK(MediaRemuxer::Probe(mkvPath, mkvinfo, &err));
    CHECK_NEAR(mkvinfo.durationSec, 3.0, 0.2);
    CHECK_EQ(mkvinfo.audioTracks, 1);

    // Thumbnail of an audio-only file must fail cleanly.
    CHECK(!MediaRemuxer::ExtractThumbnail(cfg.path, JoinPath(kMediaDir(), L"none.bmp"), 320, 0.0, &err));
    // A nonexistent input fails cleanly for every operation.
    CHECK(!MediaRemuxer::Probe(JoinPath(kMediaDir(), L"missing.mp4"), info, &err));
    CHECK(!MediaRemuxer::Remux(JoinPath(kMediaDir(), L"missing.mp4"), JoinPath(kMediaDir(), L"x.mp4"), false, true, &err));
}

TEST_CASE(media_mux_validation_errors) {
    MediaInit();
    EnsureDir(kMediaDir());
    MediaMuxer mux;
    MediaMuxerConfig cfg;
    cfg.path = JoinPath(kMediaDir(), L"nosuchdir_zzz\\bad.mp4");
    std::string err;
    CHECK(!mux.Open(cfg, &err));  // no streams
    CHECK(!err.empty());
    AudioStreamConfig a;
    a.trackId = 1;
    cfg.audio.push_back(a);
    err.clear();
    CHECK(!mux.Open(cfg, &err));  // output directory missing
    CHECK(!mux.IsOpen());
    CHECK(!err.empty());
    Packet p;
    p.track = 0;
    p.data = {1, 2, 3};
    std::string werr;
    CHECK(!mux.Write(p, &werr));
    CHECK(!mux.Finish(&werr));
    mux.Abort();
}

TEST_CASE(media_real_video_probe_remux_trim_thumbnail) {
    MediaInit();
    EnsureDir(kMediaDir());
    if (FindFfmpeg().empty()) {
        std::printf("  (ffmpeg.exe not found, skipping real-video media test)\n");
        return;
    }
    const std::wstring src = JoinPath(kMediaDir(), L"src_3s.mp4");
    DeleteFileW(src.c_str());
    CHECK(MakeTestVideo(src, 3, false));
    if (!FileExists(src)) return;

    std::string err;
    MediaRemuxer::MediaInfo info;
    CHECK(MediaRemuxer::Probe(src, info, &err));
    CHECK_EQ(info.width, 640);
    CHECK_EQ(info.height, 360);
    CHECK_NEAR(info.fps, 30.0, 0.5);
    CHECK_EQ(info.videoCodec, std::string("h264"));
    CHECK_EQ(info.audioTracks, 1);
    CHECK_NEAR(info.durationSec, 3.0, 0.2);
    if (!FindFfprobe().empty()) CHECK_NEAR(FfprobeDuration(src), 3.0, 0.2);

    // MP4 -> MKV remux keeps duration and streams.
    const std::wstring mkv = JoinPath(kMediaDir(), L"src_3s.mkv");
    DeleteFileW(mkv.c_str());
    CHECK(MediaRemuxer::Remux(src, mkv, true, false, &err));
    MediaRemuxer::MediaInfo mkvInfo;
    CHECK(MediaRemuxer::Probe(mkv, mkvInfo, &err));
    CHECK_NEAR(mkvInfo.durationSec, 3.0, 0.25);
    CHECK_EQ(mkvInfo.width, 640);
    CHECK_EQ(mkvInfo.audioTracks, 1);
    if (!FindFfprobe().empty()) CHECK_NEAR(FfprobeDuration(mkv), 3.0, 0.3);

    // Trim 0.5 .. 1.5 s: the first keyframe >= 0.5 s is at 1.0 s (GOP = 1 s), audio ends at 1.5 s.
    const std::wstring trim = JoinPath(kMediaDir(), L"src_trim.mp4");
    DeleteFileW(trim.c_str());
    CHECK(MediaRemuxer::Trim(src, trim, 0.5, 1.5, false, &err));
    MediaRemuxer::MediaInfo trimInfo;
    CHECK(MediaRemuxer::Probe(trim, trimInfo, &err));
    CHECK(trimInfo.durationSec > 0.35 && trimInfo.durationSec < 0.75);
    CHECK_EQ(trimInfo.width, 640);
    CHECK_EQ(trimInfo.audioTracks, 1);
    if (!FindFfprobe().empty()) {
        const double fd = FfprobeDuration(trim);
        CHECK(fd > 0.35 && fd < 0.8);
    }

    // Trim 0 .. end keeps the whole clip.
    const std::wstring full = JoinPath(kMediaDir(), L"src_full.mp4");
    DeleteFileW(full.c_str());
    CHECK(MediaRemuxer::Trim(src, full, 0.0, 0.0, false, &err));
    MediaRemuxer::MediaInfo fullInfo;
    CHECK(MediaRemuxer::Probe(full, fullInfo, &err));
    CHECK_NEAR(fullInfo.durationSec, 3.0, 0.25);

    // Trim to MKV container.
    const std::wstring trimMkv = JoinPath(kMediaDir(), L"src_trim.mkv");
    DeleteFileW(trimMkv.c_str());
    CHECK(MediaRemuxer::Trim(src, trimMkv, 1.0, 2.0, true, &err));
    MediaRemuxer::MediaInfo trimMkvInfo;
    CHECK(MediaRemuxer::Probe(trimMkv, trimMkvInfo, &err));
    CHECK(trimMkvInfo.durationSec > 0.6 && trimMkvInfo.durationSec < 1.3);

    // Trim past the end fails and leaves no partial output file.
    const std::wstring bad = JoinPath(kMediaDir(), L"src_bad.mp4");
    DeleteFileW(bad.c_str());
    err.clear();
    CHECK(!MediaRemuxer::Trim(src, bad, 10.0, 12.0, false, &err));
    CHECK(!FileExists(bad));

    // Thumbnail is a valid 24-bit BMP scaled to the requested width.
    const std::wstring bmp = JoinPath(kMediaDir(), L"thumb.bmp");
    DeleteFileW(bmp.c_str());
    CHECK(MediaRemuxer::ExtractThumbnail(src, bmp, 320, 1.0, &err));
    CHECK(FileExists(bmp));
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, bmp.c_str(), L"rb") == 0 && f) {
            uint8_t hdr[54]{};
            const size_t n = std::fread(hdr, 1, sizeof(hdr), f);
            std::fclose(f);
            CHECK_EQ(n, static_cast<size_t>(54));
            CHECK_EQ(hdr[0], 'B');
            CHECK_EQ(hdr[1], 'M');
            const int32_t w = *reinterpret_cast<const int32_t*>(hdr + 18);
            const int32_t h = *reinterpret_cast<const int32_t*>(hdr + 22);
            CHECK_EQ(w, 320);
            CHECK_EQ(h, 180);
            CHECK_EQ(*reinterpret_cast<const uint16_t*>(hdr + 28), static_cast<uint16_t>(24));
        }
    }
    // A thumbnail past the end falls back to a decoded frame instead of failing.
    const std::wstring bmp2 = JoinPath(kMediaDir(), L"thumb_end.bmp");
    DeleteFileW(bmp2.c_str());
    CHECK(MediaRemuxer::ExtractThumbnail(src, bmp2, 160, 100.0, &err));
    CHECK(FileExists(bmp2));
}

TEST_CASE(media_crash_recovery_from_truncated_fragmented_mp4) {
    MediaInit();
    EnsureDir(kMediaDir());
    if (FindFfmpeg().empty()) {
        std::printf("  (ffmpeg.exe not found, skipping crash recovery media test)\n");
        return;
    }
    const std::wstring frag = JoinPath(kMediaDir(), L"frag_src.mp4");
    DeleteFileW(frag.c_str());
    CHECK(MakeTestVideo(frag, 4, true));

    // Simulate an abrupt process termination: keep only the first ~60% of the file (cut through a fragment).
    const std::wstring crash = JoinPath(kMediaDir(), L"frag_crash.mp4");
    DeleteFileW(crash.c_str());
    {
        FILE* in = nullptr;
        FILE* out = nullptr;
        if (_wfopen_s(&in, frag.c_str(), L"rb") != 0) in = nullptr;
        if (_wfopen_s(&out, crash.c_str(), L"wb") != 0) out = nullptr;
        CHECK(in != nullptr && out != nullptr);
        if (in && out) {
            const long long total = static_cast<long long>(FileSizeBytes(frag));
            const long long keep = total * 60 / 100;
            std::vector<char> buf(64 * 1024);
            long long left = keep;
            while (left > 0) {
                const size_t want = static_cast<size_t>(std::min<long long>(left, static_cast<long long>(buf.size())));
                const size_t got = std::fread(buf.data(), 1, want, in);
                if (got == 0) break;
                std::fwrite(buf.data(), 1, got, out);
                left -= static_cast<long long>(got);
            }
        }
        if (in) std::fclose(in);
        if (out) std::fclose(out);
    }
    MediaRemuxer::MediaInfo info;
    std::string err;
    CHECK(MediaRemuxer::Probe(crash, info, &err));
    CHECK(info.durationSec > 0.3);
    CHECK_EQ(info.width, 640);
    CHECK_EQ(info.audioTracks, 1);

    // Recover the crashed file into a clean, faststart, seekable MP4.
    const std::wstring recovered = JoinPath(kMediaDir(), L"frag_recovered.mp4");
    DeleteFileW(recovered.c_str());
    std::string rerr;
    CHECK(MediaRemuxer::Remux(crash, recovered, false, true, &rerr));
    MediaRemuxer::MediaInfo rinfo;
    CHECK(MediaRemuxer::Probe(recovered, rinfo, &err));
    CHECK(rinfo.durationSec > 0.3);
    if (rinfo.durationSec > 0.3) {
        // A clean recovered file supports seeking and lossless trimming.
        const std::wstring trimmed = JoinPath(kMediaDir(), L"frag_recovered_trim.mp4");
        DeleteFileW(trimmed.c_str());
        std::string terr;
        CHECK(MediaRemuxer::Trim(recovered, trimmed, 0.0, 1.0, false, &terr));
        CHECK(FileExists(trimmed));
    }
}

TEST_CASE(media_unknown_tracks_are_ignored) {
    MediaInit();
    EnsureDir(kMediaDir());
    MediaMuxerConfig cfg;
    cfg.path = JoinPath(kMediaDir(), L"ignore_tracks.mkv");
    cfg.mkv = true;
    cfg.video.width = 0;
    AudioStreamConfig a;
    a.trackId = 1;
    cfg.audio.push_back(a);
    MediaMuxer mux;
    std::string err;
    CHECK(mux.Open(cfg, &err));
    Packet p;
    p.track = kTrackMicAudio;  // not configured -> silently ignored, not an error
    p.data = {9, 9, 9};
    CHECK(mux.Write(p, &err));
    CHECK(err.empty());
    p.track = 200;  // out of range track id -> ignored
    CHECK(mux.Write(p, &err));
    CHECK(mux.Finish(&err));
}

TEST_CASE(packet_pool_reuses_buffers_and_respects_limits) {
    PacketPool& pool = PacketPool::Instance();
    pool.Clear();
    pool.Configure(4, 2 * 1024 * 1024);
    const PacketPoolStats before = pool.Stats();
    {
        auto p = pool.Acquire();
        CHECK(p != nullptr);
        CHECK(p->data.empty());
        CHECK_EQ(p->track, kTrackVideo);
        p->data.resize(100000);
        std::fill(p->data.begin(), p->data.end(), static_cast<uint8_t>(0x5A));
        std::weak_ptr<Packet> weak = p;
        {
            auto copy = p;
            p.reset();
            CHECK(!weak.expired());  // shared ownership keeps the packet alive
            copy.reset();
        }
        CHECK(weak.expired());  // last owner released it back to the pool
    }
    const PacketPoolStats s1 = pool.Stats();
    CHECK_EQ(s1.released - before.released, static_cast<uint64_t>(1));
    CHECK_EQ(s1.acquired - before.acquired, static_cast<uint64_t>(1));
    CHECK_EQ(s1.pooled, static_cast<size_t>(1));
    CHECK(s1.retainedBytes >= 100000);
    {
        auto q = pool.Acquire();
        CHECK_EQ(pool.Stats().reused - before.reused, static_cast<uint64_t>(1));
        CHECK(q->data.empty());
        CHECK(q->data.capacity() >= 100000);  // capacity retained, no new allocation needed
    }
    // Buffers larger than the retained-bytes limit are dropped instead of cached.
    pool.Clear();
    pool.Configure(2, 1024);
    {
        auto big = pool.Acquire();
        big->data.resize(4096);
    }
    CHECK_EQ(pool.Stats().pooled, static_cast<size_t>(0));
    CHECK_EQ(pool.Stats().dropped, static_cast<uint64_t>(1));
    // The pool never keeps more than maxPooledPackets objects.
    pool.Configure(2, 1024 * 1024);
    {
        auto a = pool.Acquire();
        auto b = pool.Acquire();
        auto c = pool.Acquire();
        a->data.resize(64);
        b->data.resize(64);
        c->data.resize(64);
    }
    CHECK_EQ(pool.Stats().pooled, static_cast<size_t>(2));
    pool.Clear();
    pool.Configure(64, 64ULL * 1024 * 1024);
}

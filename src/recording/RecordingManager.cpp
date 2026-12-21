#include "recording/RecordingManager.h"

#include "audio/AudioEngine.h"
#include "common/Common.h"
#include "common/Logger.h"
#include "media/MediaMuxer.h"
#include "media/MediaRemuxer.h"
#include "media/PacketPool.h"
#include "recording/RecordingSession.h"
#include "storage/StorageManager.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace sr {

namespace {

std::wstring UniquePathW(const std::wstring& path) {
    if (!FileExists(path)) return path;
    const size_t dot = path.find_last_of(L'.');
    const std::wstring stem = dot == std::wstring::npos ? path : path.substr(0, dot);
    const std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    for (int i = 2; i < 10000; ++i) {
        const std::wstring cand = stem + L"_" + std::to_wstring(i) + ext;
        if (!FileExists(cand)) return cand;
    }
    return path;
}

}  // namespace

struct RecordingManager::Impl {
    RecordingManager* owner = nullptr;
    SettingsManager* settingsMgr = nullptr;
    mutable std::mutex settingsMu;
    Settings settings;
    HardwareInfo hardware;

    VideoPipeline pipeline;
    ReplayBuffer replay;

    std::mutex pipeMu;
    std::mutex sinksMu;
    std::unique_ptr<RecordingSession> session;

    std::atomic<bool> replayEnabled{false};
    std::atomic<bool> recording{false};
    std::atomic<bool> micMuted{false};
    std::atomic<bool> pttActive{false};
    std::atomic<bool> pttDown{false};
    std::atomic<int64_t> replayDurationUs{300LL * 1000000};
    std::atomic<int64_t> recordingStartUs{0};
    std::atomic<bool> saveBusy{false};
    std::atomic<int> savesOk{0};
    std::atomic<int> savesFailed{0};
    bool pipelineNeedsRestart = false;

    mutable std::mutex strMu;
    std::wstring lastReplayFile;
    std::wstring lastRecordingFile;
    std::wstring lastError;

    struct SaveJob {
        int64_t dueWallUs = 0;
        int64_t windowUs = 0;
        int64_t endPtsUs = -1;
        std::wstring tag;
    };
    std::thread saveThread;
    std::mutex saveMu;
    std::condition_variable saveCv;
    std::deque<SaveJob> saveQueue;
    bool saveStop = false;

    Settings SnapshotSettings() const {
        std::lock_guard<std::mutex> lk(settingsMu);
        return settings;
    }

    void SetLastError(const std::wstring& e) {
        {
            std::lock_guard<std::mutex> lk(strMu);
            lastError = e;
        }
        if (!e.empty()) SR_WARN("recording: %s", WideToUtf8(e).c_str());
    }

    VideoCodec ResolveCodec(const VideoSettings& v) const {
        VideoCodec c = VideoCodec::H264;
        VideoCodecFromString(v.codec, c);
        const NvencInfo& nv = hardware.nvenc;
        if (c == VideoCodec::Av1 && !nv.av1) c = nv.hevc ? VideoCodec::Hevc : VideoCodec::H264;
        if (c == VideoCodec::Hevc && !nv.hevc) c = nv.h264 ? VideoCodec::H264 : VideoCodec::Hevc;
        if (c == VideoCodec::H264 && !nv.h264) c = nv.hevc ? VideoCodec::Hevc : VideoCodec::H264;
        return c;
    }

    VideoPipelineConfig BuildPipelineConfig(const Settings& s) const {
        VideoPipelineConfig c;
        c.monitorIndex = s.video.monitorIndex;
        c.windowCapture = ToLowerAscii(s.video.captureMode) == "window";
        c.windowHandle = s.video.windowHandle;
        c.captureCursor = s.video.captureCursor;
        c.codec = ResolveCodec(s.video);
        c.width = s.video.width;
        c.height = s.video.height;
        c.sourceResolution = s.video.sourceResolution;
        c.fps = std::clamp(s.video.fps, 1, 240);
        c.bitrateKbps = std::clamp(s.video.bitrateMbps, 2, 150) * 1000;
        c.rc = RateControlFromString(s.video.rateControl);
        c.cqp = s.video.cq;
        c.keyframeIntervalSec = std::clamp(s.video.keyframeIntervalSec, 1, 10);
        c.preset = s.video.encoderPreset;
        c.lookahead = s.video.lookahead;
        c.gpuScaling = s.video.gpuScaling;
        c.adaptive = s.performance.adaptive;
        const AudioSettings& a = s.audio;
        c.audio.systemEnabled = a.systemEnabled;
        c.audio.systemGain = a.systemGain;
        c.audio.micEnabled = a.micEnabled;
        c.audio.micGain = a.micGain;
        c.audio.micDeviceId = Utf8ToWide(a.micDeviceId);
        c.audio.appEnabled = a.appEnabled;
        c.audio.appProcessName = Utf8ToWide(a.appProcessName);
        c.audio.appGain = a.appGain;
        c.audio.aacBitrateKbps = a.aacBitrateKbps;
        c.audio.pushToTalk = a.pushToTalk;
        c.audio.micMuted = a.micMuted || micMuted.load();
        return c;
    }

    ReplayStorageMode ChooseReplayMode(const Settings& s) const {
        const int tracks = (s.audio.systemEnabled ? 1 : 0) + (s.audio.micEnabled ? 1 : 0) + (s.audio.appEnabled ? 1 : 0);
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        uint64_t availRam = 8ULL * 1024 * 1024 * 1024;
        if (GlobalMemoryStatusEx(&ms)) availRam = ms.ullAvailPhys;
        return ReplayBuffer::ChooseMode(s.replay.storageMode, s.video.bitrateMbps, std::max(5, s.replay.durationSec), tracks,
                                       s.audio.aacBitrateKbps, s.replay.memoryLimitMB, availRam, s.replay.ramPercentThreshold);
    }

    void ConfigureReplayBuffer(const Settings& s, bool forceClear) {
        const int64_t durationUs = static_cast<int64_t>(std::max(5, s.replay.durationSec)) * 1000000LL;
        const ReplayStorageMode mode = ChooseReplayMode(s);
        const std::wstring tempDir = JoinPath(DefaultDataDir(), L"replay_temp");
        const bool autoMode = ToLowerAscii(s.replay.storageMode) == "auto";
        const int64_t maxBytes = (mode == ReplayStorageMode::Ram && autoMode) ? static_cast<int64_t>(s.replay.memoryLimitMB) * 1024 * 1024 : 0;
        if (forceClear || mode != replay.Mode()) {
            replay.Configure(durationUs, mode, tempDir, maxBytes);
        } else {
            replay.SetDuration(durationUs);
            replay.SetLimits(maxBytes);
        }
        replayDurationUs.store(durationUs);
    }

    bool StartPipelineLocked(const Settings& s, std::string* err) {
        if (!hardware.nvenc.available) {
            if (err) *err = "Аппаратный кодировщик NVENC недоступен: " + hardware.nvenc.error;
            return false;
        }
        VideoPipelineConfig pc = BuildPipelineConfig(s);
        ConfigureReplayBuffer(s, true);
        std::string lerr;
        if (!pipeline.Start(pc, [this](std::shared_ptr<Packet> p) { OnPipelinePacket(std::move(p)); }, &lerr)) {
            if (err) *err = lerr;
            return false;
        }
        pipeline.Audio().SetMicState(s.audio.micMuted || micMuted.load(), s.audio.pushToTalk || pttActive.load(), pttDown.load());
        return true;
    }

    void OnPipelinePacket(std::shared_ptr<Packet> p) {
        if (!p) return;
        std::lock_guard<std::mutex> lk(sinksMu);
        const bool re = replayEnabled.load(std::memory_order_relaxed);
        RecordingSession* s = session.get();
        if (re) replay.Push(p);                // RAM ring stores the shared packet, SSD ring serializes it
        if (s) s->Enqueue(std::move(p));       // writer shares the same packet if replay also holds it
    }

    void OnSessionFinalized(const std::wstring& path, bool ok, const std::wstring& message) {
        if (ok) {
            std::lock_guard<std::mutex> lk(strMu);
            lastRecordingFile = path;
        }
        Settings s = SnapshotSettings();
        if (ok && s.recording.autoDeleteOld) {
            StorageManager::EnforceQuota(StorageManager::ResolveSaveDir(s), s.recording.maxDiskGB);
        }
        if (owner && owner->OnRecordingFinalized) owner->OnRecordingFinalized(path, ok, message);
    }

    bool SaveSnapshotToFile(const ReplaySnapshot& snap, const VideoStreamInfo& vs, const Settings& s, const std::wstring& outPath, std::string* err) {
        MediaMuxerConfig mc;
        mc.path = outPath;
        mc.mkv = ToLowerAscii(s.video.container) == "mkv";
        mc.fragmented = false;
        mc.faststart = !mc.mkv;
        mc.video = vs;
        mc.video.extradata.clear();

        const StoredPacket* firstKey = nullptr;
        for (const auto& sp : snap.packets) {
            if (sp.IsVideo() && sp.IsKeyframe()) {
                firstKey = &sp;
                break;
            }
        }
        if (!firstKey) {
            if (err) *err = "В буфере нет ключевого кадра";
            return false;
        }
        std::vector<uint8_t> keyData;
        if (!ReplayBuffer::ReadPacketData(*firstKey, keyData)) {
            if (err) *err = "Не удалось прочитать ключевой кадр из буфера";
            return false;
        }
        mc.video.extradata = ExtractParameterSets(vs.codec, keyData.data(), keyData.size());
        if (mc.video.extradata.empty()) {
            if (err) *err = "Не удалось выделить параметры кодирования (SPS/PPS)";
            return false;
        }
        bool hasTrack[8] = {false, false, false, false, false, false, false, false};
        for (const auto& sp : snap.packets) {
            if (sp.track > 0 && sp.track < 8) hasTrack[sp.track] = true;
        }
        for (int tid = 1; tid < 8; ++tid) {
            if (!hasTrack[tid]) continue;
            AudioStreamConfig a;
            a.trackId = tid;
            a.sampleRate = 48000;
            a.channels = 2;
            a.bitrateKbps = s.audio.aacBitrateKbps;
            a.extradata = BuildAacAudioSpecificConfig(48000, 2);
            mc.audio.push_back(a);
        }

        MediaMuxer mux;
        std::string lerr;
        if (!mux.Open(mc, &lerr)) {
            if (err) *err = lerr;
            return false;
        }
        std::vector<uint8_t> payload;
        for (const auto& sp : snap.packets) {
            const int64_t pts = sp.ptsUs - snap.startPtsUs;
            if (pts < 0) continue;
            if (!ReplayBuffer::ReadPacketData(sp, payload)) {
                mux.Abort();
                DeleteFileW(outPath.c_str());
                if (err) *err = "Ошибка чтения пакета из буфера повтора";
                return false;
            }
            Packet p;
            p.track = sp.track;
            p.flags = sp.flags;
            p.ptsUs = pts;
            p.dtsUs = std::max<int64_t>(0, sp.dtsUs - snap.startPtsUs);
            if (p.dtsUs > p.ptsUs) p.dtsUs = p.ptsUs;
            p.durationUs = sp.durationUs;
            p.wallUs = sp.wallUs;
            p.data = std::move(payload);
            std::string werr;
            if (!mux.Write(p, &werr)) {
                mux.Abort();
                DeleteFileW(outPath.c_str());
                if (err) *err = werr;
                return false;
            }
        }
        if (!mux.Finish(&lerr)) {
            DeleteFileW(outPath.c_str());
            if (err) *err = lerr;
            return false;
        }
        return true;
    }

    bool DoSave(const SaveJob& job, std::wstring* outPath, std::wstring* errOut) {
        const int64_t windowUs = job.windowUs > 0 ? job.windowUs : replayDurationUs.load();
        if (!replayEnabled.load()) {
            if (errOut) *errOut = L"Мгновенные повторы выключены";
            return false;
        }
        ReplaySnapshot snap = replay.TakeSnapshot(windowUs, job.endPtsUs);
        if (!snap.valid()) {
            if (errOut) *errOut = L"Буфер повтора пуст (нужен хотя бы один ключевой кадр)";
            return false;
        }
        const Settings s = SnapshotSettings();
        const VideoStreamInfo vs = pipeline.StreamInfo();
        if (vs.width <= 0 || vs.height <= 0) {
            if (errOut) *errOut = L"Видеопоток ещё не запущен";
            return false;
        }
        const std::wstring game = s.recording.gameDetection ? StorageManager::DetectForegroundGame() : L"Desktop";
        const std::wstring dir = StorageManager::TargetDirectory(s, game);
        EnsureDir(dir);
        const std::wstring kind = job.tag.empty() ? L"Replay" : job.tag;
        const std::wstring base = StorageManager::MakeBaseName(kind);
        const std::wstring path = UniquePathW(JoinPath(dir, base + (ToLowerAscii(s.video.container) == "mkv" ? L".mkv" : L".mp4")));
        std::string e;
        SR_INFO("replay save started: %s (%zu packets, %.1f s, %.1f MB)", WideToUtf8(path).c_str(), snap.packets.size(),
                (snap.endPtsUs - snap.startPtsUs) / 1e6, snap.totalBytes / 1048576.0);
        if (!SaveSnapshotToFile(snap, vs, s, path, &e)) {
            if (errOut) *errOut = Utf8ToWide(e);
            if (outPath) *outPath = path;
            return false;
        }
        if (outPath) *outPath = path;
        if (errOut) errOut->clear();
        return true;
    }

    void ReportReplayResult(const std::wstring& path, bool ok, const std::wstring& message) {
        if (ok) {
            savesOk.fetch_add(1);
            {
                std::lock_guard<std::mutex> lk(strMu);
                lastReplayFile = path;
            }
            SR_INFO("replay saved: %s", WideToUtf8(path).c_str());
        } else {
            savesFailed.fetch_add(1);
            SetLastError(L"Сохранение повтора: " + message);
        }
        if (owner && owner->OnReplaySaved) owner->OnReplaySaved(path, ok, message);
    }

    void SaveWorkerLoop() {
        for (;;) {
            SaveJob job;
            {
                std::unique_lock<std::mutex> lk(saveMu);
                saveCv.wait(lk, [this] { return !saveQueue.empty() || saveStop; });
                if (saveQueue.empty()) {
                    if (saveStop) break;
                    continue;
                }
                job = saveQueue.front();
                saveQueue.pop_front();
            }
            // Wait until the job is due (post-event window).
            bool cancelled = false;
            for (;;) {
                const int64_t now = NowUs();
                if (now >= job.dueWallUs) break;
                std::unique_lock<std::mutex> lk(saveMu);
                if (saveStop) {
                    cancelled = true;
                    break;
                }
                const int64_t waitUs = std::min<int64_t>(job.dueWallUs - now, 100000);
                saveCv.wait_for(lk, std::chrono::microseconds(waitUs));
            }
            if (cancelled) break;
            saveBusy.store(true);
            std::wstring path, err;
            const bool ok = DoSave(job, &path, &err);
            saveBusy.store(false);
            ReportReplayResult(path, ok, err);
        }
        saveBusy.store(false);
    }

    bool CriticalChanged(const Settings& a, const Settings& b) const {
        const VideoSettings& x = a.video;
        const VideoSettings& y = b.video;
        if (x.codec != y.codec || x.width != y.width || x.height != y.height || x.sourceResolution != y.sourceResolution || x.fps != y.fps ||
            x.bitrateMbps != y.bitrateMbps || x.rateControl != y.rateControl || x.cq != y.cq || x.monitorIndex != y.monitorIndex ||
            x.captureCursor != y.captureCursor || x.encoderPreset != y.encoderPreset || x.keyframeIntervalSec != y.keyframeIntervalSec ||
            x.lookahead != y.lookahead || x.splitMinutes != y.splitMinutes || x.captureMode != y.captureMode || x.windowHandle != y.windowHandle)
            return true;
        if (a.performance.adaptive != b.performance.adaptive) return true;
        const AudioSettings& p = a.audio;
        const AudioSettings& q = b.audio;
        if (p.systemEnabled != q.systemEnabled || p.micEnabled != q.micEnabled || p.micDeviceId != q.micDeviceId || p.appEnabled != q.appEnabled ||
            p.appProcessName != q.appProcessName || p.aacBitrateKbps != q.aacBitrateKbps || p.systemGain != q.systemGain || p.micGain != q.micGain || p.appGain != q.appGain)
            return true;
        return false;
    }

    void ApplyLiveSettings(const Settings& s) {
        micMuted.store(s.audio.micMuted);
        pttActive.store(s.audio.pushToTalk);
        pipeline.Audio().SetMicState(s.audio.micMuted, s.audio.pushToTalk, pttDown.load());
        // Replay buffer: changing length or storage policy.
        const int64_t durationUs = static_cast<int64_t>(std::max(5, s.replay.durationSec)) * 1000000LL;
        const ReplayStorageMode newMode = ChooseReplayMode(s);
        if (replay.Mode() != newMode) {
            ConfigureReplayBuffer(s, true);
        } else {
            const bool autoMode = ToLowerAscii(s.replay.storageMode) == "auto";
            replay.SetDuration(durationUs);
            replay.SetLimits((newMode == ReplayStorageMode::Ram && autoMode) ? static_cast<int64_t>(s.replay.memoryLimitMB) * 1024 * 1024 : 0);
            replayDurationUs.store(durationUs);
        }
    }
};

RecordingManager::RecordingManager() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }
RecordingManager::~RecordingManager() { Shutdown(); }

void RecordingManager::Initialize(SettingsManager* settings) {
    Impl& d = *impl_;
    d.settingsMgr = settings;
    d.settings = settings ? settings->Snapshot() : Settings{};
    d.hardware = HardwareDetector::Detect();
    d.pipeline.Audio().SetLevelCallback([&d](int track, float db) {
        if (d.owner && d.owner->OnAudioLevel) d.owner->OnAudioLevel(track, db);
    });
    d.micMuted.store(d.settings.audio.micMuted);
    d.pttActive.store(d.settings.audio.pushToTalk);
    SR_INFO("hardware: CPU=%s (%d threads), RAM=%lld MB, NVENC=%s (%s)", d.hardware.cpuName.c_str(), d.hardware.cpuThreads,
            static_cast<long long>(d.hardware.ramTotalMB), d.hardware.nvenc.available ? "available" : "unavailable",
            d.hardware.nvenc.error.c_str());
    for (const auto& disp : d.hardware.displays) {
        SR_INFO("display %d: %s %dx%d @%dHz primary=%d adapter=%s", disp.index, WideToUtf8(disp.deviceName).c_str(), disp.width, disp.height,
                disp.refreshHz, disp.primary, WideToUtf8(disp.adapterName).c_str());
    }
    // Recover recordings interrupted by a crash.
    const std::wstring saveDir = StorageManager::ResolveSaveDir(d.settings);
    if (FileExists(saveDir) || !saveDir.empty()) {
        const int rec = RecordingSession::RecoverIncompleteFiles(saveDir);
        if (rec > 0) SR_INFO("recovered %d incomplete recording(s) in %s", rec, WideToUtf8(saveDir).c_str());
    }
    d.saveStop = false;
    d.saveThread = std::thread([&d] { d.SaveWorkerLoop(); });
    if (d.settings.replay.enabled || d.settings.general.startReplayOnLaunch) {
        SetReplayEnabled(true);
    }
}

void RecordingManager::Shutdown() {
    Impl& d = *impl_;
    StopRecording();
    SetReplayEnabled(false);
    {
        std::lock_guard<std::mutex> lk(d.pipeMu);
        d.pipeline.Stop();
    }
    {
        std::lock_guard<std::mutex> lk(d.saveMu);
        d.saveStop = true;
        d.saveQueue.clear();
    }
    d.saveCv.notify_all();
    if (d.saveThread.joinable()) d.saveThread.join();
    d.replay.Clear();
    OnReplaySaved = nullptr;
    OnRecordingFinalized = nullptr;
    d.settingsMgr = nullptr;
}

void RecordingManager::ApplySettings(const Settings& s) {
    Impl& d = *impl_;
    Settings old;
    {
        std::lock_guard<std::mutex> lk(d.settingsMu);
        old = d.settings;
        d.settings = s;
    }
    const bool critical = d.CriticalChanged(old, s);
    std::lock_guard<std::mutex> lk(d.pipeMu);
    d.micMuted.store(s.audio.micMuted);
    d.pttActive.store(s.audio.pushToTalk);
    if (!d.pipeline.IsRunning()) {
        if (d.replayEnabled.load()) {
            std::string err;
            if (!d.StartPipelineLocked(s, &err)) d.SetLastError(Utf8ToWide(err));
        }
        return;
    }
    if (!critical) {
        d.ApplyLiveSettings(s);
        d.pipelineNeedsRestart = false;
        return;
    }
    if (d.recording.load()) {
        // Do not interrupt an active recording; non-disruptive options still apply immediately.
        d.micMuted.store(s.audio.micMuted);
        d.pttActive.store(s.audio.pushToTalk);
        d.pipeline.Audio().SetMicState(s.audio.micMuted, s.audio.pushToTalk, d.pttDown.load());
        d.pipelineNeedsRestart = true;
        return;
    }
    // Pipeline is only running for instant replay: restart it with the new configuration.
    d.pipeline.Stop();
    d.replay.Clear();
    std::string err;
    if (!d.StartPipelineLocked(s, &err)) d.SetLastError(Utf8ToWide(err));
    d.pipelineNeedsRestart = false;
}

bool RecordingManager::StartRecording(std::string* err) {
    Impl& d = *impl_;
    std::lock_guard<std::mutex> lk(d.pipeMu);
    if (d.recording.load()) {
        if (err) *err = "Запись уже идёт";
        return false;
    }
    const Settings s = d.SnapshotSettings();
    const bool alreadyRunning = d.pipeline.IsRunning();
    std::string lerr;
    if (!alreadyRunning) {
        if (!d.StartPipelineLocked(s, &lerr)) {
            d.SetLastError(Utf8ToWide(lerr));
            if (err) *err = lerr;
            return false;
        }
    } else {
        d.pipeline.RequestKeyframe();
    }
    // Wait until the encoder produced its first keyframe (or reported a configuration error).
    bool ready = false;
    std::wstring perr;
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 5000) {
        const PipelineStats st = d.pipeline.Stats();
        if (st.haveVideoStream) {
            ready = true;
            break;
        }
        if (!st.running && !st.lastError.empty()) {
            perr = st.lastError;
            break;
        }
        if (st.running && !st.lastError.empty() && GetTickCount64() - t0 > 1500 && !st.haveVideoStream) {
            // Persistent encoder/capture error (e.g. unsupported resolution): fail fast.
            perr = st.lastError;
            break;
        }
        Sleep(15);
    }
    if (!ready) {
        if (!alreadyRunning) {
            d.pipeline.Stop();
            if (!d.replayEnabled.load()) d.replay.Clear();
        }
        const std::wstring msg = perr.empty() ? L"Кодировщик не запустился за отведённое время" : perr;
        d.SetLastError(msg);
        if (err) *err = WideToUtf8(msg);
        return false;
    }

    const std::wstring game = s.recording.gameDetection ? StorageManager::DetectForegroundGame() : L"Desktop";
    RecordingSessionConfig sc;
    sc.directory = StorageManager::TargetDirectory(s, game);
    sc.baseName = StorageManager::MakeBaseName(L"");
    sc.mkv = ToLowerAscii(s.video.container) == "mkv";
    sc.splitSeconds = static_cast<int64_t>(std::max(0, s.video.splitMinutes)) * 60;
    sc.video = d.pipeline.StreamInfo();
    if (s.audio.systemEnabled) sc.audio.push_back({kTrackSystemAudio, 48000, 2, s.audio.aacBitrateKbps, BuildAacAudioSpecificConfig(48000, 2)});
    if (s.audio.micEnabled) sc.audio.push_back({kTrackMicAudio, 48000, 2, s.audio.aacBitrateKbps, BuildAacAudioSpecificConfig(48000, 2)});
    if (s.audio.appEnabled) sc.audio.push_back({kTrackAppAudio, 48000, 2, s.audio.aacBitrateKbps, BuildAacAudioSpecificConfig(48000, 2)});

    auto newSession = std::make_unique<RecordingSession>(static_cast<size_t>(std::clamp(s.performance.maxQueuePackets, 64, 8192)));
    std::string serr;
    if (!newSession->Start(sc, [this](const std::wstring& path, bool ok, const std::wstring& msg) { impl_->OnSessionFinalized(path, ok, msg); }, &serr)) {
        if (!alreadyRunning) {
            d.pipeline.Stop();
            if (!d.replayEnabled.load()) d.replay.Clear();
        }
        d.SetLastError(Utf8ToWide(serr));
        if (err) *err = serr;
        return false;
    }
    {
        std::lock_guard<std::mutex> slk(d.sinksMu);
        d.session = std::move(newSession);
    }
    // Force an IDR right after the session is attached so the file starts immediately instead of
    // waiting for the next periodic keyframe (the first keyframe produced before attach was missed).
    d.pipeline.RequestKeyframe();
    d.recording.store(true);
    d.recordingStartUs.store(NowUs());
    {
        std::lock_guard<std::mutex> lk(d.strMu);
        d.lastError.clear();
    }
    SR_INFO("recording started: %s%s", WideToUtf8(JoinPath(sc.directory, sc.baseName)).c_str(), sc.mkv ? ".mkv" : ".mp4");
    return true;
}

void RecordingManager::StopRecording() {
    Impl& d = *impl_;
    if (!d.recording.exchange(false)) return;
    d.recordingStartUs.store(0);
    {
        std::lock_guard<std::mutex> lk(d.sinksMu);
        if (d.session) {
            d.session->Stop();
            d.session.reset();
        }
    }
    std::lock_guard<std::mutex> lk(d.pipeMu);
    if (!d.replayEnabled.load()) {
        d.pipeline.Stop();
    } else if (d.pipelineNeedsRestart) {
        d.pipeline.Stop();
        const Settings s = d.SnapshotSettings();
        std::string err;
        if (!d.StartPipelineLocked(s, &err)) d.SetLastError(Utf8ToWide(err));
        d.pipelineNeedsRestart = false;
    }
}

bool RecordingManager::IsRecording() const { return impl_->recording.load(); }

void RecordingManager::SetReplayEnabled(bool enabled) {
    Impl& d = *impl_;
    std::lock_guard<std::mutex> lk(d.pipeMu);
    if (enabled) {
        if (d.replayEnabled.load()) return;
        d.replayEnabled.store(true);
        const Settings s = d.SnapshotSettings();
        if (d.pipeline.IsRunning()) {
            {
                std::lock_guard<std::mutex> slk(d.sinksMu);
                d.ConfigureReplayBuffer(s, true);  // clears the buffer
            }
            d.pipelineNeedsRestart = false;
        } else {
            std::string err;
            if (!d.StartPipelineLocked(s, &err)) {
                d.replayEnabled.store(false);
                d.SetLastError(Utf8ToWide(err));
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lk2(d.strMu);
            d.lastError.clear();
        }
        SR_INFO("instant replay enabled (%lld s)", static_cast<long long>(s.replay.durationSec));
    } else {
        if (!d.replayEnabled.exchange(false)) return;
        {
            std::lock_guard<std::mutex> slk(d.sinksMu);
            d.replay.Clear();
        }
        if (!d.recording.load()) {
            d.pipeline.Stop();
        }
        SR_INFO("instant replay disabled");
    }
}

bool RecordingManager::IsReplayEnabled() const { return impl_->replayEnabled.load(); }

void RecordingManager::SaveReplay(const ReplaySaveRequest& req) {
    Impl& d = *impl_;
    if (!d.replayEnabled.load()) return;
    Impl::SaveJob job;
    job.dueWallUs = NowUs();
    job.windowUs = req.windowSeconds > 0 ? static_cast<int64_t>(req.windowSeconds) * 1000000LL : d.replayDurationUs.load();
    job.endPtsUs = -1;
    job.tag = req.tag.empty() ? L"Replay" : req.tag;
    {
        std::lock_guard<std::mutex> lk(d.saveMu);
        d.saveQueue.push_back(std::move(job));
    }
    d.saveCv.notify_one();
}

void RecordingManager::SaveReplayWithPostWindow(int preSeconds, int postSeconds, const std::wstring& tag) {
    Impl& d = *impl_;
    if (!d.replayEnabled.load()) return;
    preSeconds = std::clamp(preSeconds, 0, 3600);
    postSeconds = std::clamp(postSeconds, 0, 3600);
    Impl::SaveJob job;
    job.windowUs = static_cast<int64_t>(preSeconds + postSeconds) * 1000000LL;
    if (job.windowUs <= 0) job.windowUs = d.replayDurationUs.load();
    if (postSeconds > 0) {
        // The event happens "now": the newest buffered PTS corresponds to the event moment.
        const int64_t eventPts = d.replay.NewestPtsUs();
        job.dueWallUs = NowUs() + static_cast<int64_t>(postSeconds) * 1000000LL;
        job.endPtsUs = eventPts + static_cast<int64_t>(postSeconds) * 1000000LL;
    } else {
        job.dueWallUs = NowUs();
        job.endPtsUs = -1;
    }
    job.tag = tag.empty() ? L"Auto" : tag;
    {
        std::lock_guard<std::mutex> lk(d.saveMu);
        d.saveQueue.push_back(std::move(job));
    }
    d.saveCv.notify_one();
    SR_INFO("trigger replay save scheduled: pre=%d post=%d tag=%s", preSeconds, postSeconds, WideToUtf8(job.tag).c_str());
}

bool RecordingManager::SaveReplaySync(const ReplaySaveRequest& req, std::wstring* outPath, std::wstring* err) {
    Impl& d = *impl_;
    Impl::SaveJob job;
    job.dueWallUs = NowUs();
    job.windowUs = req.windowSeconds > 0 ? static_cast<int64_t>(req.windowSeconds) * 1000000LL : d.replayDurationUs.load();
    job.endPtsUs = -1;
    job.tag = req.tag.empty() ? L"Replay" : req.tag;
    std::wstring path, e;
    const bool ok = d.DoSave(job, &path, &e);
    if (outPath) *outPath = path;
    if (err) *err = e;
    return ok;
}

void RecordingManager::SetMicMuted(bool muted) {
    Impl& d = *impl_;
    d.micMuted.store(muted);
    if (d.settingsMgr) {
        d.settingsMgr->Modify([muted](Settings& s) { s.audio.micMuted = muted; });
    }
    {
        std::lock_guard<std::mutex> lk(d.settingsMu);
        d.settings.audio.micMuted = muted;
    }
    d.pipeline.Audio().SetMicState(muted, d.pttActive.load(), d.pttDown.load());
}

bool RecordingManager::IsMicMuted() const { return impl_->micMuted.load(); }

void RecordingManager::SetPushToTalkActive(bool active) {
    Impl& d = *impl_;
    d.pttActive.store(active);
    d.pipeline.Audio().SetMicState(d.micMuted.load(), active, d.pttDown.load());
}

void RecordingManager::SetPushToTalkDown(bool down) {
    Impl& d = *impl_;
    d.pttDown.store(down);
    d.pipeline.Audio().SetMicState(d.micMuted.load(), d.pttActive.load(), down);
}

bool RecordingManager::IsPushToTalkDown() const { return impl_->pttDown.load(); }

RecordingState RecordingManager::GetState() const {
    const Impl& d = *impl_;
    RecordingState s;
    s.recording = d.recording.load();
    s.replayEnabled = d.replayEnabled.load();
    s.pipelineRunning = d.pipeline.IsRunning();
    s.micMuted = d.micMuted.load();
    s.pttActive = d.pttActive.load();
    s.replaySaveBusy = d.saveBusy.load();
    const int64_t startUs = d.recordingStartUs.load();
    s.recordingSec = (s.recording && startUs > 0) ? static_cast<double>(NowUs() - startUs) / 1e6 : 0.0;

    const ReplayBufferStats rs = d.replay.Stats();
    s.replayMode = rs.mode;
    s.replayDurationUs = d.replayDurationUs.load();
    s.replaySpanUs = rs.spanUs;
    s.replayBytes = rs.bytes;
    s.replayPackets = rs.packets;
    s.replayKeyframes = rs.keyframes;
    s.replaySegments = rs.segments;

    const PipelineStats ps = d.pipeline.Stats();
    s.encodeFps = ps.encodeFps;
    s.bitrateKbps = ps.bitrateKbps;
    s.droppedFrames = ps.droppedFrames;
    s.encodedFrames = ps.encodedFrames;
    s.encWidth = ps.encWidth;
    s.encHeight = ps.encHeight;
    s.srcWidth = ps.srcWidth;
    s.srcHeight = ps.srcHeight;
    s.audioRunning = ps.audioRunning;
    s.avgQp = ps.avgQp;
    s.adaptiveLevel = ps.adaptiveLevel;
    s.activePreset = ps.activePreset;
    s.encodeLatencyMs = ps.encodeLatencyMs;
    s.audio = ps.audio;
    s.lastError = ps.lastError;
    const VideoStreamInfo vs = d.pipeline.StreamInfo();
    if (vs.codec == VideoCodec::H264) s.codecName = "H.264";
    else if (vs.codec == VideoCodec::Hevc) s.codecName = "H.265 (HEVC)";
    else s.codecName = "AV1";

    {
        std::lock_guard<std::mutex> lk(const_cast<Impl&>(d).sinksMu);
        if (d.session) {
            const RecordingSessionStats ss = d.session->Stats();
            s.recordingBytes = ss.bytesWritten;
            s.recordingDropped = ss.droppedFrames;
            s.recordingFile = d.session->CurrentFinalPath();
        }
    }
    s.savesOk = d.savesOk.load();
    s.savesFailed = d.savesFailed.load();
    {
        std::lock_guard<std::mutex> lk(const_cast<Impl&>(d).strMu);
        s.lastReplayFile = d.lastReplayFile;
        s.lastRecordingFile = d.lastRecordingFile;
        if (s.lastError.empty()) s.lastError = d.lastError;
        else if (!d.lastError.empty()) s.lastError = d.lastError + L" | " + s.lastError;
    }
    return s;
}

int64_t RecordingManager::RecordingElapsedUs() const {
    const int64_t startUs = impl_->recordingStartUs.load();
    return startUs > 0 ? NowUs() - startUs : 0;
}

const HardwareInfo& RecordingManager::Hardware() const { return impl_->hardware; }
bool RecordingManager::IsPipelineRunning() const { return impl_->pipeline.IsRunning(); }
std::wstring RecordingManager::DetectGame() { return StorageManager::DetectForegroundGame(); }

}  // namespace sr

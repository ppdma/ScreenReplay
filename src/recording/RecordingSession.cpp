#include "recording/RecordingSession.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "media/MediaMuxer.h"
#include "media/MediaRemuxer.h"

#include <algorithm>
#include <condition_variable>

namespace sr {

namespace {

std::wstring UniquePath(const std::wstring& path) {
    if (!FileExists(path)) return path;
    const size_t dot = path.find_last_of(L'.');
    const std::wstring stem = dot == std::wstring::npos ? path : path.substr(0, dot);
    const std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    for (int i = 2; i < 10000; ++i) {
        std::wstring cand = stem + L"_" + std::to_wstring(i) + ext;
        if (!FileExists(cand)) return cand;
    }
    return path;
}

size_t QueuedBytes(const Packet& p) {
    return p.data.capacity() + sizeof(Packet) + sizeof(std::shared_ptr<const Packet>);
}

}  // namespace

struct RecordingSession::Impl {
    size_t maxQueue = 1024;
    size_t maxQueueBytes = 0;
    RecordingSessionConfig cfg;
    FinalizedCallback onFinalized;
    std::thread worker;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<const Packet>> queue;
    size_t pendingBytes = 0;
    size_t peakPendingBytes = 0;
    bool stop = false;
    bool dropUntilKey = false;
    std::atomic<bool> active{false};

    std::atomic<uint64_t> bytesEnqueued{0};
    std::atomic<uint64_t> bytesWritten{0};
    std::atomic<uint64_t> droppedPackets{0};
    std::atomic<uint64_t> droppedFrames{0};
    std::atomic<uint64_t> writeErrors{0};
    std::atomic<int> partsFinalized{0};
    mutable std::mutex pathMu;
    std::wstring currentFinalPath;
    std::wstring lastFinalPath;

    std::wstring MakePartPaths(int partIndex, std::wstring& finalPath) const {
        std::wstring base = cfg.baseName + (partIndex > 1 ? (L"_part" + std::to_wstring(partIndex)) : L"");
        finalPath = UniquePath(JoinPath(cfg.directory, base + (cfg.mkv ? L".mkv" : L".mp4")));
        const size_t dot = finalPath.find_last_of(L'.');
        const std::wstring partPath = finalPath.substr(0, dot) + L".srpart" + finalPath.substr(dot);
        return partPath;
    }

    void WriterLoop() {
        MediaMuxer muxer;
        bool partOpen = false;
        std::wstring partPath, finalPartPath;
        int64_t partStartPtsUs = 0;
        int partIndex = 1;
        int openFailures = 0;

        auto openPart = [&](const Packet& keyPkt) -> bool {
            partPath = MakePartPaths(partIndex, finalPartPath);
            MediaMuxerConfig mc;
            mc.path = partPath;
            mc.mkv = cfg.mkv;
            mc.fragmented = !cfg.mkv;
            mc.faststart = false;
            mc.video = cfg.video;
            mc.video.extradata = ExtractParameterSets(cfg.video.codec, keyPkt.data.data(), keyPkt.data.size());
            mc.audio = cfg.audio;
            partStartPtsUs = keyPkt.ptsUs;
            std::string err;
            if (!muxer.Open(mc, &err)) {
                SR_ERROR("recording: cannot open muxer: %s", err.c_str());
                ++openFailures;
                if (openFailures <= 3 && onFinalized) onFinalized(L"", false, L"Не удалось начать запись: " + Utf8ToWide(err));
                return false;
            }
            openFailures = 0;
            partOpen = true;
            {
                std::lock_guard<std::mutex> lk(pathMu);
                currentFinalPath = finalPartPath;
            }
            return true;
        };

        auto finalizePart = [&]() {
            if (!partOpen) return;
            std::string err;
            const bool finishOk = muxer.Finish(&err);
            partOpen = false;
            bool ok = false;
            std::wstring msg;
            std::wstring reportedPath = finalPartPath;
            if (!finishOk) {
                muxer.Abort();
                msg = L"Ошибка завершения файла: " + Utf8ToWide(err) + L". Частично записанный файл: " + partPath;
                reportedPath = partPath;
            } else if (!cfg.mkv) {
                EnsureParentDir(finalPartPath);
                DeleteFileW(finalPartPath.c_str());
                std::string rerr;
                if (MediaRemuxer::Remux(partPath, finalPartPath, false, true, &rerr)) {
                    DeleteFileW(partPath.c_str());
                    ok = true;
                } else {
                    msg = L"Ошибка финализации MP4: " + Utf8ToWide(rerr) + L". Незавершённый файл сохранён: " + partPath;
                    reportedPath = partPath;
                }
            } else {
                DeleteFileW(finalPartPath.c_str());
                if (MoveFileExW(partPath.c_str(), finalPartPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    ok = true;
                } else {
                    msg = FormatStrW(L"Не удалось переименовать файл (код %lu). Файл: ", GetLastError()) + partPath;
                    reportedPath = partPath;
                }
            }
            if (ok) {
                partsFinalized.fetch_add(1);
                std::lock_guard<std::mutex> lk(pathMu);
                lastFinalPath = finalPartPath;
            }
            SR_INFO("recording part finalized: %s", WideToUtf8(reportedPath).c_str());
            if (onFinalized) onFinalized(reportedPath, ok, msg);
        };

        size_t inFlightBytes = 0;
        for (;;) {
            std::shared_ptr<const Packet> pkt;
            {
                std::unique_lock<std::mutex> lk(mu);
                pendingBytes -= inFlightBytes;  // The preceding iteration has released its packet.
                inFlightBytes = 0;
                cv.wait(lk, [this] { return !queue.empty() || stop; });
                if (queue.empty()) {
                    if (stop) break;
                    continue;
                }
                pkt = std::move(queue.front());
                queue.pop_front();
                inFlightBytes = QueuedBytes(*pkt);
            }
            if (!pkt) continue;
            const Packet& p = *pkt;  // shared and read-only: timestamps are rebased via Write() overrides
            if (!partOpen) {
                if (!(p.IsVideo() && p.IsKeyframe())) continue;
                if (!openPart(p)) continue;
            } else if (cfg.splitSeconds > 0 && p.IsVideo() && p.IsKeyframe() &&
                       p.ptsUs - partStartPtsUs >= cfg.splitSeconds * 1000000LL) {
                finalizePart();
                ++partIndex;
                if (!openPart(p)) continue;
            }
            int64_t ptsUs = p.ptsUs;
            int64_t dtsUs = p.dtsUs;
            if (ptsUs < partStartPtsUs) {
                if (partStartPtsUs - ptsUs > 100000) continue;  // audio from before the keyframe: skip
                ptsUs = partStartPtsUs;
                dtsUs = partStartPtsUs;
            }
            ptsUs -= partStartPtsUs;
            dtsUs -= partStartPtsUs;
            std::string werr;
            if (!muxer.Write(p, &werr, ptsUs, dtsUs)) {
                writeErrors.fetch_add(1);
                if (writeErrors.load() <= 3) SR_WARN("recording: write failed: %s", werr.c_str());
            } else {
                bytesWritten.fetch_add(p.data.size());
            }
        }
        finalizePart();
        active.store(false);
    }
};

RecordingSession::RecordingSession(size_t maxQueuePackets, size_t maxQueueBytes) : impl_(std::make_unique<Impl>()) {
    impl_->maxQueue = std::max<size_t>(64, maxQueuePackets);
    impl_->maxQueueBytes = maxQueueBytes;
}
RecordingSession::~RecordingSession() { Stop(); }

bool RecordingSession::Start(const RecordingSessionConfig& cfg, FinalizedCallback onFinalized, std::string* err) {
    Impl& d = *impl_;
    if (d.worker.joinable()) {
        if (err) *err = "Recording session already running";
        return false;
    }
    if (cfg.directory.empty() || cfg.baseName.empty()) {
        if (err) *err = "Recording session: invalid path";
        return false;
    }
    if (!EnsureDir(cfg.directory)) {
        if (err) *err = "Recording session: cannot create output directory";
        return false;
    }
    d.cfg = cfg;
    d.onFinalized = std::move(onFinalized);
    d.stop = false;
    d.dropUntilKey = false;
    d.queue.clear();
    d.pendingBytes = 0;
    d.peakPendingBytes = 0;
    d.bytesEnqueued.store(0);
    d.bytesWritten.store(0);
    d.droppedPackets.store(0);
    d.droppedFrames.store(0);
    d.writeErrors.store(0);
    d.partsFinalized.store(0);
    {
        std::lock_guard<std::mutex> lk(d.pathMu);
        d.currentFinalPath.clear();
        d.lastFinalPath.clear();
    }
    d.active.store(true);
    d.worker = std::thread([&d] { d.WriterLoop(); });
    return true;
}

void RecordingSession::Enqueue(Packet&& p) {
    Enqueue(std::make_shared<Packet>(std::move(p)));
}

void RecordingSession::Enqueue(std::shared_ptr<const Packet> pkt) {
    Impl& d = *impl_;
    if (!pkt) return;
    const Packet& p = *pkt;
    if (!d.active.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(d.mu);
    if (!d.active.load(std::memory_order_relaxed) || d.stop) return;
    const auto charge = QueuedBytes(p);
    const bool video = p.IsVideo();
    const bool keyframe = video && p.IsKeyframe();
    if ((d.dropUntilKey && video && !keyframe) || d.queue.size() >= d.maxQueue ||
        charge > d.maxQueueBytes - d.pendingBytes) {
        d.droppedPackets.fetch_add(1, std::memory_order_relaxed);
        if (video) {
            d.droppedFrames.fetch_add(1, std::memory_order_relaxed);
            d.dropUntilKey = true;
        }
        return;
    }
    const auto size = p.data.size();
    d.queue.push_back(std::move(pkt));
    if (keyframe) d.dropUntilKey = false;
    d.pendingBytes += charge;
    d.peakPendingBytes = std::max(d.peakPendingBytes, d.pendingBytes);
    d.bytesEnqueued.fetch_add(size, std::memory_order_relaxed);
    d.cv.notify_one();
}

void RecordingSession::Stop() {
    Impl& d = *impl_;
    if (!d.worker.joinable()) {
        d.active.store(false);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(d.mu);
        d.stop = true;
    }
    d.cv.notify_all();
    d.worker.join();
    d.active.store(false);
    d.onFinalized = nullptr;
}

bool RecordingSession::IsActive() const { return impl_->active.load(); }

RecordingSessionStats RecordingSession::Stats() const {
    const Impl& d = *impl_;
    RecordingSessionStats s;
    s.active = d.active.load();
    {
        std::lock_guard<std::mutex> lk(const_cast<Impl&>(d).mu);
        s.queueDepth = d.queue.size();
        s.pendingBytes = d.pendingBytes;
        s.peakPendingBytes = d.peakPendingBytes;
    }
    s.bytesEnqueued = d.bytesEnqueued.load();
    s.bytesWritten = d.bytesWritten.load();
    s.droppedPackets = d.droppedPackets.load();
    s.droppedFrames = d.droppedFrames.load();
    s.writeErrors = d.writeErrors.load();
    s.partsFinalized = d.partsFinalized.load();
    return s;
}

std::wstring RecordingSession::CurrentFinalPath() const {
    std::lock_guard<std::mutex> lk(impl_->pathMu);
    return impl_->currentFinalPath;
}

int RecordingSession::RecoverIncompleteFiles(const std::wstring& directory, const std::function<void(const std::wstring& path, bool ok)>& onRecovered) {
    int recovered = 0;
    if (directory.empty()) return 0;
    std::vector<std::wstring> parts;
    // Search the save directory and its direct subfolders (game folders).
    auto scan = [&](const std::wstring& dir) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(JoinPath(dir, L"*.srpart.*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) parts.push_back(JoinPath(dir, fd.cFileName));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    scan(directory);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(directory, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
                scan(JoinPath(directory, fd.cFileName));
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    for (const std::wstring& part : parts) {
        const std::wstring name = FileNameOf(part);
        const size_t pos = name.find(L".srpart");
        if (pos == std::wstring::npos) continue;
        std::wstring finalName = name;
        finalName.erase(pos, 7);  // remove ".srpart"
        const std::wstring finalPath = UniquePath(JoinPath(ParentDir(part), finalName));
        const bool isMkv = ToLower(finalName).size() >= 4 && ToLower(finalName).substr(ToLower(finalName).size() - 4) == L".mkv";
        bool ok = false;
        if (isMkv) {
            ok = MoveFileExW(part.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
        } else if (FileSizeBytes(part) > 1024) {
            std::string err;
            ok = MediaRemuxer::Remux(part, finalPath, false, true, &err);
            if (ok) {
                DeleteFileW(part.c_str());
            } else {
                SR_WARN("recovery: remux of %s failed: %s", WideToUtf8(part).c_str(), err.c_str());
            }
        }
        if (ok) {
            ++recovered;
            SR_INFO("recovered incomplete recording: %s", WideToUtf8(finalPath).c_str());
        }
        if (onRecovered) onRecovered(ok ? finalPath : part, ok);
    }
    return recovered;
}

}  // namespace sr

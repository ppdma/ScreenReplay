#include "buffer/ReplayBuffer.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <limits>

namespace sr {

namespace {
constexpr uint32_t kDiskMagic = 0x4B505253;  // "SRPK"
constexpr uint64_t kSegmentRollBytes = 8ULL * 1024 * 1024;
constexpr uint64_t kSegmentHardMaxBytes = 48ULL * 1024 * 1024;
constexpr size_t kMaxPendingPackets = 4096;
constexpr size_t kDiskBatchPackets = 32;
constexpr size_t kDiskBatchBytes = 512 * 1024;
constexpr auto kSnapshotWriteWait = std::chrono::milliseconds(250);
constexpr int64_t kRetentionMarginUs = 3LL * 1000000;  // extra tail so a keyframe before the window is available

struct DiskPacketHeader {
    uint32_t magic;
    uint8_t track;
    uint8_t flags;
    uint16_t reserved;
    int64_t ptsUs;
    int64_t dtsUs;
    int64_t durationUs;
    int64_t wallUs;
    uint32_t size;
    uint32_t headerSize;
};
static_assert(sizeof(DiskPacketHeader) == 48, "disk packet header layout");

bool WriteAll(FILE* f, const void* data, size_t size) {
    return size == 0 || std::fwrite(data, 1, size, f) == size;
}
}  // namespace

struct DiskSegment {
    uint64_t id = 0;
    std::wstring path;
    FILE* writer = nullptr;
    HANDLE reader = INVALID_HANDLE_VALUE;
    uint64_t size = 0;

    ~DiskSegment() {
        if (writer) {
            std::fclose(writer);
            writer = nullptr;
        }
        if (reader != INVALID_HANDLE_VALUE) {
            CloseHandle(reader);
            reader = INVALID_HANDLE_VALUE;
        }
        if (!path.empty()) DeleteFileW(path.c_str());
    }
};

namespace {
bool CloseWriter(DiskSegment& segment) {
    if (!segment.writer) return true;
    FILE* writer = segment.writer;
    segment.writer = nullptr;
    return std::fclose(writer) == 0;
}

std::shared_ptr<DiskSegment> OpenSegment(const std::wstring& directory) {
    if (!EnsureDir(directory)) return {};
    static std::atomic_uint64_t nextId = 1;
    auto seg = std::make_shared<DiskSegment>();
    seg->id = nextId.fetch_add(1, std::memory_order_relaxed);
    seg->path = JoinPath(directory, FormatStrW(L"rb_%lu_%06llu.bin", GetCurrentProcessId(),
                                              static_cast<unsigned long long>(seg->id)));
    seg->writer = _wfsopen(seg->path.c_str(), L"w+b", _SH_DENYNO);
    if (!seg->writer) {
        SR_ERROR("replay: cannot create segment file: %s", WideToUtf8(seg->path).c_str());
        return {};
    }
    // Keep the file protected against stale-file cleanup while a snapshot holds it.
    seg->reader = CreateFileW(seg->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (seg->reader == INVALID_HANDLE_VALUE) {
        SR_ERROR("replay: cannot open segment reader: %lu", GetLastError());
        return {};
    }
    std::setvbuf(seg->writer, nullptr, _IOFBF, 256 * 1024);
    return seg;
}

StoredPacket PacketIndex(const Packet& p) {
    StoredPacket sp;
    sp.track = p.track;
    sp.flags = p.flags;
    sp.ptsUs = p.ptsUs;
    sp.dtsUs = p.dtsUs;
    sp.durationUs = p.durationUs;
    sp.wallUs = p.wallUs;
    sp.size = static_cast<uint32_t>(p.data.size());
    return sp;
}

bool WritePacket(const Packet& packet, const std::wstring& directory,
                 std::shared_ptr<DiskSegment>& current, StoredPacket& entry) {
    const uint64_t frameBytes = sizeof(DiskPacketHeader) + packet.data.size();
    if (current && current->size > 0) {
        const auto nextSize = current->size + frameBytes;
        if (nextSize > kSegmentHardMaxBytes || (packet.IsVideo() && packet.IsKeyframe() && nextSize > kSegmentRollBytes)) {
            if (!CloseWriter(*current)) return false;
            current.reset();
        }
    }
    if (!current) current = OpenSegment(directory);
    if (!current) return false;
    entry = PacketIndex(packet);
    DiskPacketHeader header{kDiskMagic, entry.track, entry.flags, 0, entry.ptsUs, entry.dtsUs,
                            entry.durationUs, entry.wallUs, entry.size, sizeof(DiskPacketHeader)};
    if (!WriteAll(current->writer, &header, sizeof(header)) ||
        !WriteAll(current->writer, packet.data.data(), packet.data.size())) return false;
    entry.offset = current->size + sizeof(header);
    entry.segment = current;
    current->size += frameBytes;
    return true;
}
}  // namespace

ReplayBuffer::ReplayBuffer(size_t diskQueueLimitBytes) : diskQueueLimitBytes_(diskQueueLimitBytes) {}

ReplayBuffer::~ReplayBuffer() {
    StopDiskWriter();
}

uint64_t ReplayBuffer::EstimateBytes(int videoBitrateMbps, int durationSec, int audioTracks, int audioKbps) {
    if (durationSec < 0) durationSec = 0;
    const double video = static_cast<double>(videoBitrateMbps) * 1000000.0 / 8.0 * durationSec * 1.08;  // + mux/container overhead
    const double audio = static_cast<double>(audioKbps) * 1000.0 / 8.0 * durationSec * std::max(0, audioTracks) * 1.12;
    return static_cast<uint64_t>(video + audio + 1024.0 * 1024.0);  // + packet/index overhead
}

ReplayStorageMode ReplayBuffer::ChooseMode(const std::string& requested, int videoBitrateMbps, int durationSec,
                                           int audioTracks, int audioKbps, int memoryLimitMB,
                                           uint64_t availableRamBytes, int ramPercentThreshold) {
    const std::string r = ToLowerAscii(requested);
    if (r == "ram") return ReplayStorageMode::Ram;
    if (r == "disk") return ReplayStorageMode::Disk;
    const uint64_t est = EstimateBytes(videoBitrateMbps, durationSec, audioTracks, audioKbps);
    uint64_t budgetByPercent = availableRamBytes / 100ULL * static_cast<uint64_t>(std::max(1, ramPercentThreshold));
    uint64_t budgetByLimit = static_cast<uint64_t>(std::max(1, memoryLimitMB)) * 1024ULL * 1024ULL;
    const uint64_t budget = std::min(budgetByPercent, budgetByLimit);
    return est <= budget ? ReplayStorageMode::Ram : ReplayStorageMode::Disk;
}

void ReplayBuffer::Configure(int64_t durationUs, ReplayStorageMode mode, const std::wstring& tempDir, int64_t maxBytes) {
    std::lock_guard lifecycle(lifecycleMu_);
    StopDiskWriter();
    std::deque<StoredPacket> retired;
    {
        std::lock_guard lk(mu_);
        ResetIndexLocked(retired);
        durationUs_ = std::max<int64_t>(durationUs, 1000000);
        mode_ = mode;
        maxBytes_ = maxBytes;
        tempDir_ = tempDir;
    }
    retired.clear();
    if (mode == ReplayStorageMode::Disk) {
        EnsureDir(tempDir);
        // Remove segment files left over from an earlier crash.
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = JoinPath(tempDir, L"rb_*.bin");
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    DeleteFileW(JoinPath(tempDir, fd.cFileName).c_str());
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    std::lock_guard lk(mu_);
    resetting_ = false;
    if (mode == ReplayStorageMode::Disk) {
        diskThread_ = std::thread([this, directory = tempDir] { DiskWriter(directory); });
        diskStop_ = false;
    }
}

void ReplayBuffer::Clear() {
    std::lock_guard lifecycle(lifecycleMu_);
    StopDiskWriter();
    std::deque<StoredPacket> retired;
    {
        std::lock_guard lk(mu_);
        ResetIndexLocked(retired);
        resetting_ = false;
        if (mode_ == ReplayStorageMode::Disk) {
            diskThread_ = std::thread([this, directory = tempDir_] { DiskWriter(directory); });
            diskStop_ = false;
        }
    }
}

void ReplayBuffer::ResetIndexLocked(std::deque<StoredPacket>& retired) {
    entries_.swap(retired);
    totalBytes_ = 0;
    hasData_ = false;
    newestPts_ = 0;
    newestSubmittedPts_ = 0;
    diskPendingBytes_ = 0;
    diskPendingPackets_ = 0;
    diskPeakPendingBytes_ = 0;
    diskSubmitted_ = 0;
    diskCompleted_ = 0;
    diskDroppedPackets_ = 0;
    diskWriteErrors_ = 0;
    diskNeedsKeyframe_ = false;
}

void ReplayBuffer::StopDiskWriter() {
    std::deque<PendingPacket> discarded;
    {
        std::lock_guard lk(mu_);
        resetting_ = true;
        diskStop_ = true;
        ++epoch_;
        diskQueue_.swap(discarded);
    }
    diskReady_.notify_one();
    diskCommitted_.notify_all();
    if (diskThread_.joinable()) diskThread_.join();
}

void ReplayBuffer::Push(Packet&& p) {
    Push(std::make_shared<Packet>(std::move(p)));
}

void ReplayBuffer::Push(std::shared_ptr<const Packet> pkt) {
    if (!pkt || pkt->data.empty()) return;
    RetiredSegments retired;
    std::unique_lock lk(mu_);
    if (resetting_) return;
    if (mode_ == ReplayStorageMode::Ram) {
        auto entry = PacketIndex(*pkt);
        entry.ram = std::move(pkt);
        AppendLocked(std::move(entry), retired);
        return;
    }
    const bool keyframe = pkt->IsVideo() && pkt->IsKeyframe();
    const auto bytes = pkt->data.capacity() + sizeof(Packet) + sizeof(PendingPacket);
    if (diskStop_ || (diskNeedsKeyframe_ && !keyframe) || diskPendingPackets_ >= kMaxPendingPackets ||
        bytes > diskQueueLimitBytes_ - diskPendingBytes_ || pkt->data.size() > kSegmentHardMaxBytes - sizeof(DiskPacketHeader)) {
        ++diskDroppedPackets_;
        diskNeedsKeyframe_ = true;
        return;
    }
    const auto pts = pkt->ptsUs;
    const bool wake = diskQueue_.empty();
    diskQueue_.push_back({std::move(pkt), bytes, diskNeedsKeyframe_});
    diskNeedsKeyframe_ = false;
    newestSubmittedPts_ = diskSubmitted_ ? std::max(newestSubmittedPts_, pts) : pts;
    ++diskSubmitted_;
    ++diskPendingPackets_;
    diskPendingBytes_ += bytes;
    diskPeakPendingBytes_ = std::max(diskPeakPendingBytes_, diskPendingBytes_);
    lk.unlock();
    if (wake) diskReady_.notify_one();
}

void ReplayBuffer::DiskWriter(std::wstring directory) {
    std::shared_ptr<DiskSegment> current;
    std::vector<PendingPacket> batch;
    std::vector<StoredPacket> written;
    batch.reserve(kDiskBatchPackets);
    written.reserve(kDiskBatchPackets);
    for (;;) {
        size_t bytes = 0;
        {
            std::unique_lock lk(mu_);
            diskReady_.wait(lk, [this] { return diskStop_ || !diskQueue_.empty(); });
            if (diskStop_) break;
            do {
                bytes += diskQueue_.front().bytes;
                batch.push_back(std::move(diskQueue_.front()));
                diskQueue_.pop_front();
            } while (!diskQueue_.empty() && batch.size() < kDiskBatchPackets && bytes < kDiskBatchBytes);
        }
        bool ok = true;
        for (const auto& job : batch) {
            StoredPacket entry;
            if (!WritePacket(*job.packet, directory, current, entry)) {
                ok = false;
                break;
            }
            written.push_back(std::move(entry));
        }
        if (ok) ok = std::fflush(current->writer) == 0;
        if (!ok) {
            SR_ERROR("replay: segment write or flush failed");
            if (current) CloseWriter(*current);
            current.reset();
        }

        const auto count = batch.size();
        std::array<bool, kDiskBatchPackets> discontinuities{};
        for (size_t i = 0; i < count; ++i) {
            discontinuities[i] = batch[i].discontinuity;
        }
        batch.clear();  // Release payloads before removing their charge from the byte budget.
        RetiredSegments retired;
        {
            std::lock_guard lk(mu_);
            if (diskStop_) break;
            diskPendingBytes_ -= bytes;
            diskPendingPackets_ -= count;
            diskCompleted_ += count;
            if (ok) {
                for (size_t i = 0; i < written.size(); ++i) {
                    if (discontinuities[i]) {
                        // Keep the old prefix available until the recovery keyframe is readable.
                        while (!entries_.empty()) PopFrontLocked(retired);
                        hasData_ = false;
                    }
                    AppendLocked(std::move(written[i]), retired);
                }
            } else {
                ++diskWriteErrors_;
                diskDroppedPackets_ += count + diskQueue_.size();
                diskQueue_.clear();
                diskCompleted_ = diskSubmitted_;
                diskPendingBytes_ = 0;
                diskPendingPackets_ = 0;
                diskNeedsKeyframe_ = true;
                newestSubmittedPts_ = hasData_ ? newestPts_ : 0;
            }
        }
        diskCommitted_.notify_all();
        written.clear();
    }
    if (current) CloseWriter(*current);
}

void ReplayBuffer::AppendLocked(StoredPacket entry, RetiredSegments& retired) {
    const int64_t pts = entry.ptsUs;
    const auto size = entry.size;
    entries_.push_back(std::move(entry));
    if (hasData_) {
        if (pts > newestPts_) newestPts_ = pts;
    } else {
        newestPts_ = pts;
        hasData_ = true;
    }
    totalBytes_ += static_cast<int64_t>(size);
    EvictLocked(newestPts_, retired);
}

void ReplayBuffer::PopFrontLocked(RetiredSegments& retired) {
    auto& entry = entries_.front();
    totalBytes_ -= static_cast<int64_t>(entry.size);
    // A segment destructor closes handles and deletes a file. Run it outside mu_.
    if (entry.segment && (retired.empty() || retired.back() != entry.segment))
        retired.push_back(std::move(entry.segment));
    entries_.pop_front();
}

void ReplayBuffer::EvictLocked(int64_t newestPts, RetiredSegments& retired) {
    const int64_t cutoff = newestPts - durationUs_ - kRetentionMarginUs;
    while (!entries_.empty()) {
        const StoredPacket& f = entries_.front();
        const bool tooOld = f.ptsUs < cutoff;
        const bool tooBig = maxBytes_ > 0 && totalBytes_ > maxBytes_ && entries_.size() > 1;
        if (!tooOld && !tooBig) break;
        PopFrontLocked(retired);
    }
    if (totalBytes_ < 0) totalBytes_ = 0;
    if (entries_.empty()) {
        totalBytes_ = 0;
        hasData_ = false;
    }
}

ReplaySnapshot ReplayBuffer::TakeSnapshot(int64_t windowUs, int64_t endPtsUs) {
    std::unique_lock lk(mu_);
    ReplaySnapshot snap;
    if (resetting_) return snap;
    if (mode_ == ReplayStorageMode::Disk && diskSubmitted_ != diskCompleted_) {
        const auto epoch = epoch_;
        const auto target = diskSubmitted_;
        const auto cutoff = newestSubmittedPts_;
        diskCommitted_.wait_for(lk, kSnapshotWriteWait, [this, epoch, target] {
            return epoch_ != epoch || diskCompleted_ >= target;
        });
        if (epoch_ != epoch) return snap;
        if (endPtsUs < 0 || endPtsUs > cutoff) endPtsUs = cutoff;
    }
    if (entries_.empty()) return snap;

    // Exclusive upper bound of entries to consider.
    size_t count = entries_.size();
    if (endPtsUs >= 0) {
        count = 0;
        for (size_t i = entries_.size(); i-- > 0;) {
            if (entries_[i].ptsUs <= endPtsUs) {
                count = i + 1;
                break;
            }
        }
        if (count == 0) return snap;
    }

    // Determine the effective end (newest video packet inside range, otherwise newest packet).
    int64_t endPts = std::numeric_limits<int64_t>::min();
    bool haveVideo = false;
    for (size_t i = 0; i < count; ++i) {
        const StoredPacket& e = entries_[i];
        if (e.IsVideo() && e.ptsUs > endPts) {
            endPts = e.ptsUs;
            haveVideo = true;
        }
    }
    if (!haveVideo) return snap;  // cannot build a valid video-only-start clip without a video keyframe
    if (endPtsUs >= 0 && endPts > endPtsUs) endPts = endPtsUs;
    const int64_t targetStart = endPts - std::max<int64_t>(windowUs, 0);

    // Find the newest keyframe at or before targetStart; if none, the earliest available keyframe.
    size_t keyIdx = entries_.size();
    size_t firstKeyIdx = entries_.size();
    for (size_t i = 0; i < count; ++i) {
        const StoredPacket& e = entries_[i];
        if (!e.IsVideo() || !e.IsKeyframe()) continue;
        if (firstKeyIdx == entries_.size()) firstKeyIdx = i;
        if (e.ptsUs <= targetStart) keyIdx = i;
    }
    if (keyIdx == entries_.size()) keyIdx = firstKeyIdx;
    if (keyIdx == entries_.size()) return snap;  // no keyframe in buffer

    const int64_t keyPts = entries_[keyIdx].ptsUs;
    snap.startPtsUs = keyPts;
    snap.endPtsUs = keyPts;
    for (size_t i = keyIdx; i < count; ++i) {
        const StoredPacket& e = entries_[i];
        if (e.ptsUs < keyPts) continue;
        if (endPtsUs >= 0 && e.ptsUs > endPtsUs) continue;
        snap.packets.push_back(e);
        snap.totalBytes += e.size;
        if (e.IsVideo()) ++snap.videoPackets;
        if (e.ptsUs > snap.endPtsUs) snap.endPtsUs = e.ptsUs;
    }
    return snap;
}

bool ReplayBuffer::ReadPacketData(const StoredPacket& p, std::vector<uint8_t>& out) {
    if (p.ram) {
        out = p.ram->data;
        return true;
    }
    if (!p.segment || p.segment->reader == INVALID_HANDLE_VALUE) return false;
    out.resize(p.size);
    if (p.size == 0) return true;
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(p.offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = static_cast<DWORD>(p.offset >> 32);
    DWORD got = 0;
    BOOL ok = ReadFile(p.segment->reader, out.data(), p.size, &got, &ov);
    if (!ok) {
        const DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) ok = GetOverlappedResult(p.segment->reader, &ov, &got, TRUE);
    }
    if (!ok || got != p.size) {
        SR_WARN("replay: segment read failed at offset %llu (err %lu)", static_cast<unsigned long long>(p.offset), GetLastError());
        out.clear();
        return false;
    }
    return true;
}

ReplayBufferStats ReplayBuffer::Stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    ReplayBufferStats st;
    st.mode = mode_;
    st.diskPendingBytes = diskPendingBytes_;
    st.diskPeakPendingBytes = diskPeakPendingBytes_;
    st.diskDroppedPackets = diskDroppedPackets_;
    st.diskWriteErrors = diskWriteErrors_;
    st.packets = entries_.size();
    st.bytes = totalBytes_ > 0 ? static_cast<size_t>(totalBytes_) : 0;
    if (!entries_.empty()) {
        int64_t mn = entries_.front().ptsUs, mx = entries_.front().ptsUs;
        for (const auto& e : entries_) {
            if (e.ptsUs < mn) mn = e.ptsUs;
            if (e.ptsUs > mx) mx = e.ptsUs;
            if (e.IsVideo() && e.IsKeyframe()) ++st.keyframes;
        }
        uint64_t lastId = 0;
        bool any = false;
        st.segments = 0;
        for (const auto& e : entries_) {
            if (e.segment && (!any || e.segment->id != lastId)) {
                lastId = e.segment->id;
                any = true;
                ++st.segments;
            }
        }
        st.spanUs = mx - mn;
    }
    return st;
}

int64_t ReplayBuffer::DurationUs() const {
    std::lock_guard<std::mutex> lk(mu_);
    return durationUs_;
}

void ReplayBuffer::SetDuration(int64_t durationUs) {
    RetiredSegments retired;
    std::lock_guard<std::mutex> lk(mu_);
    durationUs_ = std::max<int64_t>(durationUs, 1000000);
    if (hasData_) EvictLocked(newestPts_, retired);
}

void ReplayBuffer::SetLimits(int64_t maxBytes) {
    RetiredSegments retired;
    std::lock_guard<std::mutex> lk(mu_);
    maxBytes_ = maxBytes;
    if (hasData_) EvictLocked(newestPts_, retired);
}

int64_t ReplayBuffer::NewestPtsUs() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (mode_ == ReplayStorageMode::Disk && diskSubmitted_) return newestSubmittedPts_;
    return hasData_ ? newestPts_ : 0;
}

ReplayStorageMode ReplayBuffer::Mode() const {
    std::lock_guard<std::mutex> lk(mu_);
    return mode_;
}

}  // namespace sr

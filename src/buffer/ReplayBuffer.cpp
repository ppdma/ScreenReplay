#include "buffer/ReplayBuffer.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <limits>

namespace sr {

namespace {
constexpr uint32_t kDiskMagic = 0x4B505253;  // "SRPK"
constexpr uint64_t kSegmentRollBytes = 8ULL * 1024 * 1024;
constexpr uint64_t kSegmentHardMaxBytes = 48ULL * 1024 * 1024;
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

ReplayBuffer::ReplayBuffer() = default;
ReplayBuffer::~ReplayBuffer() {
    std::lock_guard<std::mutex> lk(mu_);
    entries_.clear();
    current_.reset();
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
    std::lock_guard<std::mutex> lk(mu_);
    CloseCurrentSegmentLocked();
    entries_.clear();
    totalBytes_ = 0;
    hasData_ = false;
    newestPts_ = 0;
    durationUs_ = std::max<int64_t>(durationUs, 1000000);
    mode_ = mode;
    maxBytes_ = maxBytes;
    tempDir_ = tempDir;
    if (mode_ == ReplayStorageMode::Disk) {
        EnsureDir(tempDir_);
        // Remove segment files left over from an earlier crash.
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = JoinPath(tempDir_, L"rb_*.bin");
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    DeleteFileW(JoinPath(tempDir_, fd.cFileName).c_str());
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
}

void ReplayBuffer::Clear() {
    std::lock_guard<std::mutex> lk(mu_);
    CloseCurrentSegmentLocked();
    entries_.clear();
    totalBytes_ = 0;
    hasData_ = false;
    newestPts_ = 0;
}

void ReplayBuffer::CloseCurrentSegmentLocked() {
    if (current_) {
        if (current_->writer) {
            std::fflush(current_->writer);
            std::fclose(current_->writer);
            current_->writer = nullptr;
        }
        current_.reset();
    }
}

void ReplayBuffer::RollSegmentLocked() {
    CloseCurrentSegmentLocked();
    EnsureDir(tempDir_);
    auto seg = std::make_shared<DiskSegment>();
    seg->id = nextSegmentId_++;
    seg->path = JoinPath(tempDir_, FormatStrW(L"rb_%06llu.bin", static_cast<unsigned long long>(seg->id)));
    seg->writer = _wfsopen(seg->path.c_str(), L"w+b", _SH_DENYNO);
    if (!seg->writer) {
        SR_ERROR("replay: cannot create segment file: %s", WideToUtf8(seg->path).c_str());
        return;
    }
    seg->reader = CreateFileW(seg->path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (seg->reader == INVALID_HANDLE_VALUE) {
        SR_ERROR("replay: cannot open segment reader: %lu", GetLastError());
        seg->writer = nullptr;  // destructor closes and deletes
        return;
    }
    // Small stdio buffer reduces syscalls; we flush on keyframes and before snapshots.
    std::setvbuf(seg->writer, nullptr, _IOFBF, 256 * 1024);
    current_ = std::move(seg);
}

void ReplayBuffer::Push(Packet&& p) {
    Push(std::make_shared<Packet>(std::move(p)));
}

void ReplayBuffer::Push(std::shared_ptr<const Packet> pkt) {
    if (!pkt || pkt->data.empty()) return;
    const Packet& p = *pkt;
    std::lock_guard<std::mutex> lk(mu_);

    StoredPacket sp;
    sp.track = p.track;
    sp.flags = p.flags;
    sp.ptsUs = p.ptsUs;
    sp.dtsUs = p.dtsUs;
    sp.durationUs = p.durationUs;
    sp.wallUs = p.wallUs;
    sp.size = static_cast<uint32_t>(p.data.size());

    if (mode_ == ReplayStorageMode::Ram) {
        sp.ram = std::move(pkt);  // shared, no payload copy
        entries_.push_back(std::move(sp));
    } else {
        if (!current_) {
            RollSegmentLocked();
            if (!current_) return;
        }
        DiskPacketHeader h{};
        h.magic = kDiskMagic;
        h.track = sp.track;
        h.flags = sp.flags;
        h.ptsUs = sp.ptsUs;
        h.dtsUs = sp.dtsUs;
        h.durationUs = sp.durationUs;
        h.wallUs = sp.wallUs;
        h.size = static_cast<uint32_t>(p.data.size());
        h.headerSize = sizeof(DiskPacketHeader);

        const uint64_t frameBytes = sizeof(h) + p.data.size();
        const bool rollAtKeyframe = sp.IsVideo() && sp.IsKeyframe() && (current_->size + frameBytes > kSegmentRollBytes);
        const bool hardLimit = current_->size + frameBytes > kSegmentHardMaxBytes;
        if (current_->size > 0 && (rollAtKeyframe || hardLimit)) {
            RollSegmentLocked();
            if (!current_) return;
        }
        const uint64_t payloadOffset = current_->size + sizeof(h);
        if (!WriteAll(current_->writer, &h, sizeof(h)) || !WriteAll(current_->writer, p.data.data(), p.data.size())) {
            SR_ERROR("replay: segment write failed");
            return;
        }
        sp.offset = payloadOffset;
        sp.segment = current_;
        current_->size += frameBytes;
        sp.size = static_cast<uint32_t>(p.data.size());
        entries_.push_back(std::move(sp));
        // Flush at keyframes so the on-disk data is always discoverable by readers.
        if (h.track == kTrackVideo && (h.flags & kPacketFlagKeyframe)) std::fflush(current_->writer);
    }

    const int64_t pts = entries_.back().ptsUs;
    if (hasData_) {
        if (pts > newestPts_) newestPts_ = pts;
    } else {
        newestPts_ = pts;
        hasData_ = true;
    }
    totalBytes_ += static_cast<int64_t>(entries_.back().size);
    EvictLocked(newestPts_);
}

void ReplayBuffer::EvictLocked(int64_t newestPts) {
    const int64_t cutoff = newestPts - durationUs_ - kRetentionMarginUs;
    while (!entries_.empty()) {
        const StoredPacket& f = entries_.front();
        const bool tooOld = f.ptsUs < cutoff;
        const bool tooBig = maxBytes_ > 0 && totalBytes_ > maxBytes_ && entries_.size() > 1;
        if (!tooOld && !tooBig) break;
        totalBytes_ -= static_cast<int64_t>(f.size);
        entries_.pop_front();
    }
    if (totalBytes_ < 0) totalBytes_ = 0;
    if (entries_.empty()) {
        totalBytes_ = 0;
        hasData_ = false;
    }
}

ReplaySnapshot ReplayBuffer::TakeSnapshot(int64_t windowUs, int64_t endPtsUs) {
    std::lock_guard<std::mutex> lk(mu_);
    ReplaySnapshot snap;
    if (entries_.empty()) return snap;
    if (mode_ == ReplayStorageMode::Disk && current_ && current_->writer) std::fflush(current_->writer);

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
    st.packets = entries_.size();
    st.bytes = totalBytes_ > 0 ? static_cast<size_t>(totalBytes_) : 0;
    if (!entries_.empty()) {
        int64_t mn = entries_.front().ptsUs, mx = entries_.front().ptsUs;
        for (const auto& e : entries_) {
            if (e.ptsUs < mn) mn = e.ptsUs;
            if (e.ptsUs > mx) mx = e.ptsUs;
            if (e.IsVideo() && e.IsKeyframe()) ++st.keyframes;
            if (e.segment) {
                // count distinct segments cheaply: segment ids strictly increase with arrival order
                if (st.segments == 0) ++st.segments;
            }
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
    std::lock_guard<std::mutex> lk(mu_);
    durationUs_ = std::max<int64_t>(durationUs, 1000000);
    if (hasData_) EvictLocked(newestPts_);
}

void ReplayBuffer::SetLimits(int64_t maxBytes) {
    std::lock_guard<std::mutex> lk(mu_);
    maxBytes_ = maxBytes;
    if (hasData_) EvictLocked(newestPts_);
}

int64_t ReplayBuffer::NewestPtsUs() const {
    std::lock_guard<std::mutex> lk(mu_);
    return hasData_ ? newestPts_ : 0;
}

ReplayStorageMode ReplayBuffer::Mode() const {
    std::lock_guard<std::mutex> lk(mu_);
    return mode_;
}

}  // namespace sr

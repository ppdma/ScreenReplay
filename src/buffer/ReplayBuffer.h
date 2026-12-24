// Circular buffer of already encoded packets (video + audio) for Instant Replay.
// Storage: a RAM ring of shared packets, or a ring of temporary SSD segment files with an in-memory index.
#pragma once

#include "media/Packet.h"

#include <cstdint>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sr {

enum class ReplayStorageMode { Ram, Disk };

struct DiskSegment;

struct StoredPacket {
    uint8_t track = 0;
    uint8_t flags = 0;
    int64_t ptsUs = 0;
    int64_t dtsUs = 0;
    int64_t durationUs = 0;
    int64_t wallUs = 0;
    uint32_t size = 0;
    std::shared_ptr<const Packet> ram;  // RAM mode
    std::shared_ptr<DiskSegment> segment;  // Disk mode
    uint64_t offset = 0;                // payload offset inside the segment file

    bool IsVideo() const { return track == kTrackVideo; }
    bool IsKeyframe() const { return (flags & kPacketFlagKeyframe) != 0; }
};

struct ReplaySnapshot {
    std::vector<StoredPacket> packets;
    int64_t startPtsUs = 0;
    int64_t endPtsUs = 0;
    uint64_t totalBytes = 0;
    int videoPackets = 0;
    bool valid() const { return !packets.empty(); }
};

struct ReplayBufferStats {
    size_t packets = 0;
    size_t bytes = 0;
    int64_t spanUs = 0;
    size_t keyframes = 0;
    size_t segments = 0;
    ReplayStorageMode mode = ReplayStorageMode::Ram;
    size_t diskPendingBytes = 0;
    size_t diskPeakPendingBytes = 0;
    uint64_t diskDroppedPackets = 0;
    uint64_t diskWriteErrors = 0;
};

class ReplayBuffer {
public:
    explicit ReplayBuffer(size_t diskQueueLimitBytes = 16ULL * 1024 * 1024);
    ~ReplayBuffer();
    ReplayBuffer(const ReplayBuffer&) = delete;
    ReplayBuffer& operator=(const ReplayBuffer&) = delete;

    // estimated bytes for a recording of durationSec at the given video bitrate and audio track count.
    static uint64_t EstimateBytes(int videoBitrateMbps, int durationSec, int audioTracks, int audioKbps);
    // Automatic mode selection based on available RAM and limits.
    static ReplayStorageMode ChooseMode(const std::string& requested, int videoBitrateMbps, int durationSec,
                                        int audioTracks, int audioKbps, int memoryLimitMB,
                                        uint64_t availableRamBytes, int ramPercentThreshold);

    // (Re)configure. Clears all existing data. Thread-safe.
    void Configure(int64_t durationUs, ReplayStorageMode mode, const std::wstring& tempDir, int64_t maxBytes = 0);
    void Clear();

    // Append a packet. Evicts outdated data; never grows unbounded.
    // The shared_ptr overload stores the packet in RAM mode without copying its payload;
    // the same packet may be shared with the recording session.
    void Push(std::shared_ptr<const Packet> p);
    void Push(Packet&& p);

    // Select keyframe-aligned packets for the last windowUs ending at endPtsUs (<0 = newest).
    // Shares payloads. In disk mode waits briefly for the current queue watermark, then uses
    // only committed packets. Keeps their segments alive while the snapshot exists.
    ReplaySnapshot TakeSnapshot(int64_t windowUs, int64_t endPtsUs = -1);

    // Materializes the payload of a stored packet (copy for RAM, positional read for disk).
    static bool ReadPacketData(const StoredPacket& p, std::vector<uint8_t>& out);

    ReplayBufferStats Stats() const;
    int64_t DurationUs() const;
    // Updates the retention duration without discarding buffered data (used when the user changes
    // the replay length while the buffer is running).
    void SetDuration(int64_t durationUs);
    // Updates the RAM byte limit without discarding data (0 = unlimited).
    void SetLimits(int64_t maxBytes);
    // Newest accepted PTS, including pending disk writes (0 when empty).
    int64_t NewestPtsUs() const;
    ReplayStorageMode Mode() const;

private:
    struct PendingPacket {
        std::shared_ptr<const Packet> packet;
        size_t bytes;
        bool discontinuity;
    };
    using RetiredSegments = std::vector<std::shared_ptr<DiskSegment>>;
    void PopFrontLocked(RetiredSegments& retired);
    void AppendLocked(StoredPacket packet, RetiredSegments& retired);
    void EvictLocked(int64_t newestPts, RetiredSegments& retired);
    void StopDiskWriter();
    void ResetIndexLocked(std::deque<StoredPacket>& retired);
    void DiskWriter(std::wstring directory);

    std::mutex lifecycleMu_;
    mutable std::mutex mu_;
    std::condition_variable diskReady_;
    std::condition_variable diskCommitted_;
    std::deque<StoredPacket> entries_;
    int64_t durationUs_ = 300LL * 1000000;
    int64_t maxBytes_ = 0;
    int64_t totalBytes_ = 0;
    int64_t newestPts_ = 0;
    bool hasData_ = false;
    ReplayStorageMode mode_ = ReplayStorageMode::Ram;
    std::wstring tempDir_;
    const size_t diskQueueLimitBytes_;
    std::thread diskThread_;
    std::deque<PendingPacket> diskQueue_;
    size_t diskPendingBytes_ = 0;
    size_t diskPendingPackets_ = 0;
    size_t diskPeakPendingBytes_ = 0;
    uint64_t diskSubmitted_ = 0;
    uint64_t diskCompleted_ = 0;
    uint64_t diskDroppedPackets_ = 0;
    uint64_t diskWriteErrors_ = 0;
    uint64_t epoch_ = 0;
    int64_t newestSubmittedPts_ = 0;
    bool diskStop_ = false;
    bool resetting_ = false;
    bool diskNeedsKeyframe_ = false;
};

}  // namespace sr

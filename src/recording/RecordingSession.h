// One recording file (or a series of split files): asynchronous writer thread with bounded queue,
// crash-resilient live container, lossless finalization and keyframe-aligned splitting.
#pragma once

#include "media/MediaTypes.h"
#include "media/Packet.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sr {

struct RecordingSessionConfig {
    std::wstring directory;
    std::wstring baseName;      // file name without extension
    bool mkv = false;
    int64_t splitSeconds = 0;   // 0 = no splitting
    VideoStreamInfo video;      // extradata is taken from the first keyframe
    std::vector<AudioStreamConfig> audio;
};

struct RecordingSessionStats {
    bool active = false;
    size_t queueDepth = 0;
    size_t pendingBytes = 0;      // Includes the packet being written.
    size_t peakPendingBytes = 0;
    uint64_t bytesEnqueued = 0;
    uint64_t bytesWritten = 0;
    uint64_t droppedPackets = 0;
    uint64_t droppedFrames = 0;
    uint64_t writeErrors = 0;
    int partsFinalized = 0;
};

class RecordingSession {
public:
    // Called from the writer thread whenever a part is finalized (ok=false: message explains what was kept).
    using FinalizedCallback = std::function<void(const std::wstring& path, bool ok, const std::wstring& message)>;

    explicit RecordingSession(size_t maxQueuePackets = 1024, size_t maxQueueBytes = 64ULL * 1024 * 1024);
    ~RecordingSession();
    RecordingSession(const RecordingSession&) = delete;
    RecordingSession& operator=(const RecordingSession&) = delete;

    bool Start(const RecordingSessionConfig& cfg, FinalizedCallback onFinalized, std::string* err = nullptr);
    // The shared_ptr overload lets the replay buffer and the recording queue share one encoded packet.
    void Enqueue(std::shared_ptr<const Packet> p);
    void Enqueue(Packet&& p);
    void Stop();
    bool IsActive() const;
    RecordingSessionStats Stats() const;
    std::wstring CurrentFinalPath() const;

    // Recovers leftover .srpart.* files (after a crash). Returns the number of recovered files.
    static int RecoverIncompleteFiles(const std::wstring& directory, const std::function<void(const std::wstring& path, bool ok)>& onRecovered = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

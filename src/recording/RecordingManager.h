// Recording manager: orchestrates the video pipeline, instant replay buffer, recording sessions,
// asynchronous replay saving and settings application. Fully independent from the UI.
#pragma once

#include "buffer/ReplayBuffer.h"
#include "common/Settings.h"
#include "hardware/HardwareDetector.h"
#include "media/MediaTypes.h"
#include "recording/VideoPipeline.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace sr {

struct RecordingState {
    bool recording = false;
    bool replayEnabled = false;
    bool pipelineRunning = false;
    bool audioRunning = false;
    bool micMuted = false;
    bool pttActive = false;
    bool replaySaveBusy = false;
    double recordingSec = 0.0;

    // Replay buffer.
    ReplayStorageMode replayMode = ReplayStorageMode::Ram;
    int64_t replayDurationUs = 0;
    int64_t replaySpanUs = 0;
    uint64_t replayBytes = 0;
    size_t replayPackets = 0;
    size_t replayKeyframes = 0;
    size_t replaySegments = 0;

    // Pipeline.
    double encodeFps = 0.0;
    double bitrateKbps = 0.0;
    int64_t droppedFrames = 0;
    int64_t encodedFrames = 0;
    int encWidth = 0, encHeight = 0;
    int srcWidth = 0, srcHeight = 0;
    std::string codecName;
    int avgQp = 0;               // last reported NVENC average QP
    int adaptiveLevel = 0;       // 0 = configured preset, >0 = accelerated due to dropped frames
    std::string activePreset;    // preset currently used by the encoder chain
    double encodeLatencyMs = 0.0;
    AudioEngine::Stats audio;
    std::wstring lastError;

    // Recording session.
    uint64_t recordingBytes = 0;
    uint64_t recordingDropped = 0;
    std::wstring recordingFile;

    int savesOk = 0;
    int savesFailed = 0;
    std::wstring lastReplayFile;
    std::wstring lastRecordingFile;
};

struct ReplaySaveRequest {
    int windowSeconds = -1;   // -1 = configured replay duration
    std::wstring tag;         // file name tag, e.g. "Replay" or a trigger name
};

class RecordingManager {
public:
    // Invoked from worker threads; marshal to the UI thread before touching windows.
    std::function<void(const std::wstring& path, bool ok, const std::wstring& message)> OnReplaySaved;
    std::function<void(const std::wstring& path, bool ok, const std::wstring& message)> OnRecordingFinalized;

    RecordingManager();
    ~RecordingManager();

    void Initialize(SettingsManager* settings);
    void Shutdown();

    void ApplySettings(const Settings& s);

    bool StartRecording(std::string* err = nullptr);
    void StopRecording();
    bool IsRecording() const;
    void SetReplayEnabled(bool enabled);
    bool IsReplayEnabled() const;

    // Instant replay save (asynchronous). Captures the buffer snapshot when the job runs (now or after a delay).
    void SaveReplay(const ReplaySaveRequest& req);
    // Trigger save: keeps preSeconds before the event and waits postSeconds after it.
    void SaveReplayWithPostWindow(int preSeconds, int postSeconds, const std::wstring& tag);
    // Synchronous save of the last windowSeconds (or the replay duration); used by CLI/tests.
    bool SaveReplaySync(const ReplaySaveRequest& req, std::wstring* outPath = nullptr, std::wstring* err = nullptr);

    // Audio level notifications for the UI meters and audio triggers (called from the audio thread).
    std::function<void(int trackId, float db)> OnAudioLevel;

    void SetMicMuted(bool muted);
    bool IsMicMuted() const;
    void SetPushToTalkActive(bool active);
    void SetPushToTalkDown(bool down);
    bool IsPushToTalkDown() const;

    RecordingState GetState() const;
    int64_t RecordingElapsedUs() const;
    const HardwareInfo& Hardware() const;
    bool IsPipelineRunning() const;

    static std::wstring DetectGame();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

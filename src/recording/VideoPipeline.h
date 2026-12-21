// Video pipeline: DXGI capture -> GPU cursor overlay -> GPU BGRA->NV12 conversion -> NVENC -> packets.
// One dedicated capture/encode thread; CFR pacing with duplicate frames; automatic recovery.
#pragma once

#include "audio/AudioEngine.h"
#include "encoder/NvEncoder.h"
#include "media/MediaTypes.h"
#include "media/Packet.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace sr {

struct VideoPipelineConfig {
    int monitorIndex = 0;
    bool windowCapture = false;     // Windows Graphics Capture (window mode)
    int64_t windowHandle = 0;       // HWND value for window capture
    bool captureCursor = true;
    VideoCodec codec = VideoCodec::H264;
    int width = 1920;
    int height = 1080;
    bool sourceResolution = false;
    int fps = 60;
    int bitrateKbps = 20000;
    RateControlMode rc = RateControlMode::Cbr;
    int cqp = 22;
    int keyframeIntervalSec = 2;
    std::string preset = "P4";
    bool lookahead = false;
    bool gpuScaling = true;
    bool adaptive = false;  // automatically use a faster NVENC preset while frames are being dropped
    AudioEngineConfig audio;
};

// Returns the NVENC preset name for the given base preset moved `fasterSteps` steps towards P1
// (P1 = fastest, P7 = best quality).
std::string AdaptivePresetName(const std::string& basePreset, int fasterSteps);

struct PipelineStats {
    bool running = false;
    bool audioRunning = false;
    bool haveVideoStream = false;
    double encodeFps = 0.0;
    double bitrateKbps = 0.0;
    int64_t encodedFrames = 0;
    int64_t droppedFrames = 0;
    int srcWidth = 0;
    int srcHeight = 0;
    int encWidth = 0;
    int encHeight = 0;
    int avgQp = 0;              // last reported NVENC frame average QP
    int adaptiveLevel = 0;      // 0 = base preset, >0 = accelerated this many steps
    std::string activePreset;   // preset actually used by the running encoder chain
    double encodeLatencyMs = 0.0;  // average cursor overlay + GPU conversion + NVENC time per frame (1 s window)
    std::wstring lastError;
    AudioEngine::Stats audio;
};

class VideoPipeline {
public:
    // Packets are pooled (shared_ptr) so video and audio sinks share the encoded payload without copies.
    using PacketCallback = std::function<void(std::shared_ptr<Packet>)>;

    VideoPipeline();
    ~VideoPipeline();
    VideoPipeline(const VideoPipeline&) = delete;
    VideoPipeline& operator=(const VideoPipeline&) = delete;

    bool Start(const VideoPipelineConfig& cfg, PacketCallback onPacket, std::string* err = nullptr);
    void Stop();
    bool IsRunning() const;

    PipelineStats Stats() const;
    // Stream description of the currently encoded video. extradata is filled after the first keyframe.
    VideoStreamInfo StreamInfo() const;
    // Triggers an IDR on the next encoded frame (used when attaching a recording to a running replay pipeline).
    void RequestKeyframe();

    AudioEngine& Audio();
    const AudioEngine& Audio() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

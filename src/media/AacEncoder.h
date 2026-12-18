// AAC-LC encoder (FFmpeg libavcodec native encoder) used for system / microphone / application audio tracks.
#pragma once

#include "media/Packet.h"

#include <cstdint>
#include <functional>
#include <string>
#include <memory>

namespace sr {

class AacEncoder {
public:
    using PacketCallback = std::function<void(Packet&&)>;

    AacEncoder();
    ~AacEncoder();
    AacEncoder(const AacEncoder&) = delete;
    AacEncoder& operator=(const AacEncoder&) = delete;

    // Always encodes stereo (2 channels). Mono sources must be duplicated by the caller.
    bool Open(int sampleRate, int bitrateKbps, std::string* err = nullptr);
    void Close();

    // Interleaved stereo float samples. startPtsUs is the absolute timeline position of the first sample.
    // Discontinuities (mute, device change, silence gaps) are allowed: pending partial frames are padded.
    void EncodeInterleaved(const float* samples, int frames, int64_t startPtsUs, const PacketCallback& cb);
    // Pads and emits the last partial frame and drains the encoder.
    void Flush(const PacketCallback& cb);

    void SetTrackId(uint8_t trackId) { trackId_ = trackId; }
    int SampleRate() const { return sampleRate_; }
    bool IsOpen() const { return open_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int sampleRate_ = 48000;
    uint8_t trackId_ = kTrackSystemAudio;
    bool open_ = false;
};

}  // namespace sr

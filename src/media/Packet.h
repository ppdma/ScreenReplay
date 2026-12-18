// Encoded media packet shared between the encoder, replay buffer and muxers.
#pragma once

#include <cstdint>
#include <vector>

namespace sr {

constexpr uint8_t kTrackVideo = 0;
constexpr uint8_t kTrackSystemAudio = 1;
constexpr uint8_t kTrackMicAudio = 2;
constexpr uint8_t kTrackAppAudio = 3;

constexpr uint8_t kPacketFlagKeyframe = 0x01;

struct Packet {
    uint8_t track = kTrackVideo;
    uint8_t flags = 0;
    uint16_t reserved = 0;
    int64_t ptsUs = 0;
    int64_t dtsUs = 0;
    int64_t durationUs = 0;
    int64_t wallUs = 0;  // wall clock (NowUs) when the packet was produced
    std::vector<uint8_t> data;

    bool IsVideo() const { return track == kTrackVideo; }
    bool IsKeyframe() const { return (flags & kPacketFlagKeyframe) != 0; }
};

}  // namespace sr

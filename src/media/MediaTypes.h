// Media stream descriptions, AAC config helpers and Annex-B bitstream utilities.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sr {

enum class VideoCodec { H264 = 0, Hevc = 1, Av1 = 2 };

const char* VideoCodecName(VideoCodec c);
std::string VideoCodecDisplayName(VideoCodec c);
bool VideoCodecFromString(const std::string& s, VideoCodec& out);

struct VideoStreamInfo {
    VideoCodec codec = VideoCodec::H264;
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int bitrateKbps = 20000;
    std::vector<uint8_t> extradata;  // Annex-B parameter sets (H.264/HEVC) or AV1 sequence header OBU
};

struct AudioStreamConfig {
    int trackId = 1;  // kTrackSystemAudio / kTrackMicAudio / kTrackAppAudio
    int sampleRate = 48000;
    int channels = 2;
    int bitrateKbps = 192;
    std::vector<uint8_t> extradata;  // AudioSpecificConfig
};

// AudioSpecificConfig (AAC-LC) for MP4/MKV.
std::vector<uint8_t> BuildAacAudioSpecificConfig(int sampleRate, int channels);

// Splits an Annex-B buffer into NAL units (without start codes).
std::vector<std::vector<uint8_t>> SplitAnnexB(const uint8_t* data, size_t size);

// Extracts SPS/PPS(/VPS) from an Annex-B keyframe (H.264/HEVC) or the sequence header OBU (AV1).
std::vector<uint8_t> ExtractParameterSets(VideoCodec codec, const uint8_t* data, size_t size);

// True when the buffer looks like an Annex-B access unit (starts with 00 00 01 or 00 00 00 01).
bool LooksLikeAnnexB(const uint8_t* data, size_t size);

// Peak/RMS helpers for audio triggers and UI level meters (interleaved stereo float in [-1, 1]).
float ComputeRmsDbfs(const float* interleaved, size_t frames, int channels);

}  // namespace sr

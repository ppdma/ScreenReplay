#include "media/MediaTypes.h"

#include "common/Common.h"

#include <algorithm>
#include <cmath>

namespace sr {

const char* VideoCodecName(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return "h264";
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::Av1: return "av1";
    }
    return "h264";
}

std::string VideoCodecDisplayName(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return "H.264 (AVC)";
        case VideoCodec::Hevc: return "H.265 (HEVC)";
        case VideoCodec::Av1: return "AV1";
    }
    return "H.264";
}

bool VideoCodecFromString(const std::string& s, VideoCodec& out) {
    const std::string t = ToLowerAscii(s);
    if (t == "h264" || t == "avc") { out = VideoCodec::H264; return true; }
    if (t == "hevc" || t == "h265" || t == "h.265") { out = VideoCodec::Hevc; return true; }
    if (t == "av1") { out = VideoCodec::Av1; return true; }
    return false;
}

std::vector<uint8_t> BuildAacAudioSpecificConfig(int sampleRate, int channels) {
    static const int kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    int freqIdx = -1;
    for (int i = 0; i < static_cast<int>(sizeof(kRates) / sizeof(kRates[0])); ++i) {
        if (kRates[i] == sampleRate) { freqIdx = i; break; }
    }
    const int chanCfg = std::clamp(channels, 1, 7);
    struct BitWriter {
        std::vector<uint8_t> bytes;
        int bitPos = 0;
        void Put(uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                if (bitPos == 0) bytes.push_back(0);
                if ((v >> i) & 1u) bytes.back() |= static_cast<uint8_t>(1u << (7 - bitPos));
                bitPos = (bitPos + 1) & 7;
            }
        }
    } bw;
    bw.Put(2, 5);  // AAC-LC (object type 2)
    if (freqIdx >= 0) {
        bw.Put(static_cast<uint32_t>(freqIdx), 4);
    } else {
        bw.Put(15, 4);
        bw.Put(static_cast<uint32_t>(sampleRate), 24);
    }
    bw.Put(static_cast<uint32_t>(chanCfg), 4);
    bw.Put(0, 3);  // GASpecificConfig: frameLengthFlag=0, dependsOnCoreCoder=0, extensionFlag=0
    return bw.bytes;
}

bool LooksLikeAnnexB(const uint8_t* data, size_t size) {
    if (size < 3) return false;
    if (data[0] == 0 && data[1] == 0 && data[2] == 1) return true;
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1) return true;
    return false;
}

std::vector<std::vector<uint8_t>> SplitAnnexB(const uint8_t* data, size_t size) {
    std::vector<std::vector<uint8_t>> nals;
    if (!data || size < 3) return nals;
    size_t i = 0;
    auto findStart = [&](size_t from) -> size_t {
        for (size_t p = from; p + 2 < size; ++p) {
            if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) return p;
        }
        return size;
    };
    // Move to the first start code.
    size_t start = findStart(0);
    while (start < size) {
        size_t nalBegin = start + 3;
        size_t next = findStart(nalBegin);
        size_t nalEnd = next;
        if (nalEnd > nalBegin && data[nalEnd - 1] == 0) --nalEnd;  // 4-byte start code leaves a trailing zero
        if (nalEnd > nalBegin) nals.emplace_back(data + nalBegin, data + nalEnd);
        start = next;
    }
    return nals;
}

namespace {
void AppendAnnexB(std::vector<uint8_t>& out, const std::vector<uint8_t>& nal) {
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(1);
    out.insert(out.end(), nal.begin(), nal.end());
}

// Reads a LEB128 value for OBU sizes. Returns false on malformed data.
bool ReadLeb128(const uint8_t* data, size_t size, size_t& pos, uint64_t& value) {
    value = 0;
    for (int i = 0; i < 8; ++i) {
        if (pos >= size) return false;
        const uint8_t b = data[pos++];
        value |= static_cast<uint64_t>(b & 0x7F) << (7 * i);
        if ((b & 0x80) == 0) return true;
    }
    return false;
}
}  // namespace

std::vector<uint8_t> ExtractParameterSets(VideoCodec codec, const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    if (!data || size == 0) return out;
    if (codec == VideoCodec::Av1) {
        // OBU stream: find the sequence header OBU (type 1) and keep it (with size field).
        size_t pos = 0;
        while (pos + 2 <= size) {
            const size_t obuStart = pos;
            const uint8_t hdr = data[pos++];
            const int type = (hdr >> 3) & 0x0F;
            const bool hasExt = (hdr & 0x04) != 0;
            const bool hasSize = (hdr & 0x02) != 0;
            if (hasExt) pos += 1;
            uint64_t obuSize = size - pos;
            if (hasSize) {
                if (!ReadLeb128(data, size, pos, obuSize)) break;
            }
            if (pos + obuSize > size) break;
            if (type == 1) {  // OBU_SEQUENCE_HEADER
                out.assign(data + obuStart, data + pos + static_cast<size_t>(obuSize));
                return out;
            }
            pos += static_cast<size_t>(obuSize);
        }
        return out;
    }
    const auto nals = SplitAnnexB(data, size);
    for (const auto& nal : nals) {
        if (nal.empty()) continue;
        if (codec == VideoCodec::H264) {
            const int type = nal[0] & 0x1F;
            if (type == 7 || type == 8) AppendAnnexB(out, nal);
        } else {
            const int type = (nal[0] >> 1) & 0x3F;
            if (type == 32 || type == 33 || type == 34) AppendAnnexB(out, nal);
        }
    }
    return out;
}

float ComputeRmsDbfs(const float* interleaved, size_t frames, int channels) {
    if (!interleaved || frames == 0 || channels <= 0) return -120.0f;
    double sum = 0.0;
    const size_t n = frames * static_cast<size_t>(channels);
    for (size_t i = 0; i < n; ++i) {
        const double v = interleaved[i];
        sum += v * v;
    }
    const double rms = std::sqrt(sum / static_cast<double>(n));
    if (rms < 1e-7) return -120.0f;
    return static_cast<float>(20.0 * std::log10(rms));
}

}  // namespace sr

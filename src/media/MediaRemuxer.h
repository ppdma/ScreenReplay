// FFmpeg-based utilities: lossless remux (finalize / crash recovery), keyframe-accurate lossless trim,
// media probing and thumbnail extraction.
#pragma once

#include <cstdint>
#include <string>

namespace sr {

class MediaRemuxer {
public:
    struct MediaInfo {
        double durationSec = 0.0;
        int width = 0;
        int height = 0;
        double fps = 0.0;
        std::string videoCodec;
        int audioTracks = 0;
        int64_t bitrateKbps = 0;
        int64_t sizeBytes = 0;
    };

    // Rewrites the container of an already encoded file without re-encoding.
    static bool Remux(const std::wstring& inPath, const std::wstring& outPath, bool outMkv, bool faststart, std::string* err = nullptr);

    // Lossless trim between startSec and endSec (both are snapped to available keyframes / audio packets).
    // endSec <= 0 means "until the end".
    static bool Trim(const std::wstring& inPath, const std::wstring& outPath, double startSec, double endSec, bool outMkv, std::string* err = nullptr);

    static bool Probe(const std::wstring& inPath, MediaInfo& info, std::string* err = nullptr);
    static double DurationSec(const std::wstring& inPath);

    // Decodes a frame near atSec and writes a 24-bit BMP thumbnail (not wider than maxWidth).
    static bool ExtractThumbnail(const std::wstring& inPath, const std::wstring& outBmp, int maxWidth, double atSec, std::string* err = nullptr);
};

}  // namespace sr

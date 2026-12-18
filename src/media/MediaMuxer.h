// FFmpeg-based container muxer (MP4 / MKV). Writes already encoded NVENC and AAC packets without re-encoding.
#pragma once

#include "media/MediaTypes.h"
#include "media/Packet.h"

#include <memory>
#include <string>
#include <vector>

namespace sr {

struct MediaMuxerConfig {
    std::wstring path;
    bool mkv = false;
    bool fragmented = false;  // MP4: fragmented (crash-resilient live file)
    bool faststart = false;   // MP4: moov at the beginning (final files)
    VideoStreamInfo video;    // video.width == 0 => audio-only file
    std::vector<AudioStreamConfig> audio;
};

class MediaMuxer {
public:
    MediaMuxer();
    ~MediaMuxer();
    MediaMuxer(const MediaMuxer&) = delete;
    MediaMuxer& operator=(const MediaMuxer&) = delete;

    bool Open(const MediaMuxerConfig& cfg, std::string* err = nullptr);
    bool Write(const Packet& p, std::string* err = nullptr);
    bool Finish(std::string* err = nullptr);
    void Abort();

    bool IsOpen() const;
    bool HasVideo() const;
    int AudioTrackCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Initializes FFmpeg logging once (quiet by default, errors forwarded to the ScreenReplay log).
void MediaInit();

}  // namespace sr

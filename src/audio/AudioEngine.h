// WASAPI audio capture: system loopback, microphone, optional per-application loopback (Windows 10 2004+).
// Resamples everything to 48 kHz stereo float, encodes AAC-LC per track and delivers timestamped packets.
#pragma once

#include "media/Packet.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sr {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
    bool isCapture = true;
};

std::vector<AudioDeviceInfo> EnumerateAudioDevices();
// Resolves a process id by executable name (e.g. "chrome.exe"). Returns 0 when not found.
unsigned long FindProcessIdByExeName(const std::string& exeName);

struct AudioEngineConfig {
    bool systemEnabled = true;
    float systemGain = 1.0f;
    bool micEnabled = false;
    float micGain = 1.0f;
    std::wstring micDeviceId;         // empty = default capture endpoint
    bool appEnabled = false;          // per-process loopback
    std::wstring appProcessName;      // e.g. "chrome.exe"
    unsigned long appPid = 0;
    float appGain = 1.0f;
    int aacBitrateKbps = 192;
    bool pushToTalk = false;
    bool micMuted = false;

    bool AnyEnabled() const { return systemEnabled || micEnabled || appEnabled; }
    int TrackCount() const { return (systemEnabled ? 1 : 0) + (micEnabled ? 1 : 0) + (appEnabled ? 1 : 0); }
};

class AudioEngine {
public:
    using PacketCallback = std::function<void(Packet&&)>;

    struct Stats {
        bool running = false;
        bool systemActive = false;
        bool micActive = false;
        bool appActive = false;
        bool micGated = false;
        float systemDb = -120.0f;
        float micDb = -120.0f;
        float appDb = -120.0f;
        uint32_t restarts = 0;
        std::wstring lastError;
    };

    AudioEngine();
    ~AudioEngine();
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    // Starts the audio thread. timelineOriginUs is the QPC time (NowUs) that corresponds to PTS 0.
    // Returns false only if the thread could not be started; individual source errors are reported via Stats.
    bool Start(const AudioEngineConfig& cfg, int64_t timelineOriginUs, PacketCallback onPacket, std::string* err = nullptr);
    void Stop();
    bool IsRunning() const;

    void SetMicState(bool muted, bool pushToTalk, bool pttDown);
    // Called from the audio thread for every processed buffer: trackId (1=system, 2=mic, 3=app), level in dBFS.
    void SetLevelCallback(std::function<void(int trackId, float db)> cb);
    Stats GetStats() const;
    AudioEngineConfig Config() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sr

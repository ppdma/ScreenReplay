// NVIDIA NVENC hardware encoder wrapper (dynamically loads nvEncodeAPI64.dll, DirectX 11 zero-copy input).
#pragma once

#include "media/Packet.h"
#include "media/MediaTypes.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace sr {

struct NvencInfo {
    bool available = false;
    bool h264 = false;
    bool hevc = false;
    bool av1 = false;
    int apiMajor = 0;
    int apiMinor = 0;
    std::string gpuName;
    std::string error;
};

enum class RateControlMode { Cbr, Vbr, Cqp };

struct NvencConfig {
    VideoCodec codec = VideoCodec::H264;
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int bitrateKbps = 20000;
    RateControlMode rc = RateControlMode::Cbr;
    int cqp = 22;
    int gopLength = 120;         // frames between IDR frames
    std::string preset = "P4";   // P1 (fastest) .. P7 (best quality)
    bool lookahead = false;
};

class NvEncoder {
public:
    struct Stats {
        double fps = 0.0;
        double bitrateKbps = 0.0;
        int avgQp = 0;
    };

    NvEncoder();
    ~NvEncoder();
    NvEncoder(const NvEncoder&) = delete;
    NvEncoder& operator=(const NvEncoder&) = delete;

    // Queries NVENC availability and codec support (creates a temporary D3D11 device).
    static NvencInfo Probe();

    bool Open(ID3D11Device* device, const NvencConfig& cfg, std::string* err = nullptr);
    void Close();
    bool IsOpen() const;

    // Registers a D3D11 NV12 texture (created by GpuConverter) as a zero-copy encoder input.
    int RegisterInputTexture(ID3D11Texture2D* tex, std::string* err = nullptr);

    // Encodes one frame from the registered input. The caller must ensure the GPU has finished writing
    // the texture (this function flushes the immediate context before submitting to NVENC).
    bool Encode(int inputIndex, int64_t ptsUs, int64_t wallUs, bool forceKeyframe, Packet& out, std::string* err = nullptr);

    Stats GetStats() const;
    const NvencConfig& Config() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

std::string RateControlToString(RateControlMode rc);
RateControlMode RateControlFromString(const std::string& s);

}  // namespace sr

// GPU-side frame conversion: BGRA (or 10-bit RGB) -> NV12 with hardware scaling via D3D11 VideoProcessor.
// Keeps frames on the GPU so NVENC reads them without a copy through system memory.
#pragma once

#include "common/Common.h"

#include <d3d11.h>

#include <memory>
#include <string>

namespace sr {

class GpuConverter {
public:
    static constexpr int kPoolSize = 4;

    GpuConverter();
    ~GpuConverter();
    GpuConverter(const GpuConverter&) = delete;
    GpuConverter& operator=(const GpuConverter&) = delete;

    bool Open(ID3D11Device* device, int srcWidth, int srcHeight, int dstWidth, int dstHeight, DXGI_FORMAT srcFormat, std::string* err = nullptr);
    void Close();
    bool IsOpen() const;

    // Converts/scales the source into the next NV12 texture of the pool. Returns the pool index or -1.
    int Convert(ID3D11Texture2D* sourceTexture, std::string* err = nullptr);
    ID3D11Texture2D* PoolTexture(int index) const;
    int DstWidth() const { return dstW_; }
    int DstHeight() const { return dstH_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int dstW_ = 0;
    int dstH_ = 0;
};

}  // namespace sr

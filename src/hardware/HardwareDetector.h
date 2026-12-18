// Hardware detection: displays, GPUs, NVENC codec support, CPU, RAM.
#pragma once

#include "common/Common.h"
#include "encoder/NvEncoder.h"

#include <string>
#include <vector>

namespace sr {

struct DisplayInfo {
    int index = 0;  // stable index used for monitor selection
    std::wstring deviceName;   // \\.\DISPLAY1
    std::wstring adapterName;  // GPU name
    int x = 0, y = 0;
    int width = 0, height = 0;
    bool primary = false;
    int refreshHz = 60;
    UINT adapterIndex = 0;
    UINT outputIndex = 0;
};

struct GpuInfo {
    std::string name;
    uint64_t dedicatedVideoMemoryMB = 0;
    uint32_t vendorId = 0;
    bool nvidia = false;
    bool amd = false;
    bool intel = false;
    NvencInfo nvenc;
    bool amfRuntimePresent = false;  // future AMD AMF support
    bool qsvRuntimePresent = false;  // future Intel Quick Sync support
};

struct HardwareInfo {
    std::vector<DisplayInfo> displays;
    std::vector<GpuInfo> gpus;
    NvencInfo nvenc;  // combined NVENC capability
    std::string cpuName;
    int cpuThreads = 0;
    int64_t ramTotalMB = 0;
};

class HardwareDetector {
public:
    static std::vector<DisplayInfo> EnumerateDisplays();
    static HardwareInfo Detect();
    static NvencInfo ProbeNvenc();  // cached process-wide probe
};

}  // namespace sr

// Lightweight performance sampling for the UI: CPU, process CPU, RAM, disk free space and GPU encode utilization (PDH).
// Sampling is pull-based: the UI calls Sample() at most once per second while visible, nothing runs in the background.
#pragma once

#include "common/Common.h"

#include <string>
#include <vector>

namespace sr {

struct PerfSample {
    int64_t timestampMs = 0;
    double cpuSystemPercent = 0.0;
    double cpuProcessPercent = 0.0;
    double ramUsedMB = 0.0;
    double ramTotalMB = 0.0;
    double processRamMB = 0.0;
    uint64_t diskFreeBytes = 0;
    uint64_t diskTotalBytes = 0;
    double diskFreePercent = 0.0;
    double gpuEncodePercent = 0.0;  // GPU "VideoEncode" engine utilization of this process (PDH)
    double gpuTotalPercent = 0.0;   // sum of all GPU engines of this process
    // Extended NVIDIA metrics via NVML (0 = unavailable; nvml.dll is loaded lazily, telemetry stays local).
    double gpuTempC = 0.0;
    double gpuClockMHz = 0.0;
    double gpuBusyPercent = 0.0;
};

class PerformanceMonitor {
public:
    PerformanceMonitor();
    ~PerformanceMonitor();
    PerformanceMonitor(const PerformanceMonitor&) = delete;
    PerformanceMonitor& operator=(const PerformanceMonitor&) = delete;

    // diskPath: any path on the volume whose free space is reported (e.g. the save directory).
    void Init(const std::wstring& diskPath);
    void Shutdown();
    // First call initializes deltas; subsequent calls return rates since the previous call.
    PerfSample Sample();
    // For unit tests: pure helper computing percentages from accumulated tick counters.
    static double PercentFromTicks(uint64_t busyDelta, uint64_t totalDelta);

    struct Impl;

private:
    Impl* impl_;
};

}  // namespace sr

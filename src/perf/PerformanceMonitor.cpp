#include "perf/PerformanceMonitor.h"

#include "common/Logger.h"

#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

#include <algorithm>
#include <vector>

namespace sr {

struct PerformanceMonitor::Impl {
    std::wstring diskPath;

    bool haveCpu = false;
    uint64_t lastIdle = 0, lastKernel = 0, lastUser = 0;
    bool haveProc = false;
    uint64_t lastProcKernel = 0, lastProcUser = 0, lastProcTime = 0;

    PDH_HQUERY query = nullptr;
    struct Counter {
        PDH_HCOUNTER handle = nullptr;
        bool encode = false;
    };
    std::vector<Counter> counters;
    uint64_t lastPdhRefreshMs = 0;
    bool pdhTried = false;
};

PerformanceMonitor::PerformanceMonitor() : impl_(new Impl()) {}
PerformanceMonitor::~PerformanceMonitor() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

double PerformanceMonitor::PercentFromTicks(uint64_t busyDelta, uint64_t totalDelta) {
    if (totalDelta == 0) return 0.0;
    const double p = static_cast<double>(busyDelta) / static_cast<double>(totalDelta) * 100.0;
    return std::clamp(p, 0.0, 100.0);
}

void PerformanceMonitor::Init(const std::wstring& diskPath) {
    Impl& d = *impl_;
    d.diskPath = diskPath;
    d.haveCpu = false;
    d.haveProc = false;
}

void PerformanceMonitor::Shutdown() {
    Impl& d = *impl_;
    for (auto& c : d.counters) {
        if (d.query && c.handle) PdhRemoveCounter(c.handle);
    }
    d.counters.clear();
    if (d.query) {
        PdhCloseQuery(d.query);
        d.query = nullptr;
    }
    d.pdhTried = false;
}

namespace {

// Minimal dynamic NVML binding (temperature, graphics clock, whole-GPU utilization). No link-time dependency.
struct NvmlApi {
    HMODULE dll = nullptr;
    bool tried = false;
    bool ok = false;
    void* device = nullptr;
    int (*getTemp)(void*, int, unsigned*) = nullptr;
    int (*getClock)(void*, int, unsigned*) = nullptr;
    int (*getUtil)(void*, void*) = nullptr;
};

NvmlApi& Nvml() {
    static NvmlApi api;
    if (api.tried) return api;
    api.tried = true;
    api.dll = LoadLibraryW(L"nvml.dll");
    if (!api.dll) return api;
    auto init = reinterpret_cast<int (*)()>(GetProcAddress(api.dll, "nvmlInit_v2"));
    auto getHandle = reinterpret_cast<int (*)(unsigned, void**)>(GetProcAddress(api.dll, "nvmlDeviceGetHandleByIndex_v2"));
    api.getTemp = reinterpret_cast<int (*)(void*, int, unsigned*)>(GetProcAddress(api.dll, "nvmlDeviceGetTemperature"));
    api.getClock = reinterpret_cast<int (*)(void*, int, unsigned*)>(GetProcAddress(api.dll, "nvmlDeviceGetClockInfo"));
    api.getUtil = reinterpret_cast<int (*)(void*, void*)>(GetProcAddress(api.dll, "nvmlDeviceGetUtilizationRates"));
    if (!init || !getHandle || !api.getTemp || !api.getClock || !api.getUtil) return api;
    if (init() != 0) return api;
    if (getHandle(0, &api.device) != 0 || !api.device) return api;
    api.ok = true;
    return api;
}

bool SampleNvml(PerfSample& s) {
    NvmlApi& api = Nvml();
    if (!api.ok || !api.device) return false;
    unsigned temp = 0, clock = 0;
    struct {
        unsigned gpu;
        unsigned memory;
    } util{0, 0};
    if (api.getTemp(api.device, 0, &temp) == 0) s.gpuTempC = static_cast<double>(temp);
    if (api.getClock(api.device, 0, &clock) == 0) s.gpuClockMHz = static_cast<double>(clock);
    if (api.getUtil(api.device, &util) == 0) s.gpuBusyPercent = static_cast<double>(util.gpu);
    return true;
}


const wchar_t* kGpuEngineCounter = L"\\GPU Engine(*)\\Utilization Percentage";

void RefreshGpuCounters(PerformanceMonitor::Impl& d) {
    if (!d.pdhTried) {
        d.pdhTried = true;
        if (PdhOpenQueryW(nullptr, 0, &d.query) != ERROR_SUCCESS) {
            d.query = nullptr;
            return;
        }
    }
    if (!d.query) return;
    // Remove old counters; GPU engine instances come and go with encoder sessions.
    for (auto& c : d.counters) {
        if (c.handle) PdhRemoveCounter(c.handle);
    }
    d.counters.clear();

    DWORD size = 0;
    PDH_STATUS st = PdhExpandWildCardPathW(nullptr, kGpuEngineCounter, nullptr, &size, 0);
    if (st != PDH_MORE_DATA || size == 0) return;
    std::wstring buf(size + 2, L'\0');
    size = static_cast<DWORD>(buf.size());
    st = PdhExpandWildCardPathW(nullptr, kGpuEngineCounter, buf.data(), &size, 0);
    if (st != ERROR_SUCCESS && st != PDH_NO_MORE_DATA) return;
    const DWORD pid = GetCurrentProcessId();
    const std::wstring pidToken = L"pid_" + std::to_wstring(pid) + L"_";
    size_t pos = 0;
    while (pos < buf.size() && buf[pos] != L'\0') {
        const std::wstring path(&buf[pos]);
        pos += path.size() + 1;
        const size_t nameStart = path.find(L'(');
        const size_t nameEnd = path.rfind(L")\\");
        if (nameStart == std::wstring::npos || nameEnd == std::wstring::npos || nameEnd <= nameStart) continue;
        const std::wstring instance = path.substr(nameStart + 1, nameEnd - nameStart - 1);
        if (instance.find(pidToken) == std::wstring::npos) continue;  // only this process
        PerformanceMonitor::Impl::Counter c;
        c.encode = instance.find(L"engtype_VideoEncode") != std::wstring::npos;
        if (PdhAddEnglishCounterW(d.query, path.c_str(), 0, &c.handle) == ERROR_SUCCESS) {
            d.counters.push_back(c);
        }
    }
    PdhCollectQueryData(d.query);  // prime new counters
}

}  // namespace

PerfSample PerformanceMonitor::Sample() {
    Impl& d = *impl_;
    PerfSample s;
    s.timestampMs = UptimeMs();
    SampleNvml(s);

    // System CPU.
    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (GetSystemTimes(&idleFt, &kernelFt, &userFt)) {
        const uint64_t idle = (static_cast<uint64_t>(idleFt.dwHighDateTime) << 32) | idleFt.dwLowDateTime;
        const uint64_t kernel = (static_cast<uint64_t>(kernelFt.dwHighDateTime) << 32) | kernelFt.dwLowDateTime;
        const uint64_t user = (static_cast<uint64_t>(userFt.dwHighDateTime) << 32) | userFt.dwLowDateTime;
        if (d.haveCpu) {
            const uint64_t idleD = idle - d.lastIdle;
            const uint64_t totalD = (kernel - d.lastKernel) + (user - d.lastUser);
            s.cpuSystemPercent = PercentFromTicks(totalD > idleD ? totalD - idleD : 0, totalD);
        }
        d.lastIdle = idle;
        d.lastKernel = kernel;
        d.lastUser = user;
        d.haveCpu = true;
    }

    // Process CPU (all threads) and memory.
    FILETIME createFt{}, exitFt{}, pk{}, pu{};
    if (GetProcessTimes(GetCurrentProcess(), &createFt, &exitFt, &pk, &pu)) {
        const uint64_t k = (static_cast<uint64_t>(pk.dwHighDateTime) << 32) | pk.dwLowDateTime;
        const uint64_t u = (static_cast<uint64_t>(pu.dwHighDateTime) << 32) | pu.dwLowDateTime;
        const uint64_t now = s.timestampMs;
        if (d.haveProc && now > d.lastProcTime) {
            const double cpuMs = static_cast<double>((k - d.lastProcKernel) + (u - d.lastProcUser)) / 10000.0;
            const double wallMs = static_cast<double>(now - d.lastProcTime);
            s.cpuProcessPercent = wallMs > 0 ? std::clamp(cpuMs / wallMs * 100.0, 0.0, 100.0 * 256.0) : 0.0;
        }
        d.lastProcKernel = k;
        d.lastProcUser = u;
        d.lastProcTime = now;
        d.haveProc = true;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.processRamMB = static_cast<double>(pmc.WorkingSetSize) / 1048576.0;
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        s.ramTotalMB = static_cast<double>(ms.ullTotalPhys) / 1048576.0;
        s.ramUsedMB = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / 1048576.0;
    }

    // Disk space.
    ULARGE_INTEGER avail{}, total{}, free{};
    std::wstring probe = d.diskPath.empty() ? DefaultDataDir() : d.diskPath;
    while (!probe.empty() && !GetDiskFreeSpaceExW(probe.c_str(), &avail, &total, &free)) {
        const std::wstring parent = ParentDir(probe);
        if (parent == probe) break;
        probe = parent;
    }
    s.diskFreeBytes = avail.QuadPart;
    s.diskTotalBytes = total.QuadPart;
    s.diskFreePercent = total.QuadPart > 0 ? static_cast<double>(avail.QuadPart) * 100.0 / static_cast<double>(total.QuadPart) : 0.0;

    // GPU engine utilization via PDH (our process only). Refresh engine instance list periodically and when empty.
    if (s.timestampMs - d.lastPdhRefreshMs > 1500 || d.counters.empty()) {
        RefreshGpuCounters(d);
        d.lastPdhRefreshMs = s.timestampMs;
    }
    if (d.query && !d.counters.empty()) {
        if (PdhCollectQueryData(d.query) == ERROR_SUCCESS) {
            for (auto& c : d.counters) {
                PDH_FMT_COUNTERVALUE val{};
                if (PdhGetFormattedCounterValue(c.handle, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, nullptr, &val) == ERROR_SUCCESS &&
                    val.CStatus == PDH_CSTATUS_VALID_DATA) {
                    const double v = val.doubleValue;
                    if (v > 0.0) {
                        s.gpuTotalPercent += v;
                        if (c.encode) s.gpuEncodePercent += v;
                    }
                }
            }
        }
    }
    return s;
}

}  // namespace sr

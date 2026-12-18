#include "hardware/HardwareDetector.h"

#include "common/Logger.h"

#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <mutex>

namespace sr {

using Microsoft::WRL::ComPtr;

std::vector<DisplayInfo> HardwareDetector::EnumerateDisplays() {
    std::vector<DisplayInfo> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return out;
    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 adesc{};
        adapter->GetDesc1(&adesc);
        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            if (FAILED(output->GetDesc(&od))) continue;
            if (!od.AttachedToDesktop) continue;
            DisplayInfo d;
            d.deviceName = od.DeviceName;
            d.adapterName = adesc.Description;
            d.x = od.DesktopCoordinates.left;
            d.y = od.DesktopCoordinates.top;
            d.width = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
            d.height = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(od.Monitor, &mi)) d.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                d.refreshHz = static_cast<int>(dm.dmDisplayFrequency);
            }
            if (d.refreshHz <= 1) d.refreshHz = 60;
            d.adapterIndex = ai;
            d.outputIndex = oi;
            out.push_back(d);
        }
    }
    std::sort(out.begin(), out.end(), [](const DisplayInfo& a, const DisplayInfo& b) {
        if (a.x != b.x) return a.x < b.x;
        return a.y < b.y;
    });
    for (size_t i = 0; i < out.size(); ++i) out[i].index = static_cast<int>(i);
    return out;
}

NvencInfo HardwareDetector::ProbeNvenc() {
    static std::mutex mu;
    static bool done = false;
    static NvencInfo cached;
    std::lock_guard<std::mutex> lk(mu);
    if (!done) {
        cached = NvEncoder::Probe();
        done = true;
        if (cached.available) {
            SR_INFO("NVENC detected: %s, API %d.%d, H264=%d HEVC=%d AV1=%d", cached.gpuName.c_str(), cached.apiMajor, cached.apiMinor,
                    cached.h264, cached.hevc, cached.av1);
        } else {
            SR_WARN("NVENC not available: %s", cached.error.c_str());
        }
    }
    return cached;
}

namespace {
bool DllExists(const wchar_t* name) {
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    return FileExists(JoinPath(sys, name));
}
}  // namespace

HardwareInfo HardwareDetector::Detect() {
    HardwareInfo info;
    info.displays = EnumerateDisplays();
    info.nvenc = ProbeNvenc();

    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            GpuInfo g;
            g.name = WideToUtf8(d.Description);
            g.dedicatedVideoMemoryMB = static_cast<uint64_t>(d.DedicatedVideoMemory) / (1024 * 1024);
            g.vendorId = d.VendorId;
            g.nvidia = d.VendorId == 0x10DE;
            g.amd = d.VendorId == 0x1002;
            g.intel = d.VendorId == 0x8086;
            if (g.nvidia) g.nvenc = info.nvenc;
            info.gpus.push_back(g);
        }
    }
    const bool hasAmf = DllExists(L"amfrt64.dll") || DllExists(L"amfrt64.dll");
    const bool hasQsv = DllExists(L"libmfxhw64.dll") || DllExists(L"mfxPlugin64_hw.dll");
    for (auto& g : info.gpus) {
        g.amfRuntimePresent = g.amd && hasAmf;
        g.qsvRuntimePresent = g.intel && hasQsv;
    }

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t buf[256]{};
        DWORD size = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(key, L"ProcessorNameString", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS) {
            info.cpuName = Trim(WideToUtf8(buf));
        }
        RegCloseKey(key);
    }
    info.cpuThreads = static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) info.ramTotalMB = static_cast<int64_t>(ms.ullTotalPhys / (1024 * 1024));
    return info;
}

}  // namespace sr

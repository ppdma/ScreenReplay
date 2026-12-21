// ScreenReplay headless CLI: hardware diagnostics, recording, instant replay and media probes.
// Used for automated smoke tests and reproducible performance scenarios.
#include "common/Common.h"
#include "common/Logger.h"
#include "common/Settings.h"
#include "audio/AudioEngine.h"
#include "hardware/HardwareDetector.h"
#include "media/MediaRemuxer.h"
#include "app/UpdateChecker.h"
#include "editor/ClipEditor.h"
#include "recording/RecordingManager.h"
#include "recording/RecordingSession.h"
#include "storage/Screenshot.h"
#include "storage/StorageManager.h"

#include <psapi.h>

#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace sr;

namespace {

std::atomic<bool> g_interrupted{false};

BOOL WINAPI CtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_interrupted.store(true);
        return TRUE;
    }
    return FALSE;
}

void PrintUtf8(const std::string& s) { std::fwrite(s.data(), 1, s.size(), stdout); std::fflush(stdout); }

class Args {
public:
    Args(int argc, char** argv, int start) {
        for (int i = start; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--", 0) == 0) {
                std::string key = a.substr(2);
                std::string val;
                const size_t eq = key.find('=');
                if (eq != std::string::npos) {
                    val = key.substr(eq + 1);
                    key = key.substr(0, eq);
                } else if (i + 1 < argc) {
                    const std::string next = argv[i + 1];
                    if (next.rfind("--", 0) != 0) {
                        val = next;
                        ++i;
                    }
                }
                values_[key] = val;
            }
        }
    }
    bool Has(const std::string& k) const { return values_.count(k) > 0; }
    std::string Get(const std::string& k, const std::string& def = "") const {
        auto it = values_.find(k);
        return it == values_.end() ? def : it->second;
    }
    int GetInt(const std::string& k, int def) const {
        auto it = values_.find(k);
        return it == values_.end() ? def : std::atoi(it->second.c_str());
    }
    double GetDouble(const std::string& k, double def) const {
        auto it = values_.find(k);
        return it == values_.end() ? def : std::atof(it->second.c_str());
    }

private:
    std::map<std::string, std::string> values_;
};

std::wstring SettingsPath() { return JoinPath(DefaultDataDir(), L"settings.json"); }

void InitLogging(const std::string& level) {
    LogLevel lv = LogLevel::Info;
    if (level == "debug") lv = LogLevel::Debug;
    else if (level == "warn") lv = LogLevel::Warn;
    else if (level == "error") lv = LogLevel::Error;
    Logger::Instance().Init(JoinPath(DefaultDataDir(), L"logs\\cli.log"), lv);
}

double ProcessorLoadPercent() {
    static ULARGE_INTEGER lastIdle{}, lastKernel{}, lastUser{};
    static bool have = false;
    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (!GetSystemTimes(&idleFt, &kernelFt, &userFt)) return 0.0;
    ULARGE_INTEGER idle{}, kernel{}, user{};
    idle.LowPart = idleFt.dwLowDateTime; idle.HighPart = idleFt.dwHighDateTime;
    kernel.LowPart = kernelFt.dwLowDateTime; kernel.HighPart = kernelFt.dwHighDateTime;
    user.LowPart = userFt.dwLowDateTime; user.HighPart = userFt.dwHighDateTime;
    double pct = 0.0;
    if (have) {
        const double idleD = static_cast<double>(idle.QuadPart - lastIdle.QuadPart);
        const double totalD = static_cast<double>((kernel.QuadPart - lastKernel.QuadPart) + (user.QuadPart - lastUser.QuadPart));
        if (totalD > 0) pct = (1.0 - idleD / totalD) * 100.0;
    }
    lastIdle = idle; lastKernel = kernel; lastUser = user; have = true;
    return pct;
}

double ProcessCpuPercent() {
    static ULONGLONG lastKernel = 0, lastUser = 0, lastTime = 0;
    FILETIME create{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user)) return 0.0;
    const ULONGLONG k = (static_cast<ULONGLONG>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const ULONGLONG u = (static_cast<ULONGLONG>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    const ULONGLONG now = GetTickCount64();
    double pct = 0.0;
    if (lastTime != 0 && now > lastTime) {
        const double cpuMs = static_cast<double>((k - lastKernel) + (u - lastUser)) / 10000.0;
        const double wallMs = static_cast<double>(now - lastTime);
        pct = cpuMs / wallMs * 100.0;
    }
    lastKernel = k; lastUser = u; lastTime = now;
    return pct;
}

double ProcessRamMB() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
}

int CmdInfo() {
    const HardwareInfo hw = HardwareDetector::Detect();
    PrintUtf8("VERSION=" SR_VERSION "\n");
    PrintUtf8("CPU=" + hw.cpuName + "\n");
    PrintUtf8("CPU_THREADS=" + std::to_string(hw.cpuThreads) + "\n");
    PrintUtf8("RAM_MB=" + std::to_string(hw.ramTotalMB) + "\n");
    for (const auto& g : hw.gpus) {
        PrintUtf8(FormatStr("GPU=%s | VRAM=%llu MB | vendor=0x%04X\n", g.name.c_str(), static_cast<unsigned long long>(g.dedicatedVideoMemoryMB), g.vendorId));
    }
    PrintUtf8(FormatStr("NVENC_AVAILABLE=%d\n", hw.nvenc.available ? 1 : 0));
    PrintUtf8(FormatStr("NVENC_H264=%d\nNVENC_HEVC=%d\nNVENC_AV1=%d\n", hw.nvenc.h264 ? 1 : 0, hw.nvenc.hevc ? 1 : 0, hw.nvenc.av1 ? 1 : 0));
    PrintUtf8(FormatStr("NVENC_API=%d.%d\n", hw.nvenc.apiMajor, hw.nvenc.apiMinor));
    if (!hw.nvenc.error.empty()) PrintUtf8("NVENC_ERROR=" + hw.nvenc.error + "\n");
    for (const auto& d : hw.displays) {
        PrintUtf8(FormatStr("DISPLAY_%d=%s %dx%d @%dHz origin=(%d,%d) primary=%d adapter=%s\n", d.index, WideToUtf8(d.deviceName).c_str(), d.width,
                            d.height, d.refreshHz, d.x, d.y, d.primary ? 1 : 0, WideToUtf8(d.adapterName).c_str()));
    }
    for (const auto& a : EnumerateAudioDevices()) {
        PrintUtf8("MIC_DEVICE=" + WideToUtf8(a.name) + (a.isDefault ? " (default)" : "") + "\n");
    }
    return hw.nvenc.available && !hw.displays.empty() ? 0 : 1;
}

void ApplyCliOverrides(Settings& s, const Args& a) {
    if (a.Has("codec")) s.video.codec = a.Get("codec");
    if (a.Has("res")) {
        const std::string r = ToLowerAscii(a.Get("res"));
        if (r == "source") {
            s.video.sourceResolution = true;
        } else {
            const size_t x = r.find('x');
            if (x != std::string::npos) {
                s.video.sourceResolution = false;
                s.video.width = std::atoi(r.substr(0, x).c_str());
                s.video.height = std::atoi(r.substr(x + 1).c_str());
            }
        }
    }
    if (a.Has("fps")) s.video.fps = a.GetInt("fps", s.video.fps);
    if (a.Has("bitrate")) s.video.bitrateMbps = a.GetInt("bitrate", s.video.bitrateMbps);
    if (a.Has("rc")) s.video.rateControl = a.Get("rc");
    if (a.Has("cq")) s.video.cq = a.GetInt("cq", s.video.cq);
    if (a.Has("container")) s.video.container = a.Get("container");
    if (a.Has("monitor")) s.video.monitorIndex = a.GetInt("monitor", 0);
    if (a.Has("cursor")) s.video.captureCursor = a.GetInt("cursor", 1) != 0;
    if (a.Has("window-hwnd")) {
        s.video.captureMode = "window";
        s.video.windowHandle = std::strtoll(a.Get("window-hwnd").c_str(), nullptr, 0);
    }
    if (a.Has("preset")) s.video.encoderPreset = a.Get("preset");
    if (a.Has("keyint")) s.video.keyframeIntervalSec = a.GetInt("keyint", 2);
    if (a.Has("split")) s.video.splitMinutes = a.GetInt("split", 0);
    if (a.Has("lookahead")) s.video.lookahead = a.GetInt("lookahead", 0) != 0;
    if (a.Has("sys")) s.audio.systemEnabled = a.GetInt("sys", 1) != 0;
    if (a.Has("mic")) s.audio.micEnabled = a.GetInt("mic", 0) != 0;
    if (a.Has("app")) { s.audio.appEnabled = true; s.audio.appProcessName = a.Get("app"); }
    if (a.Has("aac")) s.audio.aacBitrateKbps = a.GetInt("aac", 192);
    if (a.Has("save-dir")) s.recording.saveDir = a.Get("save-dir");
    if (a.Has("no-organize")) s.recording.organizeByGame = false;
    if (a.Has("replay-sec")) s.replay.durationSec = a.GetInt("replay-sec", 300);
    if (a.Has("storage")) s.replay.storageMode = a.Get("storage");
    if (a.Has("replay-enabled")) s.replay.enabled = a.GetInt("replay-enabled", 0) != 0;
}

struct RunOutcome {
    int exitCode = 1;
    std::wstring file;
    double durationSec = 0;
};

RunOutcome FinalizeFile(const std::wstring& file) {
    RunOutcome o;
    MediaRemuxer::MediaInfo info;
    std::string err;
    if (file.empty() || !FileExists(file)) {
        PrintUtf8("RESULT=FAIL\nERROR=output file was not created\n");
        return o;
    }
    if (!MediaRemuxer::Probe(file, info, &err)) {
        PrintUtf8("RESULT=FAIL\nERROR=probe failed: " + err + "\n");
        return o;
    }
    o.durationSec = info.durationSec;
    o.file = file;
    PrintUtf8("FILE=" + WideToUtf8(file) + "\n");
    PrintUtf8(FormatStr("DURATION=%.3f\n", info.durationSec));
    PrintUtf8(FormatStr("VIDEO_CODEC=%s\n", info.videoCodec.c_str()));
    PrintUtf8(FormatStr("SIZE=%dx%d\n", info.width, info.height));
    PrintUtf8(FormatStr("FPS=%.2f\n", info.fps));
    PrintUtf8(FormatStr("AUDIO_TRACKS=%d\n", info.audioTracks));
    PrintUtf8(FormatStr("SIZE_BYTES=%lld\n", static_cast<long long>(info.sizeBytes)));
    PrintUtf8(FormatStr("BITRATE_KBPS=%lld\n", static_cast<long long>(info.bitrateKbps)));
    o.exitCode = (info.sizeBytes > 1000) ? 0 : 1;
    PrintUtf8(o.exitCode == 0 ? "RESULT=OK\n" : "RESULT=FAIL\n");
    return o;
}

int CmdRecord(const Args& a) {
    const double sec = a.GetDouble("sec", 5.0);
    SettingsManager sm(SettingsPath());
    Settings s = sm.Snapshot();
    ApplyCliOverrides(s, a);
    const int replaySec = a.GetInt("replay-sec", 0);
    if (replaySec > 0) s.replay.enabled = true;
    else s.replay.enabled = a.GetInt("replay-enabled", 0) != 0;

    RecordingManager rm;
    std::mutex cbMu;
    std::condition_variable cbCv;
    std::wstring recFile;
    bool recDone = false;
    bool recOk = false;
    std::wstring recMsg;
    std::wstring replayFile;
    bool replayDone = false;
    bool replayOk = false;
    std::wstring replayMsg;
    rm.OnRecordingFinalized = [&](const std::wstring& path, bool ok, const std::wstring& msg) {
        std::lock_guard<std::mutex> lk(cbMu);
        recFile = path; recOk = ok; recMsg = msg; recDone = true;
        cbCv.notify_all();
    };
    rm.OnReplaySaved = [&](const std::wstring& path, bool ok, const std::wstring& msg) {
        std::lock_guard<std::mutex> lk(cbMu);
        replayFile = path; replayOk = ok; replayMsg = msg; replayDone = true;
        cbCv.notify_all();
    };
    rm.Initialize(&sm);
    rm.ApplySettings(s);
    if (s.replay.enabled && !rm.IsReplayEnabled()) rm.SetReplayEnabled(true);
    std::string err;
    if (!rm.StartRecording(&err)) {
        PrintUtf8("RESULT=FAIL\nERROR=start recording: " + err + "\n");
        rm.Shutdown();
        return 2;
    }
    const int saveAt = a.GetInt("save-replay-at", -1);
    bool replayTriggered = false;
    const int64_t t0 = NowUs();
    int64_t nextPrintUs = t0 + 1000000;
    int nextSaveCount = 0;
    const int multiSaves = a.GetInt("multi-save", 0);
    while (!g_interrupted.load()) {
        const int64_t elapsedUs = NowUs() - t0;
        if (sec > 0 && elapsedUs >= static_cast<int64_t>(sec * 1e6)) break;
        if (replaySec > 0 && !replayTriggered && saveAt >= 0 && elapsedUs >= static_cast<int64_t>(saveAt) * 1000000) {
            replayTriggered = true;
            rm.SaveReplay({a.GetInt("save-window", -1), L"Replay"});
            PrintUtf8("REPLAY_SAVE_TRIGGERED=1\n");
        }
        if (multiSaves > 0 && replaySec > 0 && nextSaveCount < multiSaves && elapsedUs >= static_cast<int64_t>(saveAt + nextSaveCount * 2) * 1000000) {
            ++nextSaveCount;
            rm.SaveReplay({a.GetInt("save-window", -1), L"Multi" + std::to_wstring(nextSaveCount)});
        }
        if (NowUs() >= nextPrintUs) {
            nextPrintUs += 1000000;
            const RecordingState st = rm.GetState();
            PrintUtf8(FormatStr("T=%.0f CPU=%.2f%% PROC_CPU=%.2f%% RAM=%.1fMB ENCODE_FPS=%.1f BITRATE=%.0fkbps DROPPED=%lld REPLAY_MB=%.1f REPLAY_SPBUF=%zu REC_MB=%.1f SAVES=%d/%d\n",
                                elapsedUs / 1e6, ProcessorLoadPercent(), ProcessCpuPercent(), ProcessRamMB(), st.encodeFps, st.bitrateKbps,
                                static_cast<long long>(st.droppedFrames + static_cast<int64_t>(st.recordingDropped)), st.replayBytes / 1048576.0,
                                st.replayPackets, st.recordingBytes / 1048576.0, st.savesOk, st.savesFailed));
        }
        Sleep(20);
    }
    {
        const RecordingState fst = rm.GetState();
        PrintUtf8(FormatStr("FINAL encoded=%lld dropped=%lld fps=%.1f rec_sec=%.2f span=%.2f bytes=%llu\n", static_cast<long long>(fst.encodedFrames),
                            static_cast<long long>(fst.droppedFrames), fst.encodeFps, fst.recordingSec, fst.replaySpanUs / 1e6,
                            static_cast<unsigned long long>(fst.recordingBytes)));
    }
    rm.StopRecording();
    // Wait for finalization and pending replay saves.
    {
        std::unique_lock<std::mutex> lk(cbMu);
        cbCv.wait_for(lk, std::chrono::seconds(30), [&] { return recDone; });
        if (replayTriggered) cbCv.wait_for(lk, std::chrono::seconds(30), [&] { return replayDone; });
    }
    rm.Shutdown();
    PrintUtf8("RECORDING_FINALIZED=" + std::to_string(recDone ? 1 : 0) + "\n");
    if (!recMsg.empty()) PrintUtf8("RECORDING_MESSAGE=" + WideToUtf8(recMsg) + "\n");
    if (replayTriggered) {
        PrintUtf8("REPLAY_SAVED=" + std::to_string(replayDone && replayOk ? 1 : 0) + "\n");
        if (!replayMsg.empty()) PrintUtf8("REPLAY_MESSAGE=" + WideToUtf8(replayMsg) + "\n");
    }
    if (!recDone || !recOk) {
        PrintUtf8("RESULT=FAIL\nERROR=recording finalization failed: " + WideToUtf8(recMsg) + "\n");
        return 3;
    }
    const RunOutcome rec = FinalizeFile(recFile);
    int code = rec.exitCode;
    if (replayTriggered) {
        PrintUtf8("--- replay file ---\n");
        const RunOutcome rep = FinalizeFile(replayFile);
        if (rep.exitCode != 0) code = 4;
    }
    return code;
}

int CmdReplay(const Args& a) {
    const double warmup = a.GetDouble("warmup", 6.0);
    const int window = a.GetInt("window", 4);
    const int storageDur = a.GetInt("duration", std::max(window + 2, 10));
    SettingsManager sm(SettingsPath());
    Settings s = sm.Snapshot();
    ApplyCliOverrides(s, a);
    s.replay.enabled = true;
    s.replay.durationSec = std::max(storageDur, 5);
    s.replay.storageMode = a.Get("storage", "auto");

    RecordingManager rm;
    rm.Initialize(&sm);
    rm.ApplySettings(s);
    if (!rm.IsReplayEnabled()) rm.SetReplayEnabled(true);
    const int64_t t0 = NowUs();
    int64_t nextPrintUs = t0 + 1000000;
    ProcessorLoadPercent();
    ProcessCpuPercent();
    while ((NowUs() - t0) < static_cast<int64_t>(warmup * 1e6) && !g_interrupted.load()) {
        Sleep(20);
        if (NowUs() >= nextPrintUs) {
            nextPrintUs += 1000000;
            const RecordingState st = rm.GetState();
            PrintUtf8(FormatStr("REPLAY_T=%.0f CPU=%.2f%% PROC_CPU=%.2f%% RAM=%.1fMB ENCODE_FPS=%.1f BITRATE=%.0fkbps DROPPED=%lld SPAN=%.2fs BUF_MB=%.1f PACKETS=%zu\n",
                                (NowUs() - t0) / 1e6, ProcessorLoadPercent(), ProcessCpuPercent(), ProcessRamMB(), st.encodeFps, st.bitrateKbps,
                                static_cast<long long>(st.droppedFrames), st.replaySpanUs / 1e6, st.replayBytes / 1048576.0, st.replayPackets));
        }
        const RecordingState st = rm.GetState();
        if (!st.lastError.empty() && !st.pipelineRunning) break;
    }
    RecordingState st = rm.GetState();
    PrintUtf8(FormatStr("REPLAY_ENABLED=%d PIPELINE=%d SPAN=%.2fs BYTES=%llu PACKETS=%zu KEYS=%zu MODE=%s FPS=%.1f BITRATE=%.0f ERR=%s\n",
                        st.replayEnabled ? 1 : 0, st.pipelineRunning ? 1 : 0, st.replaySpanUs / 1e6, static_cast<unsigned long long>(st.replayBytes),
                        st.replayPackets, st.replayKeyframes, st.replayMode == ReplayStorageMode::Ram ? "ram" : "disk", st.encodeFps, st.bitrateKbps,
                        WideToUtf8(st.lastError).c_str()));
    std::wstring path, err;
    ReplaySaveRequest req;
    req.windowSeconds = window;
    req.tag = Utf8ToWide(a.Get("tag", "Replay"));
    const bool ok = rm.SaveReplaySync(req, &path, &err);
    rm.Shutdown();
    if (!ok) {
        PrintUtf8("RESULT=FAIL\nERROR=replay save: " + WideToUtf8(err) + "\n");
        return 4;
    }
    const RunOutcome rep = FinalizeFile(path);
    return rep.exitCode;
}

int CmdScreenshot(const Args& a) {
    const SettingsManager sm(SettingsPath());
    const Settings s = sm.Snapshot();
    std::wstring dir = StorageManager::TargetDirectory(s, StorageManager::DetectForegroundGame());
    EnsureDir(dir);
    std::wstring path = a.Get("out").empty() ? JoinPath(dir, StorageManager::MakeBaseName(L"Screenshot") + L".png") : Utf8ToWide(a.Get("out"));
    EnsureParentDir(path);
    std::wstring err;
    if (!SavePrimaryScreenshotPng(path, &err)) {
        PrintUtf8("RESULT=FAIL\nERROR=" + WideToUtf8(err) + "\n");
        return 1;
    }
    const uint64_t size = FileSizeBytes(path);
    PrintUtf8("FILE=" + WideToUtf8(path) + "\nSIZE_BYTES=" + std::to_string(size) + "\nRESULT=" + (size > 100 ? "OK" : "FAIL") + "\n");
    return size > 100 ? 0 : 1;
}

int CmdRecover(const Args& a) {
    const std::wstring dir = Utf8ToWide(a.Get("dir"));
    if (dir.empty()) {
        PrintUtf8("recover: --dir is required\n");
        return 2;
    }
    const int n = RecordingSession::RecoverIncompleteFiles(dir, [](const std::wstring& path, bool ok) {
        PrintUtf8(std::string(ok ? "RECOVERED_FILE=" : "UNRECOVERED_FILE=") + WideToUtf8(path) + "\n");
    });
    PrintUtf8("RECOVERED=" + std::to_string(n) + "\nRESULT=OK\n");
    return 0;
}

int CmdIdle(const Args& a) {
    const double sec = a.GetDouble("sec", 10.0);
    SettingsManager sm(SettingsPath());
    RecordingManager rm;
    rm.Initialize(&sm);
    ProcessorLoadPercent();
    ProcessCpuPercent();
    const int64_t t0 = NowUs();
    int64_t nextUs = t0 + 1000000;
    while (!g_interrupted.load() && (NowUs() - t0) < static_cast<int64_t>(sec * 1e6)) {
        if (NowUs() >= nextUs) {
            nextUs += 1000000;
            PrintUtf8(FormatStr("IDLE T=%.0f CPU=%.2f%% PROC_CPU=%.2f%% RAM=%.1fMB\n", (NowUs() - t0) / 1e6, ProcessorLoadPercent(), ProcessCpuPercent(), ProcessRamMB()));
        }
        Sleep(20);
    }
    rm.Shutdown();
    PrintUtf8("RESULT=OK\n");
    return 0;
}

int CmdWindows() {
    struct Item {
        HWND hwnd;
        std::wstring title;
        std::string exe;
    };
    std::vector<Item> items;
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* out = reinterpret_cast<std::vector<Item>*>(lp);
            if (!IsWindowVisible(h) || GetWindowTextLengthW(h) == 0) return TRUE;
            wchar_t title[256]{};
            GetWindowTextW(h, title, 256);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            HANDLE proc = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
            std::string exe;
            if (proc) {
                wchar_t path[MAX_PATH * 2]{};
                DWORD size = _countof(path);
                if (QueryFullProcessImageNameW(proc, 0, path, &size)) exe = WideToUtf8(FileNameOf(std::wstring(path, size)));
                CloseHandle(proc);
            }
            out->push_back({h, title, exe});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&items));
    for (const auto& it : items) PrintUtf8(FormatStr("WINDOW=%lld|%s|%s\n", static_cast<long long>(reinterpret_cast<intptr_t>(it.hwnd)), WideToUtf8(it.title).c_str(), it.exe.c_str()));
    PrintUtf8("COUNT=" + std::to_string(items.size()) + "\nRESULT=OK\n");
    return 0;
}

int CmdProbe(const Args& a, int argc, char** argv, int argStart) {
    (void)a;
    if (argStart >= argc) {
        PrintUtf8("probe: missing file argument\n");
        return 2;
    }
    return FinalizeFile(Utf8ToWide(argv[argStart])).exitCode;
}

int CmdEdit(const Args& a, int argc, char** argv, int argStart) {
    if (argStart + 1 >= argc) {
        PrintUtf8("edit: usage: sr_cli edit <input> <output> [--start S] [--end S] [--project FILE] [--demo] [--codec h264|hevc] [--bitrate Mbps]\n");
        return 2;
    }
    ClipExportRequest req;
    req.inputPath = Utf8ToWide(argv[argStart]);
    req.outputPath = Utf8ToWide(argv[argStart + 1]);
    ClipEditProject proj;
    bool haveProject = false;
    if (a.Has("project")) {
        std::wstring perr;
        if (!LoadClipProject(Utf8ToWide(a.Get("project")), proj, &perr)) {
            PrintUtf8("RESULT=FAIL\nERROR=load project: " + WideToUtf8(perr) + "\n");
            return 1;
        }
        haveProject = true;
    }
    if (a.Has("start")) proj.trimStartSec = std::atof(a.Get("start").c_str());
    if (a.Has("end")) proj.trimEndSec = std::atof(a.Get("end").c_str());
    if (a.Has("speed")) proj.speed = std::atof(a.Get("speed").c_str());
    if (a.Has("aspect")) {
        const std::string asp = ToLowerAscii(a.Get("aspect"));
        if (asp == "9:16" || asp == "vertical") proj.aspect = 1;
        else if (asp == "1:1" || asp == "square") proj.aspect = 2;
        else if (asp == "4:5") proj.aspect = 3;
        else proj.aspect = 0;
    }
    if (a.Has("demo") && a.Get("demo") != "0") {
        if (!haveProject) {
            ClipAnnotation t;
            t.type = AnnotationType::Text; t.startSec = 0.2; t.endSec = 0.0; t.x1 = 0.05; t.y1 = 0.06; t.text = "Ключевой момент"; t.color = 0xFFD54F; t.size = 42;
            proj.annotations.push_back(t);
            ClipAnnotation r;
            r.type = AnnotationType::Rect; r.startSec = 0.2; r.endSec = 0.0; r.x1 = 0.35; r.y1 = 0.35; r.x2 = 0.62; r.y2 = 0.66; r.color = 0x22C55E; r.size = 36;
            proj.annotations.push_back(r);
            ClipAnnotation o;
            o.type = AnnotationType::Ellipse; o.startSec = 0.2; o.endSec = 0.0; o.x1 = 0.64; o.y1 = 0.2; o.x2 = 0.82; o.y2 = 0.42; o.color = 0x3B82F6; o.size = 36;
            proj.annotations.push_back(o);
            ClipAnnotation ar;
            ar.type = AnnotationType::Arrow; ar.startSec = 0.2; ar.endSec = 0.0; ar.x1 = 0.85; ar.y1 = 0.7; ar.x2 = 0.63; ar.y2 = 0.58; ar.color = 0xEF4444; ar.size = 40;
            proj.annotations.push_back(ar);
            ClipAnnotation m;
            m.type = AnnotationType::Marker; m.startSec = 0.2; m.endSec = 0.0; m.x1 = 0.2; m.y1 = 0.75; m.text = "1"; m.color = 0xF59E0B; m.size = 44;
            proj.annotations.push_back(m);
            ClipAnnotation bl;
            bl.type = AnnotationType::Blur; bl.startSec = 0.2; bl.endSec = 0.0; bl.x1 = 0.68; bl.y1 = 0.55; bl.x2 = 0.95; bl.y2 = 0.9; bl.size = 28;
            proj.annotations.push_back(bl);
        }
    }
    req.project = proj;
    if (a.Has("codec")) VideoCodecFromString(ToLowerAscii(a.Get("codec")), req.codec);
    if (a.Has("bitrate")) req.bitrateMbps = std::atoi(a.Get("bitrate").c_str());
    if (a.Has("preset")) req.preset = a.Get("preset");
    if (a.Has("fps")) req.fpsOverride = std::atoi(a.Get("fps").c_str());
    ClipExportProgress prog;
    std::wstring err;
    const bool ok = ExportClip(req, prog, &err);
    if (ok) {
        PrintUtf8("RESULT=OK\nOUTPUT=" + WideToUtf8(req.outputPath) + "\n");
        return 0;
    }
    PrintUtf8("RESULT=FAIL\nERROR=" + WideToUtf8(err) + "\n");
    return 1;
}

int CmdUpdateCheck(const Args& a) {
    UpdateChecker uc;
    const std::string current = a.Has("current") ? a.Get("current") : std::string(SR_VERSION);
    const std::wstring dir = Utf8ToWide(a.Has("out") ? a.Get("out") : std::string("update_test"));
    std::mutex mu;
    UpdateStatus last;
    uc.Configure(current, dir, [&](const UpdateStatus& st) {
        std::lock_guard<std::mutex> lk(mu);
        last = st;
    });
    uc.CheckNow(a.Has("portable") && a.Get("portable") != "0");
    for (int i = 0; i < 600; ++i) {
        Sleep(200);
        UpdateStatus st;
        {
            std::lock_guard<std::mutex> lk(mu);
            st = last;
        }
        if (st.phase != UpdatePhase::Checking && st.phase != UpdatePhase::Downloading && st.phase != UpdatePhase::Idle) break;
        if (st.phase == UpdatePhase::Downloading && i % 10 == 0) PrintUtf8("progress=" + std::to_string(st.progress) + "\n");
    }
    uc.Shutdown();
    std::lock_guard<std::mutex> lk(mu);
    PrintUtf8("RESULT=" + std::to_string(last.phase == UpdatePhase::UpToDate || last.phase == UpdatePhase::ReadyToInstall ? 1 : 0) + "\n");
    PrintUtf8("VERSION=" + last.info.version + "\n");
    PrintUtf8("ASSET=" + WideToUtf8(last.info.assetName) + "\n");
    PrintUtf8("PATH=" + WideToUtf8(last.downloadedPath) + "\n");
    PrintUtf8("MESSAGE=" + WideToUtf8(last.message) + "\n");
    return (last.phase == UpdatePhase::UpToDate || last.phase == UpdatePhase::ReadyToInstall) ? 0 : 1;
}

void PrintUsage() {
    PrintUtf8(
        "ScreenReplay CLI " SR_VERSION "\n"
        "Usage:\n"
        "  sr_cli info\n"
        "  sr_cli record [--sec N] [--codec h264|hevc|av1] [--res 1920x1080|source] [--fps N] [--bitrate Mbps]\n"
        "                 [--rc cbr|vbr|cqp] [--cq N] [--container mp4|mkv] [--monitor N] [--cursor 0|1]\n"
        "                 [--sys 0|1] [--mic 0|1] [--app exe] [--split MIN] [--replay-sec N] [--save-replay-at S]\n"
        "                 [--save-window N] [--multi-save N] [--storage auto|ram|disk] [--save-dir DIR] [--no-organize]\n"
        "  sr_cli replay [--warmup S] [--window S] [--duration S] [--storage auto|ram|disk]\n"
        "  sr_cli probe <file>\n"
        "  sr_cli edit <input> <output> [--start S] [--end S] [--speed X] [--aspect source|9:16|1:1|4:5] [--project FILE] [--demo] [--codec h264|hevc] [--bitrate Mbps]\n"
        "  sr_cli update-check [--portable 0|1] [--current X.Y.Z] [--out DIR]\n");
}

}  // namespace

int wmain(int argc, wchar_t** wargv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    std::vector<std::string> argsUtf8;
    argsUtf8.reserve(argc);
    for (int i = 0; i < argc; ++i) argsUtf8.push_back(WideToUtf8(wargv[i]));
    std::vector<char*> argv;
    for (auto& s : argsUtf8) argv.push_back(s.data());
    const int n = static_cast<int>(argv.size());

    if (n < 2) {
        PrintUsage();
        return 1;
    }
    const std::string cmd = argv[1];
    Args a(n, argv.data(), 2);
    InitLogging(a.Get("loglevel", "info"));
    SR_INFO("sr_cli %s", cmd.c_str());

    int rc = 1;
    if (cmd == "info") rc = CmdInfo();
    else if (cmd == "record") rc = CmdRecord(a);
    else if (cmd == "replay") rc = CmdReplay(a);
    else if (cmd == "probe") rc = CmdProbe(a, n, argv.data(), 2);
    else if (cmd == "screenshot") rc = CmdScreenshot(a);
    else if (cmd == "recover") rc = CmdRecover(a);
    else if (cmd == "idle") rc = CmdIdle(a);
    else if (cmd == "windows") rc = CmdWindows();
    else if (cmd == "edit") rc = CmdEdit(a, n, argv.data(), 2);
    else if (cmd == "update-check") rc = CmdUpdateCheck(a);
    else {
        PrintUsage();
        rc = 1;
    }
    Logger::Instance().Shutdown();
    return rc;
}

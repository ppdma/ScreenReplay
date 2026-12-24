#include "test_framework.h"

#include "app/AppCore.h"
#include "app/UpdateChecker.h"
#include "common/Common.h"
#include "common/Logger.h"
#include "gallery/GalleryManager.h"
#include "media/MediaRemuxer.h"
#include "perf/PerformanceMonitor.h"
#include "recording/RecordingSession.h"
#include "storage/StorageManager.h"
#include "triggers/EventTriggerEngine.h"
#include "triggers/ProcessWatcher.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

using namespace sr;

namespace {

std::wstring TestDir(const wchar_t* name) {
    std::wstring d = JoinPath(DefaultDataDir(), std::wstring(L"test_tmp\\") + name);
    EnsureDir(d);
    return d;
}

void CleanDir(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring p = JoinPath(dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            CleanDir(p);
            RemoveDirectoryW(p.c_str());
        } else {
            DeleteFileW(p.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void WriteBytes(const std::wstring& path, const std::string& data) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
        std::fwrite(data.data(), 1, data.size(), f);
        std::fclose(f);
    }
}

std::wstring FindFfmpeg() {
    const wchar_t* candidates[] = {L"..\\..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe", L"..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe"};
    for (const wchar_t* c : candidates) {
        std::wstring p = JoinPath(ExeDir(), c);
        if (FileExists(p)) return p;
    }
    return {};
}

bool MakeClip(const std::wstring& out, int seconds) {
    const std::wstring ff = FindFfmpeg();
    if (ff.empty()) return false;
    const std::wstring cmd = L"\"" + ff + L"\" -y -hide_banner -loglevel error -f lavfi -i testsrc2=size=320x180:rate=30 -t " + std::to_wstring(seconds) +
                             L" -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 -bf 0 -movflags +faststart \"" + out + L"\"";
    return _wsystem((L"\"" + cmd + L"\"").c_str()) == 0 && FileExists(out);
}

}  // namespace

TEST_CASE(storage_names_and_paths) {
    CHECK(StorageManager::SanitizeName(L"a<b>c:d\"e/f\\g|h?i*j") == L"a_b_c_d_e_f_g_h_i_j");
    CHECK(StorageManager::SanitizeName(L"  name.  ") == L"name");
    CHECK(StorageManager::SanitizeName(L"") == L"Unknown");
    const std::wstring base = StorageManager::MakeBaseName(L"Replay");
    CHECK(base.rfind(L"ScreenReplay_Replay_", 0) == 0);
    CHECK(base.size() >= 20);

    Settings s;
    s.recording.saveDir = "C:\\Videos\\SR";
    s.recording.organizeByGame = true;
    s.recording.gameDetection = true;
    CHECK(StorageManager::TargetDirectory(s, L"Cyberpunk2077") == L"C:\\Videos\\SR\\Cyberpunk2077");
    CHECK(StorageManager::TargetDirectory(s, L"Desktop") == L"C:\\Videos\\SR");
    s.recording.organizeByGame = false;
    CHECK(StorageManager::TargetDirectory(s, L"Cyberpunk2077") == L"C:\\Videos\\SR");
    s.recording.saveDir.clear();
    CHECK_EQ(StorageManager::ResolveSaveDir(s), DefaultVideoDir());
    CHECK(!StorageManager::DetectForegroundGame().empty());
}

TEST_CASE(storage_quota_deletes_oldest) {
    const std::wstring dir = TestDir(L"quota");
    CleanDir(dir);
    // Four 1000-byte videos with increasing modification times; one .srpart file must be ignored.
    const wchar_t* names[] = {L"a.mp4", L"b.mkv", L"c.mp4", L"d.mp4"};
    for (int i = 0; i < 4; ++i) {
        const std::wstring p = JoinPath(dir, names[i]);
        WriteBytes(p, std::string(1000, 'x'));
        // Adjust write time so that "a" is oldest and "d" is newest.
        HANDLE h = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            SYSTEMTIME st{2026, 1, 1, 1, 0, static_cast<WORD>(i), 0, 0};
            FILETIME ft{};
            SystemTimeToFileTime(&st, &ft);
            SetFileTime(h, nullptr, nullptr, &ft);
            CloseHandle(h);
        }
    }
    WriteBytes(JoinPath(dir, L"partial.srpart.mp4"), std::string(5000, 'p'));
    uint64_t total = StorageManager::TotalVideoBytes(dir);
    CHECK_EQ(total, static_cast<uint64_t>(4000));  // .srpart ignored
    int removed = StorageManager::EnforceQuota(dir, 3500.0 / 1073741824.0);
    CHECK_EQ(removed, 1);
    CHECK(!FileExists(JoinPath(dir, L"a.mp4")));   // oldest removed
    CHECK(FileExists(JoinPath(dir, L"b.mkv")));
    CHECK(FileExists(JoinPath(dir, L"c.mp4")));
    CHECK(FileExists(JoinPath(dir, L"d.mp4")));
    CHECK(FileExists(JoinPath(dir, L"partial.srpart.mp4")));
    CHECK_EQ(StorageManager::TotalVideoBytes(dir), static_cast<uint64_t>(3000));
    // Quota already satisfied -> no removals.
    CHECK_EQ(StorageManager::EnforceQuota(dir, 1.0), 0);
    CleanDir(dir);
}

TEST_CASE(performance_monitor_sampling) {
    CHECK_NEAR(PerformanceMonitor::PercentFromTicks(50, 100), 50.0, 1e-9);
    CHECK_NEAR(PerformanceMonitor::PercentFromTicks(0, 0), 0.0, 1e-9);
    CHECK_NEAR(PerformanceMonitor::PercentFromTicks(200, 100), 100.0, 1e-9);
    PerformanceMonitor pm;
    pm.Init(L"C:\\");
    pm.Sample();  // primes deltas
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    const PerfSample s = pm.Sample();
    CHECK(s.cpuSystemPercent >= 0.0 && s.cpuSystemPercent <= 100.0);
    CHECK(s.ramTotalMB > 1024.0);
    CHECK(s.ramUsedMB > 0.0 && s.ramUsedMB <= s.ramTotalMB + 1.0);
    CHECK(s.processRamMB > 0.5);
    CHECK(s.diskTotalBytes > 0);
    CHECK(s.diskFreeBytes <= s.diskTotalBytes);
    CHECK(s.gpuEncodePercent >= 0.0);
    pm.Shutdown();
}

TEST_CASE(trigger_external_event) {
    Settings s;
    const std::string name = "UnitTest_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64());
    s.triggers.externalEnabled = true;
    s.triggers.externalEventName = name;
    s.triggers.preSeconds = 7;
    s.triggers.postSeconds = 3;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<TriggerEvent> events;
    EventTriggerEngine eng;
    eng.Initialize(s, [&](const TriggerEvent& ev) {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back(ev);
        cv.notify_all();
    });
    // Wait until the engine thread has created the event object.
    const std::wstring obj = EventTriggerEngine::ExternalEventObjectName(name);
    HANDLE h = nullptr;
    for (int i = 0; i < 100 && !h; ++i) {
        h = OpenEventW(EVENT_MODIFY_STATE, FALSE, obj.c_str());
        if (!h) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(h != nullptr);
    if (h) {
        SetEvent(h);
        CloseHandle(h);
    }
    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, std::chrono::seconds(3), [&] { return !events.empty(); });
    }
    CHECK_EQ(events.size(), static_cast<size_t>(1));
    if (!events.empty()) {
        CHECK_EQ(events[0].source, std::wstring(L"external"));
        CHECK_EQ(events[0].preSeconds, 7);
        CHECK_EQ(events[0].postSeconds, 3);
    }
    eng.Shutdown();
    CHECK(OpenEventW(EVENT_MODIFY_STATE, FALSE, obj.c_str()) == nullptr);  // event object destroyed on shutdown
}

TEST_CASE(trigger_loudness_hysteresis) {
    Settings s;
    s.triggers.loudnessEnabled = true;
    s.triggers.loudnessThresholdDb = -10.0;
    s.triggers.preSeconds = 5;
    s.triggers.postSeconds = 2;
    std::mutex mu;
    std::vector<TriggerEvent> events;
    EventTriggerEngine eng;
    eng.Initialize(s, [&](const TriggerEvent& ev) {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back(ev);
    });
    eng.UpdateAudioLevel(1, -30.0f);  // quiet: no trigger
    CHECK_EQ(events.size(), static_cast<size_t>(0));
    eng.UpdateAudioLevel(1, -9.5f);   // above threshold: trigger
    CHECK_EQ(events.size(), static_cast<size_t>(1));
    eng.UpdateAudioLevel(1, -5.0f);   // still loud: armed == false -> no duplicate
    CHECK_EQ(events.size(), static_cast<size_t>(1));
    eng.UpdateAudioLevel(3, -12.0f);  // dropped by 3 dB but cooldown (2 s) not passed -> still not armed
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    eng.UpdateAudioLevel(3, -20.0f);
    eng.UpdateAudioLevel(1, -2.0f);   // still within cooldown -> no trigger
    CHECK_EQ(events.size(), static_cast<size_t>(1));
    // After cooldown and re-arming below threshold - 3 dB a new loud event fires.
    std::this_thread::sleep_for(std::chrono::milliseconds(3100));
    eng.UpdateAudioLevel(1, -20.0f);  // re-arm
    eng.UpdateAudioLevel(1, -8.0f);   // trigger again
    CHECK_EQ(events.size(), static_cast<size_t>(2));
    if (events.size() >= 2) {
        CHECK_EQ(events[1].source, std::wstring(L"loudness"));
        CHECK_EQ(events[1].preSeconds, 5);
        CHECK_EQ(events[1].postSeconds, 2);
        CHECK_EQ(events[1].name, std::wstring(L"Loudness"));
    }
    // Disabled loudness does nothing.
    s.triggers.loudnessEnabled = false;
    eng.ApplySettings(s);
    eng.UpdateAudioLevel(1, 0.0f);
    CHECK_EQ(events.size(), static_cast<size_t>(2));
    eng.Shutdown();
}

TEST_CASE(trigger_custom_hotkeys) {
    Settings s;
    s.triggers.customHotkeys.push_back({"Epic moment", "Ctrl+Alt+F11", 20, 5, true});
    s.triggers.customHotkeys.push_back({"Disabled", "Ctrl+Alt+F12", 10, 0, false});
    std::mutex mu;
    std::vector<TriggerEvent> events;
    EventTriggerEngine eng;
    eng.Initialize(s, [&](const TriggerEvent& ev) {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back(ev);
    });
    eng.NotifyCustomHotkey(0);
    eng.NotifyCustomHotkey(1);  // disabled -> ignored
    eng.NotifyCustomHotkey(5);  // out of range -> ignored
    CHECK_EQ(events.size(), static_cast<size_t>(1));
    if (!events.empty()) {
        CHECK_EQ(events[0].source, std::wstring(L"hotkey"));
        CHECK_EQ(events[0].name, std::wstring(L"Epic moment"));
        CHECK_EQ(events[0].preSeconds, 20);
        CHECK_EQ(events[0].postSeconds, 5);
    }
    eng.Shutdown();
}

TEST_CASE(trigger_log_watch) {
    const std::wstring dir = TestDir(L"logwatch");
    CleanDir(dir);
    const std::wstring logFile = JoinPath(dir, L"game.log");
    WriteBytes(logFile, "old line GAME EVENT ignored\n");
    Settings s;
    s.triggers.fileWatchEnabled = true;
    s.triggers.watchFile = WideToUtf8(logFile);
    s.triggers.watchPattern = "GAME EVENT";
    s.triggers.preSeconds = 4;
    s.triggers.postSeconds = 1;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<TriggerEvent> events;
    EventTriggerEngine eng;
    eng.Initialize(s, [&](const TriggerEvent& ev) {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back(ev);
        cv.notify_all();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, logFile.c_str(), L"ab") == 0 && f) {
            const char* line = "12:00:01 GAME EVENT something happened\n";
            std::fwrite(line, 1, std::strlen(line), f);
            std::fclose(f);
        }
    }
    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, std::chrono::seconds(4), [&] { return !events.empty(); });
    }
    CHECK_EQ(events.size(), static_cast<size_t>(1));
    if (!events.empty()) {
        CHECK_EQ(events[0].source, std::wstring(L"log"));
        CHECK_EQ(events[0].name, std::wstring(L"GAME EVENT"));
        CHECK_EQ(events[0].preSeconds, 4);
        CHECK_EQ(events[0].postSeconds, 1);
    }
    eng.Shutdown();
    CleanDir(dir);
}

TEST_CASE(gallery_list_rename_delete_and_trim) {
    const std::wstring dir = TestDir(L"gallery");
    CleanDir(dir);
    const std::wstring gameDir = JoinPath(dir, L"MyGame");
    EnsureDir(gameDir);
    WriteBytes(JoinPath(dir, L"b.mp4"), std::string(500, 'b'));
    WriteBytes(JoinPath(gameDir, L"a.mp4"), std::string(300, 'a'));
    WriteBytes(JoinPath(dir, L"notes.txt"), "ignored");

    GalleryManager gm(dir);
    auto items = gm.List(GallerySort::NameAsc);
    CHECK_EQ(items.size(), static_cast<size_t>(2));
    if (items.size() == 2) {
        CHECK_EQ(items[0].fileName, std::wstring(L"a.mp4"));
        CHECK_EQ(items[0].game, std::wstring(L"MyGame"));
        CHECK_EQ(items[0].sizeBytes, static_cast<uint64_t>(300));
        CHECK_EQ(items[1].fileName, std::wstring(L"b.mp4"));
        CHECK_EQ(items[1].game, std::wstring(L""));
    }
    auto bySize = gm.List(GallerySort::SizeDesc);
    CHECK(!bySize.empty());
    if (!bySize.empty()) CHECK_EQ(bySize[0].fileName, std::wstring(L"b.mp4"));

    // Rename + conflict handling.
    const std::wstring oldPath = JoinPath(dir, L"b.mp4");
    WriteBytes(JoinPath(dir, L"existing.mp4"), "x");
    std::wstring newPath, err;
    CHECK(!gm.Rename(oldPath, L"existing", &newPath, &err));
    CHECK(err.find(L"уже существует") != std::wstring::npos);
    err.clear();
    std::wstring renamed;
    CHECK(gm.Rename(oldPath, L"renamed", &renamed, &err));
    CHECK_EQ(renamed, JoinPath(dir, L"renamed.mp4"));
    CHECK(FileExists(renamed));
    CHECK(!FileExists(oldPath));
    {
        auto after = gm.List(GallerySort::NameAsc);
        bool foundRenamed = false;
        for (const auto& it : after) {
            if (it.fileName == L"renamed.mp4") foundRenamed = true;
        }
        CHECK(foundRenamed);
    }
    CHECK(gm.Delete(renamed, &err));
    CHECK(!FileExists(renamed));
    err.clear();
    CHECK(!gm.Delete(renamed, &err));

    // Trim needs the FFmpeg CLI to generate a real test clip.
    if (!FindFfmpeg().empty()) {
        const std::wstring clip = JoinPath(dir, L"clip.mp4");
        CHECK(MakeClip(clip, 3));
        if (FileExists(clip)) {
            auto list = gm.List(GallerySort::DateDesc);
            uint64_t fullSize = 0;
            for (const auto& it : list) {
                if (it.fileName == L"clip.mp4") fullSize = it.sizeBytes;
            }
            CHECK(fullSize > 1000);
            std::wstring trimmed;
            CHECK(gm.Trim(clip, 0.5, 1.5, &trimmed, &err));
            CHECK(FileExists(trimmed));
            MediaRemuxer::MediaInfo info;
            CHECK(MediaRemuxer::Probe(trimmed, info));
            CHECK(info.durationSec > 0.35 && info.durationSec < 0.8);
            // Invalid range fails cleanly.
            std::wstring badOut;
            CHECK(!gm.Trim(clip, 2.0, 1.0, &badOut, &err));
            err.clear();
            CHECK(!gm.Trim(clip, 50.0, 60.0, &badOut, &err));
            CHECK(!gm.Delete(JoinPath(dir, L"does_not_exist.mp4"), &err));
        }
    }
    CleanDir(dir);
}

TEST_CASE(recording_session_byte_limit_drops_video_until_keyframe) {
    RecordingSession session(64, 4096);
    RecordingSessionConfig cfg;
    cfg.directory = TestDir(L"rec_byte_budget");
    cfg.baseName = L"queue_budget";
    std::string err;
    const bool started = session.Start(cfg, {}, &err);
    CHECK(started);
    if (!started) return;

    Packet key;
    key.flags = kPacketFlagKeyframe;
    key.data.reserve(8192);
    key.data.resize(128);  // Charge the retained capacity, not only the payload.
    session.Enqueue(std::move(key));
    Packet delta;
    delta.data.resize(100);
    session.Enqueue(std::move(delta));
    Packet audio;
    audio.track = kTrackSystemAudio;
    audio.data.resize(100);
    session.Enqueue(std::move(audio));
    session.Stop();

    const auto stats = session.Stats();
    CHECK_EQ(stats.droppedPackets, 2ULL);
    CHECK_EQ(stats.droppedFrames, 2ULL);
    CHECK_EQ(stats.bytesEnqueued, 100ULL);
    CHECK(stats.peakPendingBytes >= 100 && stats.peakPendingBytes <= 4096);
    CHECK_EQ(stats.pendingBytes, static_cast<size_t>(0));
}

TEST_CASE(recording_session_recover_mkv_part) {
    const std::wstring dir = TestDir(L"recover");
    CleanDir(dir);
    WriteBytes(JoinPath(dir, L"Test_2026.srpart.mkv"), "fake mkv data");
    WriteBytes(JoinPath(dir, L"other.txt"), "ignored");
    int calls = 0;
    const int recovered = RecordingSession::RecoverIncompleteFiles(dir, [&](const std::wstring& path, bool ok) {
        ++calls;
        CHECK(ok);
        CHECK(path.find(L".srpart") == std::wstring::npos);
    });
    CHECK_EQ(recovered, 1);
    CHECK_EQ(calls, 1);
    CHECK(FileExists(JoinPath(dir, L"Test_2026.mkv")));
    CHECK(!FileExists(JoinPath(dir, L"Test_2026.srpart.mkv")));
    CHECK(FileExists(JoinPath(dir, L"other.txt")));
    CleanDir(dir);
}

TEST_CASE(appcore_settings_validation_and_actions) {
    const std::wstring dir = TestDir(L"appcore");
    CleanDir(dir);
    const std::wstring file = JoinPath(dir, L"settings.json");
    DeleteFileW(file.c_str());
    AppCore core;
    core.Initialize(file);
    Settings s = core.SnapshotSettings();
    CHECK_EQ(s.video.width, 1920);
    CHECK(!core.Recorder().IsReplayEnabled());

    // Invalid hotkeys (duplicate) must be rejected and previous registrations restored.
    Settings bad = s;
    bad.hotkeys.record = "Ctrl+Alt+Shift+F17";
    bad.hotkeys.saveReplay = "Ctrl+Alt+Shift+F17";
    std::wstring err;
    CHECK(!core.ApplySettings(bad, &err));
    CHECK(!err.empty());
    CHECK(err.find(L"два действия") != std::wstring::npos);
    // Previously registered hotkeys still work.
    std::string serr;
    CHECK(core.Hotkeys().Validate(s.hotkeys.record, kHotkeyRecord, &serr));

    // Invalid syntax for a custom hotkey is rejected too.
    Settings bad2 = s;
    bad2.triggers.customHotkeys.push_back({"Bad", "Ctrl+NopeKey", 10, 5, true});
    err.clear();
    CHECK(!core.ApplySettings(bad2, &err));
    CHECK(!err.empty());

    // Valid settings apply and are persisted.
    Settings good = s;
    good.hotkeys.record = "Ctrl+Alt+Shift+F15";
    good.replay.durationSec = 120;
    good.video.bitrateMbps = 25;
    err.clear();
    CHECK(core.ApplySettings(good, &err));
    CHECK(err.empty());
    SettingsManager reload(file);
    CHECK(reload.Load());
    CHECK_EQ(reload.Snapshot().hotkeys.record, std::string("Ctrl+Alt+Shift+F15"));
    CHECK_EQ(reload.Snapshot().replay.durationSec, 120);
    CHECK_EQ(core.SnapshotSettings().video.bitrateMbps, 25);

    // Mic toggle hotkey updates state and persisted settings.
    CHECK(!core.Recorder().IsMicMuted());
    core.HandleHotkey(kHotkeyToggleMic);
    CHECK(core.Recorder().IsMicMuted());
    CHECK(core.Config().Snapshot().audio.micMuted);
    core.HandleHotkey(kHotkeyToggleMic);
    CHECK(!core.Recorder().IsMicMuted());

    // Saving a replay while replay is disabled is a no-op (no crash, no file).
    core.HandleHotkey(kHotkeySaveReplay);

    // Custom trigger hotkey notification with no triggers is harmless; out of range too.
    core.HandleHotkey(kHotkeyCustomBase + 3);

    core.Shutdown();
    CleanDir(dir);
}

TEST_CASE(process_name_normalization) {
    CHECK_EQ(NormalizeProcessName("Cyberpunk2077"), std::string("cyberpunk2077.exe"));
    CHECK_EQ(NormalizeProcessName("GAME.EXE"), std::string("game.exe"));
    CHECK_EQ(NormalizeProcessName("C:\\Games\\My Game\\game.Exe"), std::string("game.exe"));
    CHECK_EQ(NormalizeProcessName("  chrome.exe  "), std::string("chrome.exe"));
    CHECK_EQ(NormalizeProcessName("data.bin"), std::string("data.bin"));
    CHECK(NormalizeProcessName("   ").empty());
    CHECK_EQ(NormalizeProcessName("C:/Portable/app.exe"), std::string("app.exe"));
}

TEST_CASE(process_watcher_reports_start_and_exit) {
    const std::wstring dir = TestDir(L"watch");
    CleanDir(dir);
    const std::wstring unique = L"sr_watch_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    const std::wstring exePath = JoinPath(dir, unique + L".exe");
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    CHECK(CopyFileW(JoinPath(sys, L"PING.EXE").c_str(), exePath.c_str(), FALSE));

    Settings s;
    AppAutoRule rule;
    rule.process = WideToUtf8(unique);  // without ".exe" on purpose
    rule.enableReplay = true;
    rule.enabled = true;
    s.autoRules.push_back(rule);

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<std::string, bool>> events;
    ProcessWatcher pw;
    pw.SetScanIntervalMs(120);
    pw.Initialize([&](const AppAutoRule& r, bool started) {
        std::lock_guard<std::mutex> lk(mu);
        events.emplace_back(r.process, started);
        cv.notify_all();
    });
    pw.ApplyRules(s.autoRules);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(pw.ActiveProcesses().empty());

    // Launch a uniquely named copy of ping.exe that runs for about two seconds.
    std::wstring cmd = L"\"" + exePath + L"\" -n 3 127.0.0.1";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    CHECK(CreateProcessW(exePath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0);
    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, std::chrono::seconds(3), [&] { return !events.empty(); });
    }
    CHECK(events.size() >= 1);
    if (!events.empty()) {
        CHECK(events[0].second == true);
        CHECK_EQ(events[0].first, WideToUtf8(unique) + ".exe");
    }
    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, std::chrono::seconds(6), [&] { return events.size() >= 2; });
    }
    CHECK(events.size() >= 2);
    if (events.size() >= 2) CHECK(events[1].second == false);
    if (pi.hProcess) {
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    pw.ApplyRules({});
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(pw.ActiveProcesses().empty());
    pw.Shutdown();
    CleanDir(dir);
}

TEST_CASE(settings_auto_rules_roundtrip) {
    const std::wstring dir = TestDir(L"auto_rules_cfg");
    CleanDir(dir);
    const std::wstring file = JoinPath(dir, L"settings.json");
    DeleteFileW(file.c_str());
    {
        SettingsManager sm(file);
        sm.Modify([](Settings& s) {
            AppAutoRule a;
            a.process = "Cyberpunk2077.exe";
            a.enableReplay = true;
            a.startRecording = true;
            a.enabled = true;
            s.autoRules.push_back(a);
            AppAutoRule b;
            b.process = "notepad.exe";
            b.enableReplay = false;
            b.startRecording = false;
            b.enabled = false;
            s.autoRules.push_back(b);
        });
        CHECK(sm.Save());
    }
    {
        SettingsManager sm(file);
        CHECK(sm.Load());
        Settings s = sm.Snapshot();
        CHECK_EQ(s.autoRules.size(), static_cast<size_t>(2));
        if (s.autoRules.size() == 2) {
            CHECK_EQ(s.autoRules[0].process, std::string("Cyberpunk2077.exe"));
            CHECK(s.autoRules[0].enableReplay);
            CHECK(s.autoRules[0].startRecording);
            CHECK(s.autoRules[0].enabled);
            CHECK_EQ(s.autoRules[1].process, std::string("notepad.exe"));
            CHECK(!s.autoRules[1].enableReplay);
            CHECK(!s.autoRules[1].enabled);
        }
    }
    CleanDir(dir);
}

TEST_CASE(appcore_autostart_rule_enables_and_disables_replay) {
    const std::wstring dir = TestDir(L"appcore_auto");
    CleanDir(dir);
    const std::wstring file = JoinPath(dir, L"settings.json");
    DeleteFileW(file.c_str());
    AppCore core;
    core.Initialize(file);
    if (!core.Hardware().nvenc.available) {
        // GPU integration scenarios are skipped on machines without NVENC (e.g. CI runners).
        core.Shutdown();
        CleanDir(dir);
        return;
    }
    Settings s = core.SnapshotSettings();
    AppAutoRule rule;
    rule.process = "sr_tests";  // the test executable itself is running right now
    rule.enableReplay = true;
    rule.startRecording = false;
    rule.enabled = true;
    s.autoRules.push_back(rule);
    std::wstring err;
    CHECK(core.ApplySettings(s, &err));
    bool enabled = false;
    for (int i = 0; i < 120 && !enabled; ++i) {
        enabled = core.Recorder().IsReplayEnabled();
        if (!enabled) Sleep(50);
    }
    CHECK(enabled);
    CHECK(!core.ActiveAutoProcesses().empty());

    // Manual override: the user turns replay off while the rule is active -> automation must not re-enable it.
    core.SetReplayEnabled(false);
    CHECK(!core.Recorder().IsReplayEnabled());
    Sleep(2400);  // longer than the watcher scan interval
    CHECK(!core.Recorder().IsReplayEnabled());

    // Removing the rule releases automation state; replay stays off because the user turned it off.
    s.autoRules.clear();
    CHECK(core.ApplySettings(s, &err));
    Sleep(300);
    CHECK(!core.Recorder().IsReplayEnabled());

    // Now the user enables replay manually and a rule for the running process is added: automation must not
    // take ownership, so after the rule is removed the manually enabled replay remains on.
    core.SetReplayEnabled(true);
    CHECK(core.Recorder().IsReplayEnabled());
    rule.process = "sr_tests.exe";
    rule.enableReplay = true;
    s.autoRules.push_back(rule);
    CHECK(core.ApplySettings(s, &err));
    Sleep(500);
    s.autoRules.clear();
    CHECK(core.ApplySettings(s, &err));
    Sleep(300);
    CHECK(core.Recorder().IsReplayEnabled());

    core.SetReplayEnabled(false);
    core.Shutdown();
    CleanDir(dir);
}

TEST_CASE(adaptive_preset_selection) {
    CHECK_EQ(AdaptivePresetName("P4", 0), std::string("P4"));
    CHECK_EQ(AdaptivePresetName("P4", 1), std::string("P3"));
    CHECK_EQ(AdaptivePresetName("P4", 2), std::string("P2"));
    CHECK_EQ(AdaptivePresetName("P4", 3), std::string("P1"));
    CHECK_EQ(AdaptivePresetName("P4", 9), std::string("P1"));  // never faster than P1
    CHECK_EQ(AdaptivePresetName("P1", 2), std::string("P1"));
    CHECK_EQ(AdaptivePresetName("P7", 2), std::string("P5"));
    CHECK_EQ(AdaptivePresetName("P2", 1), std::string("P1"));
    CHECK_EQ(AdaptivePresetName("garbage", 1), std::string("P3"));  // unknown base -> P4 default
    CHECK_EQ(AdaptivePresetName("P5", -3), std::string("P5"));      // negative steps are ignored
}

TEST_CASE(update_checker_version_compare) {
    CHECK_EQ(UpdateChecker::CompareVersions("0.3.0", "0.2.1"), 1);
    CHECK_EQ(UpdateChecker::CompareVersions("v0.3.0", "0.3.0"), 0);
    CHECK_EQ(UpdateChecker::CompareVersions("0.2.1", "0.3.0"), -1);
    CHECK_EQ(UpdateChecker::CompareVersions("0.10.0", "0.9.9"), 1);
    CHECK_EQ(UpdateChecker::CompareVersions("1.0", "1.0.0"), 0);
    CHECK_EQ(UpdateChecker::CompareVersions("0.3.1", "0.3.0"), 1);
    CHECK_EQ(UpdateChecker::CompareVersions("0.3.0-beta", "0.3.0"), 0);  // numeric components only
    CHECK_EQ(UpdateChecker::CompareVersions("bad", "bad"), 0);
}

TEST_CASE(update_checker_parse_github_release) {
    const std::string json = R"({
      "tag_name": "v0.3.0",
      "body": "Clip editor and auto-update",
      "html_url": "https://github.com/ppdma/ScreenReplay/releases/tag/v0.3.0",
      "assets": [
        {"name": "ScreenReplay-0.3.0-setup.exe", "browser_download_url": "https://example.invalid/ScreenReplay-0.3.0-setup.exe", "size": 57000000, "digest": "sha256:ABCDEF0123"},
        {"name": "ScreenReplay-0.3.0-portable-win64.zip", "browser_download_url": "https://example.invalid/ScreenReplay-0.3.0-portable-win64.zip", "size": 80000000}
      ]
    })";
    UpdateInfo info;
    std::string err;
    CHECK(UpdateChecker::ParseLatestRelease(json, "0.2.1", false, info, &err));
    CHECK(info.available);
    CHECK_EQ(info.version, std::string("0.3.0"));
    CHECK_EQ(info.notes, std::string("Clip editor and auto-update"));
    CHECK_EQ(info.assetName, std::wstring(L"ScreenReplay-0.3.0-setup.exe"));  // installed copy prefers the installer
    CHECK_EQ(info.assetSize, static_cast<int64_t>(57000000));
    CHECK_EQ(info.assetSha256, std::string("abcdef0123"));
    CHECK_EQ(info.htmlUrl, std::wstring(L"https://github.com/ppdma/ScreenReplay/releases/tag/v0.3.0"));

    UpdateInfo portable;
    CHECK(UpdateChecker::ParseLatestRelease(json, "0.2.1", true, portable, &err));
    CHECK(portable.available);
    CHECK_EQ(portable.assetName, std::wstring(L"ScreenReplay-0.3.0-portable-win64.zip"));
    CHECK(portable.assetSha256.empty());

    UpdateInfo same;
    CHECK(UpdateChecker::ParseLatestRelease(json, "0.3.0", false, same, &err));
    CHECK(!same.available);
    CHECK_EQ(same.version, std::string("0.3.0"));

    UpdateInfo older;
    CHECK(UpdateChecker::ParseLatestRelease(json, "0.4.0", false, older, &err));
    CHECK(!older.available);

    UpdateInfo bad;
    CHECK(!UpdateChecker::ParseLatestRelease("not json", "0.2.1", false, bad, &err));
    CHECK(!err.empty());
    CHECK(!UpdateChecker::ParseLatestRelease("{\"assets\":[]}", "0.2.1", false, bad, &err));
}

TEST_CASE(appcore_hotkey_conflicts_warn_but_do_not_block_settings) {
    // Reproduces a PC where NVIDIA overlay owns Alt+F9 and a newly chosen combo is also occupied:
    // the other defaults must still register, settings must save, and reassigning one key must work.
    const std::wstring dir = TestDir(L"appcore_hotkeys");
    CleanDir(dir);
    const std::wstring file = JoinPath(dir, L"settings.json");
    DeleteFileW(file.c_str());
    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    if (!RegisterHotKey(nullptr, 0x7ABD, mods, VK_F18)) {
        std::printf("  (could not reserve Ctrl+Alt+Shift+F18, skipping hotkey conflict test)\n");
        CleanDir(dir);
        return;
    }
    const bool altF9Held = RegisterHotKey(nullptr, 0x7ABE, MOD_ALT | MOD_NOREPEAT, VK_F9) != FALSE;

    AppCore core;
    core.Initialize(file);
    std::string herr;
    if (altF9Held) CHECK(core.Hotkeys().Validate("Alt+F8", kHotkeyToggleReplay, &herr));  // still registered despite Alt+F9 being taken

    Settings s = core.SnapshotSettings();
    s.hotkeys.record = "Ctrl+Alt+Shift+F18";     // occupied externally
    s.hotkeys.saveReplay = "Ctrl+Alt+Shift+F16"; // free
    s.video.bitrateMbps = 23;
    std::wstring err;
    CHECK(core.ApplySettings(s, &err));
    CHECK(err.find(L"занята") != std::wstring::npos);
    CHECK_EQ(core.SnapshotSettings().video.bitrateMbps, 23);  // unrelated settings were applied
    CHECK_EQ(core.SnapshotSettings().hotkeys.record, std::string("Ctrl+Alt+Shift+F18"));
    CHECK_EQ(core.SnapshotSettings().hotkeys.saveReplay, std::string("Ctrl+Alt+Shift+F16"));
    CHECK(core.Hotkeys().Validate("Ctrl+Alt+Shift+F16", kHotkeySaveReplay, &herr));  // free combo is registered
    {
        SettingsManager reload(file);
        CHECK(reload.Load());
        CHECK_EQ(reload.Snapshot().hotkeys.saveReplay, std::string("Ctrl+Alt+Shift+F16"));
        CHECK_EQ(reload.Snapshot().video.bitrateMbps, 23);
    }

    // Reassigning the conflicting key to a free combo saves cleanly and registers it.
    s.hotkeys.record = "Ctrl+Alt+Shift+F17";
    err.clear();
    CHECK(core.ApplySettings(s, &err));
    CHECK(err.empty());
    CHECK(core.Hotkeys().Validate("Ctrl+Alt+Shift+F17", kHotkeyRecord, &herr));

    // Syntax errors / duplicates among own actions are still hard errors and do not change saved settings.
    Settings bad = s;
    bad.hotkeys.toggleReplay = bad.hotkeys.record;
    err.clear();
    CHECK(!core.ApplySettings(bad, &err));
    CHECK(err.find(L"два действия") != std::wstring::npos);
    CHECK_EQ(core.SnapshotSettings().hotkeys.record, std::string("Ctrl+Alt+Shift+F17"));

    core.Shutdown();
    UnregisterHotKey(nullptr, 0x7ABD);
    if (altF9Held) UnregisterHotKey(nullptr, 0x7ABE);
    CleanDir(dir);
}

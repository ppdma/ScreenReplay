#include "test_framework.h"

#include "common/Common.h"
#include "common/Json.h"
#include "common/Settings.h"

using namespace sr;

TEST_CASE(json_roundtrip) {
    const std::string src = R"({"a":1,"b":"x\ny \"q\"","c":[true,false,null,2.5],"d":{"k":"v"}})";
    std::string err;
    Json j = Json::Parse(src, &err);
    CHECK(err.empty());
    CHECK(j.IsObject());
    CHECK_EQ(j.GetInt("a"), 1);
    CHECK_EQ(j.GetString("b"), std::string("x\ny \"q\""));
    CHECK_EQ(j.At("c").Size(), static_cast<size_t>(4));
    CHECK(j.At("c")[0].AsBool());
    CHECK(!j.At("c")[1].AsBool());
    CHECK(j.At("c")[2].IsNull());
    CHECK_NEAR(j.At("c")[3].AsDouble(), 2.5, 1e-9);
    CHECK_EQ(j.At("d").GetString("k"), std::string("v"));

    const std::string dumped = j.Dump();
    Json j2 = Json::Parse(dumped, &err);
    CHECK(err.empty());
    CHECK_EQ(j2.GetInt("a"), 1);
    CHECK_EQ(j2.GetString("b"), std::string("x\ny \"q\""));
    CHECK_EQ(j2.At("c").Size(), static_cast<size_t>(4));
    CHECK_EQ(j2.At("d").GetString("k"), std::string("v"));

    Json arr = Json::Array();
    arr.Push(1);
    arr.Push("two");
    CHECK_EQ(arr.Dump(0), std::string("[1,\"two\"]"));
    CHECK_EQ(Json::Object().Dump(), std::string("{}"));
}

TEST_CASE(json_invalid) {
    std::string err;
    Json j = Json::Parse("{", &err);
    CHECK(j.IsNull());
    CHECK(!err.empty());
    err.clear();
    Json::Parse("{\"a\":1} trailing", &err);
    CHECK(!err.empty());
    err.clear();
    Json j3 = Json::Parse("[1,2,3]", &err);
    CHECK(err.empty());
    CHECK_EQ(j3.Size(), static_cast<size_t>(3));
    CHECK_EQ(j3.GetInt("missing", 7), 7);
    CHECK_EQ(Json::Object().GetBool("x", true), true);
}

TEST_CASE(settings_defaults_balanced) {
    SettingsManager sm(JoinPath(DefaultDataDir(), L"unit_test_nonexistent_settings.json"));
    Settings s = sm.Snapshot();
    CHECK_EQ(s.profile, std::string("balanced"));
    CHECK_EQ(s.video.codec, std::string("h264"));
    CHECK_EQ(s.video.width, 1920);
    CHECK_EQ(s.video.height, 1080);
    CHECK_EQ(s.video.fps, 60);
    CHECK_EQ(s.video.bitrateMbps, 20);
    CHECK_EQ(s.replay.durationSec, 300);
    CHECK(s.video.gpuScaling);
    CHECK(!s.video.lookahead);
    CHECK_EQ(s.hotkeys.record, std::string("Alt+F9"));
    CHECK_EQ(s.hotkeys.saveReplay, std::string("Alt+F10"));
    CHECK_EQ(s.hotkeys.toggleReplay, std::string("Alt+F8"));
    CHECK_EQ(s.hotkeys.toggleMic, std::string("Alt+F7"));
    CHECK_EQ(s.hotkeys.openUi, std::string("Alt+F6"));
    CHECK_EQ(s.hotkeys.screenshot, std::string("Alt+F12"));
}

TEST_CASE(settings_save_load_roundtrip) {
    const std::wstring dir = JoinPath(DefaultDataDir(), L"test_tmp");
    EnsureDir(dir);
    const std::wstring file = JoinPath(dir, L"settings_roundtrip.json");
    DeleteFileW(file.c_str());
    {
        SettingsManager sm(file);
        sm.Modify([](Settings& s) {
            s.video.codec = "hevc";
            s.video.width = 2560;
            s.video.height = 1440;
            s.video.fps = 120;
            s.video.bitrateMbps = 75;
            s.video.rateControl = "vbr";
            s.video.container = "mkv";
            s.audio.micEnabled = true;
            s.audio.micGain = 1.5f;
            s.audio.appProcessName = "game \"X\"\\test.exe";
            s.replay.durationSec = 900;
            s.replay.storageMode = "disk";
            s.hotkeys.record = "Ctrl+Shift+F9";
            s.triggers.preSeconds = 45;
            s.triggers.postSeconds = 20;
            s.triggers.customHotkeys.push_back({"Epic moment", "Ctrl+Alt+F11", 20, 5, true});
            s.recording.organizeByGame = false;
            s.performance.maxQueuePackets = 256;
            s.general.autoUpdate = false;
        });
        CHECK(sm.Save());
    }
    {
        SettingsManager sm(file);
        CHECK(sm.Load());
        Settings s = sm.Snapshot();
        CHECK_EQ(s.video.codec, std::string("hevc"));
        CHECK_EQ(s.video.width, 2560);
        CHECK_EQ(s.video.height, 1440);
        CHECK_EQ(s.video.fps, 120);
        CHECK_EQ(s.video.bitrateMbps, 75);
        CHECK_EQ(s.video.rateControl, std::string("vbr"));
        CHECK_EQ(s.video.container, std::string("mkv"));
        CHECK(s.audio.micEnabled);
        CHECK_NEAR(s.audio.micGain, 1.5, 1e-6);
        CHECK_EQ(s.audio.appProcessName, std::string("game \"X\"\\test.exe"));
        CHECK_EQ(s.replay.durationSec, 900);
        CHECK_EQ(s.replay.storageMode, std::string("disk"));
        CHECK_EQ(s.hotkeys.record, std::string("Ctrl+Shift+F9"));
        CHECK_EQ(s.triggers.preSeconds, 45);
        CHECK_EQ(s.triggers.postSeconds, 20);
        CHECK_EQ(s.triggers.customHotkeys.size(), static_cast<size_t>(1));
        CHECK_EQ(s.triggers.customHotkeys[0].name, std::string("Epic moment"));
        CHECK_EQ(s.triggers.customHotkeys[0].hotkey, std::string("Ctrl+Alt+F11"));
        CHECK_EQ(s.triggers.customHotkeys[0].preSeconds, 20);
        CHECK_EQ(s.triggers.customHotkeys[0].postSeconds, 5);
        CHECK(!s.recording.organizeByGame);
        CHECK_EQ(s.performance.maxQueuePackets, 256);
        CHECK(!s.general.autoUpdate);
    }
    DeleteFileW(file.c_str());
}

TEST_CASE(settings_clamping_and_profiles) {
    // Invalid values must be clamped / defaulted when loaded.
    const wchar_t* bad = LR"({"profile":"custom","video":{"codec":"vp9","width":99999,"height":10,"fps":1000,"bitrateMbps":9999,"rateControl":"weird","cq":0,"container":"avi","encoderPreset":"P9"},"replay":{"durationSec":100000,"storageMode":"tape"},"audio":{"aacBitrateKbps":5}})";
    Json j = Json::Parse(WideToUtf8(bad));
    const std::wstring file = JoinPath(DefaultDataDir(), L"test_tmp\\settings_bad.json");
    EnsureDir(ParentDir(file));
    {
        FILE* f = nullptr;
        _wfopen_s(&f, file.c_str(), L"wb");
        CHECK(f != nullptr);
        if (f) {
            const std::string text = WideToUtf8(bad);
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
        }
    }
    SettingsManager sm(file);
    CHECK(sm.Load());
    Settings s = sm.Snapshot();
    CHECK_EQ(s.video.codec, std::string("h264"));
    CHECK_EQ(s.video.width, 7680);
    CHECK_EQ(s.video.height, 240);
    CHECK_EQ(s.video.fps, 240);
    CHECK_EQ(s.video.bitrateMbps, 150);
    CHECK_EQ(s.video.rateControl, std::string("cbr"));
    CHECK_EQ(s.video.cq, 1);
    CHECK_EQ(s.video.container, std::string("mp4"));
    CHECK_EQ(s.video.encoderPreset, std::string("P4"));
    CHECK_EQ(s.replay.durationSec, 3600);
    CHECK_EQ(s.replay.storageMode, std::string("auto"));
    CHECK_EQ(s.audio.aacBitrateKbps, 64);
    DeleteFileW(file.c_str());

    Settings p;
    ApplyProfile(p, "economy");
    CHECK_EQ(p.video.width, 1280);
    CHECK_EQ(p.video.height, 720);
    CHECK_EQ(p.video.fps, 30);
    CHECK_EQ(p.video.bitrateMbps, 8);
    CHECK_EQ(p.profile, std::string("economy"));
    ApplyProfile(p, "high");
    CHECK_EQ(p.video.codec, std::string("hevc"));
    CHECK_EQ(p.video.width, 2560);
    ApplyProfile(p, "max");
    CHECK(p.video.sourceResolution);
    CHECK_EQ(p.video.bitrateMbps, 100);
    p.video.fps = 42;
    ApplyProfile(p, "custom");
    CHECK_EQ(p.video.fps, 42);
    CHECK_EQ(p.profile, std::string("custom"));
}

TEST_CASE(settings_corrupt_file) {
    const std::wstring file = JoinPath(DefaultDataDir(), L"test_tmp\\settings_corrupt.json");
    EnsureDir(ParentDir(file));
    FILE* f = nullptr;
    _wfopen_s(&f, file.c_str(), L"wb");
    if (f) {
        std::fputs("{not valid json", f);
        std::fclose(f);
    }
    SettingsManager sm(file);
    CHECK(!sm.Load());
    CHECK_EQ(sm.Snapshot().video.width, 1920);  // defaults survive corruption
    DeleteFileW(file.c_str());
}

TEST_CASE(hotkey_bindings_list) {
    Settings s;
    auto list = HotkeyBindings(s);
    CHECK_EQ(list.size(), static_cast<size_t>(7));
    CHECK(list[0].target == &s.hotkeys.record);
    list[0].target[0] = "Alt+F1";
    CHECK_EQ(s.hotkeys.record, std::string("Alt+F1"));
}

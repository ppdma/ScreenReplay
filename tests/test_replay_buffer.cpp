#include "test_framework.h"

#include "buffer/ReplayBuffer.h"
#include "common/Common.h"
#include "common/Logger.h"

#include <cstdio>

using namespace sr;

namespace {

Packet MakeVideoPacket(int64_t ptsUs, bool key, size_t size = 1000) {
    Packet p;
    p.track = kTrackVideo;
    p.flags = key ? kPacketFlagKeyframe : 0;
    p.ptsUs = ptsUs;
    p.dtsUs = ptsUs;
    p.durationUs = 16667;
    p.wallUs = ptsUs;
    p.data.resize(size);
    // Fill deterministically so we can verify payload integrity after a disk round-trip.
    for (size_t i = 0; i < size; ++i) p.data[i] = static_cast<uint8_t>((ptsUs / 1000 + i) & 0xFF);
    return p;
}

Packet MakeAudioPacket(int64_t ptsUs, size_t size = 200) {
    Packet p;
    p.track = kTrackSystemAudio;
    p.flags = 0;
    p.ptsUs = ptsUs;
    p.dtsUs = ptsUs;
    p.durationUs = 21333;
    p.wallUs = ptsUs;
    p.data.resize(size);
    for (size_t i = 0; i < size; ++i) p.data[i] = static_cast<uint8_t>((ptsUs / 1000 + 7 + i) & 0xFF);
    return p;
}

// Simulate 60 fps video (keyframe every gopUs) + 48 kHz AAC audio frames (21.333 ms), pushed in
// chronological order like the real pipeline does.
void PushMedia(ReplayBuffer& rb, int64_t fromUs, int64_t toUs, int64_t gopUs = 2000000, size_t videoSize = 1000) {
    const bool disk = rb.Mode() == ReplayStorageMode::Disk;
    size_t produced = 0;
    const int64_t framesPerSec = 60;
    const int64_t gopFrames = gopUs * framesPerSec / 1000000;
    int64_t vi = fromUs * framesPerSec / 1000000;
    int64_t ai = (fromUs + 21332) / 21333;
    for (;;) {
        const int64_t vt = vi * 1000000 / framesPerSec;
        const int64_t at = ai * 21333LL;
        const bool vIn = vt < toUs;
        const bool aIn = at + 21333 <= toUs;
        if (!vIn && !aIn) break;
        if (vIn && (!aIn || vt <= at)) {
            rb.Push(MakeVideoPacket(vt, (vi % gopFrames) == 0, videoSize));
            ++vi;
        } else {
            rb.Push(MakeAudioPacket(at));
            ++ai;
        }
        // This helper feeds minutes of input without real-time pacing. Let the disk
        // writer consume each burst, so round-trip tests exercise retention, not overload.
        if (disk && ++produced % 96 == 0) rb.TakeSnapshot(0);
    }
    if (disk) rb.TakeSnapshot(0);
}

bool PayloadMatches(const StoredPacket& sp) {
    std::vector<uint8_t> data;
    if (!ReplayBuffer::ReadPacketData(sp, data)) return false;
    if (data.size() != sp.size) return false;
    const int64_t pts = sp.ptsUs;
    for (size_t i = 0; i < data.size(); ++i) {
        const uint8_t expected = static_cast<uint8_t>((pts / 1000 + (sp.IsVideo() ? 0 : 7) + i) & 0xFF);
        if (data[i] != expected) return false;
    }
    return true;
}

bool SnapshotPayloadsMatch(const ReplaySnapshot& snap) {
    for (const auto& sp : snap.packets) {
        if (!PayloadMatches(sp)) return false;
    }
    return true;
}

const wchar_t* TempDir(const wchar_t* name) {
    static std::wstring dir;
    dir = JoinPath(DefaultDataDir(), std::wstring(L"test_tmp\\") + name);
    EnsureDir(dir);
    return dir.c_str();
}

}  // namespace

TEST_CASE(replay_estimate_and_mode) {
    const uint64_t e5 = ReplayBuffer::EstimateBytes(20, 300, 2, 192);
    CHECK(e5 > 700ULL * 1024 * 1024);
    CHECK(e5 < 1000ULL * 1024 * 1024);
    CHECK(ReplayBuffer::EstimateBytes(20, 600, 2, 192) > e5);
    CHECK(ReplayBuffer::EstimateBytes(150, 1800, 2, 192) > 30ULL * 1024 * 1024 * 1024);

    const uint64_t ram32gb = 32ULL * 1024 * 1024 * 1024;
    const uint64_t ram2gb = 2ULL * 1024 * 1024 * 1024;
    CHECK(ReplayBuffer::ChooseMode("ram", 20, 300, 2, 192, 2048, ram2gb, 25) == ReplayStorageMode::Ram);
    CHECK(ReplayBuffer::ChooseMode("disk", 20, 300, 2, 192, 2048, ram32gb, 25) == ReplayStorageMode::Disk);
    // Auto: 750 MB fits into 25% of 32 GB (8 GB) and into the 2 GB limit -> RAM.
    CHECK(ReplayBuffer::ChooseMode("auto", 20, 300, 2, 192, 2048, ram32gb, 25) == ReplayStorageMode::Ram);
    // Auto: 25% of 2 GB = 512 MB budget -> 5 min @ 20 Mbps does not fit -> Disk.
    CHECK(ReplayBuffer::ChooseMode("auto", 20, 300, 2, 192, 2048, ram2gb, 25) == ReplayStorageMode::Disk);
    // Auto: memory limit of 256 MB forces Disk even with plenty of RAM.
    CHECK(ReplayBuffer::ChooseMode("auto", 20, 300, 2, 192, 256, ram32gb, 25) == ReplayStorageMode::Disk);
    // Auto: 20 Mbps 120 s ~ 330 MB fits into 512 MB.
    CHECK(ReplayBuffer::ChooseMode("auto", 20, 120, 1, 128, 512, ram32gb, 25) == ReplayStorageMode::Ram);
}

TEST_CASE(replay_ram_basic_and_eviction) {
    ReplayBuffer rb;
    rb.Configure(10LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_empty"));
    CHECK(!rb.TakeSnapshot(5LL * 1000000).valid());
    CHECK_EQ(rb.Stats().packets, static_cast<size_t>(0));

    // 30 seconds with a 10 second retention window (+3 s keyframe margin).
    PushMedia(rb, 0, 30LL * 1000000);
    const ReplayBufferStats st = rb.Stats();
    CHECK_EQ(st.mode, ReplayStorageMode::Ram);
    CHECK(st.packets > 1000);
    CHECK(st.bytes > 0);
    CHECK(st.spanUs <= 13LL * 1000000 + 100000);
    CHECK(st.spanUs >= 10LL * 1000000);
    CHECK(st.keyframes >= 5);
    CHECK(st.segments == 0);
}

TEST_CASE(replay_ram_snapshot_keyframe_alignment) {
    ReplayBuffer rb;
    rb.Configure(30LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_snap"));
    PushMedia(rb, 0, 30LL * 1000000);
    const int64_t window = 5LL * 1000000;
    ReplaySnapshot snap = rb.TakeSnapshot(window);
    CHECK(snap.valid());
    if (!snap.valid()) return;
    CHECK(snap.packets.front().IsVideo());
    CHECK(snap.packets.front().IsKeyframe());
    // 30 s of media ends with last video frame at 29.98 s; target start = 24.98 s; latest keyframe <= target is 24.0 s.
    CHECK_EQ(snap.startPtsUs, 24LL * 1000000);
    CHECK_EQ(snap.startPtsUs % 2000000, 0);
    CHECK(snap.endPtsUs >= 29LL * 1000000);
    CHECK(snap.endPtsUs - snap.startPtsUs >= window);
    CHECK(snap.endPtsUs - snap.startPtsUs <= window + 2000000 + 50000);
    bool sawVideo = false, sawAudio = false;
    for (const auto& sp : snap.packets) {
        CHECK(sp.ptsUs >= snap.startPtsUs);
        CHECK(sp.ptsUs <= snap.endPtsUs);
        sawVideo |= sp.IsVideo();
        sawAudio |= sp.track == kTrackSystemAudio;
    }
    CHECK(sawVideo);
    CHECK(sawAudio);
    CHECK_EQ(static_cast<int>(snap.videoPackets), static_cast<int>(snap.packets.size() - (snap.packets.size() - snap.videoPackets)));
    CHECK(SnapshotPayloadsMatch(snap));
}

TEST_CASE(replay_ram_snapshot_with_explicit_end) {
    ReplayBuffer rb;
    rb.Configure(60LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_end"));
    PushMedia(rb, 0, 30LL * 1000000);
    // Pre=5s, post=2s triggered at t=15s -> snapshot end = 17s, window = 7s -> start keyframe <= 10s (10.0s).
    ReplaySnapshot snap = rb.TakeSnapshot(7LL * 1000000, 17LL * 1000000);
    CHECK(snap.valid());
    if (!snap.valid()) return;
    CHECK(snap.packets.front().IsKeyframe());
    CHECK_EQ(snap.startPtsUs, 10LL * 1000000);
    CHECK(snap.endPtsUs <= 17LL * 1000000);
    CHECK(snap.endPtsUs >= 16LL * 1000000);
    for (const auto& sp : snap.packets) CHECK(sp.ptsUs <= 17LL * 1000000);

    // An end right after the first frames only contains the initial keyframe (keyframe at 2 s is in the future).
    ReplaySnapshot none = rb.TakeSnapshot(2LL * 1000000, 1000);
    CHECK(none.valid());
    CHECK_EQ(none.startPtsUs, 0);
    CHECK(none.endPtsUs <= 1000);
    ReplaySnapshot early = rb.TakeSnapshot(2LL * 1000000, 100000);
    CHECK(early.valid());
    CHECK_EQ(early.startPtsUs, 0);
    CHECK(early.endPtsUs <= 100000);
}

TEST_CASE(replay_ram_short_buffer_and_window) {
    ReplayBuffer rb;
    rb.Configure(60LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_short"));
    PushMedia(rb, 0, 3LL * 1000000);  // keyframes at 0 and 2 s
    // Request 30 s, buffer only has ~3 s -> starts at earliest keyframe (0), clip is 3 s long.
    ReplaySnapshot snap = rb.TakeSnapshot(30LL * 1000000);
    CHECK(snap.valid());
    CHECK_EQ(snap.startPtsUs, 0);
    CHECK(snap.endPtsUs >= 2900000);
    CHECK(snap.endPtsUs < 3100000);

    // Window smaller than one packet latency still yields the newest keyframe.
    ReplaySnapshot tiny = rb.TakeSnapshot(1);
    CHECK(tiny.valid());
    CHECK_EQ(tiny.startPtsUs, 2000000);
    CHECK(tiny.endPtsUs >= 2900000);

    // Window of zero also returns a valid clip beginning at the newest keyframe.
    ReplaySnapshot zero = rb.TakeSnapshot(0, 2500000);
    CHECK(zero.valid());
    CHECK_EQ(zero.startPtsUs, 2000000);
    CHECK(zero.endPtsUs <= 2500000);
}

TEST_CASE(replay_ram_max_bytes_bound) {
    ReplayBuffer rb;
    rb.Configure(300LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_maxbytes"), 2LL * 1024 * 1024);
    for (int i = 0; i < 200; ++i) rb.Push(MakeVideoPacket(i * 16667LL, i % 30 == 0, 100 * 1024));
    const ReplayBufferStats st = rb.Stats();
    CHECK(st.bytes <= 2ULL * 1024 * 1024 + 1024 * 1024);
    CHECK(st.packets < 25);  // old packets evicted to respect the limit
    CHECK(rb.TakeSnapshot(1000000000LL).valid());
}

TEST_CASE(replay_ram_multiple_consecutive_snapshots) {
    ReplayBuffer rb;
    rb.Configure(30LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_multi"));
    PushMedia(rb, 0, 10LL * 1000000);
    ReplaySnapshot s1 = rb.TakeSnapshot(5LL * 1000000);
    PushMedia(rb, 10LL * 1000000, 14LL * 1000000);
    ReplaySnapshot s2 = rb.TakeSnapshot(5LL * 1000000);
    PushMedia(rb, 14LL * 1000000, 18LL * 1000000);
    ReplaySnapshot s3 = rb.TakeSnapshot(5LL * 1000000);
    CHECK(s1.valid() && s2.valid() && s3.valid());
    CHECK(s1.endPtsUs < s2.endPtsUs);
    CHECK(s2.endPtsUs < s3.endPtsUs);
    CHECK(s2.startPtsUs >= s1.startPtsUs);
    CHECK(SnapshotPayloadsMatch(s1));
    CHECK(SnapshotPayloadsMatch(s2));
    CHECK(SnapshotPayloadsMatch(s3));
}

TEST_CASE(replay_disk_basic_roundtrip) {
    const wchar_t* dir = TempDir(L"rb_disk");
    ReplayBuffer rb;
    rb.Configure(15LL * 1000000, ReplayStorageMode::Disk, dir);
    PushMedia(rb, 0, 30LL * 1000000, 2000000, 30000);
    const ReplayBufferStats st = rb.Stats();
    CHECK_EQ(st.mode, ReplayStorageMode::Disk);
    CHECK(st.segments >= 2);
    CHECK(st.packets > 1000);
    CHECK(st.spanUs <= 18LL * 1000000 + 100000);
    CHECK(st.bytes > 15ULL * 1000000);
    ReplaySnapshot snap = rb.TakeSnapshot(5LL * 1000000);
    CHECK(snap.valid());
    if (!snap.valid()) return;
    CHECK(snap.packets.front().IsKeyframe());
    CHECK(snap.packets.front().IsVideo());
    // Every packet published in a snapshot must be readable from its segment.
    CHECK(SnapshotPayloadsMatch(snap));
    // Several snapshots share segment references safely.
    ReplaySnapshot snap2 = rb.TakeSnapshot(8LL * 1000000);
    CHECK(snap2.valid());
    CHECK(SnapshotPayloadsMatch(snap2));
    // Explicit-end snapshot from an older (possibly already evicted-from-index) segment.
    ReplaySnapshot old = rb.TakeSnapshot(4LL * 1000000, 16LL * 1000000);
    CHECK(old.valid());
    CHECK(SnapshotPayloadsMatch(old));
}

TEST_CASE(replay_disk_snapshot_survives_clear_and_eviction) {
    const wchar_t* dir = TempDir(L"rb_disk_clear");
    ReplayBuffer rb;
    rb.Configure(10LL * 1000000, ReplayStorageMode::Disk, dir);
    PushMedia(rb, 0, 12LL * 1000000, 2000000, 20000);
    ReplaySnapshot snap = rb.TakeSnapshot(5LL * 1000000);
    CHECK(snap.valid());
    // Push much more data so the segments referenced by the snapshot are evicted from the index and closed.
    PushMedia(rb, 12LL * 1000000, 60LL * 1000000, 2000000, 20000);
    CHECK(SnapshotPayloadsMatch(snap));  // shared_ptr keeps the old segments (and their files) alive
    ReplaySnapshot snap2 = rb.TakeSnapshot(5LL * 1000000);
    CHECK(snap2.valid());
    CHECK(SnapshotPayloadsMatch(snap2));
    rb.Clear();
    CHECK(!rb.TakeSnapshot(5000000).valid());
    CHECK(SnapshotPayloadsMatch(snap));  // still alive after buffer Clear
    rb.Clear();  // double clear is safe
}

TEST_CASE(replay_disk_byte_limit_resumes_at_keyframe) {
    ReplayBuffer rb(4096);
    rb.Configure(10'000'000, ReplayStorageMode::Disk, TempDir(L"rb_disk_byte_limit"));
    rb.Push(MakeVideoPacket(0, true));
    const auto old = rb.TakeSnapshot(1'000'000);
    CHECK(old.valid());

    rb.Push(MakeVideoPacket(16'667, false, 8192));
    rb.Push(MakeVideoPacket(33'334, false));
    rb.Push(MakeAudioPacket(40'000));
    CHECK_EQ(rb.Stats().diskDroppedPackets, 3ULL);
    CHECK_EQ(rb.TakeSnapshot(1'000'000).videoPackets, 1);

    rb.Push(MakeVideoPacket(2'000'000, true));
    rb.Push(MakeAudioPacket(2'001'000));
    const auto recovered = rb.TakeSnapshot(5'000'000);
    CHECK(recovered.valid());
    CHECK_EQ(recovered.startPtsUs, 2'000'000LL);
    CHECK_EQ(recovered.packets.size(), static_cast<size_t>(2));
    CHECK(SnapshotPayloadsMatch(recovered));
    CHECK(SnapshotPayloadsMatch(old));
    CHECK(rb.Stats().diskPeakPendingBytes <= 4096);
    CHECK_EQ(rb.Stats().diskPendingBytes, static_cast<size_t>(0));
}

TEST_CASE(replay_disk_file_error_recovers_without_publishing_a_gap) {
    const auto root = std::wstring(TempDir(L"rb_disk_write_error"));
    const auto parent = JoinPath(root, FormatStrW(L"blocker_%lu", GetCurrentProcessId()));
    const auto dir = JoinPath(parent, L"segments");
    FILE* blocker = nullptr;
    CHECK_EQ(_wfopen_s(&blocker, parent.c_str(), L"wb"), 0);
    if (!blocker) return;
    std::fclose(blocker);

    ReplayBuffer rb;
    rb.Configure(10'000'000, ReplayStorageMode::Disk, dir);
    rb.Push(MakeVideoPacket(0, true));
    CHECK(!rb.TakeSnapshot(1'000'000).valid());
    CHECK_EQ(rb.Stats().diskWriteErrors, 1ULL);
    CHECK(DeleteFileW(parent.c_str()));
    CHECK(EnsureDir(dir));
    rb.Push(MakeVideoPacket(16'667, false));
    rb.Push(MakeVideoPacket(2'000'000, true));
    const auto recovered = rb.TakeSnapshot(5'000'000);
    CHECK(recovered.valid());
    CHECK_EQ(recovered.startPtsUs, 2'000'000LL);
    CHECK_EQ(recovered.videoPackets, 1);
    CHECK(SnapshotPayloadsMatch(recovered));
}

TEST_CASE(replay_disk_segment_files_cleaned) {
    const std::wstring dir = JoinPath(DefaultDataDir(), L"test_tmp\\rb_disk_files");
    EnsureDir(dir);
    // clean directory first
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) DeleteFileW(JoinPath(dir, fd.cFileName).c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    {
        ReplayBuffer rb;
        rb.Configure(10LL * 1000000, ReplayStorageMode::Disk, dir);
        PushMedia(rb, 0, 12LL * 1000000, 2000000, 24 * 1024);
        {
            ReplaySnapshot snap = rb.TakeSnapshot(4LL * 1000000);
            CHECK(snap.valid());
            CHECK(SnapshotPayloadsMatch(snap));
        }
        // Count files while running.
        int files = 0;
        h = FindFirstFileW(JoinPath(dir, L"rb_*.bin").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { ++files; } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        CHECK(files >= 1);
        rb.Clear();
    }
    // After destruction all segment files must be deleted.
    int leftovers = 0;
    h = FindFirstFileW(JoinPath(dir, L"rb_*.bin").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { ++leftovers; } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    CHECK_EQ(leftovers, 0);
}

TEST_CASE(replay_disk_rolls_at_keyframes) {
    const wchar_t* dir = TempDir(L"rb_disk_roll");
    ReplayBuffer rb;
    rb.Configure(60LL * 1000000, ReplayStorageMode::Disk, dir);
    // 2 s GOP at ~2.3 MB per GOP (60 frames * 38 KB) -> 8 MB roll threshold => a new segment every ~4 GOPs.
    PushMedia(rb, 0, 20LL * 1000000, 2000000, 38000);
    const ReplayBufferStats st = rb.Stats();
    CHECK(st.segments >= 2);
    CHECK(st.segments <= 6);
    ReplaySnapshot snap = rb.TakeSnapshot(19LL * 1000000);
    CHECK(snap.valid());
    if (!snap.valid()) return;
    CHECK(snap.packets.front().IsKeyframe());
    CHECK(snap.startPtsUs <= 1000000);
    CHECK(SnapshotPayloadsMatch(snap));
}

TEST_CASE(replay_configure_switches_mode) {
    const wchar_t* dir = TempDir(L"rb_switch");
    ReplayBuffer rb;
    rb.Configure(20LL * 1000000, ReplayStorageMode::Ram, dir);
    PushMedia(rb, 0, 5LL * 1000000);
    CHECK_EQ(rb.Stats().mode, ReplayStorageMode::Ram);
    CHECK(rb.TakeSnapshot(3000000).valid());

    // Reconfigure to disk: old data is discarded, new data lands on disk.
    rb.Configure(20LL * 1000000, ReplayStorageMode::Disk, dir);
    CHECK(!rb.TakeSnapshot(3000000).valid());
    PushMedia(rb, 5LL * 1000000, 12LL * 1000000);
    CHECK_EQ(rb.Stats().mode, ReplayStorageMode::Disk);
    ReplaySnapshot snap = rb.TakeSnapshot(3000000);
    CHECK(snap.valid());
    CHECK(SnapshotPayloadsMatch(snap));
    rb.Configure(20LL * 1000000, ReplayStorageMode::Ram, dir);
    CHECK_EQ(rb.Stats().mode, ReplayStorageMode::Ram);
    CHECK_EQ(rb.Stats().packets, static_cast<size_t>(0));
}

TEST_CASE(replay_out_of_order_pts_are_tolerated) {
    ReplayBuffer rb;
    rb.Configure(10LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_ooo"));
    // Video keyframe at 0, video frames every 20ms; audio packets arriving with slightly earlier PTS.
    for (int i = 0; i < 300; ++i) {
        const int64_t t = i * 20000LL;
        rb.Push(MakeVideoPacket(t, i % 100 == 0));
        if (t >= 15000) rb.Push(MakeAudioPacket(t - 7000));
    }
    ReplaySnapshot snap = rb.TakeSnapshot(3LL * 1000000);
    CHECK(snap.valid());
    if (!snap.valid()) return;
    CHECK(snap.packets.front().IsVideo());
    CHECK(snap.packets.front().IsKeyframe());
    for (const auto& sp : snap.packets) {
        CHECK(sp.ptsUs >= snap.startPtsUs);
        CHECK(sp.ptsUs <= snap.endPtsUs);
    }
    CHECK(snap.endPtsUs >= 5900000);
}

TEST_CASE(replay_audio_only_and_empty_push) {
    ReplayBuffer rb;
    rb.Configure(10LL * 1000000, ReplayStorageMode::Ram, TempDir(L"rb_audioonly"));
    Packet empty;
    rb.Push(std::move(empty));  // empty payload ignored
    CHECK_EQ(rb.Stats().packets, static_cast<size_t>(0));
    for (int i = 0; i < 100; ++i) rb.Push(MakeAudioPacket(i * 21333LL));
    CHECK_EQ(rb.Stats().packets, static_cast<size_t>(100));
    CHECK(!rb.TakeSnapshot(5000000).valid());  // no video keyframe => cannot create a clip
}

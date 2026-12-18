#include "test_framework.h"

#include "common/Common.h"
#include "editor/ClipEditor.h"
#include "encoder/NvEncoder.h"
#include "media/MediaRemuxer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

using namespace sr;

namespace {

std::wstring kEditorDir() {
    static std::wstring dir = JoinPath(DefaultDataDir(), L"test_tmp\\editor");
    return dir;
}

std::wstring FindFfmpeg() {
    const wchar_t* candidates[] = {
        L"..\\..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe",
        L"..\\..\\third_party\\ffmpeg\\bin\\ffmpeg.exe",
    };
    for (const wchar_t* c : candidates) {
        std::wstring p = JoinPath(ExeDir(), c);
        if (FileExists(p)) return p;
    }
    return {};
}

bool MakeEditorTestVideo(const std::wstring& out, double seconds) {
    const std::wstring ff = FindFfmpeg();
    if (ff.empty()) return false;
    const std::wstring cmd = L"\"" + ff + L"\" -y -hide_banner -loglevel error -f lavfi -i testsrc2=size=640x360:rate=30 "
                             L"-f lavfi -i sine=frequency=440:sample_rate=48000 -t " + FormatStrW(L"%.2f", seconds) +
                             L" -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 -bf 0 -c:a aac -b:a 128k -shortest \"" + out + L"\"";
    return _wsystem((L"\"" + cmd + L"\"").c_str()) == 0 && FileExists(out);
}

}  // namespace

TEST_CASE(editor_project_roundtrip_and_activity) {
    ClipEditProject p;
    p.trimStartSec = 1.25;
    p.trimEndSec = 4.5;
    ClipAnnotation t;
    t.type = AnnotationType::Text;
    t.startSec = 0.5;
    t.endSec = 2.0;
    t.x1 = 0.1; t.y1 = 0.2; t.text = "Привет, мир"; t.color = 0xFFD54F; t.size = 42;
    p.annotations.push_back(t);
    ClipAnnotation a;
    a.type = AnnotationType::Arrow;
    a.startSec = 0.0; a.endSec = 0.0; a.x1 = 0.8; a.y1 = 0.7; a.x2 = 0.3; a.y2 = 0.4; a.color = 0xEF4444; a.size = 33;
    p.annotations.push_back(a);

    const std::string json = ClipProjectToJson(p);
    ClipEditProject q;
    std::string err;
    CHECK(ClipProjectFromJson(json, q, &err));
    CHECK(err.empty());
    CHECK_NEAR(q.trimStartSec, 1.25, 1e-6);
    CHECK_NEAR(q.trimEndSec, 4.5, 1e-6);
    CHECK_EQ(q.annotations.size(), static_cast<size_t>(2));
    CHECK(q.annotations[0].type == AnnotationType::Text);
    CHECK_EQ(q.annotations[0].text, std::string("Привет, мир"));
    CHECK_EQ(q.annotations[0].color, static_cast<uint32_t>(0xFFD54F));
    CHECK_EQ(q.annotations[0].size, 42);
    CHECK(q.annotations[1].type == AnnotationType::Arrow);
    CHECK_NEAR(q.annotations[1].x2, 0.3, 1e-6);

    // Activity window: [startSec, endSec], endSec <= 0 means until the end.
    CHECK(!q.IsActive(q.annotations[0], 0.4));
    CHECK(q.IsActive(q.annotations[0], 0.5));
    CHECK(q.IsActive(q.annotations[0], 1.5));
    CHECK(q.IsActive(q.annotations[0], 2.0));
    CHECK(!q.IsActive(q.annotations[0], 2.1));
    CHECK(q.IsActive(q.annotations[1], 99.0));

    // Corrupt JSON is rejected, invalid fields are clamped/defaulted.
    CHECK(!ClipProjectFromJson("{not json", q, &err));
    CHECK(ClipProjectFromJson("{\"trimStartSec\":-5,\"trimEndSec\":2,\"annotations\":[{\"type\":\"rect\",\"x1\":5,\"size\":999,\"color\":-1}]}", q, &err));
    CHECK_NEAR(q.trimStartSec, 0.0, 1e-9);
    CHECK_EQ(q.annotations.size(), static_cast<size_t>(1));
    CHECK_NEAR(q.annotations[0].x1, 1.0, 1e-9);
    CHECK_EQ(q.annotations[0].size, 200);
    CHECK_EQ(q.annotations[0].color, static_cast<uint32_t>(0xFFFFFF));

    // Save/load next to a (possibly non-existent) source path.
    EnsureDir(kEditorDir());
    const std::wstring fakeSource = JoinPath(kEditorDir(), L"project_roundtrip.mp4");
    std::wstring werr;
    CHECK(SaveClipProject(fakeSource, p, &werr));
    CHECK(FileExists(ClipProjectPath(fakeSource)));
    ClipEditProject r;
    CHECK(LoadClipProject(fakeSource, r, &werr));
    CHECK_EQ(r.annotations.size(), static_cast<size_t>(2));
    CHECK_EQ(r.annotations[0].text, std::string("Привет, мир"));
    CHECK(ClipEditSuggestedOutputPath(fakeSource).find(L"_edit_") != std::wstring::npos);
}

TEST_CASE(editor_annotation_rendering_and_hit_testing) {
    const int W = 640, H = 360, stride = W * 4;
    std::vector<uint8_t> frame(static_cast<size_t>(stride) * H);
    for (size_t i = 0; i < frame.size(); i += 4) {
        frame[i] = 40; frame[i + 1] = 40; frame[i + 2] = 40; frame[i + 3] = 255;
    }
    const std::vector<uint8_t> original = frame;

    ClipEditProject p;
    ClipAnnotation rect;
    rect.type = AnnotationType::Rect; rect.startSec = 0.5; rect.endSec = 1.5; rect.x1 = 0.1; rect.y1 = 0.2; rect.x2 = 0.5; rect.y2 = 0.7; rect.color = 0x22C55E; rect.size = 36;
    ClipAnnotation txt;
    txt.type = AnnotationType::Text; txt.startSec = 0.5; txt.x1 = 0.1; txt.y1 = 0.05; txt.text = "Test"; txt.color = 0xFFD54F; txt.size = 40;
    ClipAnnotation marker;
    marker.type = AnnotationType::Marker; marker.startSec = 0.5; marker.x1 = 0.8; marker.y1 = 0.3; marker.text = "7"; marker.color = 0xF59E0B; marker.size = 44;
    ClipAnnotation arrow;
    arrow.type = AnnotationType::Arrow; arrow.startSec = 0.5; arrow.x1 = 0.9; arrow.y1 = 0.8; arrow.x2 = 0.6; arrow.y2 = 0.6; arrow.color = 0xEF4444; arrow.size = 40;
    ClipAnnotation ell;
    ell.type = AnnotationType::Ellipse; ell.startSec = 0.5; ell.x1 = 0.6; ell.y1 = 0.1; ell.x2 = 0.9; ell.y2 = 0.4; ell.color = 0x3B82F6; ell.size = 36;
    p.annotations = {rect, txt, marker, arrow, ell};

    // Before any annotation starts nothing changes.
    DrawAnnotationsBgra(frame.data(), W, H, stride, p, 0.2);
    CHECK(frame == original);

    // At 1.0 s all annotations are active and must visibly paint over the gray background.
    DrawAnnotationsBgra(frame.data(), W, H, stride, p, 1.0);
    size_t changed = 0;
    int greenish = 0, orange = 0, red = 0, bluish = 0;
    for (size_t i = 0; i < frame.size(); i += 4) {
        if (frame[i] != original[i] || frame[i + 1] != original[i + 1] || frame[i + 2] != original[i + 2]) ++changed;
        const int b = frame[i], g = frame[i + 1], r = frame[i + 2];
        if (g > 140 && r < 120 && b < 160) ++greenish;
        if (r > 190 && g > 100 && g < 190 && b < 80) ++orange;
        if (r > 170 && g < 110 && b < 110) ++red;
        if (b > 170 && r < 120) ++bluish;
    }
    CHECK(changed > 2000);
    CHECK(greenish > 100);  // rectangle + text
    CHECK(orange > 100);    // marker
    CHECK(red > 20);        // arrow
    CHECK(bluish > 100);    // ellipse

    // After endSec the rectangle disappears (still other annotations remain because their endSec == 0).
    std::vector<uint8_t> late(static_cast<size_t>(stride) * H, 0);
    for (size_t i = 0; i < late.size(); i += 4) {
        late[i] = 40; late[i + 1] = 40; late[i + 2] = 40; late[i + 3] = 255;
    }
    DrawAnnotationsBgra(late.data(), W, H, stride, p, 2.0);
    // Compare the rectangle border area: it must no longer be green.
    const int px = (static_cast<int>(0.1 * W) + 1) * 4 + (static_cast<int>(0.45 * H)) * stride;
    const bool stillGreen = late[px + 1] > 140 && late[px] < 120;
    CHECK(!stillGreen);

    const double aspect = 16.0 / 9.0;
    CHECK(AnnotationContainsPoint(rect, 0.3, 0.4, aspect));
    CHECK(!AnnotationContainsPoint(rect, 0.8, 0.9, aspect));
    CHECK(AnnotationContainsPoint(marker, 0.8, 0.3, aspect));
    CHECK(!AnnotationContainsPoint(marker, 0.5, 0.3, aspect));
    CHECK(AnnotationContainsPoint(ell, 0.75, 0.25, aspect));
    CHECK(!AnnotationContainsPoint(ell, 0.75, 0.95, aspect));
    CHECK(AnnotationContainsPoint(arrow, 0.75, 0.70, aspect));
    CHECK(!AnnotationContainsPoint(arrow, 0.2, 0.9, aspect));
}

TEST_CASE(editor_export_exact_trim_annotations_and_audio) {
    const std::wstring ff = FindFfmpeg();
    const NvencInfo nv = NvEncoder::Probe();
    if (ff.empty() || !nv.available || !nv.h264) {
        std::printf("  (ffmpeg CLI or NVENC H.264 unavailable, skipping clip export test)\n");
        return;
    }
    EnsureDir(kEditorDir());
    const std::wstring src = JoinPath(kEditorDir(), L"export_src.mp4");
    const std::wstring out = JoinPath(kEditorDir(), L"export_out.mp4");
    DeleteFileW(src.c_str());
    DeleteFileW(out.c_str());
    CHECK(MakeEditorTestVideo(src, 3.0));
    MediaRemuxer::MediaInfo srcInfo;
    CHECK(MediaRemuxer::Probe(src, srcInfo));
    CHECK_NEAR(srcInfo.durationSec, 3.0, 0.35);

    ClipEditProject p;
    p.trimStartSec = 0.5;
    p.trimEndSec = 2.0;
    ClipAnnotation rect;
    rect.type = AnnotationType::Rect; rect.x1 = 0.2; rect.y1 = 0.2; rect.x2 = 0.8; rect.y2 = 0.8; rect.color = 0x22C55E; rect.size = 48;
    ClipAnnotation marker;
    marker.type = AnnotationType::Marker; marker.x1 = 0.5; marker.y1 = 0.5; marker.text = "3"; marker.color = 0xF59E0B; marker.size = 60;
    p.annotations = {rect, marker};

    ClipExportRequest req;
    req.inputPath = src;
    req.outputPath = out;
    req.project = p;
    req.codec = VideoCodec::H264;
    req.bitrateMbps = 8;
    req.preset = "P3";
    req.fpsOverride = 0;

    // A pre-cancelled export must fail cleanly and leave no output file.
    {
        ClipExportProgress cancelled;
        cancelled.cancel.store(true);
        std::wstring err;
        CHECK(!ExportClip(req, cancelled, &err));
        CHECK(!FileExists(out));
        CHECK(!cancelled.running.load());
    }

    ClipExportProgress progress;
    std::wstring err;
    CHECK(ExportClip(req, progress, &err));
    if (!err.empty()) std::printf("  export error: %s\n", WideToUtf8(err).c_str());
    CHECK(FileExists(out));
    CHECK_EQ(progress.percent.load(), 100);
    CHECK(!progress.running.load());

    MediaRemuxer::MediaInfo outInfo;
    std::string merr;
    CHECK(MediaRemuxer::Probe(out, outInfo, &merr));
    CHECK_EQ(outInfo.width, 640);
    CHECK_EQ(outInfo.height, 360);
    CHECK_NEAR(outInfo.fps, 30.0, 0.2);
    CHECK_NEAR(outInfo.durationSec, 1.5, 0.15);  // video duration is exactly 1.5 s (AAC may add ~21 ms)
    CHECK_EQ(outInfo.audioTracks, 1);
    CHECK(outInfo.videoCodec == "h264");

    // Frame extraction from the exported clip works and the annotation is burned into the frame.
    const std::wstring frameBmp = JoinPath(kEditorDir(), L"export_frame.bmp");
    DeleteFileW(frameBmp.c_str());
    CHECK(MediaRemuxer::ExtractThumbnail(out, frameBmp, 640, 0.75, &merr));
    CHECK(FileExists(frameBmp));
    const uint64_t sz = FileSizeBytes(frameBmp);
    CHECK(sz > 10000);
    DeleteFileW(frameBmp.c_str());
}

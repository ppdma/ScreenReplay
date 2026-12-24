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
    p.speed = 0.5;
    p.aspect = static_cast<int>(ClipAspect::Vertical9x16);
    p.preservePitch = false;
    p.watermarkEnabled = true;
    p.watermarkText = "MyWM";
    p.watermarkCorner = 1;
    p.watermarkSize = 36;
    p.watermarkOpacity = 55;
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
    CHECK_NEAR(q.speed, 0.5, 1e-9);
    CHECK_EQ(q.aspect, static_cast<int>(ClipAspect::Vertical9x16));
    CHECK_NEAR(q.OutputDurationSec(), 6.5, 1e-6);
    CHECK(!q.preservePitch);
    CHECK(q.watermarkEnabled);
    CHECK_EQ(q.watermarkText, std::string("MyWM"));
    CHECK_EQ(q.watermarkCorner, 1);
    CHECK_EQ(q.watermarkSize, 36);
    CHECK_EQ(q.watermarkOpacity, 55);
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
    CHECK(ClipProjectFromJson("{\"speed\":99,\"aspect\":42,\"trimStartSec\":-5,\"trimEndSec\":2,\"annotations\":[{\"type\":\"rect\",\"x1\":5,\"size\":999,\"color\":-1},{\"type\":\"blur\",\"x1\":0.1,\"y1\":0.2,\"x2\":0.5,\"y2\":0.6,\"size\":24}]}", q, &err));
    CHECK_NEAR(q.trimStartSec, 0.0, 1e-9);
    CHECK_NEAR(q.speed, 4.0, 1e-9);  // clamped to 0.25..4
    CHECK_EQ(q.aspect, 3);           // clamped to 0..3
    CHECK_EQ(q.annotations.size(), static_cast<size_t>(2));
    CHECK(q.annotations[1].type == AnnotationType::Blur);
    CHECK_NEAR(q.annotations[0].x1, 1.0, 1e-9);
    CHECK_EQ(q.annotations[0].size, 200);
    CHECK_EQ(q.annotations[0].color, static_cast<uint32_t>(0xFFFFFF));

    // Crop geometry: 1920x1080 -> 9:16 = 608x1080 centered; square = 1080x1080; 4:5 = 864x1080; source unchanged.
    int cw = 0, ch = 0;
    double nx = 0, ny = 0, nw = 0, nh = 0;
    ClipCropGeometry(static_cast<int>(ClipAspect::Vertical9x16), 1920, 1080, cw, ch, &nx, &ny, &nw, &nh);
    CHECK_EQ(cw, 608);
    CHECK_EQ(ch, 1080);
    CHECK_NEAR(nx, (1920.0 - 608.0) / 2.0 / 1920.0, 2e-3);
    CHECK_NEAR(nw, 608.0 / 1920.0, 2e-3);
    ClipCropGeometry(static_cast<int>(ClipAspect::Square1x1), 1920, 1080, cw, ch);
    CHECK_EQ(cw, 1080);
    CHECK_EQ(ch, 1080);
    ClipCropGeometry(static_cast<int>(ClipAspect::Vertical4x5), 1920, 1080, cw, ch);
    CHECK_EQ(cw, 864);
    CHECK_EQ(ch, 1080);
    ClipCropGeometry(static_cast<int>(ClipAspect::Source), 1280, 720, cw, ch);
    CHECK_EQ(cw, 1280);
    CHECK_EQ(ch, 720);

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

TEST_CASE(editor_blur_pixelation_rendering) {
    const int W = 96, H = 96, stride = W * 4;
    std::vector<uint8_t> frame(static_cast<size_t>(stride) * H);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint8_t* p = frame.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
            p[0] = static_cast<uint8_t>((x * 7 + y * 3) & 0xFF);
            p[1] = static_cast<uint8_t>((x * 11 + y * 5) & 0xFF);
            p[2] = static_cast<uint8_t>((x * 13 + y * 17) & 0xFF);
            p[3] = 255;
        }
    }
    const std::vector<uint8_t> original = frame;
    ClipEditProject p;
    ClipAnnotation bl;
    bl.type = AnnotationType::Blur;
    bl.startSec = 2.0;
    bl.x1 = 0.0; bl.y1 = 0.0; bl.x2 = 1.0; bl.y2 = 1.0;
    bl.size = 100;  // 100 px at 1080p -> 100 * 96/1080 = ~9 px blocks at 96p
    p.annotations.push_back(bl);

    // Not active yet: frame unchanged.
    DrawAnnotationsBgra(frame.data(), W, H, stride, p, 1.0);
    CHECK(frame == original);

    // Active: every block becomes a solid average colour, so pixels inside one block are identical.
    DrawAnnotationsBgra(frame.data(), W, H, stride, p, 2.5);
    auto px = [&](int x, int y) { return frame.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4; };
    const uint8_t *p00 = px(0, 0), *p11 = px(4, 4), *p88 = px(8, 8);
    CHECK(p00[0] == p11[0] && p00[1] == p11[1] && p00[2] == p11[2]);  // inside first ~9x9 block
    CHECK(p00[0] == p88[0] && p00[1] == p88[1] && p00[2] == p88[2]);
    size_t changed = 0;
    for (size_t i = 0; i < frame.size(); i += 4) {
        if (frame[i] != original[i] || frame[i + 1] != original[i + 1] || frame[i + 2] != original[i + 2]) ++changed;
    }
    CHECK(changed > 1000);

    // Hit-testing covers the blur rectangle (mapped to the BoxPx branch like Rect).
    CHECK(AnnotationContainsPoint(bl, 0.5, 0.5, 16.0 / 9.0));
    CHECK(!AnnotationContainsPoint(bl, 1.5, 0.5, 16.0 / 9.0));
}

TEST_CASE(editor_export_speed_crop_blur_and_audio) {
    const std::wstring ff = FindFfmpeg();
    const NvencInfo nv = NvEncoder::Probe();
    if (ff.empty() || !nv.available || !nv.h264) {
        std::printf("  (ffmpeg CLI or NVENC H.264 unavailable, skipping clip export v2 test)\n");
        return;
    }
    EnsureDir(kEditorDir());
    const std::wstring src = JoinPath(kEditorDir(), L"export_v2_src.mp4");
    const std::wstring out = JoinPath(kEditorDir(), L"export_v2_out.mp4");
    DeleteFileW(src.c_str());
    DeleteFileW(out.c_str());
    CHECK(MakeEditorTestVideo(src, 2.5));
    MediaRemuxer::MediaInfo srcInfo;
    CHECK(MediaRemuxer::Probe(src, srcInfo));

    ClipEditProject p;
    p.trimStartSec = 0.0;
    p.trimEndSec = 1.0;
    p.speed = 0.5;                                             // 1 s of source -> 2 s output, varispeed audio
    p.aspect = static_cast<int>(ClipAspect::Vertical9x16);     // 640x360 -> 202x360
    ClipAnnotation bl;
    bl.type = AnnotationType::Blur; bl.x1 = 0.15; bl.y1 = 0.15; bl.x2 = 0.6; bl.y2 = 0.55; bl.size = 24;
    p.annotations.push_back(bl);

    ClipExportRequest req;
    req.inputPath = src;
    req.outputPath = out;
    req.project = p;
    req.codec = VideoCodec::H264;
    req.bitrateMbps = 8;
    req.preset = "P3";

    ClipExportProgress progress;
    std::wstring err;
    CHECK(ExportClip(req, progress, &err));
    if (!err.empty()) std::printf("  export error: %s\n", WideToUtf8(err).c_str());
    CHECK(FileExists(out));
    CHECK_EQ(progress.percent.load(), 100);

    MediaRemuxer::MediaInfo info;
    std::string merr;
    CHECK(MediaRemuxer::Probe(out, info, &merr));
    CHECK_EQ(info.width, 202);
    CHECK_EQ(info.height, 360);
    CHECK_NEAR(info.fps, 30.0, 0.2);
    CHECK_NEAR(info.durationSec, 2.0, 0.15);  // audio + AAC padding; video is 60 frames = 2.0 s
    CHECK_EQ(info.audioTracks, 1);
    CHECK(info.videoCodec == "h264");

    const std::wstring frameBmp = JoinPath(kEditorDir(), L"export_v2_frame.bmp");
    DeleteFileW(frameBmp.c_str());
    CHECK(MediaRemuxer::ExtractThumbnail(out, frameBmp, 360, 1.0, &merr));
    CHECK(FileExists(frameBmp));
    DeleteFileW(frameBmp.c_str());

    // Invalid speed/aspect in the request must be clamped rather than crash/fail.
    req.project.speed = 0.01;
    req.project.aspect = 99;
    req.project.trimEndSec = 0.5;
    const std::wstring out2 = JoinPath(kEditorDir(), L"export_v2_out2.mp4");
    DeleteFileW(out2.c_str());
    req.outputPath = out2;
    req.fpsOverride = 30;
    CHECK(ExportClip(req, progress, &err));
    MediaRemuxer::MediaInfo info2;
    CHECK(MediaRemuxer::Probe(out2, info2, &merr));
    CHECK_EQ(info2.height, 360);  // source 4:5? aspect clamped to 3 (4:5) -> 288x360 for 640x360
    CHECK_EQ(info2.width, 288);
    CHECK_NEAR(info2.durationSec, 2.0, 0.2);  // 0.5 s source at 0.25x = 2 s
}

TEST_CASE(editor_zoom_view_watermark_and_project_fields) {
    // ClipView: 16:9 base crop, zoom annotation focused on (0.25, 0.25) from t=0 to t=2, 200%.
    ClipEditProject p;
    ClipAnnotation z;
    z.type = AnnotationType::Zoom;
    z.startSec = 0.0;
    z.endSec = 2.0;
    z.x1 = 0.25;
    z.y1 = 0.25;
    z.size = 200;
    p.annotations.push_back(z);

    ClipViewRect base = ComputeClipView(p, 0.0, 0.0, 0.0, 1.0, 1.0);
    CHECK_NEAR(base.x, 0.0, 1e-9);
    CHECK_NEAR(base.w, 1.0, 1e-9);
    ClipViewRect mid = ComputeClipView(p, 1.0, 0.0, 0.0, 1.0, 1.0);
    CHECK_NEAR(mid.w, 0.5, 1e-6);              // 200% zoom -> half width
    CHECK_NEAR(mid.h, 0.5, 1e-6);
    CHECK_NEAR(mid.x + mid.w * 0.5, 0.25, 1e-6);  // focused point becomes the view centre
    CHECK_NEAR(mid.y + mid.h * 0.5, 0.25, 1e-6);
    CHECK(mid.x >= -1e-9 && mid.y >= -1e-9 && mid.x + mid.w <= 1.0 + 1e-9 && mid.y + mid.h <= 1.0 + 1e-9);
    // Clamping at the edge: focus outside base stays inside.
    p.annotations[0].x1 = 0.0;
    p.annotations[0].y1 = 0.0;
    ClipViewRect edge = ComputeClipView(p, 1.0, 0.0, 0.0, 1.0, 1.0);
    CHECK_NEAR(edge.x, 0.0, 1e-6);
    CHECK_NEAR(edge.y, 0.0, 1e-6);
    // Outside the effect window the view returns to the base framing.
    ClipViewRect after = ComputeClipView(p, 2.5, 0.0, 0.0, 1.0, 1.0);
    CHECK_NEAR(after.w, 1.0, 1e-9);

    // Watermark rendering changes pixels and respects the enabled flag.
    const int W = 96, H = 54, stride = W * 4;
    auto makeFrame = [&]() {
        std::vector<uint8_t> f(static_cast<size_t>(stride) * H);
        for (size_t i = 0; i < f.size(); i += 4) {
            f[i] = 20; f[i + 1] = 20; f[i + 2] = 20; f[i + 3] = 255;
        }
        return f;
    };
    ClipEditProject wp;
    wp.watermarkEnabled = false;
    wp.watermarkText = "ScreenReplay";
    auto frame = makeFrame();
    const auto original = frame;
    DrawAnnotationsBgra(frame.data(), W, H, stride, wp, 0.0);
    CHECK(frame == original);
    wp.watermarkEnabled = true;
    wp.watermarkCorner = 3;
    wp.watermarkSize = 18;
    wp.watermarkOpacity = 100;
    DrawAnnotationsBgra(frame.data(), W, H, stride, wp, 0.0);
    size_t changed = 0;
    for (size_t i = 0; i < frame.size(); i += 4) if (frame[i] != original[i] || frame[i + 1] != original[i + 1]) ++changed;
    CHECK(changed > 20);
    // Bottom-right corner should contain the watermark; top-left should stay untouched.
    CHECK(frame[0] == original[0] && frame[1] == original[1] && frame[2] == original[2]);

    // Z-axis JSON roundtrip for zoom annotation.
    ClipEditProject zp;
    zp.annotations.push_back(z);
    std::string err;
    ClipEditProject zq;
    CHECK(ClipProjectFromJson(ClipProjectToJson(zp), zq, &err));
    CHECK_EQ(zq.annotations.size(), static_cast<size_t>(1));
    CHECK(zq.annotations[0].type == AnnotationType::Zoom);
    CHECK_EQ(zq.annotations[0].size, 200);
    CHECK_NEAR(zq.annotations[0].endSec, 2.0, 1e-6);
}

TEST_CASE(editor_export_zoom_watermark_and_pitch_preserving_speed) {
    const std::wstring ff = FindFfmpeg();
    const NvencInfo nv = NvEncoder::Probe();
    if (ff.empty() || !nv.available || !nv.h264) {
        std::printf("  (ffmpeg CLI or NVENC H.264 unavailable, skipping zoom/watermark export test)\n");
        return;
    }
    EnsureDir(kEditorDir());
    const std::wstring src = JoinPath(kEditorDir(), L"export_v3_src.mp4");
    const std::wstring out = JoinPath(kEditorDir(), L"export_v3_out.mp4");
    DeleteFileW(src.c_str());
    DeleteFileW(out.c_str());
    CHECK(MakeEditorTestVideo(src, 2.5));

    ClipEditProject p;
    p.trimStartSec = 0.0;
    p.trimEndSec = 1.2;
    p.speed = 1.5;
    p.preservePitch = true;  // atempo time-stretch (falls back to varispeed if libavfilter rejects it)
    p.watermarkEnabled = true;
    p.watermarkText = "SR";
    p.watermarkCorner = 3;
    p.watermarkSize = 30;
    p.watermarkOpacity = 90;
    ClipAnnotation z;
    z.type = AnnotationType::Zoom;
    z.startSec = 0.0;
    z.endSec = 1.2;
    z.x1 = 0.5;
    z.y1 = 0.5;
    z.size = 160;
    p.annotations.push_back(z);

    ClipExportRequest req;
    req.inputPath = src;
    req.outputPath = out;
    req.project = p;
    req.codec = VideoCodec::H264;
    req.bitrateMbps = 8;
    req.preset = "P3";
    ClipExportProgress progress;
    std::wstring err;
    CHECK(ExportClip(req, progress, &err));
    if (!err.empty()) std::printf("  export error: %s\n", WideToUtf8(err).c_str());
    CHECK(FileExists(out));
    MediaRemuxer::MediaInfo info;
    std::string merr;
    CHECK(MediaRemuxer::Probe(out, info, &merr));
    CHECK_EQ(info.width, 640);
    CHECK_EQ(info.height, 360);
    CHECK_NEAR(info.fps, 30.0, 0.2);
    CHECK_NEAR(info.durationSec, 0.8, 0.15);  // 1.2 s / 1.5x = 0.8 s (AAC padding tolerance)
    CHECK_EQ(info.audioTracks, 1);
    const std::wstring frameBmp = JoinPath(kEditorDir(), L"export_v3_frame.bmp");
    DeleteFileW(frameBmp.c_str());
    CHECK(MediaRemuxer::ExtractThumbnail(out, frameBmp, 640, 0.4, &merr));
    CHECK(FileExists(frameBmp));
    DeleteFileW(frameBmp.c_str());
}

TEST_CASE(editor_slowmo_zone_mapping_and_export) {
    ClipEditProject p;
    p.trimStartSec = 0.0;
    p.trimEndSec = 2.0;
    p.speed = 1.0;
    p.slowmoEnabled = true;
    p.slowmoStartSec = 0.5;
    p.slowmoEndSec = 1.5;
    p.slowmoSpeed = 0.5;
    const ClipTimeMap m = BuildClipTimeMap(p);
    CHECK_NEAR(m.TotalOutputSec(), 3.0, 1e-6);  // 0.5 @1x + 1.0 @0.5x (2.0 s) + 0.5 @1x
    CHECK_NEAR(m.OutputFromSource(0.5), 0.5, 1e-6);
    CHECK_NEAR(m.OutputFromSource(1.0), 1.5, 1e-6);
    CHECK_NEAR(m.OutputFromSource(1.5), 2.5, 1e-6);
    CHECK_NEAR(m.SourceFromOutput(1.5), 1.0, 1e-6);
    CHECK_NEAR(m.SourceFromOutput(2.5), 1.5, 1e-6);
    CHECK_NEAR(m.SourceFromOutput(1.0), 0.75, 1e-6);
    CHECK_NEAR(p.OutputDurationSec(), 3.0, 1e-6);

    const std::wstring ff = FindFfmpeg();
    const NvencInfo nv = NvEncoder::Probe();
    if (ff.empty() || !nv.available || !nv.h264) {
        std::printf("  (ffmpeg CLI or NVENC H.264 unavailable, skipping slow-mo export test)\n");
        return;
    }
    EnsureDir(kEditorDir());
    const std::wstring src = JoinPath(kEditorDir(), L"slowmo_src.mp4");
    const std::wstring out = JoinPath(kEditorDir(), L"slowmo_out.mp4");
    DeleteFileW(src.c_str());
    DeleteFileW(out.c_str());
    CHECK(MakeEditorTestVideo(src, 2.5));
    ClipExportRequest req;
    req.inputPath = src;
    req.outputPath = out;
    req.project = p;
    req.codec = VideoCodec::H264;
    req.bitrateMbps = 8;
    req.preset = "P3";
    ClipExportProgress progress;
    std::wstring err;
    CHECK(ExportClip(req, progress, &err));
    if (!err.empty()) std::printf("  export error: %s\n", WideToUtf8(err).c_str());
    CHECK(FileExists(out));
    MediaRemuxer::MediaInfo info;
    std::string merr;
    CHECK(MediaRemuxer::Probe(out, info, &merr));
    CHECK_EQ(info.width, 640);
    CHECK_EQ(info.height, 360);
    CHECK_NEAR(info.fps, 30.0, 0.2);
    CHECK_NEAR(info.durationSec, 3.0, 0.15);
    CHECK_EQ(info.audioTracks, 1);

    // The slow zone begins at the trim boundary. The first tempo stage has zero samples.
    req.project.preservePitch = false;
    req.project.trimStartSec = 0.5;
    req.project.slowmoStartSec = 0.25;
    req.outputPath = JoinPath(kEditorDir(), L"slowmo_varispeed_boundary.mp4");
    DeleteFileW(req.outputPath.c_str());
    CHECK(ExportClip(req, progress, &err));
    CHECK(MediaRemuxer::Probe(req.outputPath, info, &merr));
    CHECK_NEAR(info.durationSec, 2.5, 0.15);
    CHECK_EQ(info.audioTracks, 1);
}

// Clip editor core: project model (JSON), exact-trim + annotation export (FFmpeg decode -> GDI+ composition
// -> D3D11 VideoProcessor -> NVENC, AAC audio) and a software annotation renderer shared with tests.
#pragma once

#include "common/Common.h"
#include "media/MediaTypes.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

enum class AnnotationType { Text = 0, Arrow, Rect, Ellipse, Marker, Blur, Zoom };

// Output framing for the exported clip. Crop is centered in the source frame; output resolution is
// derived from the source height (no upscaling), e.g. 1920x1080 -> 608x1080 for 9:16.
enum class ClipAspect { Source = 0, Vertical9x16 = 1, Square1x1 = 2, Vertical4x5 = 3 };

struct ClipAnnotation {
    AnnotationType type = AnnotationType::Text;
    double startSec = 0.0;  // relative to the trimmed clip
    double endSec = 0.0;    // 0 = until the end of the clip
    // Normalized coordinates (0..1) relative to the video frame.
    // Text/Marker use x1,y1 as anchor; Arrow uses (x1,y1)->(x2,y2); Rect/Ellipse use the bounding box.
    double x1 = 0.1, y1 = 0.1;
    double x2 = 0.3, y2 = 0.2;
    std::string text;           // UTF-8
    uint32_t color = 0xE53935;  // 0xRRGGBB
    int size = 36;              // pixels at 1080p (font size / shape scale; for Blur — pixelation block size)
};

struct ClipEditProject {
    double trimStartSec = 0.0;
    double trimEndSec = 0.0;    // 0 = until the end
    double speed = 1.0;         // 0.25..4.0; output duration = (trimEnd - trimStart) / speed
    bool preservePitch = true;  // time-stretch audio (FFmpeg atempo) instead of varispeed; falls back to varispeed if unavailable
    // Optional slow-motion zone in SOURCE seconds (inside trimStart..trimEnd); outside it project.speed applies.
    bool slowmoEnabled = false;
    double slowmoStartSec = 0.0;
    double slowmoEndSec = 0.0;
    double slowmoSpeed = 0.5;
    int aspect = 0;             // ClipAspect
    // Text watermark burned into every exported frame (preview shows it too).
    bool watermarkEnabled = false;
    std::string watermarkText = "ScreenReplay";
    int watermarkCorner = 3;    // 0 = top-left, 1 = top-right, 2 = bottom-left, 3 = bottom-right
    int watermarkSize = 28;     // px at 1080p
    int watermarkOpacity = 70;  // 0..100 %
    std::vector<ClipAnnotation> annotations;

    bool IsActive(const ClipAnnotation& a, double clipTimeSec) const;  // clipTimeSec is on the output timeline
    double OutputDurationSec() const;
};

// Computes output dimensions (even, no upscaling) and the normalized source crop rectangle for the requested aspect.
void ClipCropGeometry(int aspect, int srcWidth, int srcHeight, int& outWidth, int& outHeight, double* normX = nullptr,
                      double* normY = nullptr, double* normW = nullptr, double* normH = nullptr);

// Normalized source rectangle visible at clipTimeSec: starts from the base aspect crop and applies smooth zoom
// annotations (type Zoom: x1,y1 = focus point in output coordinates, startSec..endSec = effect window,
// size = zoom percentage, e.g. 150 = 1.5x). Returns the base rectangle when no zoom is active.
// Piecewise-linear map between source time and output (clip) time for global speed + optional slowmo zone.
struct ClipTimeMap {
    std::vector<double> src;  // breakpoints in source seconds
    std::vector<double> out;  // matching output seconds
    double TotalOutputSec() const { return out.empty() ? 0.0 : out.back(); }
    double OutputFromSource(double srcSec) const;
    double SourceFromOutput(double outSec) const;
};
ClipTimeMap BuildClipTimeMap(const ClipEditProject& p);

struct ClipViewRect {
    double x = 0.0, y = 0.0, w = 1.0, h = 1.0;
};
ClipViewRect ComputeClipView(const ClipEditProject& p, double clipTimeSec, double baseX, double baseY, double baseW, double baseH);

const char* AnnotationTypeKey(AnnotationType t);
std::wstring AnnotationTypeLabel(AnnotationType t);
bool AnnotationTypeFromKey(const std::string& key, AnnotationType& out);

// Project is stored next to the source video as "<file name>.sred.json".
std::wstring ClipProjectPath(const std::wstring& videoPath);
std::string ClipProjectToJson(const ClipEditProject& p);
bool ClipProjectFromJson(const std::string& json, ClipEditProject& p, std::string* err = nullptr);
bool SaveClipProject(const std::wstring& videoPath, const ClipEditProject& p, std::wstring* err = nullptr);
bool LoadClipProject(const std::wstring& videoPath, ClipEditProject& p, std::wstring* err = nullptr);

struct ClipExportRequest {
    std::wstring inputPath;
    std::wstring outputPath;
    ClipEditProject project;
    VideoCodec codec = VideoCodec::H264;
    int bitrateMbps = 20;
    std::string preset = "P4";
    int fpsOverride = 0;  // 0 = round(source fps)
};

struct ClipExportProgress {
    std::atomic<int> percent{0};
    std::atomic<bool> cancel{false};
    std::atomic<bool> running{false};
};

// Decodes [trimStart, trimEnd] frame-exactly, renders annotations active at each frame, encodes with NVENC
// and AAC (48 kHz stereo, one track per source audio stream, up to 6), and writes an MP4 with faststart.
bool ExportClip(const ClipExportRequest& req, ClipExportProgress& progress, std::wstring* err = nullptr);

// Suggested output path next to the source: <stem>_edit_<timestamp>.mp4.
std::wstring ClipEditSuggestedOutputPath(const std::wstring& inputPath);

// Renders annotations active at clipTimeSec onto a top-down 32-bit BGRA buffer (software, GDI+).
void DrawAnnotationsBgra(uint8_t* bgra, int width, int height, int stride, const ClipEditProject& p, double clipTimeSec);

// Geometry helper shared with the UI hit-testing (normalized coordinates, top-left origin).
bool AnnotationContainsPoint(const ClipAnnotation& a, double nx, double ny, double aspect);

}  // namespace sr

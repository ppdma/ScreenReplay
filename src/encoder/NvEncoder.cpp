#include "encoder/NvEncoder.h"

#include "common/Common.h"
#include "common/Logger.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include <ffnvcodec/nvEncodeAPI.h>

namespace sr {

using Microsoft::WRL::ComPtr;

namespace {

typedef NVENCSTATUS(NVENCAPI* PNvEncodeAPIGetMaxSupportedVersion)(uint32_t* version);
typedef NVENCSTATUS(NVENCAPI* PNvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST* functionList);

struct NvRuntime {
    HMODULE dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn{};
    uint32_t rawMaxVersion = 0;
    int major = 0;
    int minor = 0;
    bool loaded = false;
};

NvRuntime& Runtime() {
    static NvRuntime rt;
    return rt;
}

bool LoadRuntime(std::string* err) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    NvRuntime& rt = Runtime();
    if (rt.loaded) {
        if (rt.dll == nullptr) {
            if (err) *err = rt.fn.version == 0 ? "nvEncodeAPI64.dll is not available" : "NVENC runtime initialization failed";
            return rt.dll != nullptr;
        }
        return true;
    }
    rt.dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!rt.dll) {
        rt.loaded = true;
        if (err) *err = "nvEncodeAPI64.dll not found (NVIDIA driver is not installed or is too old)";
        return false;
    }
    auto getMax = reinterpret_cast<PNvEncodeAPIGetMaxSupportedVersion>(GetProcAddress(rt.dll, "NvEncodeAPIGetMaxSupportedVersion"));
    auto create = reinterpret_cast<PNvEncodeAPICreateInstance>(GetProcAddress(rt.dll, "NvEncodeAPICreateInstance"));
    if (!getMax || !create) {
        FreeLibrary(rt.dll);
        rt.dll = nullptr;
        rt.loaded = true;
        if (err) *err = "nvEncodeAPI64.dll does not export the expected functions";
        return false;
    }
    if (getMax(&rt.rawMaxVersion) != NV_ENC_SUCCESS) {
        if (err) *err = "NvEncodeAPIGetMaxSupportedVersion failed";
        return false;
    }
    rt.major = static_cast<int>(rt.rawMaxVersion >> 4);
    rt.minor = static_cast<int>(rt.rawMaxVersion & 0xF);
    rt.fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    const NVENCSTATUS st = create(&rt.fn);
    rt.loaded = true;
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "NvEncodeAPICreateInstance failed (status " + std::to_string(st) + ")";
        rt.dll = nullptr;  // do not FreeLibrary: function table may be partially used; process lifetime only
        return false;
    }
    SR_INFO("NVENC runtime loaded: driver API %d.%d, header API %d.%d", rt.major, rt.minor, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
    if (rt.major < NVENCAPI_MAJOR_VERSION) {
        // The v12 headers require an API 12.x driver. Try anyway if the major version is close.
        SR_WARN("NVENC driver API %d.%d is older than header API %d.%d", rt.major, rt.minor, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
    }
    return true;
}

std::string NvStatusStr(NVENCSTATUS st, const NV_ENCODE_API_FUNCTION_LIST& fn, void* encoder) {
    const char* s = nullptr;
    if (encoder && fn.nvEncGetLastErrorString) s = fn.nvEncGetLastErrorString(encoder);
    return "NVENC status " + std::to_string(static_cast<int>(st)) + (s && *s ? std::string(": ") + s : std::string());
}

GUID CodecGuid(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return NV_ENC_CODEC_H264_GUID;
        case VideoCodec::Hevc: return NV_ENC_CODEC_HEVC_GUID;
        case VideoCodec::Av1: return NV_ENC_CODEC_AV1_GUID;
    }
    return NV_ENC_CODEC_H264_GUID;
}

GUID PresetGuid(const std::string& preset) {
    if (preset == "P1") return NV_ENC_PRESET_P1_GUID;
    if (preset == "P2") return NV_ENC_PRESET_P2_GUID;
    if (preset == "P3") return NV_ENC_PRESET_P3_GUID;
    if (preset == "P5") return NV_ENC_PRESET_P5_GUID;
    if (preset == "P6") return NV_ENC_PRESET_P6_GUID;
    if (preset == "P7") return NV_ENC_PRESET_P7_GUID;
    return NV_ENC_PRESET_P4_GUID;
}

}  // namespace

std::string RateControlToString(RateControlMode rc) {
    switch (rc) {
        case RateControlMode::Cbr: return "CBR";
        case RateControlMode::Vbr: return "VBR";
        case RateControlMode::Cqp: return "CQP";
    }
    return "CBR";
}

RateControlMode RateControlFromString(const std::string& s) {
    const std::string t = ToLowerAscii(s);
    if (t == "vbr") return RateControlMode::Vbr;
    if (t == "cqp" || t == "constqp") return RateControlMode::Cqp;
    return RateControlMode::Cbr;
}

NvencInfo NvEncoder::Probe() {
    NvencInfo info;
    std::string err;
    if (!LoadRuntime(&err)) {
        info.error = err;
        return info;
    }
    NvRuntime& rt = Runtime();
    info.apiMajor = rt.major;
    info.apiMinor = rt.minor;

    // Find the first NVIDIA adapter through DXGI.
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        info.error = "CreateDXGIFactory1 failed";
        return info;
    }
    ComPtr<IDXGIAdapter1> nvAdapter;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            nvAdapter = adapter;
            info.gpuName = WideToUtf8(desc.Description);
            break;
        }
    }
    if (!nvAdapter) {
        info.error = "NVIDIA GPU not found";
        return info;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nvAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                   ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, &fl, &context);
    if (FAILED(hr)) {
        info.error = FormatStr("D3D11CreateDevice failed (0x%08X)", static_cast<unsigned>(hr));
        return info;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params{};
    params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    params.device = device.Get();
    params.apiVersion = NVENCAPI_VERSION;
    void* encoder = nullptr;
    NVENCSTATUS st = rt.fn.nvEncOpenEncodeSessionEx(&params, &encoder);
    if (st != NV_ENC_SUCCESS) {
        info.error = "nvEncOpenEncodeSessionEx failed: " + NvStatusStr(st, rt.fn, nullptr);
        return info;
    }
    uint32_t count = 0;
    st = rt.fn.nvEncGetEncodeGUIDCount(encoder, &count);
    if (st == NV_ENC_SUCCESS && count > 0 && count < 64) {
        std::vector<GUID> guids(count);
        uint32_t actual = 0;
        st = rt.fn.nvEncGetEncodeGUIDs(encoder, guids.data(), count, &actual);
        if (st == NV_ENC_SUCCESS) {
            for (uint32_t i = 0; i < actual; ++i) {
                if (IsEqualGUID(guids[i], NV_ENC_CODEC_H264_GUID)) info.h264 = true;
                if (IsEqualGUID(guids[i], NV_ENC_CODEC_HEVC_GUID)) info.hevc = true;
                if (IsEqualGUID(guids[i], NV_ENC_CODEC_AV1_GUID)) info.av1 = true;
            }
            info.available = info.h264 || info.hevc || info.av1;
        }
    }
    if (!info.available && info.error.empty()) info.error = "No supported NVENC codecs reported by the driver";
    rt.fn.nvEncDestroyEncoder(encoder);
    return info;
}

struct NvEncoder::Impl {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    void* encoder = nullptr;
    NV_ENC_CONFIG nvConfig{};
    NV_ENC_PIC_PARAMS picTemplate{};
    NV_ENC_OUTPUT_PTR bitstream = nullptr;
    uint32_t frameIdx = 0;

    struct Input {
        NV_ENC_REGISTERED_PTR registered = nullptr;
        ID3D11Texture2D* texture = nullptr;
    };
    std::vector<Input> inputs;
    NvencConfig cfg;
    bool open = false;
    bool firstFrame = true;
};

NvEncoder::NvEncoder() : impl_(std::make_unique<Impl>()) {}
NvEncoder::~NvEncoder() { Close(); }

bool NvEncoder::Open(ID3D11Device* device, const NvencConfig& cfg, std::string* err) {
    Close();
    if (!device) {
        if (err) *err = "NvEncoder::Open: null device";
        return false;
    }
    std::string lerr;
    if (!LoadRuntime(&lerr)) {
        if (err) *err = lerr;
        return false;
    }
    NvRuntime& rt = Runtime();
    if (rt.major < NVENCAPI_MAJOR_VERSION) {
        if (err) *err = FormatStr("NVENC API %d.%d is required, driver provides %d.%d (update the NVIDIA driver)", NVENCAPI_MAJOR_VERSION,
                                  NVENCAPI_MINOR_VERSION, rt.major, rt.minor);
        return false;
    }
    if (cfg.width <= 0 || cfg.height <= 0 || cfg.fps <= 0 || cfg.width > 8192 || cfg.height > 8192) {
        if (err) *err = "Invalid NVENC configuration (resolution/fps)";
        return false;
    }
    Impl& d = *impl_;
    d.cfg = cfg;
    d.device = device;
    device->GetImmediateContext(&d.context);
    d.context->Release();  // GetImmediateContext adds a reference; the device keeps it alive

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params{};
    params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    params.device = device;
    params.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS st = rt.fn.nvEncOpenEncodeSessionEx(&params, &d.encoder);
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "nvEncOpenEncodeSessionEx failed: " + NvStatusStr(st, rt.fn, nullptr);
        Close();
        return false;
    }

    const GUID codecGuid = CodecGuid(cfg.codec);
    const GUID presetGuid = PresetGuid(cfg.preset);
    // LOW_LATENCY tuning keeps GPU time-slicing friendly while preserving good quality.
    const NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_LOW_LATENCY;
    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    st = rt.fn.nvEncGetEncodePresetConfigEx(d.encoder, codecGuid, presetGuid, tuning, &presetCfg);
    if (st != NV_ENC_SUCCESS) {
        // Very old drivers may only expose the non-Ex variant.
        if (rt.fn.nvEncGetEncodePresetConfig) st = rt.fn.nvEncGetEncodePresetConfig(d.encoder, codecGuid, presetGuid, &presetCfg);
    }
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "nvEncGetEncodePresetConfigEx failed: " + NvStatusStr(st, rt.fn, d.encoder);
        Close();
        return false;
    }

    d.nvConfig = presetCfg.presetCfg;
    NV_ENC_CONFIG& c = d.nvConfig;
    c.version = NV_ENC_CONFIG_VER;
    c.profileGUID = GUID_NULL;  // let the driver pick a profile compatible with the input (NV12 8-bit)
    c.gopLength = static_cast<uint32_t>(std::max(1, cfg.gopLength));
    c.frameIntervalP = 1;  // no B-frames: low latency, DTS == PTS, simpler crash-safe muxing
    c.monoChromeEncoding = 0;

    NV_ENC_RC_PARAMS& rc = c.rcParams;
    rc.version = NV_ENC_RC_PARAMS_VER;
    rc.enableLookahead = cfg.lookahead ? 1 : 0;
    rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    rc.lookaheadDepth = cfg.lookahead ? 8 : 0;
    rc.zeroReorderDelay = 1;
    rc.qpMapMode = NV_ENC_QP_MAP_DISABLED;
    const uint32_t bitrate = static_cast<uint32_t>(std::clamp(cfg.bitrateKbps, 500, 300000)) * 1000u;
    switch (cfg.rc) {
        case RateControlMode::Cbr:
            rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
            rc.averageBitRate = bitrate;
            rc.maxBitRate = bitrate;
            rc.vbvBufferSize = bitrate;        // 1 second VBV
            rc.vbvInitialDelay = bitrate;
            break;
        case RateControlMode::Vbr:
            rc.rateControlMode = NV_ENC_PARAMS_RC_VBR;
            rc.averageBitRate = bitrate;
            rc.maxBitRate = std::min<uint32_t>(bitrate * 3u / 2u, 300000000u);
            rc.vbvBufferSize = rc.maxBitRate;
            rc.vbvInitialDelay = rc.vbvBufferSize;
            break;
        case RateControlMode::Cqp: {
            rc.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
            const int qp = std::clamp(cfg.cqp, 1, 51);
            rc.constQP.qpInterB = qp;
            rc.constQP.qpInterP = qp;
            rc.constQP.qpIntra = qp;
            rc.averageBitRate = bitrate;
            rc.maxBitRate = bitrate;
            break;
        }
    }

    if (cfg.codec == VideoCodec::H264) {
        c.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
        c.encodeCodecConfig.h264Config.idrPeriod = c.gopLength;
        c.encodeCodecConfig.h264Config.outputAUD = 0;
        c.encodeCodecConfig.h264Config.disableSPSPPS = 0;
    } else if (cfg.codec == VideoCodec::Hevc) {
        c.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
        c.encodeCodecConfig.hevcConfig.idrPeriod = c.gopLength;
        c.encodeCodecConfig.hevcConfig.outputAUD = 0;
        c.encodeCodecConfig.hevcConfig.disableSPSPPS = 0;
    } else {
        c.encodeCodecConfig.av1Config.repeatSeqHdr = 1;
        c.encodeCodecConfig.av1Config.idrPeriod = c.gopLength;
        c.encodeCodecConfig.av1Config.outputAnnexBFormat = 0;
    }

    NV_ENC_INITIALIZE_PARAMS init{};
    init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init.encodeGUID = codecGuid;
    init.presetGUID = presetGuid;
    init.encodeWidth = static_cast<uint32_t>(cfg.width);
    init.encodeHeight = static_cast<uint32_t>(cfg.height);
    init.darWidth = static_cast<uint32_t>(cfg.width);
    init.darHeight = static_cast<uint32_t>(cfg.height);
    init.frameRateNum = static_cast<uint32_t>(cfg.fps);
    init.frameRateDen = 1;
    init.enableEncodeAsync = 0;  // nvEncLockBitstream blocks until the picture is done (no polling)
    init.enablePTD = 1;
    init.encodeConfig = &d.nvConfig;
    init.maxEncodeWidth = 0;   // no dynamic resolution changes; we re-create the session instead
    init.maxEncodeHeight = 0;
    init.tuningInfo = tuning;
    init.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    st = rt.fn.nvEncInitializeEncoder(d.encoder, &init);
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "nvEncInitializeEncoder failed: " + NvStatusStr(st, rt.fn, d.encoder);
        Close();
        return false;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    bs.memoryHeap = NV_ENC_MEMORY_HEAP_AUTOSELECT;
    st = rt.fn.nvEncCreateBitstreamBuffer(d.encoder, &bs);
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "nvEncCreateBitstreamBuffer failed: " + NvStatusStr(st, rt.fn, d.encoder);
        Close();
        return false;
    }
    d.bitstream = bs.bitstreamBuffer;
    d.frameIdx = 0;
    d.firstFrame = true;
    d.open = true;
    SR_INFO("NVENC opened: %s %dx%d@%d %s %s %d kbps", VideoCodecName(cfg.codec), cfg.width, cfg.height, cfg.fps,
            cfg.preset.c_str(), RateControlToString(cfg.rc).c_str(), cfg.bitrateKbps);
    return true;
}

void NvEncoder::Close() {
    if (!impl_) return;
    Impl& d = *impl_;
    NvRuntime& rt = Runtime();
    if (d.encoder && d.open) {
        // Unregister inputs first.
        for (auto& in : d.inputs) {
            if (in.registered) rt.fn.nvEncUnregisterResource(d.encoder, in.registered);
        }
    }
    d.inputs.clear();
    if (d.encoder && d.bitstream) {
        rt.fn.nvEncDestroyBitstreamBuffer(d.encoder, d.bitstream);
        d.bitstream = nullptr;
    }
    if (d.encoder) {
        if (d.open) rt.fn.nvEncDestroyEncoder(d.encoder);
        d.encoder = nullptr;
    }
    d.open = false;
    d.device = nullptr;
    d.context = nullptr;
    d.firstFrame = true;
}

bool NvEncoder::IsOpen() const { return impl_ && impl_->open; }

int NvEncoder::RegisterInputTexture(ID3D11Texture2D* tex, std::string* err) {
    Impl& d = *impl_;
    if (!d.open || !tex) {
        if (err) *err = "NvEncoder is not open";
        return -1;
    }
    NvRuntime& rt = Runtime();
    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.width = static_cast<uint32_t>(d.cfg.width);
    reg.height = static_cast<uint32_t>(d.cfg.height);
    reg.pitch = 0;
    reg.subResourceIndex = 0;
    reg.resourceToRegister = tex;
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;
    const NVENCSTATUS st = rt.fn.nvEncRegisterResource(d.encoder, &reg);
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "nvEncRegisterResource failed: " + NvStatusStr(st, rt.fn, d.encoder);
        return -1;
    }
    Impl::Input in;
    in.registered = reg.registeredResource;
    in.texture = tex;
    d.inputs.push_back(in);
    return static_cast<int>(d.inputs.size() - 1);
}

bool NvEncoder::Encode(int inputIndex, int64_t ptsUs, int64_t wallUs, bool forceKeyframe, Packet& out, std::string* err) {
    Impl& d = *impl_;
    if (!d.open) {
        if (err) *err = "NvEncoder is not open";
        return false;
    }
    if (inputIndex < 0 || inputIndex >= static_cast<int>(d.inputs.size())) {
        if (err) *err = "Invalid encoder input index";
        return false;
    }
    NvRuntime& rt = Runtime();
    Impl::Input& in = d.inputs[inputIndex];

    // Submit pending GPU commands so the CUDA/D3D11 interop layer sees the finished conversion.
    d.context->Flush();

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = in.registered;
    NVENCSTATUS st = rt.fn.nvEncMapInputResource(d.encoder, &map);
    if (st != NV_ENC_SUCCESS) {
        if (err) *err = "nvEncMapInputResource failed: " + NvStatusStr(st, rt.fn, d.encoder);
        return false;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = static_cast<uint32_t>(d.cfg.width);
    pic.inputHeight = static_cast<uint32_t>(d.cfg.height);
    pic.inputPitch = 0;
    pic.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = static_cast<uint64_t>(ptsUs);
    pic.inputDuration = static_cast<uint64_t>(1000000 / std::max(1, d.cfg.fps));
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = d.bitstream;
    pic.encodePicFlags = (forceKeyframe || d.firstFrame) ? NV_ENC_PIC_FLAG_FORCEIDR : 0;
    pic.frameIdx = d.frameIdx++;

    st = rt.fn.nvEncEncodePicture(d.encoder, &pic);
    if (st != NV_ENC_SUCCESS) {
        rt.fn.nvEncUnmapInputResource(d.encoder, map.mappedResource);
        if (err) *err = "nvEncEncodePicture failed: " + NvStatusStr(st, rt.fn, d.encoder);
        return false;
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = d.bitstream;
    lock.doNotWait = 0;  // blocks until encoding completes: no busy waiting
    st = rt.fn.nvEncLockBitstream(d.encoder, &lock);
    if (st != NV_ENC_SUCCESS) {
        rt.fn.nvEncUnmapInputResource(d.encoder, map.mappedResource);
        if (err) *err = "nvEncLockBitstream failed: " + NvStatusStr(st, rt.fn, d.encoder);
        return false;
    }

    const bool key = d.firstFrame || forceKeyframe || lock.pictureType == NV_ENC_PIC_TYPE_IDR || lock.pictureType == NV_ENC_PIC_TYPE_I;
    // Do not reset the whole Packet here: out.data may be a pooled buffer with retained capacity.
    out.track = kTrackVideo;
    out.flags = key ? kPacketFlagKeyframe : 0;
    out.reserved = 0;
    out.ptsUs = ptsUs;
    out.dtsUs = ptsUs;
    out.durationUs = static_cast<int64_t>(1000000 / std::max(1, d.cfg.fps));
    out.wallUs = wallUs;
    out.data.resize(lock.bitstreamSizeInBytes);
    if (lock.bitstreamSizeInBytes > 0) std::memcpy(out.data.data(), lock.bitstreamBufferPtr, lock.bitstreamSizeInBytes);

    rt.fn.nvEncUnlockBitstream(d.encoder, d.bitstream);
    rt.fn.nvEncUnmapInputResource(d.encoder, map.mappedResource);
    d.firstFrame = false;

    if (out.data.empty()) {
        if (err) *err = "NVENC returned an empty bitstream";
        return false;
    }
    return true;
}

NvEncoder::Stats NvEncoder::GetStats() const {
    Impl& d = *impl_;
    Stats s{};
    if (!d.open) return s;
    NvRuntime& rt = Runtime();
    NV_ENC_STAT stat{};
    stat.version = NV_ENC_STAT_VER;
    const NVENCSTATUS st = rt.fn.nvEncGetEncodeStats(d.encoder, &stat);
    if (st == NV_ENC_SUCCESS) {
        s.avgQp = static_cast<int>(stat.frameAvgQP);
        const int64_t elapsedUs = d.cfg.fps > 0 ? static_cast<int64_t>(s.fps) : 0;
        (void)elapsedUs;
    }
    return s;
}

const NvencConfig& NvEncoder::Config() const { return impl_->cfg; }

}  // namespace sr

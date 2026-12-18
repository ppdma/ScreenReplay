#include "audio/AudioEngine.h"

#include "common/Common.h"
#include "common/Logger.h"
#include "media/AacEncoder.h"
#include "media/MediaTypes.h"

#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <propsys.h>
#include <propkey.h>
#include <functiondiscoverykeys_devpkey.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <ksmedia.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace sr {

using Microsoft::WRL::ComPtr;

constexpr int kOutRate = 48000;
constexpr int kOutChannels = 2;

namespace {

std::string HrStr(const char* what, HRESULT hr) {
    return FormatStr("%s failed (0x%08X)", what, static_cast<unsigned>(hr));
}

// Completion handler for ActivateAudioInterfaceAsync (per-process loopback capture).
class ActivateHandler : public IActivateAudioInterfaceCompletionHandler {
public:
    HANDLE event = nullptr;
    std::atomic<ULONG> refs{1};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        if (event) SetEvent(event);
        return S_OK;
    }
};

}  // namespace

// ---------------------------------------------------------------------------------------------
// Device enumeration helpers

std::vector<AudioDeviceInfo> EnumerateAudioDevices() {
    std::vector<AudioDeviceInfo> out;
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(coHr);
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        if (needUninit) CoUninitialize();
        return out;
    }
    std::wstring defaultId;
    {
        ComPtr<IMMDevice> def;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &def))) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                defaultId = id;
                CoTaskMemFree(id);
            }
        }
    }
    ComPtr<IMMDeviceCollection> coll;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &coll))) {
        UINT count = 0;
        coll->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(coll->Item(i, &dev))) continue;
            AudioDeviceInfo info;
            info.isCapture = true;
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id)) && id) {
                info.id = id;
                CoTaskMemFree(id);
            }
            info.isDefault = (info.id == defaultId);
            ComPtr<IPropertyStore> store;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store))) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                    info.name = pv.pwszVal;
                }
                PropVariantClear(&pv);
            }
            if (info.name.empty()) info.name = L"Аудиоустройство";
            out.push_back(std::move(info));
        }
    }
    if (needUninit) CoUninitialize();
    return out;
}

unsigned long FindProcessIdByExeName(const std::string& exeName) {
    if (exeName.empty()) return 0;
    const std::wstring target = ToLower(Utf8ToWide(exeName));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    unsigned long pid = 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (ToLower(pe.szExeFile) == target) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

// ---------------------------------------------------------------------------------------------
// Implementation

struct WasapiSource {
    enum class Kind { Loopback, Input, ProcessLoopback };

    Kind kind = Kind::Loopback;
    uint8_t trackId = kTrackSystemAudio;
    float gain = 1.0f;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    HANDLE dataEvent = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;
    SwrContext* swr = nullptr;
    int inRate = 48000;
    int inChannels = 2;
    int inBlockAlign = 8;
    AVSampleFormat inFmt = AV_SAMPLE_FMT_FLT;
    bool isMic = false;
    bool active = false;

    ~WasapiSource() { Close(); }

    void Close() {
        if (client) client->Stop();
        if (capture) capture.Reset();
        if (client) client.Reset();
        if (mixFormat) {
            CoTaskMemFree(mixFormat);
            mixFormat = nullptr;
        }
        if (swr) {
            swr_free(&swr);
            swr = nullptr;
        }
        if (dataEvent) {
            CloseHandle(dataEvent);
            dataEvent = nullptr;
        }
        active = false;
    }

    bool InitSwr(std::string* err) {
        if (swr) swr_free(&swr);
        AVChannelLayout inLayout{};
        AVChannelLayout outLayout{};
        av_channel_layout_default(&inLayout, inChannels);
        av_channel_layout_default(&outLayout, kOutChannels);
        const int ret = swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_FLT, kOutRate, &inLayout, inFmt, inRate, 0, nullptr);
        if (ret < 0 || !swr || swr_init(swr) < 0) {
            if (err) *err = "swr_init failed";
            return false;
        }
        return true;
    }

    bool ConfigureFromFormat(const WAVEFORMATEX* wfx, std::string* err) {
        inRate = static_cast<int>(wfx->nSamplesPerSec);
        inChannels = static_cast<int>(wfx->nChannels);
        inBlockAlign = static_cast<int>(wfx->nBlockAlign);
        bool isFloat = wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        int bits = wfx->wBitsPerSample;
        if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            const auto* ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
            isFloat = IsEqualGUID(ex->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
        }
        if (isFloat && bits == 32) {
            inFmt = AV_SAMPLE_FMT_FLT;
        } else if (!isFloat && bits == 16) {
            inFmt = AV_SAMPLE_FMT_S16;
        } else if (!isFloat && bits == 32) {
            inFmt = AV_SAMPLE_FMT_S32;
        } else {
            if (err) *err = FormatStr("Unsupported WASAPI mix format (tag=%u, bits=%d)", wfx->wFormatTag, bits);
            return false;
        }
        if (inRate <= 0 || inChannels <= 0 || inBlockAlign <= 0) {
            if (err) *err = "Invalid WASAPI mix format";
            return false;
        }
        return InitSwr(err);
    }

    bool OpenEndpoint(IMMDeviceEnumerator* enumerator, Kind k, const std::wstring& deviceId, std::string* err) {
        kind = k;
        isMic = (k == Kind::Input);
        ComPtr<IMMDevice> device;
        HRESULT hr;
        if (!deviceId.empty() && k == Kind::Input) {
            hr = enumerator->GetDevice(deviceId.c_str(), &device);
        } else {
            hr = enumerator->GetDefaultAudioEndpoint(k == Kind::Loopback ? eRender : eCapture, eConsole, &device);
        }
        if (FAILED(hr)) {
            if (err) *err = HrStr("GetDefaultAudioEndpoint/GetDevice", hr);
            return false;
        }
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr)) {
            if (err) *err = HrStr("IAudioClient activation", hr);
            return false;
        }
        hr = client->GetMixFormat(&mixFormat);
        if (FAILED(hr) || !mixFormat) {
            if (err) *err = HrStr("GetMixFormat", hr);
            return false;
        }
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (k == Kind::Loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, mixFormat, nullptr);  // 200 ms buffer
        if (FAILED(hr)) {
            if (err) *err = HrStr("IAudioClient::Initialize", hr);
            return false;
        }
        dataEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!dataEvent) {
            if (err) *err = "CreateEvent failed";
            return false;
        }
        hr = client->SetEventHandle(dataEvent);
        if (FAILED(hr)) {
            if (err) *err = HrStr("SetEventHandle", hr);
            return false;
        }
        hr = client->GetService(IID_PPV_ARGS(&capture));
        if (FAILED(hr)) {
            if (err) *err = HrStr("GetService(IAudioCaptureClient)", hr);
            return false;
        }
        if (!ConfigureFromFormat(mixFormat, err)) return false;
        hr = client->Start();
        if (FAILED(hr)) {
            if (err) *err = HrStr("IAudioClient::Start", hr);
            return false;
        }
        active = true;
        return true;
    }

    // Per-process loopback (Windows 10 2004+). Opens the virtual process-loopback device for the given PID.
    bool OpenProcessLoopback(DWORD pid, std::string* err) {
        kind = Kind::ProcessLoopback;
        isMic = false;
        if (pid == 0) {
            if (err) *err = "Process not found";
            return false;
        }
        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = pid;
        params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(params);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        auto* handler = new ActivateHandler();
        handler->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handler->event) {
            handler->Release();
            if (err) *err = "CreateEvent failed";
            return false;
        }
        ComPtr<IActivateAudioInterfaceAsyncOperation> op;
        HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, handler, &op);
        if (FAILED(hr)) {
            CloseHandle(handler->event);
            handler->Release();
            if (err) *err = HrStr("ActivateAudioInterfaceAsync", hr);
            return false;
        }
        WaitForSingleObject(handler->event, 5000);
        CloseHandle(handler->event);
        handler->event = nullptr;
        handler->Release();
        HRESULT activateHr = E_FAIL;
        ComPtr<IUnknown> punk;
        hr = op->GetActivateResult(&activateHr, &punk);
        if (FAILED(hr) || FAILED(activateHr) || !punk) {
            if (err) *err = HrStr("GetActivateResult(process loopback)", FAILED(activateHr) ? activateHr : hr);
            return false;
        }
        hr = punk.As(&client);
        if (FAILED(hr)) {
            if (err) *err = HrStr("QueryInterface(IAudioClient)", hr);
            return false;
        }
        // Process loopback supports shared-mode loopback with an explicit format. Try float 48k stereo first, then PCM16.
        WAVEFORMATEX wfx{};
        wfx.nChannels = 2;
        wfx.nSamplesPerSec = 48000;
        wfx.wBitsPerSample = 32;
        wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * wfx.wBitsPerSample / 8);
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
        wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wfx.cbSize = 0;
        const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, &wfx, nullptr);
        if (FAILED(hr)) {
            wfx.wBitsPerSample = 16;
            wfx.nBlockAlign = 4;
            wfx.nAvgBytesPerSec = 48000 * 4;
            wfx.wFormatTag = WAVE_FORMAT_PCM;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, &wfx, nullptr);
            if (FAILED(hr)) {
                if (err) *err = HrStr("Process loopback IAudioClient::Initialize", hr);
                return false;
            }
        }
        dataEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!dataEvent || FAILED(client->SetEventHandle(dataEvent)) || FAILED(client->GetService(IID_PPV_ARGS(&capture)))) {
            if (err) *err = "Process loopback event/capture setup failed";
            return false;
        }
        if (!ConfigureFromFormat(&wfx, err)) return false;
        hr = client->Start();
        if (FAILED(hr)) {
            if (err) *err = HrStr("Process loopback Start", hr);
            return false;
        }
        active = true;
        return true;
    }

    // Drains available packets and appends converted 48 kHz stereo float samples to out.
    bool ReadConverted(std::vector<float>& out, int& outFrames, std::string* err) {
        outFrames = 0;
        if (!capture || !active) return true;
        UINT32 packetFrames = 0;
        HRESULT hr = capture->GetNextPacketSize(&packetFrames);
        if (FAILED(hr)) {
            if (err) *err = HrStr("GetNextPacketSize", hr);
            return false;
        }
        std::vector<uint8_t> zeros;
        while (packetFrames > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) break;
            if (FAILED(hr)) {
                if (err) *err = HrStr("IAudioCaptureClient::GetBuffer", hr);
                return false;
            }
            if (frames > 0) {
                const int outCap = swr_get_out_samples(swr, static_cast<int>(frames)) + 64;
                const size_t old = out.size();
                out.resize(old + static_cast<size_t>(outCap) * kOutChannels);
                uint8_t* outPtrs[1] = {reinterpret_cast<uint8_t*>(out.data() + old)};
                int got = 0;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    zeros.assign(static_cast<size_t>(frames) * inBlockAlign, 0);
                    const uint8_t* inPtrs[1] = {zeros.data()};
                    got = swr_convert(swr, outPtrs, outCap, inPtrs, static_cast<int>(frames));
                } else {
                    const uint8_t* inPtrs[1] = {data};
                    got = swr_convert(swr, outPtrs, outCap, inPtrs, static_cast<int>(frames));
                }
                if (got < 0) got = 0;
                out.resize(old + static_cast<size_t>(got) * kOutChannels);
                outFrames += got;
            }
            capture->ReleaseBuffer(frames);
            hr = capture->GetNextPacketSize(&packetFrames);
            if (FAILED(hr)) {
                if (err) *err = HrStr("GetNextPacketSize", hr);
                return false;
            }
        }
        return true;
    }
};

struct AudioEngine::Impl {
    AudioEngineConfig cfg;
    int64_t originUs = 0;
    AudioEngine::PacketCallback callback;

    HANDLE stopEvent = nullptr;
    HANDLE wakeEvent = nullptr;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> wakeRequested{false};
    std::atomic<bool> devicesChanged{false};

    std::atomic<bool> micMuted{false};
    std::atomic<bool> pushToTalk{false};
    std::atomic<bool> pttDown{false};

    // Statistics shared with the UI thread.
    std::atomic<bool> systemActive{false};
    std::atomic<bool> micActive{false};
    std::atomic<bool> appActive{false};
    std::atomic<bool> micGated{false};
    std::atomic<float> systemDb{-120.0f};
    std::atomic<float> micDb{-120.0f};
    std::atomic<float> appDb{-120.0f};
    std::atomic<uint32_t> restarts{0};
    mutable std::mutex errMu;
    std::wstring lastError;
    std::mutex levelCbMu;
    std::function<void(int, float)> levelCb;

    void SetError(const std::wstring& e) {
        std::lock_guard<std::mutex> lk(errMu);
        lastError = e;
        SR_WARN("audio: %s", WideToUtf8(e).c_str());
    }

    // IMMNotificationClient forwarding device changes to the audio thread.
    struct Notifier : public IMMNotificationClient {
        Impl* owner = nullptr;
        std::atomic<ULONG> refs{1};
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
                *ppv = static_cast<IMMNotificationClient*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG r = --refs;
            if (r == 0) delete this;
            return r;
        }
        void Notify() {
            if (!owner) return;
            owner->devicesChanged.store(true);
            owner->wakeRequested.store(true);
            if (owner->wakeEvent) SetEvent(owner->wakeEvent);
        }
        HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Notify(); return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Notify(); return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Notify(); return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole role, LPCWSTR) override {
            if (role == eConsole || role == eMultimedia) Notify();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    };

    Notifier* notifier = nullptr;
    ComPtr<IMMDeviceEnumerator> enumerator;
    std::vector<std::unique_ptr<WasapiSource>> sources;
    std::vector<std::unique_ptr<AacEncoder>> encoders;

    void CloseSources(bool flush) {
        for (size_t i = 0; i < encoders.size(); ++i) {
            if (!encoders[i]) continue;
            if (flush && callback) {
                encoders[i]->Flush([this](Packet&& p) {
                    p.wallUs = NowUs() - originUs;
                    if (callback) callback(std::move(p));
                });
            }
            encoders[i]->Close();
        }
        encoders.clear();
        sources.clear();
    }

    void BuildSources() {
        std::string e;
        // System loopback.
        if (cfg.systemEnabled) {
            auto src = std::make_unique<WasapiSource>();
            src->trackId = kTrackSystemAudio;
            src->gain = cfg.systemGain;
            auto enc = std::make_unique<AacEncoder>();
            enc->SetTrackId(kTrackSystemAudio);
            if (src->OpenEndpoint(enumerator.Get(), WasapiSource::Kind::Loopback, L"", &e) && enc->Open(kOutRate, cfg.aacBitrateKbps, &e)) {
                systemActive.store(true);
                sources.push_back(std::move(src));
                encoders.push_back(std::move(enc));
            } else {
                systemActive.store(false);
                SetError(L"Системный звук: " + Utf8ToWide(e));
            }
        } else {
            systemActive.store(false);
        }
        // Microphone.
        if (cfg.micEnabled) {
            auto src = std::make_unique<WasapiSource>();
            src->trackId = kTrackMicAudio;
            src->gain = cfg.micGain;
            auto enc = std::make_unique<AacEncoder>();
            enc->SetTrackId(kTrackMicAudio);
            e.clear();
            if (src->OpenEndpoint(enumerator.Get(), WasapiSource::Kind::Input, cfg.micDeviceId, &e) && enc->Open(kOutRate, cfg.aacBitrateKbps, &e)) {
                micActive.store(true);
                sources.push_back(std::move(src));
                encoders.push_back(std::move(enc));
            } else {
                micActive.store(false);
                SetError(L"Микрофон: " + Utf8ToWide(e));
            }
        } else {
            micActive.store(false);
        }
        // Per-application loopback.
        if (cfg.appEnabled) {
            unsigned long pid = cfg.appPid;
            if (pid == 0) pid = FindProcessIdByExeName(WideToUtf8(cfg.appProcessName));
            if (pid != 0) {
                auto src = std::make_unique<WasapiSource>();
                src->trackId = kTrackAppAudio;
                src->gain = cfg.appGain;
                auto enc = std::make_unique<AacEncoder>();
                enc->SetTrackId(kTrackAppAudio);
                e.clear();
                if (src->OpenProcessLoopback(static_cast<DWORD>(pid), &e) && enc->Open(kOutRate, cfg.aacBitrateKbps, &e)) {
                    appActive.store(true);
                    sources.push_back(std::move(src));
                    encoders.push_back(std::move(enc));
                } else {
                    appActive.store(false);
                    SetError(L"Звук приложения: " + Utf8ToWide(e));
                }
            } else {
                appActive.store(false);
                SetError(L"Звук приложения: процесс «" + cfg.appProcessName + L"» не найден");
            }
        } else {
            appActive.store(false);
        }
    }

    void RebuildSources() {
        CloseSources(true);
        BuildSources();
        restarts.fetch_add(1);
    }

    void Run() {
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) {
            SetError(L"CoInitializeEx failed");
            running.store(false);
            return;
        }
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            SetError(L"MMDeviceEnumerator недоступен");
            running.store(false);
            return;
        }
        notifier = new Notifier();
        notifier->owner = this;
        enumerator->RegisterEndpointNotificationCallback(notifier);
        BuildSources();

        std::vector<HANDLE> handles;
        std::vector<size_t> handleSourceIndex;
        std::vector<float> buffer;

        while (!stopRequested.load()) {
            handles.clear();
            handleSourceIndex.clear();
            handles.push_back(stopEvent);
            handles.push_back(wakeEvent);
            for (size_t i = 0; i < sources.size(); ++i) {
                if (sources[i]->dataEvent) {
                    handles.push_back(sources[i]->dataEvent);
                    handleSourceIndex.push_back(i);
                }
            }
            const DWORD w = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) break;  // stop
            if (w == WAIT_OBJECT_0 + 1) {
                wakeRequested.store(false);
                if (devicesChanged.exchange(false)) RebuildSources();
                continue;
            }
            if (w >= WAIT_OBJECT_0 + 2 && w < WAIT_OBJECT_0 + handles.size()) {
                const size_t srcIdx = handleSourceIndex[w - (WAIT_OBJECT_0 + 2)];
                if (srcIdx >= sources.size()) continue;
                WasapiSource& src = *sources[srcIdx];
                AacEncoder* enc = encoders[srcIdx].get();
                if (!enc) continue;

                const bool gated = src.isMic && (micMuted.load() || (pushToTalk.load() && !pttDown.load()));
                if (src.isMic) micGated.store(gated);

                buffer.clear();
                int frames = 0;
                std::string e;
                const bool ok = src.ReadConverted(buffer, frames, &e);
                if (!ok) {
                    SetError(L"Ошибка чтения аудио, перезапуск захвата: " + Utf8ToWide(e));
                    devicesChanged.store(true);
                    wakeRequested.store(true);
                    if (wakeEvent) SetEvent(wakeEvent);
                    continue;
                }
                if (frames <= 0) continue;

                const float g = gated ? 0.0f : src.gain;
                const float* dataPtr = buffer.data();
                static thread_local std::vector<float> gained;
                if (g != 1.0f) {
                    gained.resize(buffer.size());
                    for (size_t k = 0; k < buffer.size(); ++k) gained[k] = buffer[k] * g;
                    dataPtr = gained.data();
                }
                // Level meter (dBFS after gain). System/app level is also used by the loudness trigger.
                const float db = ComputeRmsDbfs(dataPtr, static_cast<size_t>(frames), kOutChannels);
                if (src.trackId == kTrackSystemAudio) systemDb.store(db);
                else if (src.trackId == kTrackMicAudio) micDb.store(db);
                else if (src.trackId == kTrackAppAudio) appDb.store(db);
                {
                    std::function<void(int, float)> lcb;
                    {
                        std::lock_guard<std::mutex> lk(levelCbMu);
                        lcb = levelCb;
                    }
                    if (lcb) lcb(static_cast<int>(src.trackId), db);
                }

                if (gated) continue;  // mic muted / push-to-talk not held: no packets are emitted

                const int64_t endUs = NowUs() - originUs;
                const int64_t startUs = endUs - static_cast<int64_t>(frames) * 1000000LL / kOutRate;
                enc->EncodeInterleaved(dataPtr, frames, startUs, [this](Packet&& p) {
                    p.wallUs = NowUs() - originUs;
                    if (callback) callback(std::move(p));
                });
            }
        }

        CloseSources(true);
        if (enumerator && notifier) enumerator->UnregisterEndpointNotificationCallback(notifier);
        if (notifier) {
            notifier->owner = nullptr;
            notifier->Release();
            notifier = nullptr;
        }
        enumerator.Reset();
        systemActive.store(false);
        micActive.store(false);
        appActive.store(false);
        running.store(false);
        if (SUCCEEDED(coHr)) CoUninitialize();
    }
};

AudioEngine::AudioEngine() : impl_(std::make_unique<Impl>()) {}
AudioEngine::~AudioEngine() { Stop(); }

bool AudioEngine::Start(const AudioEngineConfig& cfg, int64_t timelineOriginUs, PacketCallback onPacket, std::string* err) {
    Stop();
    Impl& d = *impl_;
    d.cfg = cfg;
    d.originUs = timelineOriginUs;
    d.callback = std::move(onPacket);
    d.stopRequested.store(false);
    d.wakeRequested.store(false);
    d.devicesChanged.store(false);
    d.micMuted.store(cfg.micMuted);
    d.pushToTalk.store(cfg.pushToTalk);
    d.pttDown.store(false);
    d.systemDb.store(-120.0f);
    d.micDb.store(-120.0f);
    d.appDb.store(-120.0f);
    d.systemActive.store(false);
    d.micActive.store(false);
    d.appActive.store(false);
    d.restarts.store(0);
    {
        std::lock_guard<std::mutex> lk(d.errMu);
        d.lastError.clear();
    }
    d.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d.wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!d.stopEvent || !d.wakeEvent) {
        if (err) *err = "Cannot create audio events";
        if (d.stopEvent) CloseHandle(d.stopEvent);
        if (d.wakeEvent) CloseHandle(d.wakeEvent);
        d.stopEvent = d.wakeEvent = nullptr;
        return false;
    }
    d.running.store(true);
    d.thread = std::thread([&d] { d.Run(); });
    return true;
}

void AudioEngine::Stop() {
    Impl& d = *impl_;
    if (!d.thread.joinable()) {
        d.running.store(false);
        return;
    }
    d.stopRequested.store(true);
    if (d.stopEvent) SetEvent(d.stopEvent);
    d.thread.join();
    if (d.stopEvent) {
        CloseHandle(d.stopEvent);
        d.stopEvent = nullptr;
    }
    if (d.wakeEvent) {
        CloseHandle(d.wakeEvent);
        d.wakeEvent = nullptr;
    }
    d.running.store(false);
    d.callback = nullptr;
}

bool AudioEngine::IsRunning() const { return impl_->running.load(); }

void AudioEngine::SetLevelCallback(std::function<void(int, float)> cb) {
    std::lock_guard<std::mutex> lk(impl_->levelCbMu);
    impl_->levelCb = std::move(cb);
}

void AudioEngine::SetMicState(bool muted, bool pushToTalk, bool pttDown) {
    impl_->micMuted.store(muted);
    impl_->pushToTalk.store(pushToTalk);
    impl_->pttDown.store(pttDown);
}

AudioEngine::Stats AudioEngine::GetStats() const {
    const Impl& d = *impl_;
    Stats s;
    s.running = d.running.load();
    s.systemActive = d.systemActive.load();
    s.micActive = d.micActive.load();
    s.appActive = d.appActive.load();
    s.micGated = d.micGated.load();
    s.systemDb = d.systemDb.load();
    s.micDb = d.micDb.load();
    s.appDb = d.appDb.load();
    s.restarts = d.restarts.load();
    {
        std::lock_guard<std::mutex> lk(d.errMu);
        s.lastError = d.lastError;
    }
    return s;
}

AudioEngineConfig AudioEngine::Config() const {
    return impl_->cfg;
}

}  // namespace sr

// One run of one webcam, using Media Foundation. open() and stop() can block,
// so they are only called on a worker thread, never on the main thread.
#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <map>
#include <mutex>
#include "controller.h"
#include "renderer.h"

inline std::wstring deviceString(IMFActivate* device, REFGUID key) {
    WCHAR* text = nullptr;
    UINT32 length = 0;
    if (FAILED(device->GetAllocatedString(key, &text, &length))) return L"";
    std::wstring result(text, length);
    CoTaskMemFree(text);
    return result;
}

inline std::vector<Camera> findCameras() {
    std::vector<Camera> result;
    ComPtr<IMFAttributes> want;
    if (FAILED(MFCreateAttributes(&want, 1))) return result;
    want->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    if (FAILED(MFEnumDeviceSources(want.Get(), &devices, &count))) return result;
    for (UINT32 i = 0; i < count; i++) {
        Camera c;
        c.id = deviceString(devices[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);
        c.name = deviceString(devices[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        if (c.name.empty()) c.name = L"Webcam " + std::to_wstring(i + 1);
        if (!c.id.empty()) result.push_back(c);
        devices[i]->Release();
    }
    CoTaskMemFree(devices);
    return result;
}

class Capture : public IMFSourceReaderCallback {
public:
    // Both are called on Media Foundation's threads.
    Capture(Renderer& r, std::function<void()> firstFrame, std::function<void()> failed)
        : renderer(r), onFirstFrame(std::move(firstFrame)), onFailed(std::move(failed)) {}

    std::atomic<long long> frames{0};

    // safeMode leaves the webcam in whichever mode it starts in.
    Opened open(const Camera& camera, const Mode& saved, bool useGpu, bool safeMode) {
        Opened result;
        HRESULT hr = tryOpen(camera, saved, useGpu, safeMode, result);
        if (SUCCEEDED(hr)) {
            result.result = OpenResult::ok;
        } else {
            WCHAR text[80];
            swprintf_s(text, L"Webcam Viewer: could not open webcam, error 0x%08lX\n", static_cast<unsigned long>(hr));
            OutputDebugStringW(text);
            result.result = hr == E_ACCESSDENIED ? OpenResult::blocked : OpenResult::failed;
            stop();
        }
        return result;
    }

    // Stops drawing without waiting for anything, so the main thread can call it.
    void silence() { stopped = true; }

    void stop() {
        ComPtr<IMFSourceReader> oldReader;
        ComPtr<IMFMediaSource> oldSource;
        {
            std::lock_guard<std::mutex> hold(lock);
            stopped = true;
            oldReader.Swap(reader);
            oldSource.Swap(source);
        }
        // Outside the lock, as these can wait for a callback to finish.
        oldReader.Reset();
        if (oldSource) oldSource->Shutdown();
    }

    // IMFSourceReaderCallback
    STDMETHODIMP OnReadSample(HRESULT status, DWORD, DWORD flags, LONGLONG, IMFSample* sample) override {
        bool first = false, broken = false;
        {
            std::lock_guard<std::mutex> hold(lock);
            if (stopped) return S_OK;
            broken = FAILED(status) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM));
            if (!broken && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) broken = FAILED(readFormat());
            if (!broken && sample) {
                if (draw(sample)) first = ++frames == 1;
                else broken = true;
            }
            if (!broken) broken = FAILED(reader->ReadSample(stream, 0, nullptr, nullptr, nullptr, nullptr));
            if (broken) stopped = true;
        }
        if (first) onFirstFrame();
        if (broken) onFailed();
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id == __uuidof(IUnknown) || id == __uuidof(IMFSourceReaderCallback)) {
            *out = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG left = --references;
        if (!left) delete this;
        return left;
    }

private:
    static constexpr DWORD stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

    std::atomic<ULONG> references{1};
    Renderer& renderer;
    std::function<void()> onFirstFrame, onFailed;
    std::mutex lock;
    std::atomic<bool> stopped{false};
    ComPtr<IMFMediaSource> source;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFDXGIDeviceManager> deviceManager;
    FrameFormat format;

    virtual ~Capture() = default;

    struct Native {
        Mode mode;
        ComPtr<IMFMediaType> type;
        GUID subtype = {};
        int cost = 0;
    };

    // How much work a pixel format takes to show; -1 if unusable. Compressed
    // video streams such as H.264 are skipped, as decoding them adds delay.
    static int cost(const GUID& subtype) {
        if (subtype == MFVideoFormat_NV12 || subtype == MFVideoFormat_YUY2) return 0;
        if (subtype == MFVideoFormat_MJPG) return 1;
        if (subtype == MFVideoFormat_H264 || subtype == MFVideoFormat_H264_ES || subtype == MFVideoFormat_HEVC ||
            subtype == MFVideoFormat_HEVC_ES || subtype == MFVideoFormat_L8 || subtype == MFVideoFormat_L16 || subtype == MFVideoFormat_D16) return -1;
        return 2;
    }

    static bool describe(IMFMediaType* type, Native& out) {
        UINT32 width = 0, height = 0, top = 0, bottom = 0;
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &out.subtype))) return false;
        if (FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height))) return false;
        if (FAILED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &top, &bottom)) || !bottom) return false;
        out.mode = {static_cast<int>(width), static_cast<int>(height), static_cast<int>(std::lround(static_cast<double>(top) / bottom))};
        out.cost = cost(out.subtype);
        out.type = type;
        return out.cost >= 0 && out.mode.valid();
    }

    HRESULT tryOpen(const Camera& camera, const Mode& saved, bool useGpu, bool safeMode, Opened& result) {
        HRESULT hr;
        if (!renderer.ensure()) return E_FAIL;

        ComPtr<IMFAttributes> which;
        if (FAILED(hr = MFCreateAttributes(&which, 2))) return hr;
        which->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        which->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, camera.id.c_str());
        if (FAILED(hr = MFCreateDeviceSource(which.Get(), &source))) return hr;

        ComPtr<IMFAttributes> options;
        if (FAILED(hr = MFCreateAttributes(&options, 5))) return hr;
        options->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, this);
        options->SetUINT32(MF_LOW_LATENCY, TRUE);
        ComPtr<ID3D11Device> device = useGpu ? renderer.videoDevice() : nullptr;
        if (device) {
            UINT token = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &deviceManager)) && SUCCEEDED(deviceManager->ResetDevice(device.Get(), token))) {
                options->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, deviceManager.Get());
                options->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            }
        }
        options->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        if (FAILED(hr = MFCreateSourceReaderFromMediaSource(source.Get(), options.Get(), &reader))) return hr;
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(hr = reader->SetStreamSelection(stream, TRUE))) return hr;

        // List the webcam's modes, keeping the cheapest pixel format for each.
        std::vector<Native> natives;
        for (DWORD i = 0;; i++) {
            ComPtr<IMFMediaType> type;
            if (FAILED(reader->GetNativeMediaType(stream, i, &type))) break;
            Native n;
            if (!describe(type.Get(), n)) continue;
            auto same = std::find_if(natives.begin(), natives.end(), [&](const Native& o) { return o.mode == n.mode; });
            if (same == natives.end()) natives.push_back(n);
            else if (n.cost < same->cost) *same = n;
        }
        std::sort(natives.begin(), natives.end(), [](const Native& a, const Native& b) { return modeBefore(a.mode, b.mode); });
        for (const Native& n : natives) result.modes.push_back(n.mode);
        if (natives.empty()) return MF_E_INVALIDMEDIATYPE;

        Native chosen;
        ComPtr<IMFMediaType> currentType;
        bool keep = safeMode && SUCCEEDED(reader->GetCurrentMediaType(stream, &currentType)) && describe(currentType.Get(), chosen);
        if (!keep) {
            Mode wanted = chooseMode(result.modes, saved);
            chosen = *std::find_if(natives.begin(), natives.end(), [&](const Native& n) { return n.mode == wanted; });
            if (FAILED(hr = reader->SetCurrentMediaType(stream, nullptr, chosen.type.Get()))) return hr;
        }
        result.mode = chosen.mode;

        // NV12 and YUY2 are drawn as they are; anything else is decoded to NV12.
        if (chosen.cost > 0) {
            ComPtr<IMFMediaType> output;
            if (FAILED(hr = MFCreateMediaType(&output))) return hr;
            output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            UINT64 value = 0;
            if (SUCCEEDED(chosen.type->GetUINT64(MF_MT_FRAME_SIZE, &value))) output->SetUINT64(MF_MT_FRAME_SIZE, value);
            if (SUCCEEDED(chosen.type->GetUINT64(MF_MT_FRAME_RATE, &value))) output->SetUINT64(MF_MT_FRAME_RATE, value);
            if (FAILED(hr = reader->SetCurrentMediaType(stream, nullptr, output.Get()))) return hr;
        }
        std::lock_guard<std::mutex> hold(lock);
        if (stopped) return E_ABORT; // given up on while opening
        if (FAILED(hr = readFormat())) return hr;
        return reader->ReadSample(stream, 0, nullptr, nullptr, nullptr, nullptr);
    }

    HRESULT readFormat() {
        ComPtr<IMFMediaType> type;
        GUID subtype = {};
        HRESULT hr = reader->GetCurrentMediaType(stream, &type);
        if (FAILED(hr)) return hr;
        if (FAILED(hr = type->GetGUID(MF_MT_SUBTYPE, &subtype))) return hr;
        if (subtype != MFVideoFormat_NV12 && subtype != MFVideoFormat_YUY2) return MF_E_INVALIDMEDIATYPE;
        FrameFormat f;
        if (FAILED(hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &f.width, &f.height))) return hr;
        if (!f.width || !f.height) return MF_E_INVALIDMEDIATYPE;
        f.yuy2 = subtype == MFVideoFormat_YUY2;
        UINT32 matrix = MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
        f.bt709 = matrix == MFVideoTransferMatrix_BT709 || (matrix != MFVideoTransferMatrix_BT601 && f.height >= 720);
        f.fullRange = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown) == MFNominalRange_0_255;
        format = f;
        return S_OK;
    }

    bool draw(IMFSample* sample) {
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->GetBufferByIndex(0, &buffer))) return false;

        // Decoded on the graphics card: no copy through main memory.
        ComPtr<IMFDXGIBuffer> onCard;
        if (!format.yuy2 && SUCCEEDED(buffer.As(&onCard))) {
            ComPtr<ID3D11Texture2D> texture;
            UINT index = 0;
            D3D11_TEXTURE2D_DESC desc = {};
            if (SUCCEEDED(onCard->GetResource(IID_PPV_ARGS(&texture))) && SUCCEEDED(onCard->GetSubresourceIndex(&index))) {
                texture->GetDesc(&desc);
                if (desc.Format == DXGI_FORMAT_NV12) return renderer.drawTexture(format, texture.Get(), index);
            }
        }

        UINT rowBytes = format.yuy2 ? format.width * 2 : format.width;
        ComPtr<IMF2DBuffer2> buffer2D;
        if (SUCCEEDED(buffer.As(&buffer2D))) {
            BYTE *data = nullptr, *start = nullptr;
            LONG pitch = 0;
            DWORD length = 0;
            if (SUCCEEDED(buffer2D->Lock2DSize(MF2DBuffer_LockFlags_Read, &data, &pitch, &start, &length))) {
                bool ok = drawLocked(data, pitch, length, rowBytes);
                buffer2D->Unlock2D();
                return ok;
            }
        }
        BYTE* data = nullptr;
        DWORD length = 0;
        if (FAILED(buffer->Lock(&data, nullptr, &length))) return false;
        bool ok = drawLocked(data, static_cast<LONG>(rowBytes), length, rowBytes);
        buffer->Unlock();
        return ok;
    }

    bool drawLocked(const BYTE* data, LONG pitch, DWORD length, UINT rowBytes) {
        if (pitch < static_cast<LONG>(rowBytes)) return false;
        UINT rows = length / static_cast<UINT>(pitch);
        if (format.yuy2) {
            // A cut-off frame (seen on a busy USB bus) is skipped, not treated as an error.
            return length < static_cast<UINT>(pitch) * (format.height - 1) + rowBytes || renderer.drawMemory(format, data, pitch, 0);
        }
        UINT planeRows = std::max(rows * 2 / 3, format.height);
        ULONGLONG needed = static_cast<ULONGLONG>(pitch) * (planeRows + (format.height + 1) / 2 - 1) + rowBytes;
        return length < needed || renderer.drawMemory(format, data, pitch, planeRows);
    }
};

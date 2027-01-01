// vcam_probe: lists the cameras Media Foundation sees and reads raw frames from the VirCam virtual
// camera with an MF Source Reader (what an MF consumer does).
//
//   vcam_probe --enum
//   vcam_probe --grab <rawfile> [frames]      raw NV12 frames, one after another
#include <cstdarg>
#include <cstdio>
#include <string>

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

void Log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}

std::wstring ActivatedString(IMFActivate* activate, const GUID& key) {
    wchar_t* text = nullptr;
    UINT32 length = 0;
    if (FAILED(activate->GetAllocatedString(key, &text, &length)) || text == nullptr) {
        return std::wstring();
    }
    std::wstring result(text, length);
    CoTaskMemFree(text);
    return result;
}

HRESULT FindCamera(const wchar_t* nameFragment, ComPtr<IMFActivate>& chosen) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateAttributes(attributes.GetAddressOf(), 1);
    if (SUCCEEDED(hr)) {
        hr = attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    }
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(hr)) {
        hr = MFEnumDeviceSources(attributes.Get(), &activates, &count);
    }
    Log("MFEnumDeviceSources hr=0x%08X count=%u", hr, count);
    for (UINT32 i = 0; i < count; ++i) {
        // Console code pages cannot render every name; print the UTF-16 units safely.
        const std::wstring name = ActivatedString(activates[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        std::string printable;
        for (wchar_t c : name) {
            printable += c < 128 ? static_cast<char>(c) : '?';
        }
        Log("  [%u] %s", i, printable.c_str());
        if (nameFragment != nullptr && chosen == nullptr && name.find(nameFragment) != std::wstring::npos) {
            chosen = activates[i];
        }
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    if (nameFragment == nullptr) {
        return hr;
    }
    return chosen ? S_OK : (FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
}

int Grab(const wchar_t* rawFile, UINT32 frameCount) {
    ComPtr<IMFActivate> activate;
    HRESULT hr = FindCamera(L"VirCam (", activate);
    if (FAILED(hr)) {
        Log("VirCam virtual camera not found hr=0x%08X (is vircam_host running?)", hr);
        return 1;
    }

    ComPtr<IMFMediaSource> source;
    hr = activate->ActivateObject(IID_PPV_ARGS(source.GetAddressOf()));
    ComPtr<IMFSourceReader> reader;
    if (SUCCEEDED(hr)) {
        hr = MFCreateSourceReaderFromMediaSource(source.Get(), nullptr, reader.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        ComPtr<IMFMediaType> requested;
        MFCreateMediaType(requested.GetAddressOf());
        requested->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        hr = E_FAIL;
        for (const GUID& subtype : {MFVideoFormat_NV12, MFVideoFormat_RGB32}) {
            requested->SetGUID(MF_MT_SUBTYPE, subtype);
            hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, requested.Get());
            if (SUCCEEDED(hr)) {
                break;
            }
        }
    }

    UINT32 width = 0;
    UINT32 height = 0;
    GUID subtype = GUID_NULL;
    FILE* file = nullptr;
    if (SUCCEEDED(hr)) {
        ComPtr<IMFMediaType> actual;
        hr = reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, actual.GetAddressOf());
        if (SUCCEEDED(hr)) {
            MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &width, &height);
            actual->GetGUID(MF_MT_SUBTYPE, &subtype);
        }
        if (SUCCEEDED(hr)) {
            file = _wfopen(rawFile, L"wb");
            hr = file ? S_OK : E_FAIL;
        }
    }
    if (FAILED(hr)) {
        Log("cannot start reading hr=0x%08X", hr);
        return 1;
    }

    UINT32 written = 0;
    for (UINT32 attempts = 0; SUCCEEDED(hr) && written < frameCount && attempts < frameCount + 300; ++attempts) {
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &timestamp, sample.GetAddressOf());
        if (SUCCEEDED(hr) && sample) {
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* bytes = nullptr;
            DWORD current = 0;
            hr = sample->ConvertToContiguousBuffer(buffer.GetAddressOf());
            if (SUCCEEDED(hr)) {
                hr = buffer->Lock(&bytes, nullptr, &current);
            }
            if (SUCCEEDED(hr)) {
                fwrite(bytes, 1, current, file);
                buffer->Unlock();
            }
            LONGLONG duration = 0;
            sample->GetSampleDuration(&duration);
            Log("  frame %u: %lu bytes, ts=%lld, duration=%lld", written, current, timestamp, duration);
            ++written;
        } else if (attempts % 50 == 0) {
            Log("  waiting for samples (flags=0x%lX)", flags);
        }
    }
    fclose(file);
    reader.Reset();
    source->Shutdown();

    const wchar_t* format = subtype == MFVideoFormat_NV12 ? L"NV12" : subtype == MFVideoFormat_RGB32 ? L"RGB32" : L"other";
    fprintf(stderr, "saved %u frames to \"%ls\" (%ls %ux%u)\n", written, rawFile, format, width, height);
    return SUCCEEDED(hr) && written == frameCount ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    const bool enumerate = argc == 2 && wcscmp(argv[1], L"--enum") == 0;
    const bool grab = (argc == 3 || argc == 4) && wcscmp(argv[1], L"--grab") == 0;
    if (!enumerate && !grab) {
        Log("usage: vcam_probe --enum | --grab <rawfile> [frames]");
        return 1;
    }
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        hr = MFStartup(MF_VERSION);
    }
    if (FAILED(hr)) {
        Log("init failed hr=0x%08X", hr);
        return 1;
    }
    int result = 1;
    if (enumerate) {
        ComPtr<IMFActivate> ignored;
        result = SUCCEEDED(FindCamera(nullptr, ignored)) ? 0 : 1;
    } else {
        result = Grab(argv[2], argc == 4 ? static_cast<UINT32>(wcstoul(argv[3], nullptr, 10)) : 5);
    }
    MFShutdown();
    CoUninitialize();
    return result;
}

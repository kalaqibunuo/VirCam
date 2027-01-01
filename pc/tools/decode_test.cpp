// decode_test: feeds an Annex-B H.264 file to vircam::H264Decoder and reports how many access units the
// decoder buffers before the first output, plus the timestamp lag between input and output.
//
//   decode_test <file.h264>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <strmif.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>
#include <mfidl.h>

#include "core/h264_decoder_mf.h"

namespace {

// An access unit starts at a slice NAL (type 1 or 5) whose first payload bit is set.
std::vector<size_t> FindAccessUnits(const std::vector<uint8_t>& data) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 4 < data.size(); ++i) {
        if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) {
            continue;
        }
        const int type = data[i + 3] & 0x1F;
        if ((type == 1 || type == 5) && (data[i + 4] & 0x80) != 0) {
            starts.push_back(i);
        }
    }
    if (starts.empty() || starts[0] != 0) {
        starts.insert(starts.begin(), 0); // parameter sets in front of the first picture
    }
    starts.push_back(data.size());
    return starts;
}

} // namespace

// Lists every H.264 decoder Media Foundation has (hardware ones are flagged) with their CLSIDs.
static void ListDecoders() {
    MFT_REGISTER_TYPE_INFO input{};
    input.guidMajorType = MFMediaType_Video;
    input.guidSubtype = MFVideoFormat_H264;
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_ALL, &input, nullptr, &activates, &count);
    printf("MFTEnumEx hr=0x%08X count=%u\n", hr, count);
    for (UINT32 i = 0; i < count; ++i) {
        wchar_t* name = nullptr;
        UINT32 length = 0;
        activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &length);
        GUID clsid{};
        activates[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
        wchar_t clsidText[64] = {};
        StringFromGUID2(clsid, clsidText, 64);
        char printable[256] = {};
        for (UINT32 c = 0; name && c < length && c < 250; ++c) {
            printable[c] = name[c] < 128 ? (char)name[c] : '?';
        }
        printf("  [%u] %ls  %s\n", i, clsidText, printable);
        CoTaskMemFree(name);
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
}

// Probes which ICodecAPI properties the Microsoft H.264 decoder accepts (it rejected SetValue earlier).
static void ProbeCodecApi() {
    Microsoft::WRL::ComPtr<IMFTransform> decoder;
    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder));
    Microsoft::WRL::ComPtr<ICodecAPI> codecApi;
    hr = decoder.As(&codecApi);
    printf("ICodecAPI hr=0x%08X\n", hr);
    const GUID* properties[] = {&CODECAPI_AVLowLatencyMode, &CODECAPI_AVDecNumWorkerThreads,
                                &CODECAPI_AVDecSoftwareDynamicFormatChange};
    const char* names[] = {"AVLowLatencyMode", "AVDecNumWorkerThreads", "AVDecSoftwareDynamicFormatChange"};
    for (int i = 0; i < 3; ++i) {
        HRESULT supported = codecApi->IsSupported(properties[i]);
        VARIANT current;
        VariantInit(&current);
        HRESULT got = codecApi->GetValue(properties[i], &current);
        printf("  %s: IsSupported hr=0x%08X GetValue hr=0x%08X (vt=%u, %ld)\n", names[i], supported, got, current.vt,
               current.vt == VT_UI4 ? (long)current.ulVal : current.vt == VT_BOOL ? current.boolVal : -1);
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--probe") == 0) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION);
        ProbeCodecApi();
        MFShutdown();
        CoUninitialize();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION);
        ListDecoders();
        MFShutdown();
        CoUninitialize();
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: decode_test <file.h264>\n");
        return 1;
    }
    std::ifstream file(argv[1], std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (data.empty()) {
        fprintf(stderr, "empty file\n");
        return 1;
    }

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);
    vircam::H264Decoder decoder;
    HRESULT hr = decoder.Open(1920, 1080, 30);
    printf("Open hr=0x%08X, %zu bytes\n", hr, data.size());

    const std::vector<size_t> starts = FindAccessUnits(data);
    constexpr long long frameDuration = 333333;
    int firstOutputAt = -1;
    long long lastLag = 0;
    long long maxLag = 0;
    size_t totalFrames = 0;
    for (size_t i = 0; i + 1 < starts.size(); ++i) {
        std::vector<vircam::DecodedFrame> frames;
        long long inputTime = static_cast<long long>(i) * frameDuration;
        hr = decoder.Decode(data.data() + starts[i], starts[i + 1] - starts[i], inputTime, frames);
        if (FAILED(hr)) {
            printf("Decode failed at AU %zu hr=0x%08X\n", i, hr);
            break;
        }
        if (!frames.empty() && firstOutputAt < 0) {
            firstOutputAt = static_cast<int>(i);
            printf("first output after %d access units: %ux%u\n", firstOutputAt, frames[0].width, frames[0].height);
        }
        for (const vircam::DecodedFrame& frame : frames) {
            lastLag = inputTime - frame.timestamp100ns;
            if (lastLag > maxLag) {
                maxLag = lastLag;
            }
            totalFrames++;
        }
    }
    printf("access units=%zu frames out=%zu first output at AU=%d lag: last=%lld max=%lld (100ns units, max %.1f ms)\n",
           starts.size() - 1, totalFrames, firstOutputAt, lastLag, maxLag, maxLag / 10000.0);

    decoder.Close();
    MFShutdown();
    CoUninitialize();
    return 0;
}

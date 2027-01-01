#include <initguid.h>
#include "core/h264_decoder_mf.h"

#include <algorithm>
#include <cstring>

#include <mferror.h>
#include <mfobjects.h>
#include <strmif.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

namespace vircam {
namespace {

using Microsoft::WRL::ComPtr;

// Copies the visible part of one NV12 sample (whose planes may be strided and padded to the
// coded size) into a tight buffer of visibleWidth x visibleHeight.
void CopyNv12(const BYTE* data, LONG stride, UINT32 codedHeight, UINT32 left, UINT32 top, UINT32 visibleWidth,
              UINT32 visibleHeight, DecodedFrame& frame) {
    frame.width = visibleWidth;
    frame.height = visibleHeight;
    frame.nv12.resize((size_t)visibleWidth * visibleHeight * 3 / 2);

    const BYTE* yPlane = data + (size_t)top * stride + left;
    uint8_t* destination = frame.nv12.data();
    for (UINT32 row = 0; row < visibleHeight; ++row) {
        memcpy(destination, yPlane + (size_t)row * stride, visibleWidth);
        destination += visibleWidth;
    }

    const BYTE* uvPlane = data + (size_t)codedHeight * stride + (size_t)(top / 2) * stride + (left / 2) * 2;
    const UINT32 uvWidth = visibleWidth; // interleaved U/V: one byte each
    for (UINT32 row = 0; row < visibleHeight / 2; ++row) {
        memcpy(destination, uvPlane + (size_t)row * stride, uvWidth);
        destination += uvWidth;
    }
}

} // namespace

H264Decoder::~H264Decoder() {
    Close();
}

HRESULT H264Decoder::Open(uint32_t width, uint32_t height, uint32_t fps) {
    Close();
    frameDuration100ns_ = fps ? 10000000 / fps : 0;
    expectedWidth_ = width;
    expectedHeight_ = height;
    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder_));
    if (FAILED(hr)) {
        return hr;
    }

    // Low latency through the transform's attribute store (MF_LOW_LATENCY has the GUID of
    // CODECAPI_AVLowLatencyMode, but ICodecAPI::SetValue rejects it while this is accepted).
    ComPtr<IMFAttributes> transformAttributes;
    decoder_->GetAttributes(&transformAttributes);
    HRESULT lowLatencyAttributeHr =
        transformAttributes ? transformAttributes->SetUINT32(MF_LOW_LATENCY, TRUE) : E_POINTER;

    ComPtr<ICodecAPI> codecApi;
    HRESULT codecApiHr = decoder_.As(&codecApi);
    VARIANT lowLatency;
    VariantInit(&lowLatency);
    lowLatency.vt = VT_BOOL;
    lowLatency.boolVal = VARIANT_TRUE;
    HRESULT lowLatencyHr =
        SUCCEEDED(codecApiHr) ? codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &lowLatency) : codecApiHr;

    // The decoder pipelines frames across worker threads and holds about one frame per thread, so cap
    // the worker count (VIRCAM_DECODER_THREADS, default 2) to keep the decode delay small.
    char threadsText[8] = {};
    int workerThreads = GetEnvironmentVariableA("VIRCAM_DECODER_THREADS", threadsText, sizeof(threadsText)) > 0
                            ? atoi(threadsText)
                            : 2;
    VARIANT threads;
    VariantInit(&threads);
    threads.vt = VT_I4; // the decoder reports VT_I4 for this property and rejects VT_UI4
    threads.lVal = workerThreads > 0 ? workerThreads : 1;
    HRESULT threadsHr =
        SUCCEEDED(codecApiHr) ? codecApi->SetValue(&CODECAPI_AVDecNumWorkerThreads, &threads) : codecApiHr;
    if (GetEnvironmentVariableA("VIRCAM_DEBUG", nullptr, 0) > 0) {
        printf("H264Decoder: ICodecAPI hr=0x%08X, AVLowLatencyMode hr=0x%08X, AVDecNumWorkerThreads=%lu hr=0x%08X\n",
               codecApiHr, lowLatencyHr, threads.lVal, threadsHr);
    }

    ComPtr<IMFMediaType> inputType;
    MFCreateMediaType(&inputType);
    inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (width && height) {
        // Without frame rate and size the decoder reorders against a one-second window and lags a full GOP.
        MFSetAttributeSize(inputType.Get(), MF_MT_FRAME_SIZE, width, height);
    }
    if (fps) {
        MFSetAttributeRatio(inputType.Get(), MF_MT_FRAME_RATE, fps, 1);
    }
    hr = decoder_->SetInputType(0, inputType.Get(), 0);
    if (FAILED(hr)) {
        return hr;
    }

    // The decoder refuses input until an output type is set, so set what it publishes now and
    // re-negotiate when it reports a stream change (once it has seen the sequence header).
    NegotiateOutputType();
    RefreshOutputInfo();

    if (GetEnvironmentVariableA("VIRCAM_DEBUG", nullptr, 0) > 0) {
        ComPtr<IMFAttributes> attributes;
        UINT32 isAsync = 0;
        decoder_->GetAttributes(&attributes);
        if (attributes) {
            attributes->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
        }
        MFT_INPUT_STREAM_INFO in{};
        MFT_OUTPUT_STREAM_INFO out{};
        decoder_->GetInputStreamInfo(0, &in);
        decoder_->GetOutputStreamInfo(0, &out);
        printf("H264Decoder: async=%u in(flags=0x%lX size=%lu) out(flags=0x%lX size=%lu)\n", isAsync, in.dwFlags,
               in.cbSize, out.dwFlags, out.cbSize);
    }

    hr = decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        return hr;
    }
    return decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
}

void H264Decoder::RefreshOutputInfo() {
    MFT_OUTPUT_STREAM_INFO info{};
    if (SUCCEEDED(decoder_->GetOutputStreamInfo(0, &info))) {
        decoderProvidesSamples_ = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        outputBufferSize_ = std::max(info.cbSize, 1ul);
    }
}

void H264Decoder::Close() {
    if (decoder_) {
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    outputType_.Reset();
    decoder_.Reset();
}

HRESULT H264Decoder::NegotiateOutputType() {
    // Ask the decoder to publish the type matching the current sequence header.
    HRESULT hr = decoder_->SetOutputType(0, nullptr, MFT_SET_TYPE_TEST_ONLY);
    if (FAILED(hr)) {
        return hr;
    }
    for (DWORD index = 0;; ++index) {
        ComPtr<IMFMediaType> type;
        hr = decoder_->GetOutputAvailableType(0, index, &type);
        if (hr == MF_E_NO_MORE_TYPES) {
            break;
        }
        if (FAILED(hr)) {
            return hr;
        }
        GUID subtype{};
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype != MFVideoFormat_NV12) {
            continue;
        }
        hr = decoder_->SetOutputType(0, type.Get(), 0);
        if (SUCCEEDED(hr)) {
            outputType_ = type;
            return S_OK;
        }
    }
    return MF_E_INVALIDMEDIATYPE;
}

HRESULT H264Decoder::CopyOutput(IMFSample* sample, std::vector<DecodedFrame>& frames) {
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) {
        return hr;
    }
    BYTE* data = nullptr;
    DWORD currentLength = 0;
    hr = buffer->Lock(&data, nullptr, &currentLength);
    if (FAILED(hr)) {
        return hr;
    }

    UINT32 codedWidth = 0;
    UINT32 codedHeight = 0;
    MFGetAttributeSize(outputType_.Get(), MF_MT_FRAME_SIZE, &codedWidth, &codedHeight);
    LONG stride = 0;
    if (FAILED(outputType_->GetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32*)&stride)) || stride == 0) {
        stride = (LONG)codedWidth;
    }
    // Encoders pad to macroblocks; the display aperture says which part is the real picture.
    UINT32 left = 0;
    UINT32 top = 0;
    UINT32 width = codedWidth;
    UINT32 height = codedHeight;
    MFGetAttributeRatio(outputType_.Get(), MF_MT_MINIMUM_DISPLAY_APERTURE, &width, &height);
    // This decoder does not publish an aperture; use the picture size the phone announced instead.
    if (expectedWidth_ && expectedWidth_ <= codedWidth && expectedHeight_ && expectedHeight_ <= codedHeight) {
        width = expectedWidth_;
        height = expectedHeight_;
    }

    DecodedFrame frame;
    LONGLONG time = 0;
    sample->GetSampleTime(&time);
    frame.timestamp100ns = time;
    if (width > 0 && height > 0 && left + width <= codedWidth && top + height <= codedHeight && data != nullptr
        && stride > 0) {
        CopyNv12(data, stride, codedHeight, left, top, width, height, frame);
        frames.push_back(std::move(frame));
    }
    buffer->Unlock();
    return S_OK;
}

HRESULT H264Decoder::Decode(const uint8_t* data, size_t size, int64_t timestamp100ns, std::vector<DecodedFrame>& frames) {
    if (!decoder_ || size == 0 || size > 32u * 1024 * 1024) {
        return E_UNEXPECTED;
    }

    ComPtr<IMFSample> input;
    HRESULT hr = MFCreateSample(&input);
    ComPtr<IMFMediaBuffer> inputBuffer;
    if (SUCCEEDED(hr)) {
        hr = MFCreateMemoryBuffer((DWORD)size, &inputBuffer);
    }
    if (SUCCEEDED(hr)) {
        BYTE* destination = nullptr;
        hr = inputBuffer->Lock(&destination, nullptr, nullptr);
        if (SUCCEEDED(hr)) {
            memcpy(destination, data, size);
            inputBuffer->SetCurrentLength((DWORD)size);
            inputBuffer->Unlock();
        }
    }
    if (SUCCEEDED(hr)) {
        input->AddBuffer(inputBuffer.Get());
        input->SetSampleTime(timestamp100ns);
        input->SetSampleDuration(frameDuration100ns_);
        hr = decoder_->ProcessInput(0, input.Get(), 0);
    }
    if (FAILED(hr)) {
        if (hr == MF_E_TRANSFORM_TYPE_NOT_SET) {
            return MF_E_TRANSFORM_TYPE_NOT_SET; // input type rejected: the host logs it and reconnects
        }
        return hr;
    }

    for (;;) {
        MFT_OUTPUT_DATA_BUFFER output{};
        DWORD status = 0;
        ComPtr<IMFSample> allocated; // ours when the decoder wants caller-allocated samples
        if (!decoderProvidesSamples_) {
            MFCreateSample(&allocated);
            ComPtr<IMFMediaBuffer> buffer;
            MFCreateMemoryBuffer(outputBufferSize_, &buffer);
            allocated->AddBuffer(buffer.Get());
            output.pSample = allocated.Get();
        }
        hr = decoder_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) {
            output.pEvents->Release();
            output.pEvents = nullptr;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return S_OK;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE || hr == MF_E_TRANSFORM_TYPE_NOT_SET) {
            hr = NegotiateOutputType();
            if (FAILED(hr)) {
                return hr;
            }
            RefreshOutputInfo();
            continue;
        }
        if (FAILED(hr)) {
            return hr;
        }
        hr = CopyOutput(output.pSample, frames);
        if (decoderProvidesSamples_ && output.pSample) {
            output.pSample->Release(); // ProcessOutput add-ref'd it
        }
        if (FAILED(hr)) {
            return hr;
        }
    }
}

} // namespace vircam

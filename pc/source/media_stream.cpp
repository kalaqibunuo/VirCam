#include "source/media_stream.h"

#include <cstring>

#include "core/color_convert.h"
#include "source/media_source.h"

namespace vircam {
namespace {

using Microsoft::WRL::ComPtr;

HRESULT CreateVideoType(const GUID& subtype, const frame_wire::Info& format, IMFMediaType** result) {
    *result = nullptr;
    const UINT32 fps = format.fps ? format.fps : 30;
    const bool nv12 = subtype == MFVideoFormat_NV12;
    const UINT32 bytes = nv12 ? frame_wire::Nv12Bytes(format.width, format.height) : format.width * format.height * 4;
    const bool bt709 = (format.colorFlags & frame_wire::kColorBt709) != 0;
    const bool fullRange = (format.colorFlags & frame_wire::kColorFullRange) != 0;

    ComPtr<IMFMediaType> type;
    VC_HR(MFCreateMediaType(&type));
    VC_HR(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    VC_HR(type->SetGUID(MF_MT_SUBTYPE, subtype));
    VC_HR(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, format.width, format.height));
    VC_HR(type->SetUINT32(MF_MT_DEFAULT_STRIDE, nv12 ? format.width : format.width * 4));
    VC_HR(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    VC_HR(type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    VC_HR(type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    VC_HR(type->SetUINT32(MF_MT_COMPRESSED, FALSE));
    VC_HR(type->SetUINT32(MF_MT_SAMPLE_SIZE, bytes));
    VC_HR(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1));
    VC_HR(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    VC_HR(type->SetUINT32(MF_MT_AVG_BITRATE, bytes * 8 * fps));
    VC_HR(type->SetUINT32(MF_MT_YUV_MATRIX, bt709 ? MFVideoTransferMatrix_BT709 : MFVideoTransferMatrix_BT601));
    VC_HR(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, fullRange ? MFNominalRange_0_255 : MFNominalRange_16_235));
    VC_HR(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, bt709 ? MFVideoPrimaries_BT709 : MFVideoPrimaries_BT470_2_SysBG));
    VC_HR(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
    VC_HR(type->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2));
    *result = type.Detach();
    return S_OK;
}

} // namespace

HRESULT MediaStream::Initialize(MediaSource* source, DWORD index, const frame_wire::Info& format) {
    auto step = [](HRESULT hr, const char* what) -> HRESULT {
        if (FAILED(hr)) {
            SourceLog("MediaStream init: %s failed hr=0x%08X", what, hr);
        }
        return hr;
    };
    index_ = index;
    format_ = format;
    // Kept as the interface: MediaSource is only forward-declared here; the reference keeps the
    // source alive as long as the stream (released again in Shutdown).
    ComPtr<IMFMediaSource> sourceInterface;
    VC_HR(step(source->QueryInterface(IID_PPV_ARGS(&sourceInterface)), "source QueryInterface IMFMediaSource"));
    source_ = sourceInterface;

    VC_HR(step(MFCreateAttributes(&attributes_, 8), "MFCreateAttributes"));
    VC_HR(step(attributes_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE), "STREAM_CATEGORY"));
    VC_HR(step(attributes_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, index), "STREAM_ID"));
    VC_HR(step(attributes_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1), "FRAMESERVER_SHARED"));
    VC_HR(step(attributes_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color), "FRAMESOURCE_TYPES"));
    VC_HR(step(MFCreateEventQueue(&queue_), "MFCreateEventQueue"));

    ComPtr<IMFMediaType> types[2];
    VC_HR(step(CreateVideoType(MFVideoFormat_NV12, format, &types[0]), "CreateVideoType NV12"));
    VC_HR(step(CreateVideoType(MFVideoFormat_RGB32, format, &types[1]), "CreateVideoType RGB32"));
    IMFMediaType* rawTypes[] = {types[0].Get(), types[1].Get()};
    VC_HR(step(MFCreateStreamDescriptor(index, 2, rawTypes, &descriptor_), "MFCreateStreamDescriptor"));

    ComPtr<IMFMediaTypeHandler> handler;
    VC_HR(step(descriptor_->GetMediaTypeHandler(&handler), "GetMediaTypeHandler"));
    VC_HR(step(handler->SetCurrentMediaType(types[0].Get()), "SetCurrentMediaType"));
    return S_OK;
}

// ---- IMFMediaEventGenerator ---------------------------------------------------------------------

STDMETHODIMP MediaStream::BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->BeginGetEvent(callback, state) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaStream::EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) {
    if (event == nullptr) {
        return E_POINTER;
    }
    *event = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->EndGetEvent(result, event) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaStream::GetEvent(DWORD flags, IMFMediaEvent** event) {
    if (event == nullptr) {
        return E_POINTER;
    }
    *event = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->GetEvent(flags, event) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaStream::QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT* value) {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->QueueEventParamVar(type, extendedType, status, value) : MF_E_SHUTDOWN;
}

// ---- IMFMediaStream -----------------------------------------------------------------------------

STDMETHODIMP MediaStream::GetMediaSource(IMFMediaSource** source) {
    if (source == nullptr) {
        return E_POINTER;
    }
    *source = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return source_ ? source_.CopyTo(IID_PPV_ARGS(source)) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaStream::GetStreamDescriptor(IMFStreamDescriptor** descriptor) {
    if (descriptor == nullptr) {
        return E_POINTER;
    }
    *descriptor = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return descriptor_ ? descriptor_.CopyTo(descriptor) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaStream::RequestSample(IUnknown* token) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_) {
        return MF_E_SHUTDOWN;
    }
    if (state_ == MF_STREAM_STATE_RUNNING && latest_) {
        // A frame arrived since the last request: hand it out right away.
        std::unique_ptr<Buffered> frame = std::move(latest_);
        deliveredSequence_ = latestSequence_;
        return DeliverLocked(token, frame->header, frame->nv12.data());
    }
    ComPtr<IUnknown> holder = token;
    pending_.push_back(std::move(holder));
    return S_OK;
}

STDMETHODIMP MediaStream::SetStreamState(MF_STREAM_STATE state) {
    std::lock_guard<std::mutex> lock(mutex_);
    switch (state) {
    case MF_STREAM_STATE_RUNNING:
        if (state_ == MF_STREAM_STATE_STOPPED) {
            return Start(nullptr);
        }
        state_ = MF_STREAM_STATE_RUNNING;
        return S_OK;
    case MF_STREAM_STATE_PAUSED:
        if (state_ != MF_STREAM_STATE_RUNNING) {
            return MF_E_INVALID_STATE_TRANSITION;
        }
        state_ = MF_STREAM_STATE_PAUSED;
        return S_OK;
    case MF_STREAM_STATE_STOPPED:
        return state_ == MF_STREAM_STATE_STOPPED ? S_OK : Stop();
    default:
        return MF_E_INVALID_STATE_TRANSITION;
    }
}

STDMETHODIMP MediaStream::GetStreamState(MF_STREAM_STATE* state) {
    if (state == nullptr) {
        return E_POINTER;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    *state = state_;
    return S_OK;
}

// ---- IKsControl ---------------------------------------------------------------------------------

STDMETHODIMP_(LONG) MediaStream::KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* bytesReturned) {
    if (bytesReturned) {
        *bytesReturned = 0;
    }
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP_(LONG) MediaStream::KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* bytesReturned) {
    if (bytesReturned) {
        *bytesReturned = 0;
    }
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP_(LONG) MediaStream::KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* bytesReturned) {
    if (bytesReturned) {
        *bytesReturned = 0;
    }
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

// ---- frame flow ---------------------------------------------------------------------------------

HRESULT MediaStream::Start(IMFMediaType* type) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_) {
        return MF_E_SHUTDOWN;
    }
    ComPtr<IMFMediaType> mediaType = type;
    if (mediaType) {
        VC_HR(mediaType->GetGUID(MF_MT_SUBTYPE, &subtype_));
    } else {
        // Resume without a new type: size the samples for whatever the consumer selected before.
        ComPtr<IMFMediaTypeHandler> handler;
        VC_HR(descriptor_->GetMediaTypeHandler(&handler));
        VC_HR(handler->GetMediaTypeByIndex(subtype_ == MFVideoFormat_RGB32 ? 1 : 0, &mediaType));
    }
    if (!allocator_) {
        VC_HR(MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&allocator_)));
    }
    VC_HR(allocator_->InitializeSampleAllocator(10, mediaType.Get()));
    pending_.clear();
    latest_.reset();
    deliveredSequence_ = latestSequence_;
    VC_HR(queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr));
    state_ = MF_STREAM_STATE_RUNNING;
    if (onActive_) {
        onActive_(true);
    }
    SourceLog("MediaStream::Start %ux%u %ls", format_.width, format_.height,
              subtype_ == MFVideoFormat_RGB32 ? L"RGB32" : L"NV12");
    return S_OK;
}

HRESULT MediaStream::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_) {
        return MF_E_SHUTDOWN;
    }
    if (allocator_) {
        allocator_->UninitializeSampleAllocator();
    }
    pending_.clear();
    latest_.reset();
    state_ = MF_STREAM_STATE_STOPPED;
    SourceLog("MediaStream::Stop");
    if (onActive_) {
        onActive_(false);
    }
    return queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
}

HRESULT MediaStream::SetAllocator(IUnknown* allocator) {
    if (allocator == nullptr) {
        return E_POINTER;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ComPtr<IMFVideoSampleAllocatorEx> provided;
    VC_HR(allocator->QueryInterface(IID_PPV_ARGS(&provided)));
    allocator_ = provided;
    return S_OK;
}

void MediaStream::OnFrame(const frame_wire::Frame& header, const uint8_t* nv12) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_ || state_ != MF_STREAM_STATE_RUNNING || nv12 == nullptr) {
        return;
    }
    // The phone may change its picture size while a consumer keeps the type it was started with
    // (e.g. the user picks another resolution in the tray). Fit such frames into the advertised
    // size; a consumer that starts later is given the new size natively.
    frame_wire::Frame fitted = header;
    if (header.width != format_.width || header.height != format_.height) {
        scratch_.resize(frame_wire::Nv12Bytes(format_.width, format_.height));
        Nv12Scale(nv12, static_cast<int>(header.width), static_cast<int>(header.height), static_cast<int>(header.width),
                  scratch_.data(), static_cast<int>(format_.width), static_cast<int>(format_.height),
                  static_cast<int>(format_.width));
        fitted.width = format_.width;
        fitted.height = format_.height;
        nv12 = scratch_.data();
        if (!formatMismatchLogged_) {
            SourceLog("MediaStream: phone now sends %ux%u, scaling into the advertised %ux%u", header.width, header.height,
                      format_.width, format_.height);
            formatMismatchLogged_ = true;
        }
    }
    ++latestSequence_;
    if (pending_.empty()) {
        auto frame = std::make_unique<Buffered>();
        frame->header = fitted;
        frame->nv12.assign(nv12, nv12 + frame_wire::Nv12Bytes(fitted.width, fitted.height));
        latest_ = std::move(frame);
        return;
    }
    ComPtr<IUnknown> token = pending_.front();
    pending_.pop_front();
    deliveredSequence_ = latestSequence_;
    DeliverLocked(token.Get(), fitted, nv12);
}

HRESULT MediaStream::DeliverLocked(IUnknown* token, const frame_wire::Frame& header, const uint8_t* nv12) {
    ComPtr<IMFSample> sample;
    if (!allocator_ || FAILED(allocator_->AllocateSample(&sample)) || !sample) {
        VC_HR(MFCreateSample(&sample));
    }
    VC_HR(FillSample(sample.Get(), header, nv12));
    VC_HR(sample->SetSampleTime(header.timestamp100ns));
    VC_HR(sample->SetSampleDuration(header.duration100ns > 0 ? header.duration100ns : 333333));
    if (token) {
        sample->SetUnknown(MFSampleExtension_Token, token);
    }
    return queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
}

HRESULT MediaStream::FillSample(IMFSample* sample, const frame_wire::Frame& header, const uint8_t* nv12) {
    const bool rgb = subtype_ == MFVideoFormat_RGB32;
    const DWORD bytes =
        rgb ? header.width * header.height * 4 : static_cast<DWORD>(frame_wire::Nv12Bytes(header.width, header.height));

    ComPtr<IMFMediaBuffer> buffer;
    DWORD count = 0;
    VC_HR(sample->GetBufferCount(&count));
    if (count > 0) {
        sample->GetBufferByIndex(0, &buffer);
    }
    DWORD maxLength = 0;
    if (buffer) {
        buffer->GetMaxLength(&maxLength);
    }
    if (!buffer || maxLength < bytes) {
        sample->RemoveAllBuffers();
        buffer.Reset();
        VC_HR(MFCreateMemoryBuffer(bytes, &buffer));
        VC_HR(sample->AddBuffer(buffer.Get()));
    }

    BYTE* destination = nullptr;
    VC_HR(buffer->Lock(&destination, nullptr, nullptr));
    HRESULT hr = S_OK;
    if (destination == nullptr) {
        hr = E_POINTER;
    } else if (rgb) {
        Nv12ToBgra(nv12, static_cast<int>(header.width), static_cast<int>(header.width), static_cast<int>(header.height),
                   destination, static_cast<int>(header.width) * 4, header.colorFlags);
    } else {
        memcpy(destination, nv12, bytes);
    }
    if (SUCCEEDED(hr)) {
        buffer->SetCurrentLength(bytes);
    }
    buffer->Unlock();
    return hr;
}

void MediaStream::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == MF_STREAM_STATE_RUNNING && onActive_) {
        onActive_(false);
    }
    state_ = MF_STREAM_STATE_STOPPED;
    if (queue_) {
        queue_->Shutdown();
        queue_.Reset();
    }
    pending_.clear();
    latest_.reset();
    allocator_.Reset();
    descriptor_.Reset();
    source_.Reset(); // breaks the source <-> stream reference cycle
}

} // namespace vircam

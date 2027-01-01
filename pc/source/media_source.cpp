#include "source/media_source.h"

#include "source/media_stream.h"

namespace vircam {

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;

namespace {

constexpr DWORD kStreamId = 0;

} // namespace

MediaSource::~MediaSource() {
    if (client_) {
        client_->Stop(); // nothing may call OnFrame once we start going away
    }
}

HRESULT MediaSource::RuntimeClassInitialize() {
    VC_HR(MFCreateAttributes(&attributes_, 16));

    // Camera profiles the Frame Server shows to apps; only the legacy profile is meaningful here.
    ComPtr<IMFSensorProfileCollection> collection;
    VC_HR(MFCreateSensorProfileCollection(&collection));
    ComPtr<IMFSensorProfile> profile;
    VC_HR(MFCreateSensorProfile(KSCAMERAPROFILE_Legacy, kStreamId, nullptr, &profile));
    VC_HR(profile->AddProfileFilter(kStreamId, L"((RES==;FRT<=30,1;SUT==))"));
    VC_HR(collection->AddProfile(profile.Get()));
    profile.Reset();
    VC_HR(MFCreateSensorProfile(KSCAMERAPROFILE_HighFrameRate, kStreamId, nullptr, &profile));
    VC_HR(profile->AddProfileFilter(kStreamId, L"((RES==;FRT>=60,1;SUT==))"));
    VC_HR(collection->AddProfile(profile.Get()));
    VC_HR(attributes_->SetUnknown(MF_DEVICEMFT_SENSORPROFILE_COLLECTION, collection.Get()));

    // The stream type is fixed when the source is created, so try once to learn the host's format.
    client_ = std::make_unique<FrameClient>([this](const frame_wire::Frame& header, const uint8_t* nv12) { OnFrame(header, nv12); },
                                            FrameClient::DefaultPipeName());
    client_->Start(800);
    frame_wire::Info info{};
    if (!client_->GetInfo(info)) {
        info.width = 1920;
        info.height = 1080;
        info.fps = 30;
        info.colorFlags = 0;
    }

    auto step = [](HRESULT hr, const char* what) -> HRESULT {
        if (FAILED(hr)) {
            SourceLog("MediaSource init: %s failed hr=0x%08X", what, hr);
        }
        return hr;
    };
    stream_ = Make<MediaStream>();
    stream_->SetActivityCallback([this](bool active) {
        if (client_) {
            client_->SetActive(active);
        }
    });
    VC_HR(step(stream_->Initialize(this, kStreamId, info), "MediaStream::Initialize"));

    ComPtr<IMFStreamDescriptor> streamDescriptor;
    VC_HR(step(stream_->GetStreamDescriptor(&streamDescriptor), "MediaStream::GetStreamDescriptor"));
    IMFStreamDescriptor* descriptors[] = {streamDescriptor.Get()};
    VC_HR(step(MFCreatePresentationDescriptor(1, descriptors, &descriptor_), "MFCreatePresentationDescriptor"));
    VC_HR(step(MFCreateEventQueue(&queue_), "MFCreateEventQueue"));
    SourceLog("MediaSource created: advertising %ux%u@%u flags=%u", info.width, info.height, info.fps, info.colorFlags);
    return S_OK;
}

void MediaSource::OnFrame(const frame_wire::Frame& header, const uint8_t* nv12) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stream_) {
        stream_->OnFrame(header, nv12);
    }
}

// ---- IMFMediaEventGenerator ---------------------------------------------------------------------

STDMETHODIMP MediaSource::BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->BeginGetEvent(callback, state) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaSource::EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) {
    if (event == nullptr) {
        return E_POINTER;
    }
    *event = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->EndGetEvent(result, event) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaSource::GetEvent(DWORD flags, IMFMediaEvent** event) {
    if (event == nullptr) {
        return E_POINTER;
    }
    *event = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->GetEvent(flags, event) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaSource::QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT* value) {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_ ? queue_->QueueEventParamVar(type, extendedType, status, value) : MF_E_SHUTDOWN;
}

// ---- IMFMediaSource -----------------------------------------------------------------------------

STDMETHODIMP MediaSource::CreatePresentationDescriptor(IMFPresentationDescriptor** descriptor) {
    if (descriptor == nullptr) {
        return E_POINTER;
    }
    *descriptor = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    return descriptor_ ? descriptor_->Clone(descriptor) : MF_E_SHUTDOWN;
}

STDMETHODIMP MediaSource::GetCharacteristics(DWORD* characteristics) {
    if (characteristics == nullptr) {
        return E_POINTER;
    }
    *characteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
}

STDMETHODIMP MediaSource::Pause() {
    return MF_E_INVALID_STATE_TRANSITION;
}

STDMETHODIMP MediaSource::Start(IMFPresentationDescriptor* requested, const GUID* timeFormat, const PROPVARIANT* startPosition) {
    if (requested == nullptr || startPosition == nullptr) {
        return E_POINTER;
    }
    if (timeFormat != nullptr && *timeFormat != GUID_NULL) {
        return MF_E_UNSUPPORTED_TIME_FORMAT;
    }
    if (startPosition->vt != VT_EMPTY && startPosition->vt != VT_I8) {
        return E_INVALIDARG;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_ || !descriptor_ || !stream_) {
        return MF_E_SHUTDOWN;
    }

    DWORD count = 0;
    VC_HR(requested->GetStreamDescriptorCount(&count));
    if (count != 1) {
        return E_INVALIDARG;
    }
    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> streamDescriptor;
    VC_HR(requested->GetStreamDescriptorByIndex(0, &selected, &streamDescriptor));
    DWORD id = 0;
    VC_HR(streamDescriptor->GetStreamIdentifier(&id));
    if (id != kStreamId) {
        return E_FAIL;
    }

    MF_STREAM_STATE state = MF_STREAM_STATE_STOPPED;
    VC_HR(stream_->GetStreamState(&state));
    if (selected && state == MF_STREAM_STATE_STOPPED) {
        VC_HR(descriptor_->SelectStream(0));
        ComPtr<IMFMediaType> type;
        ComPtr<IMFMediaTypeHandler> handler;
        VC_HR(streamDescriptor->GetMediaTypeHandler(&handler));
        VC_HR(handler->GetCurrentMediaType(&type));
        VC_HR(stream_->Start(type.Get()));
        ComPtr<IUnknown> streamUnknown;
        VC_HR(stream_.CopyTo(IID_PPV_ARGS(&streamUnknown)));
        VC_HR(queue_->QueueEventParamUnk(MENewStream, GUID_NULL, S_OK, streamUnknown.Get()));
    } else if (!selected && state != MF_STREAM_STATE_STOPPED) {
        VC_HR(descriptor_->DeselectStream(0));
        VC_HR(stream_->Stop());
    }

    PROPVARIANT started;
    PropVariantInit(&started);
    started.vt = VT_I8;
    started.hVal.QuadPart = MFGetSystemTime();
    return queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &started);
}

STDMETHODIMP MediaSource::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_ || !descriptor_ || !stream_) {
        return MF_E_SHUTDOWN;
    }
    VC_HR(stream_->Stop());
    VC_HR(descriptor_->DeselectStream(0));
    PROPVARIANT stopped;
    PropVariantInit(&stopped);
    stopped.vt = VT_I8;
    stopped.hVal.QuadPart = MFGetSystemTime();
    return queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, &stopped);
}

STDMETHODIMP MediaSource::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_) {
        return MF_E_SHUTDOWN;
    }
    if (client_) {
        client_->Stop();
    }
    if (stream_) {
        stream_->Shutdown();
    }
    queue_->Shutdown();
    queue_.Reset();
    descriptor_.Reset();
    stream_.Reset();
    SourceLog("MediaSource shutdown");
    return S_OK;
}

// ---- IMFMediaSourceEx / IMFMediaSource2 ---------------------------------------------------------

STDMETHODIMP MediaSource::GetSourceAttributes(IMFAttributes** attributes) {
    if (attributes == nullptr) {
        return E_POINTER;
    }
    *attributes = nullptr;
    return QueryInterface(IID_PPV_ARGS(attributes));
}

STDMETHODIMP MediaSource::SetMediaType(DWORD, IMFMediaType*) {
    return S_OK; // the consumer's choice arrives through the presentation descriptor in Start
}

STDMETHODIMP MediaSource::GetStreamAttributes(DWORD streamId, IMFAttributes** attributes) {
    if (attributes == nullptr) {
        return E_POINTER;
    }
    *attributes = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    if (streamId != kStreamId || !stream_) {
        return E_FAIL;
    }
    return stream_.CopyTo(IID_PPV_ARGS(attributes));
}

STDMETHODIMP MediaSource::SetD3DManager(IUnknown*) {
    return S_OK; // samples are always system-memory; the Frame Server uploads them if an app wants GPU textures
}

// ---- IMFGetService ------------------------------------------------------------------------------

STDMETHODIMP MediaSource::GetService(REFGUID, REFIID, LPVOID* result) {
    if (result) {
        *result = nullptr;
    }
    return MF_E_UNSUPPORTED_SERVICE;
}

// ---- IMFSampleAllocatorControl ------------------------------------------------------------------

STDMETHODIMP MediaSource::SetDefaultAllocator(DWORD streamId, IUnknown* allocator) {
    if (allocator == nullptr) {
        return E_POINTER;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (streamId != kStreamId || !stream_) {
        return E_FAIL;
    }
    return stream_->SetAllocator(allocator);
}

STDMETHODIMP MediaSource::GetAllocatorUsage(DWORD streamId, DWORD* inputStreamId, MFSampleAllocatorUsage* usage) {
    if (inputStreamId == nullptr || usage == nullptr) {
        return E_POINTER;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (streamId != kStreamId || !stream_) {
        return E_FAIL;
    }
    *inputStreamId = streamId;
    *usage = MFSampleAllocatorUsage_UsesProvidedAllocator;
    return S_OK;
}

// ---- IKsControl ---------------------------------------------------------------------------------

STDMETHODIMP_(LONG) MediaSource::KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* bytesReturned) {
    if (bytesReturned) {
        *bytesReturned = 0;
    }
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP_(LONG) MediaSource::KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* bytesReturned) {
    if (bytesReturned) {
        *bytesReturned = 0;
    }
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP_(LONG) MediaSource::KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* bytesReturned) {
    if (bytesReturned) {
        *bytesReturned = 0;
    }
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

} // namespace vircam

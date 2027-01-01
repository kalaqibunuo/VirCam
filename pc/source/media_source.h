#pragma once
#include <memory>
#include <mutex>

#include "common/frame_wire.h"
#include "source/attribute_forward.h"
#include "source/frame_client.h"
#include "source/media_stream.h"
#include "source/source_common.h"

namespace vircam {

// IMFMediaSource of the VirCam virtual camera: one stream whose frames come from the host process.
class MediaSource : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                        Microsoft::WRL::FtmBase,
                                                        Microsoft::WRL::ChainInterfaces<IMFMediaSourceEx, IMFMediaSource, IMFMediaEventGenerator>,
                                                        IMFMediaSource2, IMFGetService, IMFSampleAllocatorControl, IMFAttributes, IKsControl> {
public:
    ~MediaSource() override;
    HRESULT RuntimeClassInitialize();

    // IMFMediaEventGenerator
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override;
    STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override;
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override;
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT* value) override;

    // IMFMediaSource
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** descriptor) override;
    STDMETHODIMP GetCharacteristics(DWORD* characteristics) override;
    STDMETHODIMP Pause() override;
    STDMETHODIMP Shutdown() override;
    STDMETHODIMP Start(IMFPresentationDescriptor* descriptor, const GUID* timeFormat, const PROPVARIANT* startPosition) override;
    STDMETHODIMP Stop() override;

    // IMFMediaSourceEx
    STDMETHODIMP GetSourceAttributes(IMFAttributes** attributes) override;

    // IMFMediaSource2
    STDMETHODIMP SetMediaType(DWORD streamId, IMFMediaType* mediaType) override;
    STDMETHODIMP GetStreamAttributes(DWORD streamId, IMFAttributes** attributes) override;
    STDMETHODIMP SetD3DManager(IUnknown* manager) override;

    // IMFGetService
    STDMETHODIMP GetService(REFGUID serviceId, REFIID iid, LPVOID* result) override;

    // IMFSampleAllocatorControl
    STDMETHODIMP SetDefaultAllocator(DWORD streamId, IUnknown* allocator) override;
    STDMETHODIMP GetAllocatorUsage(DWORD streamId, DWORD* inputStreamId, MFSampleAllocatorUsage* usage) override;

    // IKsControl: no KS properties are exposed.
    STDMETHODIMP_(LONG) KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* bytesReturned) override;
    STDMETHODIMP_(LONG) KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* bytesReturned) override;
    STDMETHODIMP_(LONG) KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* bytesReturned) override;

    VC_FORWARD_ATTRIBUTES(attributes_)

    // Called on the FrameClient thread.
    void OnFrame(const frame_wire::Frame& header, const uint8_t* nv12);

private:
    std::mutex mutex_;
    Microsoft::WRL::ComPtr<IMFAttributes> attributes_;
    Microsoft::WRL::ComPtr<IMFPresentationDescriptor> descriptor_;
    Microsoft::WRL::ComPtr<IMFMediaEventQueue> queue_;
    Microsoft::WRL::ComPtr<MediaStream> stream_;
    std::unique_ptr<FrameClient> client_;
};

} // namespace vircam

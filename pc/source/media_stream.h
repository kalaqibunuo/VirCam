#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "common/frame_wire.h"
#include "source/attribute_forward.h"
#include "source/source_common.h"

namespace vircam {

class MediaSource;

// The single video stream of the virtual camera: NV12 (native) or RGB32 (converted), fed with the
// frames the FrameClient receives from the host process.
class MediaStream : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                        Microsoft::WRL::FtmBase,
                                                        Microsoft::WRL::ChainInterfaces<IMFMediaStream2, IMFMediaStream, IMFMediaEventGenerator>,
                                                        IMFAttributes, IKsControl> {
public:
    HRESULT Initialize(MediaSource* source, DWORD index, const frame_wire::Info& format);

    // IMFMediaEventGenerator
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override;
    STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override;
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override;
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT* value) override;

    // IMFMediaStream
    STDMETHODIMP GetMediaSource(IMFMediaSource** source) override;
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** descriptor) override;
    STDMETHODIMP RequestSample(IUnknown* token) override;

    // IMFMediaStream2
    STDMETHODIMP SetStreamState(MF_STREAM_STATE state) override;
    STDMETHODIMP GetStreamState(MF_STREAM_STATE* state) override;

    // IKsControl: no KS properties are exposed.
    STDMETHODIMP_(LONG) KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* bytesReturned) override;
    STDMETHODIMP_(LONG) KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* bytesReturned) override;
    STDMETHODIMP_(LONG) KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* bytesReturned) override;

    VC_FORWARD_ATTRIBUTES(attributes_)

    HRESULT Start(IMFMediaType* type);
    HRESULT Stop();
    HRESULT SetAllocator(IUnknown* allocator);
    // Called with true when a consumer starts reading the stream and false when it stops.
    void SetActivityCallback(std::function<void(bool)> callback) { onActive_ = std::move(callback); }

    // Called on the FrameClient thread for every frame; frames of another size are scaled to the advertised one.
    void OnFrame(const frame_wire::Frame& header, const uint8_t* nv12);
    void Shutdown();

private:
    HRESULT DeliverLocked(IUnknown* token, const frame_wire::Frame& header, const uint8_t* nv12);
    HRESULT FillSample(IMFSample* sample, const frame_wire::Frame& header, const uint8_t* nv12);

    std::mutex mutex_;
    Microsoft::WRL::ComPtr<IMFAttributes> attributes_;
    Microsoft::WRL::ComPtr<IMFMediaSource> source_; // held as the interface: MediaSource is only forward-declared here
    Microsoft::WRL::ComPtr<IMFStreamDescriptor> descriptor_;
    Microsoft::WRL::ComPtr<IMFMediaEventQueue> queue_;
    Microsoft::WRL::ComPtr<IMFVideoSampleAllocatorEx> allocator_;
    std::deque<Microsoft::WRL::ComPtr<IUnknown>> pending_; // tokens of unanswered RequestSample calls
    struct Buffered {
        frame_wire::Frame header{};
        std::vector<uint8_t> nv12;
    };
    std::unique_ptr<Buffered> latest_; // a frame that arrived while no request was pending
    uint64_t latestSequence_ = 0;
    uint64_t deliveredSequence_ = 0;
    MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
    GUID subtype_ = MFVideoFormat_NV12; // what the consumer selected (NV12 or RGB32)
    frame_wire::Info format_{};         // what the host advertises
    std::vector<uint8_t> scratch_;      // receiving buffer for frames that need scaling
    bool formatMismatchLogged_ = false;
    DWORD index_ = 0;
    std::function<void(bool)> onActive_;
};

} // namespace vircam

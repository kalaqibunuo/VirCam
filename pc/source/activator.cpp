#include "source/activator.h"

#include "common/source_clsid.h"
#include "source/media_source.h"

namespace vircam {

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::MakeAndInitialize;

HRESULT Activator::RuntimeClassInitialize() {
    VC_HR(MFCreateAttributes(&attributes_, 4));
    VC_HR(attributes_->SetUINT32(MF_VIRTUALCAMERA_PROVIDE_ASSOCIATED_CAMERA_SOURCES, 1));
    VC_HR(attributes_->SetGUID(MFT_TRANSFORM_CLSID_Attribute, kVirCamSourceClsid));
    HRESULT hr = MakeAndInitialize<MediaSource>(&source_);
    if (FAILED(hr)) {
        SourceLog("MediaSource initialization failed hr=0x%08X", hr);
    }
    return hr;
}

STDMETHODIMP Activator::ActivateObject(REFIID riid, void** result) {
    if (result == nullptr) {
        return E_POINTER;
    }
    *result = nullptr;
    if (!source_) {
        return MF_E_SHUTDOWN;
    }
    SourceLog("Activator::ActivateObject");
    return source_->QueryInterface(riid, result);
}

STDMETHODIMP Activator::ShutdownObject() {
    SourceLog("Activator::ShutdownObject");
    if (source_) {
        source_->Shutdown();
    }
    return S_OK;
}

STDMETHODIMP Activator::DetachObject() {
    source_.Reset();
    return S_OK;
}

} // namespace vircam

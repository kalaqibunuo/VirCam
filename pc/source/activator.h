#pragma once
#include "source/attribute_forward.h"
#include "source/media_source.h"
#include "source/source_common.h"

namespace vircam {

// IMFActivate the Frame Server instantiates for the virtual camera (the CLSID registered by
// DllRegisterServer). ActivateObject hands out the IMFMediaSource.
class Activator : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                      Microsoft::WRL::FtmBase, IMFActivate, IMFAttributes> {
public:
    HRESULT RuntimeClassInitialize();

    STDMETHODIMP ActivateObject(REFIID riid, void** result) override;
    STDMETHODIMP ShutdownObject() override;
    STDMETHODIMP DetachObject() override;

    VC_FORWARD_ATTRIBUTES(attributes_)

private:
    Microsoft::WRL::ComPtr<IMFAttributes> attributes_;
    Microsoft::WRL::ComPtr<MediaSource> source_;
};

} // namespace vircam

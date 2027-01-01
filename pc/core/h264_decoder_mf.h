#pragma once
#include <cstdint>
#include <vector>

#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <wrl/client.h>

namespace vircam {

struct DecodedFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t timestamp100ns = 0; // copied from the input sample
    std::vector<uint8_t> nv12;  // tight layout: width*height Y, then width*height/2 interleaved UV
};

// H.264 decoding through the Media Foundation "Microsoft H264 Video Decoder MFT"
// (hardware accelerated when the GPU offers it, software otherwise; NV12 system-memory output).
class H264Decoder {
public:
    H264Decoder() = default;
    ~H264Decoder();
    H264Decoder(const H264Decoder&) = delete;
    H264Decoder& operator=(const H264Decoder&) = delete;

    // `width`/`height`/`fps` describe the stream (0 = unknown); they only shape the input type.
    HRESULT Open(uint32_t width = 0, uint32_t height = 0, uint32_t fps = 0);
    void Close();

    // Feeds one Annex-B access unit; any frames the decoder emits are appended to `frames`.
    HRESULT Decode(const uint8_t* data, size_t size, int64_t timestamp100ns, std::vector<DecodedFrame>& frames);

private:
    HRESULT NegotiateOutputType();
    void RefreshOutputInfo();
    HRESULT CopyOutput(IMFSample* sample, std::vector<DecodedFrame>& frames);

    Microsoft::WRL::ComPtr<IMFTransform> decoder_;
    Microsoft::WRL::ComPtr<IMFMediaType> outputType_;
    bool decoderProvidesSamples_ = false;
    DWORD outputBufferSize_ = 0;
    int64_t frameDuration100ns_ = 0;
    uint32_t expectedWidth_ = 0; // announced picture size, i.e. without the encoder's macroblock padding
    uint32_t expectedHeight_ = 0;
};

} // namespace vircam

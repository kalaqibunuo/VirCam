#pragma once
#include <cstdint>

namespace vircam {

// NV12 (optionally strided) -> BGRA, the byte order of MFVideoFormat_RGB32.
// `colorFlags` is frame_wire::kColorFullRange | frame_wire::kColorBt709 and says how to read the NV12 data.
void Nv12ToBgra(const uint8_t* nv12, int nv12Stride, int width, int height, uint8_t* bgra, int bgraStride,
                uint32_t colorFlags);

// Bilinear resize between NV12 images (both strided; the chroma plane follows the luma plane).
void Nv12Scale(const uint8_t* src, int srcWidth, int srcHeight, int srcStride, uint8_t* dst, int dstWidth, int dstHeight,
               int dstStride);

} // namespace vircam

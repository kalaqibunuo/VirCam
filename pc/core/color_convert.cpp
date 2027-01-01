#include "core/color_convert.h"

#include <algorithm>
#include <array>
#include <vector>

#include "common/frame_wire.h"

namespace vircam {
namespace {

// Fixed-point (16.16) conversion tables for one combination of range and matrix.
struct Tables {
    std::array<int32_t, 256> y{};
    std::array<int32_t, 256> uBlue{};
    std::array<int32_t, 256> uGreen{};
    std::array<int32_t, 256> vRed{};
    std::array<int32_t, 256> vGreen{};

    Tables(uint32_t colorFlags) {
        // Y' = (Y - yOffset) * 255 / yRange ; U', V' centered on 128, scaled by 255 / cRange.
        const double yOffset = (colorFlags & frame_wire::kColorFullRange) ? 0.0 : 16.0;
        const double yRange = (colorFlags & frame_wire::kColorFullRange) ? 255.0 : 219.0;
        const double cRange = (colorFlags & frame_wire::kColorFullRange) ? 255.0 : 224.0;
        // R = Y + a V ; G = Y - b U - c V ; B = Y + d U
        const bool bt709 = (colorFlags & frame_wire::kColorBt709) != 0;
        const double a = bt709 ? 1.5748 : 1.402;
        const double b = bt709 ? 0.187324 : 0.344136;
        const double c = bt709 ? 0.468124 : 0.714136;
        const double d = bt709 ? 1.8556 : 1.772;

        for (int i = 0; i < 256; ++i) {
            const double yValue = (i - yOffset) * 255.0 / yRange;
            y[static_cast<size_t>(i)] = static_cast<int32_t>(std::clamp(yValue, 0.0, 255.0) * 65536.0);
            const double u = (i - 128) * 255.0 / cRange;
            const double v = u;
            uBlue[static_cast<size_t>(i)] = static_cast<int32_t>(d * u * 65536.0);
            uGreen[static_cast<size_t>(i)] = static_cast<int32_t>(-b * u * 65536.0);
            vRed[static_cast<size_t>(i)] = static_cast<int32_t>(a * v * 65536.0);
            vGreen[static_cast<size_t>(i)] = static_cast<int32_t>(-c * v * 65536.0);
        }
    }
};

const Tables& TablesFor(uint32_t colorFlags) {
    static const Tables tables[] = {Tables(0), Tables(frame_wire::kColorBt709), Tables(frame_wire::kColorFullRange),
                                    Tables(frame_wire::kColorFullRange | frame_wire::kColorBt709)};
    return tables[(colorFlags & 3) % 4];
}

inline uint8_t ClampByte(int32_t value) {
    return static_cast<uint8_t>(value < 0 ? 0 : value > 255 ? 255 : value);
}

} // namespace

void Nv12ToBgra(const uint8_t* nv12, int nv12Stride, int width, int height, uint8_t* bgra, int bgraStride,
                uint32_t colorFlags) {
    const Tables& tables = TablesFor(colorFlags);
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + static_cast<size_t>(nv12Stride) * height;
    const int stride = nv12Stride > 0 ? nv12Stride : width;

    for (int row = 0; row < height; ++row) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(row) * stride;
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(row / 2) * stride;
        uint8_t* out = bgra + static_cast<size_t>(row) * bgraStride;
        for (int column = 0; column < width; ++column) {
            const uint8_t u = uvRow[column & ~1];
            const uint8_t v = uvRow[(column & ~1) + 1];
            const int32_t yValue = tables.y[yRow[column]];
            out[0] = ClampByte((yValue + tables.uBlue[u]) >> 16);
            out[1] = ClampByte((yValue + tables.uGreen[u] + tables.vGreen[v]) >> 16);
            out[2] = ClampByte((yValue + tables.vRed[v]) >> 16);
            out[3] = 0;
            out += 4;
        }
    }
}

namespace {

// Source coordinates for one output pixel: integer neighbours and a 16.16 fraction, clamped to the image.
struct Tap {
    int index;
    int fraction;
};

Tap SourceTap(int dst, int dstSize, int srcSize) {
    // Pixel centres: (dst + 0.5) * srcSize / dstSize - 0.5
    int64_t position = (static_cast<int64_t>(dst) * 2 + 1) * srcSize * 32768 / dstSize - 32768;
    int index = static_cast<int>(position >> 16);
    int fraction = static_cast<int>(position & 0xFFFF);
    if (srcSize < 2) {
        return {0, 0};
    }
    if (index < 0) {
        return {0, 0};                           // before the first pixel
    }
    if (index > srcSize - 2) {
        return {srcSize - 2, 65536};             // at or beyond the last pixel
    }
    return {index, fraction};
}

} // namespace

void Nv12Scale(const uint8_t* src, int srcWidth, int srcHeight, int srcStride, uint8_t* dst, int dstWidth, int dstHeight,
               int dstStride) {
    if (srcWidth < 1 || srcHeight < 1 || dstWidth < 1 || dstHeight < 1 || src == nullptr || dst == nullptr) {
        return;
    }
    std::vector<Tap> xTaps(static_cast<size_t>(dstWidth));
    std::vector<Tap> yTaps(static_cast<size_t>(dstHeight));
    for (int x = 0; x < dstWidth; ++x) {
        xTaps[static_cast<size_t>(x)] = SourceTap(x, dstWidth, srcWidth);
    }
    for (int y = 0; y < dstHeight; ++y) {
        yTaps[static_cast<size_t>(y)] = SourceTap(y, dstHeight, srcHeight);
    }

    // Luma.
    for (int y = 0; y < dstHeight; ++y) {
        const Tap& ty = yTaps[static_cast<size_t>(y)];
        const uint8_t* row0 = src + static_cast<size_t>(srcStride) * ty.index;
        const uint8_t* row1 = row0 + srcStride;
        uint8_t* out = dst + static_cast<size_t>(dstStride) * y;
        for (int x = 0; x < dstWidth; ++x) {
            const Tap& tx = xTaps[static_cast<size_t>(x)];
            const int64_t top = row0[tx.index] * (65536 - tx.fraction) + row0[tx.index + 1] * tx.fraction;
            const int64_t bottom = row1[tx.index] * (65536 - tx.fraction) + row1[tx.index + 1] * tx.fraction;
            out[x] = static_cast<uint8_t>((top * (65536 - ty.fraction) + bottom * ty.fraction) >> 32);
        }
    }

    // Chroma: half resolution in both directions, interleaved U then V.
    const int srcChromaWidth = srcWidth / 2;
    const int srcChromaHeight = srcHeight / 2;
    const int dstChromaWidth = dstWidth / 2;
    const int dstChromaHeight = dstHeight / 2;
    const uint8_t* srcChroma = src + static_cast<size_t>(srcStride) * srcHeight;
    uint8_t* dstChroma = dst + static_cast<size_t>(dstStride) * dstHeight;
    if (srcChromaWidth < 1 || srcChromaHeight < 1 || dstChromaWidth < 1 || dstChromaHeight < 1) {
        return;
    }
    std::vector<Tap> cxTaps(static_cast<size_t>(dstChromaWidth));
    std::vector<Tap> cyTaps(static_cast<size_t>(dstChromaHeight));
    for (int x = 0; x < dstChromaWidth; ++x) {
        cxTaps[static_cast<size_t>(x)] = SourceTap(x, dstChromaWidth, srcChromaWidth);
    }
    for (int y = 0; y < dstChromaHeight; ++y) {
        cyTaps[static_cast<size_t>(y)] = SourceTap(y, dstChromaHeight, srcChromaHeight);
    }
    for (int y = 0; y < dstChromaHeight; ++y) {
        const Tap& ty = cyTaps[static_cast<size_t>(y)];
        const uint8_t* row0 = srcChroma + static_cast<size_t>(srcStride) * ty.index;
        const uint8_t* row1 = row0 + srcStride;
        uint8_t* out = dstChroma + static_cast<size_t>(dstStride) * y;
        for (int x = 0; x < dstChromaWidth; ++x) {
            const Tap& tx = cxTaps[static_cast<size_t>(x)];
            const int sx = tx.index * 2;
            for (int c = 0; c < 2; ++c) {
                const int64_t top = row0[sx + c] * (65536 - tx.fraction) + row0[sx + 2 + c] * tx.fraction;
                const int64_t bottom = row1[sx + c] * (65536 - tx.fraction) + row1[sx + 2 + c] * tx.fraction;
                out[x * 2 + c] = static_cast<uint8_t>((top * (65536 - ty.fraction) + bottom * ty.fraction) >> 32);
            }
        }
    }
}

} // namespace vircam

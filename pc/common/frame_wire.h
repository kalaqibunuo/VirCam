#pragma once
#include <cstdint>

namespace vircam::frame_wire {

// Messages on the named pipe between the PC host (server) and the MF media source instances (clients).
// Every message is: uint32 tag, uint32 payloadBytes, payload. All integers little-endian.
// The host pushes the newest frame to each client; clients only send Hello and Active.

constexpr uint32_t kHelloTag = 0x314C4356;  // 'VCL1' client -> host
constexpr uint32_t kInfoTag = 0x314E4356;   // 'VCN1' host -> client, answers Hello
constexpr uint32_t kFrameTag = 0x31524356;  // 'VCR1' host -> client, followed by the NV12 pixels
constexpr uint32_t kActiveTag = 0x31414356; // 'VCA1' client -> host, tells whether a consumer is reading

constexpr uint32_t kColorFullRange = 1; // samples span 0..255 instead of 16..235
constexpr uint32_t kColorBt709 = 2;     // BT.709 matrix, otherwise BT.601

#pragma pack(push, 1)
struct Hello {
    uint32_t version;
};
struct Info {
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t colorFlags;
};
struct Frame {
    uint32_t width;
    uint32_t height;
    uint32_t colorFlags;
    int64_t timestamp100ns;
    int64_t duration100ns;
};
struct Active {
    uint32_t active;
};
#pragma pack(pop)
static_assert(sizeof(Frame) == 28);

constexpr uint32_t Nv12Bytes(uint32_t width, uint32_t height) {
    return width * height * 3 / 2;
}

} // namespace vircam::frame_wire

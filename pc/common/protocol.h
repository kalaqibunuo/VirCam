#pragma once
#include <cstdint>

namespace vircam {

// Wire format of the single TCP connection between the Android app and the PC host. The PC reaches
// the phone either through `adb forward tcp:<port> localabstract:vircam`, or, when USB debugging is
// unavailable, directly over the USB tethering network link (the phone listens on kTetherPort on
// its tethering interface and the PC connects to the phone's gateway address). All integers are
// little-endian.
namespace protocol {

constexpr uint32_t kMagic = 0x56435631; // "VCV1"
constexpr char kSocketName[] = "vircam";
constexpr uint16_t kTetherPort = 17397; // TCP port on the phone's USB tethering interface
constexpr uint16_t kWifiPort = 17398;   // TCP port on the phone's Wi-Fi interface (same-Wi-Fi sharing, token required)
constexpr uint16_t kWifiDiscoveryPort = 17399; // UDP port answering LAN discovery broadcasts while Wi-Fi sharing is on
constexpr char kWifiDiscoveryRequest[] = "VIRCAM_DISCOVER";
constexpr char kWifiDiscoveryReply[] = "VIRCAM1";

enum class PacketType : uint8_t {
    VideoConfig = 0, // H.264 parameter sets (Annex B), no picture
    VideoFrame = 1,  // H.264 access unit (Annex B)
    Control = 2,     // UTF-8 JSON, both directions
    Ping = 3,        // timestampUs: sender's clock; the peer answers with Pong
    Pong = 4,        // timestampUs: the peer's clock when it handled the Ping
};

constexpr uint8_t kFlagKeyframe = 0x01;

#pragma pack(push, 1)
struct Header {
    uint32_t magic;
    uint32_t length;
    int64_t timestampUs;
    uint8_t type;
    uint8_t flags;
    uint16_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 20);

} // namespace protocol
} // namespace vircam

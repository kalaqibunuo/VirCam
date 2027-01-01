#pragma once
#include <cstdint>
#include <vector>

namespace vircam {

// What an H.264 SPS says about the colour coding of its stream (VUI part, Annex E).
struct SpsColorInfo {
    bool valid = false;      // an SPS was found and parsed
    bool vuiPresent = false; // ... and it carries video_signal_type_present_flag information
    bool fullRange = false;  // video_full_range_flag
    bool colourDescribed = false;
    uint8_t primaries = 0;   // colour_primaries (1 = BT.709, 0/2 = unspecified)
    uint8_t transfer = 0;    // transfer_characteristics
    uint8_t matrix = 0;      // matrix_coefficients (1 = BT.709, 5/6 = BT.601)
    uint32_t codedWidth = 0; // in pixels, before cropping
    uint32_t codedHeight = 0;
    uint32_t cropRight = 0;  // in pixels (assuming 4:2:0)
    uint32_t cropBottom = 0;
};

// Finds the first SPS NAL in an Annex-B access unit (the phone's VideoConfig packet) and reads it.
SpsColorInfo ParseSpsColorInfo(const uint8_t* data, size_t size);

// frame_wire colour flags for the stream: from the VUI when it says, otherwise `fallback`.
uint32_t ColorFlagsFromSps(const SpsColorInfo& sps, uint32_t fallback);

} // namespace vircam

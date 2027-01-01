#include "core/h264_sps.h"

#include "common/frame_wire.h"

namespace vircam {
namespace {

// Exp-Golber reader over one NAL with the emulation-prevention bytes removed.
class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) {
        bytes_.reserve(size);
        for (size_t i = 0; i < size; ++i) {
            if (i >= 2 && data[i] == 0x03 && data[i - 1] == 0x00 && data[i - 2] == 0x00) {
                continue; // 0x000003 -> 0x0000
            }
            bytes_.push_back(data[i]);
        }
    }

    bool ok() const { return !failed_; }
    uint32_t bits(uint32_t count) {
        uint32_t value = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (position_ >= bytes_.size() * 8) {
                failed_ = true;
                return 0;
            }
            value = (value << 1) | ((bytes_[position_ / 8] >> (7 - position_ % 8)) & 1);
            ++position_;
        }
        return value;
    }
    uint32_t ue() {
        uint32_t zeros = 0;
        while (bits(1) == 0 && !failed_) {
            if (++zeros > 31) {
                failed_ = true;
                return 0;
            }
        }
        return (1u << zeros) - 1 + (zeros ? bits(zeros) : 0);
    }
    int32_t se() {
        uint32_t code = ue();
        return (code & 1) ? static_cast<int32_t>((code + 1) / 2) : -static_cast<int32_t>(code / 2);
    }
    void skipScalingList(uint32_t size) {
        int32_t lastScale = 8;
        int32_t nextScale = 8;
        for (uint32_t i = 0; i < size && !failed_; ++i) {
            if (nextScale != 0) {
                int32_t delta = se();
                nextScale = (lastScale + delta + 256) % 256;
            }
            lastScale = nextScale == 0 ? lastScale : nextScale;
        }
    }

private:
    std::vector<uint8_t> bytes_;
    size_t position_ = 0;
    bool failed_ = false;
};

constexpr bool HighProfileFamily(uint32_t profile) {
    return profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83
            || profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134
            || profile == 135;
}

} // namespace

SpsColorInfo ParseSpsColorInfo(const uint8_t* data, size_t size) {
    SpsColorInfo info;
    if (data == nullptr || size < 4) {
        return info;
    }
    // Walk the Annex-B start codes looking for a sequence parameter set (nal_unit_type 7).
    size_t i = 0;
    while (i + 3 < size) {
        if (data[i] != 0 || data[i + 1] != 0) {
            ++i;
            continue;
        }
        if (data[i + 2] == 0x00 && i + 3 < size && data[i + 3] == 0x01) { // four-byte start code 0x00000001
            i += 4;
        } else if (data[i + 2] == 0x01) { // three-byte start code 0x000001
            i += 3;
        } else {
            ++i;
            continue;
        }
        if (i >= size) {
            break;
        }
        size_t nalStart = i;
        size_t nalEnd = size;
        for (size_t j = nalStart + 1; j + 2 < size; ++j) {
            if (data[j] == 0 && data[j + 1] == 0 && (data[j + 2] == 0x01 || (data[j + 2] == 0x00 && j + 3 < size && data[j + 3] == 0x01))) {
                nalEnd = j;
                break;
            }
        }
        const uint8_t type = data[nalStart] & 0x1F;
        if (type == 7) {
            BitReader bits(data + nalStart + 1, nalEnd - nalStart - 1);
            const uint32_t profile = bits.bits(8);
            bits.bits(8); // constraint flags + reserved
            bits.bits(8); // level_idc
            bits.ue();    // seq_parameter_set_id
            uint32_t chromaFormatIdc = 1;
            if (HighProfileFamily(profile)) {
                chromaFormatIdc = bits.ue();
                if (chromaFormatIdc == 3) {
                    bits.bits(1); // separate_colour_plane_flag
                }
                bits.ue();    // bit_depth_luma_minus8
                bits.ue();    // bit_depth_chroma_minus8
                bits.bits(1); // qpprime_y_zero_transform_bypass_flag
                if (bits.bits(1)) { // seq_scaling_matrix_present_flag
                    const uint32_t lists = chromaFormatIdc != 3 ? 8 : 12;
                    for (uint32_t k = 0; k < lists; ++k) {
                        if (bits.bits(1)) {
                            bits.skipScalingList(k < 6 ? 16 : 64);
                        }
                    }
                }
            }
            bits.ue(); // log2_max_frame_num_minus4
            const uint32_t picOrderCntType = bits.ue();
            if (picOrderCntType == 0) {
                bits.ue();
            } else if (picOrderCntType == 1) {
                bits.bits(1);
                bits.se();
                bits.se();
                const uint32_t cycle = bits.ue();
                for (uint32_t k = 0; k < cycle; ++k) {
                    bits.se();
                }
            }
            bits.ue();    // max_num_ref_frames
            bits.bits(1); // gaps_in_frame_num_value_allowed_flag
            const uint32_t widthInMbs = bits.ue() + 1;
            const uint32_t heightInMapUnits = bits.ue() + 1;
            const uint32_t frameMbsOnly = bits.bits(1);
            if (!frameMbsOnly) {
                bits.bits(1); // mb_adaptive_frame_field_flag
            }
            bits.bits(1); // direct_8x8_inference_flag
            if (bits.bits(1)) { // frame_cropping_flag
                const uint32_t cropUnitX = chromaFormatIdc == 0 ? 1 : 2;
                const uint32_t cropUnitY = chromaFormatIdc == 0 ? (2 - frameMbsOnly) : (2 - frameMbsOnly) * 2;
                bits.ue(); // left
                info.cropRight = bits.ue() * cropUnitX;
                bits.ue(); // top
                info.cropBottom = bits.ue() * cropUnitY;
            }
            info.codedWidth = widthInMbs * 16;
            info.codedHeight = (2 - frameMbsOnly) * heightInMapUnits * 16;
            if (bits.bits(1)) { // vui_parameters_present_flag
                if (bits.bits(1)) { // aspect_ratio_info_present_flag
                    if (bits.bits(8) == 255) {
                        bits.bits(16);
                        bits.bits(16);
                    }
                }
                if (bits.bits(1)) { // overscan_info_present_flag
                    bits.bits(1);
                }
                if (bits.bits(1)) { // video_signal_type_present_flag
                    bits.bits(3); // video_format
                    info.fullRange = bits.bits(1) != 0;
                    info.vuiPresent = true;
                    if (bits.bits(1)) { // colour_description_present_flag
                        info.primaries = static_cast<uint8_t>(bits.bits(8));
                        info.transfer = static_cast<uint8_t>(bits.bits(8));
                        info.matrix = static_cast<uint8_t>(bits.bits(8));
                        info.colourDescribed = true;
                    }
                }
            }
            info.valid = bits.ok();
            return info;
        }
        i = nalEnd;
    }
    return info;
}

uint32_t ColorFlagsFromSps(const SpsColorInfo& sps, uint32_t fallback) {
    if (!sps.valid) {
        return fallback;
    }
    if (!sps.vuiPresent) {
        return fallback; // the stream does not say; trust the phone's report
    }
    uint32_t flags = sps.fullRange ? frame_wire::kColorFullRange : 0;
    if (sps.colourDescribed && (sps.matrix == 1 || sps.primaries == 1)) {
        flags |= frame_wire::kColorBt709;
    }
    return flags;
}

} // namespace vircam

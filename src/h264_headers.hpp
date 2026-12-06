#pragma once

#include <cstddef>
#include <optional>
#include <vector>

namespace tegra {

// Progressive AVC Annex B SPS and PPS for native NVENC slices.
// The caller uses the same values when programming the firmware.
struct H264Vui {
    bool aspect = false, timing = false, restriction = false;
    bool fixed_rate = false, motion_over_boundaries = false;
    unsigned aspect_idc = 0, sar_width = 0, sar_height = 0;
    unsigned tick = 0, scale = 0;
    unsigned mv_horizontal = 0, mv_vertical = 0;
};

struct H264Hrd {
    unsigned peak_bps, buffer_bits;
};

struct H264Headers {
    unsigned width, height;
    unsigned level;
    unsigned frame_number_bits;
    unsigned poc_bits;
    unsigned max_references;
    unsigned default_l0_references;
    unsigned initial_qp = 26;
    unsigned poc_type = 0;
    bool deblocking = true;
    std::optional<H264Vui> vui{};
    unsigned profile_idc = 77;
    bool transform8x8 = false;
    bool constrained_high = false;
    std::optional<H264Hrd> packed_nal_hrd{};
    unsigned reorder_frames = 0;
    bool baseline() const { return profile_idc == 66; }
    bool high() const { return profile_idc == 100; }
    bool lossless_444() const { return profile_idc == 244; }
    bool extended_syntax() const { return high() || lossless_444(); }
    bool cabac() const { return !baseline() && !lossless_444(); }
    unsigned crop_unit() const { return lossless_444() ? 1 : 2; }
};

void validate_h264_headers(const H264Headers &headers);
std::vector<std::byte> h264_headers(const H264Headers &headers);

}  // namespace tegra

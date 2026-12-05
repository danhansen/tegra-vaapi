#pragma once

#include <cstddef>
#include <optional>
#include <vector>

namespace tegra {

// Progressive Main-profile Annex B SPS and PPS for native NVENC slices.
// The caller uses the same values when programming the firmware.
struct H264Vui {
    bool aspect = false, timing = false, restriction = false;
    bool fixed_rate = false, motion_over_boundaries = false;
    unsigned aspect_idc = 0, sar_width = 0, sar_height = 0;
    unsigned tick = 0, scale = 0;
    unsigned mv_horizontal = 0, mv_vertical = 0;
};

struct H264MainHeaders {
    static constexpr unsigned profile_idc = 77;
    static constexpr bool cabac = true;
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
};

void validate_h264_main_headers(const H264MainHeaders &headers);
std::vector<std::byte> h264_main_headers(const H264MainHeaders &headers);

}  // namespace tegra

#pragma once

#include <cstddef>
#include <vector>

namespace tegra {

// Progressive Main-profile Annex B SPS and PPS for native NVENC slices.
// The caller uses the same values when programming the firmware.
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
};

std::vector<std::byte> h264_main_headers(const H264MainHeaders &headers);

}  // namespace tegra

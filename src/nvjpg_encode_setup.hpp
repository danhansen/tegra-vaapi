#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace tegra {

enum class JpegInput { nv12, i420 };

struct NvjpgEncodeLayout {
    unsigned width, height, y_pitch, uv_pitch;
    JpegInput input;
};

using NvjpgEncodeSetup = std::array<std::byte, 4096>;

// Serialize the firmware setup and the matching baseline JPEG marker segments.
NvjpgEncodeSetup nvjpg_encode_setup(NvjpgEncodeLayout layout, unsigned quality);
std::vector<std::byte> nvjpg_jpeg_header(unsigned width, unsigned height, unsigned quality);

} // namespace tegra

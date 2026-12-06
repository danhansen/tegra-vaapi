#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tegra {

struct Mpeg4Picture {
    unsigned width = 0, height = 0;
    unsigned time_bits = 0, time_resolution = 0;
    unsigned type = 0; // VOP coding type: I=0, P=1, B=2.
    unsigned forward_code = 1, backward_code = 1;
    unsigned reference_distance = 1, past_distance = 1;
    bool resync_disabled = false;
    bool matrix_quantization = false;
    bool quarter_sample = false;
    bool rounding = false;
    bool interlaced = false, top_field_first = false, alternate_scan = false;
    std::array<std::uint8_t, 64> intra{}, non_intra{};
};

class Mpeg4FieldTiming {
public:
    Mpeg4Picture normalize(Mpeg4Picture picture);

private:
    unsigned width_ = 0, height_ = 0, resolution_ = 0;
    unsigned frame_ticks_ = 0;
};

using Mpeg4FirmwareSetup = std::array<std::byte, 1024>;

unsigned mpeg4_time_bits(unsigned resolution);
std::vector<std::byte> mpeg4_vop_stream(const std::byte *data, std::size_t size);
Mpeg4FirmwareSetup mpeg4_picture_setup(const Mpeg4Picture &picture, std::size_t stream_size, unsigned pitch);

} // namespace tegra

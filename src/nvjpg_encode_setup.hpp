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
using JpegQuantization = std::array<std::array<unsigned char, 64>, 2>; // JPEG zig-zag order.
using JpegComponents = std::array<unsigned char, 3>;

struct JpegHuffman {
    std::array<unsigned char, 16> dc_lengths, ac_lengths;
    std::array<unsigned char, 12> dc_symbols;
    std::array<unsigned char, 162> ac_symbols;
};

JpegQuantization jpeg_standard_quantizers();
JpegQuantization jpeg_scale_quantizers(JpegQuantization tables, unsigned quality);
std::array<JpegHuffman, 2> jpeg_standard_huffman();

// Serialize the firmware setup and the matching baseline JPEG marker segments.
NvjpgEncodeSetup nvjpg_encode_setup(NvjpgEncodeLayout layout, const JpegQuantization &quant);
std::vector<std::byte> nvjpg_jpeg_header(unsigned width, unsigned height, const JpegQuantization &quant,
                                        JpegComponents components = {0, 1, 2});
void nvjpg_validate_packed_header(const std::vector<std::byte> &header, unsigned width, unsigned height,
                                   const JpegQuantization &quant, JpegComponents components);

inline NvjpgEncodeSetup nvjpg_encode_setup(NvjpgEncodeLayout layout, unsigned quality)
{
    return nvjpg_encode_setup(layout, jpeg_scale_quantizers(jpeg_standard_quantizers(), quality));
}

inline std::vector<std::byte> nvjpg_jpeg_header(unsigned width, unsigned height, unsigned quality)
{
    return nvjpg_jpeg_header(width, height, jpeg_scale_quantizers(jpeg_standard_quantizers(), quality));
}

} // namespace tegra

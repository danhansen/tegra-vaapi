#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tegra {

using Mpeg2Matrix = std::array<std::uint8_t, 64>;
inline constexpr std::size_t mpeg2_eos_bytes = 16;
using Mpeg2FirmwareSetup = std::array<std::byte, 1024>;

enum class MpegVersion : unsigned { mpeg1 = 0, mpeg2 = 1, vc1_advanced = 2, mpeg4 = 4, vc1_main, vc1_simple };

enum class Mpeg2Structure : unsigned { top = 1, bottom = 2, frame = 3 };

struct Mpeg2Picture {
    MpegVersion version = MpegVersion::mpeg2;
    unsigned width = 0;
    unsigned height = 0;
    Mpeg2Structure structure = Mpeg2Structure::frame;
    unsigned type = 0; // 1 = I, 2 = P, 3 = B.
    unsigned intra_dc_precision = 0;
    bool frame_pred_frame_dct = true;
    bool concealment_motion_vectors = false;
    bool intra_vlc_format = false;
    bool alternate_scan = false;
    bool q_scale_type = false;
    bool top_field_first = false;
    std::array<unsigned, 4> f_code{};
    std::array<bool, 2> full_pel{};
    Mpeg2Matrix intra{};
    Mpeg2Matrix non_intra{};
};

struct Mpeg2SliceView {
    const std::byte *data;
    std::size_t size;
};

struct Mpeg2SliceStream {
    std::vector<std::byte> bytes;
    std::vector<std::uint32_t> offsets;
};

Mpeg2Matrix mpeg2_matrix_to_raster(const Mpeg2Matrix &scan_order);
Mpeg2SliceStream mpeg2_slice_stream(const std::vector<Mpeg2SliceView> &slices);
// Interlaced sequences can code a final slice in the padded macroblock row.
constexpr unsigned mpeg2_frame_slice_rows(unsigned height) { return ((height + 31) / 32) * 2; }

Mpeg2FirmwareSetup mpeg2_picture_setup(const Mpeg2Picture &picture,
                                      const Mpeg2SliceStream &stream, unsigned pitch, bool second_field = false);

} // namespace tegra

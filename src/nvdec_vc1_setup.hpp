#pragma once

#include "nvdec_mpeg2_setup.hpp"

#include <optional>

namespace tegra {

enum class Vc1Profile : unsigned { simple = 0, main = 1, advanced = 3 };

// VC-1 sequence and entry-point fields. The firmware
// parses the remaining picture and slice syntax from the Annex B payload.
struct Vc1Picture {
    Vc1Profile profile = Vc1Profile::advanced;
    unsigned width = 0, height = 0;
    unsigned type = 0; // 1 = I, 2 = P or skipped P, 3 = B, 4 = BI.
    unsigned dquant = 0, quantizer = 0, max_b_frames = 0;
    bool multires = false, syncmarker = false;
    bool postproc = false, pulldown = false, tfcntr = false, finterp = false, psf = false;
    bool panscan = false, refdist = false, extended_mv = false, overlap = false, vstransform = false;
    bool loopfilter = false, fastuvmc = false, interlace = false, extended_dmv = false;
    bool range_reduction = false, reduced_range = false;
    std::optional<unsigned> luma_range, chroma_range;
    bool transforms_display() const { return reduced_range || luma_range.has_value() || chroma_range.has_value(); }
};

inline constexpr unsigned vc1_min_width = 160, vc1_min_height = 120;
inline constexpr unsigned vc1_max_width = 1920, vc1_max_height = 1088;

constexpr bool vc1_extent(unsigned width, unsigned height)
{
    return width >= vc1_min_width && height >= vc1_min_height &&
           width <= vc1_max_width && height <= vc1_max_height &&
           width % 2 == 0 && height % 2 == 0;
}

constexpr unsigned vc1_history_bytes(unsigned width) { return ((width + 31) / 32) * 2 * 0x300; }

Mpeg2SliceStream vc1_frame_stream(const std::vector<std::byte> &annex_b, Vc1Profile profile, bool second_field = false);
Mpeg2FirmwareSetup vc1_picture_setup(const Vc1Picture &picture, const Mpeg2SliceStream &stream, unsigned pitch);

} // namespace tegra

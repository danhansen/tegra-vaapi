#include "h264_headers.hpp"
#include "rbsp.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

namespace tegra {
namespace {

void validate_level(const H264Headers &headers, unsigned width_mb, unsigned height_mb)
{
    // H.264 Annex A maximum picture size, macroblocks/s, and DPB capacity.
    // Level 1b needs separate constraint-set signalling.
    struct Level { unsigned id, frame, rate, dpb; };
    constexpr std::array levels{
        Level{10, 99, 1485, 396}, Level{11, 396, 3000, 900}, Level{12, 396, 6000, 2376},
        Level{13, 396, 11880, 2376}, Level{20, 396, 11880, 2376},
        Level{21, 792, 19800, 4752}, Level{22, 1620, 20250, 8100},
        Level{30, 1620, 40500, 8100}, Level{31, 3600, 108000, 18000},
        Level{32, 5120, 216000, 20480}, Level{40, 8192, 245760, 32768},
        Level{41, 8192, 245760, 32768}, Level{42, 8704, 522240, 34816},
        Level{50, 22080, 589824, 110400}, Level{51, 36864, 983040, 184320},
        Level{52, 36864, 2073600, 184320}, Level{60, 139264, 4177920, 696320},
        Level{61, 139264, 8355840, 696320}, Level{62, 139264, 16711680, 696320},
    };
    const auto level = std::find_if(levels.begin(), levels.end(),
                                    [&](const Level &entry) { return headers.level == entry.id; });
    const auto macroblocks = width_mb * height_mb;
    if (level == levels.end() || macroblocks > level->frame ||
        width_mb * width_mb > 8 * level->frame || height_mb * height_mb > 8 * level->frame ||
        macroblocks * headers.max_references > level->dpb)
        throw std::invalid_argument("picture dimensions or references exceed the H.264 level");
    if (headers.vui && headers.vui->timing &&
        std::uint64_t(macroblocks) * headers.vui->scale > 2ULL * headers.vui->tick * level->rate)
        throw std::invalid_argument("picture rate exceeds the H.264 level");
}

void write_vui(Rbsp &sps, const H264Vui &vui, unsigned references, unsigned reorder_frames)
{
    sps.bit(vui.aspect);
    if (vui.aspect) {
        if (vui.aspect_idc > 16 && vui.aspect_idc != 255)
            throw std::invalid_argument("unknown H.264 aspect ratio");
        sps.bits(vui.aspect_idc, 8);
        if (vui.aspect_idc == 255) {
            if (!vui.sar_width || !vui.sar_height || vui.sar_width > 65535 || vui.sar_height > 65535)
                throw std::invalid_argument("invalid H.264 extended sample aspect ratio");
            sps.bits(vui.sar_width, 16);
            sps.bits(vui.sar_height, 16);
        }
    }
    sps.bit(false); // Overscan.
    sps.bit(false); // Video signal type.
    sps.bit(false); // Chroma location.
    sps.bit(vui.timing);
    if (vui.timing) {
        if (!vui.tick || !vui.scale)
            throw std::invalid_argument("invalid H.264 timing information");
        sps.bits(vui.tick, 32);
        sps.bits(vui.scale, 32);
        sps.bit(vui.fixed_rate);
    }
    sps.bit(false); // NAL HRD parameters.
    sps.bit(false); // VCL HRD parameters.
    sps.bit(false); // Picture structure.
    sps.bit(vui.restriction);
    if (vui.restriction) {
        if (vui.mv_horizontal > 16 || vui.mv_vertical > 16)
            throw std::invalid_argument("invalid H.264 motion-vector restriction");
        sps.bit(vui.motion_over_boundaries);
        sps.ue(2); // Default maximum bytes per picture denominator.
        sps.ue(1); // Default maximum bits per macroblock denominator.
        sps.ue(vui.mv_horizontal);
        sps.ue(vui.mv_vertical);
        sps.ue(reorder_frames);
        sps.ue(references);
    }
}

}  // namespace

void validate_h264_headers(const H264Headers &headers)
{
    const auto width = headers.width;
    const auto height = headers.height;
    if (!width || !height || width > 4096 || height > 4096 || (width | height) % 2 ||
        (!headers.baseline() && headers.profile_idc != 77 && !headers.extended_syntax()) ||
        (headers.transform8x8 && !headers.extended_syntax()) ||
        (headers.constrained_high && !headers.high()) ||
        !headers.level || headers.level > 62 || (headers.poc_type != 0 && headers.poc_type != 2) ||
        headers.frame_number_bits < 4 ||
        headers.frame_number_bits > 16 || headers.poc_bits < 4 || headers.poc_bits > 16 ||
        headers.max_references > 16 || headers.reorder_frames > headers.max_references || !headers.default_l0_references ||
        headers.default_l0_references > 16 || headers.initial_qp > 51)
        throw std::invalid_argument("invalid H.264 encode parameters");

    const auto mb_width = (width + 15) / 16;
    const auto mb_height = (height + 15) / 16;
    validate_level(headers, mb_width, mb_height);
}

std::vector<std::byte> h264_headers(const H264Headers &headers)
{
    validate_h264_headers(headers);
    const auto width = headers.width;
    const auto height = headers.height;
    const auto mb_width = (width + 15) / 16;
    const auto mb_height = (height + 15) / 16;
    const auto right = (mb_width * 16 - width) / headers.crop_unit();
    const auto bottom = (mb_height * 16 - height) / headers.crop_unit();
    std::vector<std::byte> output;
    Rbsp sps;
    sps.bits(headers.profile_idc, 8);
    // Constrained Baseline sets constraint 1. Constrained High sets 4 and 5.
    sps.bits(headers.baseline() ? 0x40 : headers.constrained_high ? 0x0c : 0, 8);
    sps.bits(headers.level, 8);
    sps.ue(0); // SPS ID.
    if (headers.extended_syntax()) {
        sps.ue(headers.lossless_444() ? 3 : 1);
        if (headers.lossless_444())
            sps.bit(false); // Code all colour components together.
        sps.ue(0);     // 8-bit luma.
        sps.ue(0);     // 8-bit chroma.
        sps.bit(headers.lossless_444()); // Transform bypass at QP zero.
        sps.bit(false); // Default scaling lists.
    }
    sps.ue(headers.frame_number_bits - 4);
    sps.ue(headers.poc_type);
    if (headers.poc_type == 0)
        sps.ue(headers.poc_bits - 4);
    sps.ue(headers.max_references);
    sps.bit(false); // Gaps in frame numbers.
    sps.ue(mb_width - 1);
    sps.ue(mb_height - 1);
    sps.bit(true); // Progressive frames.
    sps.bit(true); // Direct motion vectors for 8x8.
    sps.bit(right || bottom);
    if (right || bottom) {
        sps.ue(0); // Crop only coded padding on the right and bottom.
        sps.ue(right);
        sps.ue(0);
        sps.ue(bottom);
    }
    sps.bit(headers.vui.has_value());
    if (headers.vui)
        write_vui(sps, *headers.vui, headers.max_references, headers.reorder_frames);
    sps.finish(output, {0x67});

    Rbsp pps;
    pps.ue(0); // PPS and SPS IDs.
    pps.ue(0);
    pps.bit(headers.cabac());
    pps.bit(false); // Bottom-field picture order in frame slices.
    pps.ue(0); // One slice group.
    pps.ue(headers.default_l0_references - 1);
    pps.ue(0);
    pps.bit(false); // Weighted prediction.
    pps.bits(0, 2);
    pps.se(static_cast<int>(headers.initial_qp) - 26);
    pps.se(0); // Initial QS.
    pps.se(0); // Chroma QP offset.
    pps.bit(headers.deblocking);
    pps.bit(false); // Constrained intra prediction.
    pps.bit(false); // Redundant pictures.
    if (headers.extended_syntax()) {
        pps.bit(headers.transform8x8);
        pps.bit(false); // Default scaling lists.
        pps.se(0);      // Second chroma QP offset.
    }
    pps.finish(output, {0x68});
    return output;
}

}  // namespace tegra

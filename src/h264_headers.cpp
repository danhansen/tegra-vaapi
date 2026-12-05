#include "h264_headers.hpp"

#include <cstdint>
#include <stdexcept>

namespace tegra {
namespace {

class Rbsp {
public:
    void bit(bool set)
    {
        if (used_ == 0)
            bytes_.push_back(0);
        if (set)
            bytes_.back() |= 0x80U >> used_;
        used_ = (used_ + 1) % 8;
    }

    void bits(unsigned value, unsigned count)
    {
        while (count)
            bit((value >> --count) & 1);
    }

    void ue(unsigned value)
    {
        const unsigned code = value + 1;
        unsigned length = 0;
        for (auto remaining = code; remaining; remaining >>= 1)
            ++length;
        bits(0, length - 1);
        bits(code, length);
    }

    void se(int value)
    {
        ue(value <= 0 ? static_cast<unsigned>(-2 * value)
                      : static_cast<unsigned>(2 * value - 1));
    }

    void finish(std::vector<std::byte> &annex_b, unsigned header)
    {
        bit(true);
        while (used_)
            bit(false);
        annex_b.insert(annex_b.end(), {std::byte{0}, std::byte{0}, std::byte{0},
                                     std::byte{1}, static_cast<std::byte>(header)});
        unsigned zeros = 0;
        for (auto value : bytes_) {
            if (zeros == 2 && value <= 3) {
                annex_b.push_back(std::byte{3});
                zeros = 0;
            }
            annex_b.push_back(static_cast<std::byte>(value));
            zeros = value ? 0 : zeros + 1;
        }
    }

private:
    std::vector<std::uint8_t> bytes_;
    unsigned used_ = 0;
};

void write_vui(Rbsp &sps, const H264Vui &vui, unsigned references)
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
        sps.ue(0); // IDR-only pictures never reorder.
        sps.ue(references);
    }
}

}  // namespace

std::vector<std::byte> h264_main_headers(const H264MainHeaders &headers)
{
    const auto width = headers.width;
    const auto height = headers.height;
    if (!width || !height || width > 4096 || height > 4096 || (width | height) % 2 ||
        !headers.level || headers.level > 62 || (headers.poc_type != 0 && headers.poc_type != 2) ||
        headers.frame_number_bits < 4 ||
        headers.frame_number_bits > 16 || headers.poc_bits < 4 || headers.poc_bits > 16 ||
        headers.max_references > 16 || !headers.default_l0_references ||
        headers.default_l0_references > 16 || headers.initial_qp > 51)
        throw std::invalid_argument("invalid H.264 Main-profile parameters");

    const auto mb_width = (width + 15) / 16;
    const auto mb_height = (height + 15) / 16;
    const auto right = (mb_width * 16 - width) / 2;
    const auto bottom = (mb_height * 16 - height) / 2;
    std::vector<std::byte> output;
    Rbsp sps;
    sps.bits(H264MainHeaders::profile_idc, 8);
    sps.bits(0, 8); // Constraint flags and reserved bits.
    sps.bits(headers.level, 8);
    sps.ue(0); // SPS ID.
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
        write_vui(sps, *headers.vui, headers.max_references);
    sps.finish(output, 0x67);

    Rbsp pps;
    pps.ue(0); // PPS and SPS IDs.
    pps.ue(0);
    pps.bit(H264MainHeaders::cabac);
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
    pps.finish(output, 0x68);
    return output;
}

}  // namespace tegra

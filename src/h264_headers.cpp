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

}  // namespace

std::vector<std::byte> h264_main_headers(const H264MainHeaders &headers)
{
    const auto width = headers.width;
    const auto height = headers.height;
    if (!width || !height || width > 4096 || height > 4096 || (width | height) % 2 ||
        !headers.level || headers.level > 62 || headers.frame_number_bits < 4 ||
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
    sps.ue(0); // Picture order count type.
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
    sps.bit(false); // VUI.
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
    pps.bit(true); // Deblocking control.
    pps.bit(false); // Constrained intra prediction.
    pps.bit(false); // Redundant pictures.
    pps.finish(output, 0x68);
    return output;
}

}  // namespace tegra

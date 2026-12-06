#include "hevc_slice.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace tegra {
namespace {

class Rbsp {
public:
    Rbsp(const std::byte *begin, const std::byte *end) : next_(begin), end_(end) {}

    unsigned read(unsigned count)
    {
        unsigned value = 0;
        while (count--) {
            if (!bits_left_)
                next_byte();
            value = (value << 1) | ((byte_ >> --bits_left_) & 1);
            ++position_;
        }
        return value;
    }

    unsigned ue(unsigned maximum)
    {
        unsigned zeros = 0;
        while (!read(1))
            if (++zeros >= 16)
                throw std::invalid_argument("HEVC slice Exp-Golomb value is out of range");
        const unsigned value = (1U << zeros) - 1 + read(zeros);
        if (value > maximum)
            throw std::invalid_argument("unsupported HEVC slice syntax value");
        return value;
    }

    unsigned position() const { return position_; }
    bool has_more_bytes() const { return next_ != end_; }

private:
    void next_byte()
    {
        if (next_ == end_)
            throw std::invalid_argument("truncated HEVC slice header");
        byte_ = std::to_integer<unsigned>(*next_++);
        if (zeros_ == 2 && byte_ == 3) {
            if (next_ == end_ || *next_ > std::byte{3})
                throw std::invalid_argument("invalid HEVC emulation-prevention byte");
            byte_ = std::to_integer<unsigned>(*next_++);
            zeros_ = 0;
        } else if (zeros_ == 2 && byte_ < 3) {
            throw std::invalid_argument("forbidden unescaped HEVC bytes");
        }
        zeros_ = byte_ == 0 ? zeros_ + 1 : 0;
        bits_left_ = 8;
    }

    const std::byte *next_, *end_;
    unsigned byte_ = 0, bits_left_ = 0, position_ = 0, zeros_ = 0;
};

}  // namespace

HevcSlice parse_hevc_slice(const std::vector<std::byte> &annex_b, const std::vector<HevcShortRef> &sps_refs,
                          unsigned sps_count, unsigned extra_header_bits)
{
    constexpr std::array start{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
    constexpr std::array another_nal{std::byte{0}, std::byte{0}, std::byte{1}};
    if (annex_b.size() < 8 || annex_b.size() > 1572864 - 4096 ||
        !std::equal(start.begin(), start.end(), annex_b.begin()) || annex_b[5] != std::byte{1} ||
        std::search(annex_b.begin() + 6, annex_b.end(), another_nal.begin(), another_nal.end()) != annex_b.end())
        throw std::invalid_argument("expected a single base-layer HEVC Annex B slice");

    const auto nal = std::to_integer<unsigned>(annex_b[4]);
    const bool idr = nal == 0x26 || nal == 0x28;
    if (!idr && nal != 0 && nal != 2)
        throw std::invalid_argument("HEVC slice type outside IDR and ordinary predictive pictures");
    Rbsp bits(annex_b.data() + 6, annex_b.data() + annex_b.size());
    if (!bits.read(1))
        throw std::invalid_argument("dependent or additional HEVC slice segments are unsupported");
    if (idr)
        bits.read(1); // no_output_of_prior_pics_flag
    bits.ue(0); // PPS ID.
    if (extra_header_bits > 7)
        throw std::invalid_argument("invalid HEVC extra slice header length");
    if (extra_header_bits)
        bits.read(extra_header_bits);
    const auto type = static_cast<HevcSliceType>(bits.ue(2));
    if ((type == HevcSliceType::i) != idr)
        throw std::invalid_argument("HEVC slice type contradicts the NAL type");

    HevcSlice slice{type, idr, idr || nal == 2, 0, 0, {}};
    if (idr) {
        if (!bits.has_more_bytes())
            throw std::invalid_argument("HEVC IDR has no slice data");
        return slice;
    }

    if (sps_count > 1)
        throw std::invalid_argument("unsupported HEVC SPS reference-set count");
    const auto start_bit = bits.position();
    slice.poc_lsb = bits.read(8);
    if (bits.read(1)) {
        if (sps_count != 1 || sps_refs.empty() || sps_refs.size() > 15)
            throw std::invalid_argument("unavailable HEVC SPS short-term reference set");
        slice.short_term = sps_refs;
    } else {
        if (sps_count && bits.read(1))
            throw std::invalid_argument("inter-predicted HEVC reference sets are unsupported");
        const auto negative = bits.ue(15);
        const auto positive = bits.ue(15 - negative);
        int delta = 0;
        for (unsigned i = 0; i < negative; ++i) {
            delta -= 1 + static_cast<int>(bits.ue(127));
            slice.short_term.push_back({delta, bits.read(1) != 0});
        }
        delta = 0;
        for (unsigned i = 0; i < positive; ++i) {
            delta += 1 + static_cast<int>(bits.ue(127));
            slice.short_term.push_back({delta, bits.read(1) != 0});
        }
    }
    slice.skip_bits = bits.position() - start_bit;
    if (!bits.has_more_bytes())
        throw std::invalid_argument("HEVC predictive picture has no slice data");
    return slice;
}

}  // namespace tegra

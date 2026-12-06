#include "hevc_slice.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <stdexcept>
#include <utility>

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

constexpr std::array start{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
constexpr std::array another_nal{std::byte{0}, std::byte{0}, std::byte{1}};

unsigned bit_width(unsigned value)
{
    unsigned width = 0;
    for (; value; value >>= 1)
        ++width;
    return width;
}

// Only progressive 4:2:0 and 4:4:4 without separate colour planes reach
// this parser. Neither path carries long-term references.
void parse_lists(Rbsp &bits, HevcSlice &slice, const HevcListSyntax &syntax)
{
    if (syntax.temporal_mvp)
        bits.read(1); // slice_temporal_mvp_enabled_flag
    if (syntax.sao)
        bits.read(2); // slice_sao_luma_flag and slice_sao_chroma_flag
    const bool bipredictive = slice.type == HevcSliceType::b;
    slice.active = syntax.default_active;
    if (bits.read(1)) {
        slice.active[0] = 1 + bits.ue(14);
        if (bipredictive)
            slice.active[1] = 1 + bits.ue(14);
    }

    const auto total = static_cast<unsigned>(std::count_if(slice.short_term.begin(), slice.short_term.end(),
        [](const auto &ref) { return ref.used; }));
    if (!total)
        throw std::invalid_argument("HEVC predictive slice has no active reference pictures");
    const auto width = bit_width(total - 1);
    for (unsigned list = 0; list < (bipredictive ? 2U : 1U); ++list) {
        if (!slice.active[list] || slice.active[list] > 15)
            throw std::invalid_argument("invalid HEVC active reference list extent");
        if (total == 1 || !bits.read(1))
            continue;
        for (unsigned n = 0; n < slice.active[list]; ++n) {
            const auto index = bits.read(width);
            if (index >= total)
                throw std::invalid_argument("HEVC reference list index exceeds NumPicTotalCurr");
            slice.list_entries[list].push_back(index);
        }
    }
}

HevcSlice parse_slice(const std::byte *begin, const std::byte *end, const HevcRpsSyntax &rps,
                      unsigned extra_header_bits, unsigned ctb_count, unsigned poc_bits,
                      bool dependent_segments, const HevcSlice *parent, const HevcListSyntax *list_syntax)
{
    if (end - begin < 8 || !std::equal(start.begin(), start.end(), begin) || begin[5] != std::byte{1} ||
        std::search(begin + 6, end, another_nal.begin(), another_nal.end()) != end)
        throw std::invalid_argument("expected a single base-layer HEVC Annex B slice");

    const auto header = std::to_integer<unsigned>(begin[4]);
    const auto nal = header >> 1;
    const bool idr = nal == 19 || nal == 20;
    const bool cra = nal == 21;
    if ((header & 1) || (!idr && !cra && nal > 9))
        throw std::invalid_argument("unsupported HEVC slice NAL type");
    Rbsp bits(begin + 6, end);
    const bool first_segment = bits.read(1);
    if (idr || cra)
        bits.read(1); // no_output_of_prior_pics_flag
    bits.ue(0); // PPS ID.
    unsigned address = 0;
    bool dependent = false;
    if (!first_segment) {
        if (ctb_count < 2)
            throw std::invalid_argument("unexpected additional HEVC slice");
        if (dependent_segments)
            dependent = bits.read(1);
        address = bits.read(bit_width(ctb_count - 1));
        if (!address || address >= ctb_count)
            throw std::invalid_argument("invalid HEVC slice segment address");
    }
    if (dependent) {
        if (!parent || parent->nal_type != nal || !bits.has_more_bytes())
            throw std::invalid_argument("HEVC dependent segment has no compatible parent or payload");
        auto slice = *parent;
        slice.dependent = true;
        slice.segment_address = address;
        return slice;
    }
    if (extra_header_bits > 7)
        throw std::invalid_argument("invalid HEVC extra slice header length");
    if (extra_header_bits)
        bits.read(extra_header_bits);
    const auto type = static_cast<HevcSliceType>(bits.ue(2));
    if ((type == HevcSliceType::i) != (idr || cra))
        throw std::invalid_argument("HEVC slice type contradicts the NAL type");

    HevcSlice slice{type, idr, cra, idr || cra || bool(nal & 1), false, 0, 0, address, nal, {}, {}, {}, {}};
    if (idr) {
        if (rps.inline_bits.value_or(0))
            throw std::invalid_argument("HEVC IDR has unexpected inline reference syntax");
        if (!bits.has_more_bytes())
            throw std::invalid_argument("HEVC IDR has no slice data");
        return slice;
    }

    if (rps.sps_count > 64 || rps.resolved.size() > 15)
        throw std::invalid_argument("invalid HEVC short-term reference set extent");
    const auto start_bit = bits.position();
    slice.poc_lsb = bits.read(poc_bits);
    const bool from_sps = bits.read(1);
    const auto rps_start = bits.position();
    if (from_sps) {
        if (!rps.sps_count || (rps.resolved.empty() && type != HevcSliceType::i) ||
            rps.inline_bits.value_or(0))
            throw std::invalid_argument("unavailable HEVC SPS short-term reference set");
        const auto index = bits.read(bit_width(rps.sps_count - 1));
        if (index >= rps.sps_count)
            throw std::invalid_argument("HEVC short-term reference set index exceeds SPS count");
        slice.sps_rps_index = index;
        slice.short_term = rps.resolved;
    } else if (rps.sps_count && bits.read(1)) {
        // The client resolves the SPS dependencies before submitting the VA
        // picture. Use its DPB and the supplied RBSP bit count to resume
        // parsing at the next slice field.
        if (!rps.inline_bits || *rps.inline_bits > 80 ||
            (rps.resolved.empty() && type != HevcSliceType::i))
            throw std::invalid_argument("unavailable HEVC predicted short-term reference set");
        bits.ue(rps.sps_count - 1); // delta_idx_minus1
        bits.read(1); // delta_rps_sign
        bits.ue(32767); // abs_delta_rps_minus1
        const auto rps_end = rps_start + *rps.inline_bits;
        if (bits.position() >= rps_end)
            throw std::invalid_argument("invalid HEVC predicted short-term reference syntax length");
        for (unsigned i = 0; bits.position() < rps_end; ++i) {
            if (i == 16)
                throw std::invalid_argument("too many HEVC predicted reference flags");
            if (!bits.read(1)) {
                if (bits.position() == rps_end)
                    throw std::invalid_argument("missing HEVC predicted reference use-delta flag");
                bits.read(1); // use_delta_flag
            }
        }
        slice.short_term = rps.resolved;
    } else {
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
        if (rps.inline_bits && bits.position() - rps_start != *rps.inline_bits)
            throw std::invalid_argument("HEVC inline short-term reference syntax length differs from VA metadata");
    }
    slice.skip_bits = bits.position() - start_bit;
    if (cra && std::any_of(slice.short_term.begin(), slice.short_term.end(), [](const auto &ref) { return ref.used; }))
        throw std::invalid_argument("HEVC CRA lists an active reference");
    if (list_syntax && type != HevcSliceType::i)
        parse_lists(bits, slice, *list_syntax);
    if (!bits.has_more_bytes())
        throw std::invalid_argument("HEVC predictive picture has no slice data");
    return slice;
}

}  // namespace

HevcSlice parse_hevc_slice(const std::vector<std::byte> &annex_b, const HevcRpsSyntax &rps, unsigned extra_header_bits)
{
    if (annex_b.size() < 8 || annex_b.size() > hevc_max_access_unit_bytes)
        throw std::invalid_argument("invalid HEVC slice extent");
    return parse_slice(annex_b.data(), annex_b.data() + annex_b.size(), rps,
                       extra_header_bits, 1, 8, false, nullptr, nullptr);
}

std::vector<unsigned> HevcTileGrid::scan_order(unsigned columns, unsigned rows) const
{
    if (widths.empty() && heights.empty())
        return {};
    const auto complete = [](const auto &extents, unsigned total, unsigned limit) {
        return !extents.empty() && extents.size() <= limit &&
            std::all_of(extents.begin(), extents.end(), [total](unsigned extent) { return extent && extent <= total; }) &&
            std::accumulate(extents.begin(), extents.end(), 0U) == total;
    };
    if (!complete(widths, columns, 20) || !complete(heights, rows, 22))
        throw std::invalid_argument("HEVC tiles do not partition the CTB grid");
    std::vector<unsigned> order(columns * rows);
    unsigned index = 0, top = 0;
    for (const auto height : heights) {
        unsigned left = 0;
        for (const auto width : widths) {
            for (unsigned y = top; y < top + height; ++y)
                for (unsigned x = left; x < left + width; ++x)
                    order[y * columns + x] = index++;
            left += width;
        }
        top += height;
    }
    return order;
}

std::vector<HevcSlice> parse_hevc_access_unit(const std::vector<std::byte> &annex_b, unsigned ctb_count,
                                            const HevcRpsSyntax &rps, unsigned extra_header_bits, unsigned poc_bits,
                                            const std::vector<unsigned> &tile_scan, bool dependent_segments,
                                            const HevcListSyntax *list_syntax)
{
    if (annex_b.size() < 8 || annex_b.size() > hevc_max_access_unit_bytes || !ctb_count ||
        poc_bits < 4 || poc_bits > 16 || (!tile_scan.empty() && tile_scan.size() != ctb_count))
        throw std::invalid_argument("invalid HEVC access-unit extent or POC width");
    const auto scan = [&](unsigned address) { return tile_scan.empty() ? address : tile_scan[address]; };
    std::vector<HevcSlice> slices;
    const auto *end = annex_b.data() + annex_b.size();
    for (const auto *begin = annex_b.data(); begin != end;) {
        if (end - begin < 8)
            throw std::invalid_argument("truncated HEVC slice");
        const auto *next = std::search(begin + 6, end, start.begin(), start.end());
        const auto *parent = slices.empty() ? nullptr : &slices.back();
        auto slice = parse_slice(begin, next, rps, extra_header_bits, ctb_count, poc_bits,
                                 dependent_segments, parent, list_syntax);
        if (slices.empty()) {
            if (slice.segment_address)
                throw std::invalid_argument("HEVC access unit does not start at the first CTB");
        } else {
            const auto &first = slices.front();
            const auto same_ref = [](const auto &a, const auto &b) {
                return a.delta_poc == b.delta_poc && a.used == b.used;
            };
            if (scan(slice.segment_address) <= scan(slices.back().segment_address) ||
                slice.type != first.type || slice.nal_type != first.nal_type ||
                slice.poc_lsb != first.poc_lsb || slice.skip_bits != first.skip_bits ||
                slice.sps_rps_index != first.sps_rps_index ||
                !std::equal(first.short_term.begin(), first.short_term.end(), slice.short_term.begin(),
                            slice.short_term.end(), same_ref))
                throw std::invalid_argument("HEVC slices disagree on picture, reference set or order");
        }
        slices.push_back(std::move(slice));
        begin = next;
    }
    return slices;
}

}  // namespace tegra

#include "hevc_slice.hpp"
#include "hevc_packed_prefix.hpp"
#include "rbsp.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace tegra {
namespace {

class RbspReader {
public:
    RbspReader(const std::byte *begin, const std::byte *end) : next_(begin), end_(end) {}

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

    int se(unsigned maximum)
    {
        const unsigned value = ue(maximum);
        return value & 1 ? int((value + 1) / 2) : -int(value / 2);
    }

    void expect(unsigned count, unsigned expected)
    {
        if (read(count) != expected)
            throw std::invalid_argument("unsupported HEVC packed parameter-set syntax");
    }

    void end()
    {
        expect(1, 1);
        while (position() % 8)
            expect(1, 0);
        if (has_more_bytes())
            throw std::invalid_argument("unexpected bytes after HEVC parameter-set trailing bits");
    }

    unsigned position() const { return position_; }
    bool has_more_bytes() const { return next_ != end_; }

    const std::byte *slice_payload()
    {
        if (!read(1))
            throw std::invalid_argument("missing HEVC slice alignment bit");
        while (position() % 8)
            if (read(1))
                throw std::invalid_argument("invalid HEVC slice alignment padding");
        if (!has_more_bytes())
            throw std::invalid_argument("missing HEVC slice payload");
        return next_;
    }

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
// this parser.
void parse_lists(RbspReader &bits, HevcSlice &slice, const HevcListSyntax &syntax)
{
    if (syntax.sao)
        bits.read(2); // slice_sao_luma_flag and slice_sao_chroma_flag
    const bool bipredictive = slice.type == HevcSliceType::b;
    slice.active = syntax.default_active;
    if (bits.read(1)) {
        slice.active[0] = 1 + bits.ue(14);
        if (bipredictive)
            slice.active[1] = 1 + bits.ue(14);
    }

    const auto used = [](const auto &ref) { return ref.used; };
    const auto temporal = std::count_if(slice.short_term.begin(), slice.short_term.end(), used) +
                          std::count_if(slice.long_term.begin(), slice.long_term.end(), used);
    const auto total = static_cast<unsigned>(temporal) + unsigned(slice.inter_layer_prediction);
    if (!total)
        throw std::invalid_argument("HEVC predictive slice has no active reference pictures");
    const auto width = bit_width(total - 1);
    for (unsigned list = 0; list < (bipredictive ? 2U : 1U); ++list) {
        if (!slice.active[list] || slice.active[list] > 15)
            throw std::invalid_argument("invalid HEVC active reference list extent");
        if (total == 1 || !syntax.list_modification || !bits.read(1))
            continue;
        for (unsigned n = 0; n < slice.active[list]; ++n) {
            const auto index = bits.read(width);
            if (index >= total)
                throw std::invalid_argument("HEVC reference list index exceeds NumPicTotalCurr");
            slice.list_entries[list].push_back(index);
        }
    }
}

std::vector<HevcLongRef> order_sps_long_refs(
    const std::vector<HevcLongRef> &available, const std::vector<std::optional<std::int64_t>> &bases,
    unsigned max_lsb, const std::vector<std::optional<int>> &active_order)
{
    if (available.size() > bases.size())
        throw std::invalid_argument("HEVC SPS long-term set exceeds selected entries");

    // At most fifteen candidates. Cache a failed state by SPS position
    // and remaining references. The active-list position depends only
    // on which active references have already been assigned.
    const unsigned combinations = 1U << available.size();
    std::vector<bool> failed(bases.size() * combinations);
    std::vector<HevcLongRef> ordered;
    ordered.reserve(available.size());
    const auto assign = [&](const auto &self, unsigned slot, unsigned remaining,
                            unsigned count, unsigned active) -> bool {
        if (!remaining)
            return true;
        if (count > bases.size() - slot)
            return false;
        const auto state = slot * combinations + remaining;
        if (failed[state])
            return false;

        const auto base = bases[slot];
        for (unsigned i = 0; i < available.size(); ++i) {
            const unsigned bit = 1U << i;
            if (!(remaining & bit))
                continue;
            const auto &ref = available[i];
            if (base && (ref.poc < *base || ref.poc >= *base + max_lsb))
                continue;
            if (ref.used && !active_order.empty() && active_order[active] &&
                *active_order[active] != ref.poc)
                continue;

            ordered.push_back(ref);
            if (self(self, slot + 1, remaining & ~bit, count - 1, active + ref.used))
                return true;
            ordered.pop_back();
        }
        // VA may omit an unneeded SPS picture from its retained DPB.
        if (self(self, slot + 1, remaining, count, active))
            return true;
        failed[state] = true;
        return false;
    };
    if (!assign(assign, 0, combinations - 1, available.size(), 0))
        throw std::invalid_argument("HEVC SPS long-term references disagree with slice order or POC cycles");
    return ordered;
}

void parse_long_refs(RbspReader &bits, const HevcRpsSyntax &rps, unsigned poc_bits, HevcSlice &slice)
{
    const auto sps_count = *rps.long_term_sps_count;
    if (sps_count > 32 || rps.long_term_dpb.size() > 15)
        throw std::invalid_argument("invalid HEVC long-term reference set extent");
    const auto from_sps = sps_count ? bits.ue(std::min(sps_count, 15U)) : 0;
    const auto inline_count = bits.ue(15 - from_sps);
    const auto max_lsb = 1U << poc_bits;
    const auto lsb_mask = max_lsb - 1;
    const auto poc_base = std::int64_t(rps.current_poc) - (static_cast<unsigned>(rps.current_poc) & lsb_mask);
    auto available = rps.long_term_dpb;
    std::vector<HevcLongRef> in_slice;
    std::vector<std::optional<std::int64_t>> sps_bases;
    std::int64_t cycle = 0;
    for (unsigned i = 0; i < from_sps + inline_count; ++i) {
        const bool sps_entry = i < from_sps;
        if (sps_entry && bits.read(bit_width(sps_count - 1)) >= sps_count)
            throw std::invalid_argument("HEVC long-term index exceeds SPS count");
        const auto lsb = sps_entry ? 0 : bits.read(poc_bits);
        const bool used = !sps_entry && bits.read(1);
        const bool have_msb = bits.read(1);
        if (i == from_sps)
            cycle = 0;
        if (have_msb)
            cycle += bits.ue(32767);
        const auto base = poc_base - cycle * max_lsb;
        if (sps_entry) {
            sps_bases.push_back(have_msb ? std::optional{base} : std::nullopt);
            continue;
        }

        const auto matches = [&](const auto &ref) {
            if ((static_cast<unsigned>(ref.poc) & lsb_mask) != lsb)
                return false;
            return !have_msb || ref.poc == base + lsb;
        };
        const auto ref = std::find_if(available.begin(), available.end(), matches);
        if (ref == available.end()) {
            if (used)
                throw std::invalid_argument("active HEVC long-term reference unavailable");
            continue;
        }
        if (ref->used != used || std::find_if(ref + 1, available.end(), matches) != available.end())
            throw std::invalid_argument("HEVC long-term reference is ambiguous or has the wrong category");
        in_slice.push_back(*ref);
        available.erase(ref);
    }

    // The VA DPB supplies the set of SPS references after excluding
    // inline entries. Reconcile the position-specific POC cycles with
    // any active base-list positions observed in the effective VA lists.
    slice.active_sps_long_term = std::count_if(available.begin(), available.end(),
                                               [](const auto &ref) { return ref.used; });
    if (!rps.active_sps_long_term_order.empty() &&
        rps.active_sps_long_term_order.size() != slice.active_sps_long_term)
        throw std::invalid_argument("HEVC SPS long-term reference order has the wrong extent");
    slice.long_term = order_sps_long_refs(available, sps_bases, max_lsb, rps.active_sps_long_term_order);
    slice.long_term.insert(slice.long_term.end(), in_slice.begin(), in_slice.end());
}

void parse_temporal_refs(RbspReader &bits, const HevcRpsSyntax &rps, unsigned poc_bits, HevcSlice &slice, bool multilayer)
{
    if (rps.sps_count > 64 || rps.resolved.size() > 15)
        throw std::invalid_argument("invalid HEVC short-term reference set extent");
    const bool from_sps = bits.read(1);
    const auto rps_start = bits.position();
    if (from_sps) {
        if (!rps.sps_count || (rps.resolved.empty() && slice.type != HevcSliceType::i && !multilayer) ||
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
            (rps.resolved.empty() && slice.type != HevcSliceType::i && !multilayer))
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
    if (rps.long_term_sps_count)
        parse_long_refs(bits, rps, poc_bits, slice);
}

HevcSlice parse_slice(const std::byte *begin, const std::byte *end, const HevcRpsSyntax &rps,
                      unsigned extra_header_bits, unsigned ctb_count, unsigned poc_bits,
                      bool dependent_segments, const HevcSlice *parent, const HevcListSyntax *list_syntax,
                      const HevcLayerSyntax *layer)
{
    if (end - begin < 8 || !std::equal(start.begin(), start.end(), begin) ||
        std::search(begin + 6, end, another_nal.begin(), another_nal.end()) != end)
        throw std::invalid_argument("expected a single HEVC Annex B slice");

    const auto header = std::to_integer<unsigned>(begin[4]);
    const auto second = std::to_integer<unsigned>(begin[5]);
    const auto layer_id = ((header & 1) << 5) | (second >> 3);
    if ((header & 0x80) || (second & 7) != 1 || layer_id != (layer ? layer->layer_id : 0))
        throw std::invalid_argument("HEVC NAL has an unexpected layer or temporal ID");
    const auto nal = (header >> 1) & 63;
    const bool idr = nal == 19 || nal == 20;
    const bool cra = nal == 21;
    if (!idr && !cra && nal > 9)
        throw std::invalid_argument("unsupported HEVC slice NAL type");
    RbspReader bits(begin + 6, end);
    const bool first_segment = bits.read(1);
    if (idr || cra)
        bits.read(1); // no_output_of_prior_pics_flag
    const auto expected_pps = layer ? layer->pps_id : 0;
    if (bits.ue(63) != expected_pps)
        throw std::invalid_argument("HEVC slice has an unexpected PPS ID");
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
    if ((type == HevcSliceType::i) != (idr || cra) &&
        !(layer && (idr || cra) && type == HevcSliceType::p))
        throw std::invalid_argument("HEVC slice type contradicts the NAL type");
    if (layer && layer->output_flag_present)
        bits.read(1);

    HevcSlice slice{type, idr, cra, idr || cra || bool(nal & 1), false, 0, 0, address, nal, {}, {}, {}, {}};
    if (idr && !layer) {
        if (rps.inline_bits.value_or(0))
            throw std::invalid_argument("HEVC IDR has unexpected inline reference syntax");
        if (!bits.has_more_bytes())
            throw std::invalid_argument("HEVC IDR has no slice data");
        return slice;
    }

    const auto start_bit = bits.position();
    if (!idr || (layer && !layer->poc_lsb_absent))
        slice.poc_lsb = bits.read(poc_bits);
    if (!idr)
        parse_temporal_refs(bits, rps, poc_bits, slice, layer != nullptr);
    slice.skip_bits = bits.position() - start_bit;
    const auto used = [](const auto &ref) { return ref.used; };
    if (cra && (std::any_of(slice.short_term.begin(), slice.short_term.end(), used) ||
                std::any_of(slice.long_term.begin(), slice.long_term.end(), used)))
        throw std::invalid_argument("HEVC CRA lists an active reference");
    const bool predictive = type != HevcSliceType::i;
    if (!idr && list_syntax && list_syntax->temporal_mvp && (predictive || layer))
        bits.read(1); // slice_temporal_mvp_enabled_flag
    if (layer) {
        slice.inter_layer_prediction = layer->default_ref_layers_active || bits.read(1);
        if ((idr || cra) && predictive && !slice.inter_layer_prediction)
            throw std::invalid_argument("HEVC dependent IRAP has no inter-layer reference");
    }
    if (list_syntax && predictive)
        parse_lists(bits, slice, *list_syntax);
    if (!bits.has_more_bytes())
        throw std::invalid_argument("HEVC predictive picture has no slice data");
    return slice;
}

struct HevcProfileLevel {
    unsigned profile, level;
};

HevcProfileLevel read_profile_level(RbspReader &bits)
{
    bits.expect(3, 0); // General profile space and Main tier.
    const auto profile = bits.read(5);
    if (profile != 1 && profile != 2)
        throw std::invalid_argument("expected packed HEVC Main or Main10");
    bits.read(32); // Profile compatibility flags.
    bits.read(16);
    bits.read(32); // Source and profile constraint flags.
    return {profile, bits.read(8)};
}

void read_cqp_dpb(RbspReader &bits)
{
    bits.read(1); // With one sublayer, ordering is always present for layer 0.
    if (bits.ue(1) != 1)
        throw std::invalid_argument("packed HEVC CQP requires two decoded picture slots");
    bits.ue(0); // No reordered pictures.
    bits.ue(65535); // Maximum latency increase.
}

HevcProfileLevel read_cqp_vps(RbspReader &bits)
{
    bits.expect(16, 0x0c01); // VPS 0, internal/available base layer, one layer, nesting.
    bits.expect(16, 0xffff);
    const auto profile = read_profile_level(bits);
    read_cqp_dpb(bits);
    bits.expect(6, 0);
    bits.ue(0); // vps_num_layer_sets_minus1
    if (bits.read(1)) {
        const auto tick = bits.read(32);
        const auto scale = bits.read(32);
        if (!tick || !scale)
            throw std::invalid_argument("invalid packed HEVC VPS timing");
        if (bits.read(1))
            bits.ue(65535);
        bits.ue(0); // No VPS HRD parameters.
    }
    bits.expect(1, 0); // No VPS extension.
    bits.end();
    return profile;
}

void read_cqp_vui(RbspReader &bits)
{
    if (bits.read(1)) {
        const auto aspect = bits.read(8);
        if (aspect == 255)
            bits.read(32);
        else if (aspect > 16)
            throw std::invalid_argument("reserved packed HEVC aspect ratio");
    }
    if (bits.read(1))
        bits.read(1); // Overscan.
    if (bits.read(1)) {
        bits.read(4); // Video format and range.
        if (bits.read(1))
            bits.read(24); // Colour description.
    }
    if (bits.read(1)) {
        bits.ue(5); // Chroma sample locations.
        bits.ue(5);
    }
    bits.read(1); // Neutral chroma.
    bits.expect(3, 0); // Progressive, no frame-field info or default display window.
    if (bits.read(1)) {
        const auto tick = bits.read(32);
        const auto scale = bits.read(32);
        if (!tick || !scale)
            throw std::invalid_argument("invalid packed HEVC VUI timing");
        if (bits.read(1))
            bits.ue(65535);
        bits.expect(1, 0); // No VUI HRD.
    }
    if (bits.read(1)) {
        bits.read(3);
        bits.ue(4095); // Min spatial segmentation.
        bits.ue(16);   // Max bytes per picture denominator.
        bits.ue(16);   // Max bits per minimum CU denominator.
        bits.ue(16);
        bits.ue(16);   // Horizontal and vertical motion-vector lengths.
    }
}

void read_cqp_sps(RbspReader &bits, HevcProfileLevel vps, HevcCqpClientHeaders &sets)
{
    bits.expect(8, 1); // VPS 0 and one temporal sublayer with nesting.
    const auto profile = read_profile_level(bits);
    if (profile.profile != vps.profile || profile.level != vps.level)
        throw std::invalid_argument("packed HEVC VPS and SPS profile-level disagree");
    sets.level = profile.level;
    bits.ue(0); // SPS 0.
    if (bits.ue(3) != 1)
        throw std::invalid_argument("packed HEVC encoder requires 4:2:0");
    sets.width = bits.ue(4096);
    sets.height = bits.ue(2176);
    if (!sets.width || !sets.height || sets.width % 32 || sets.height % 32)
        throw std::invalid_argument("packed HEVC SPS must describe the full CTU grid");
    sets.visible_width = sets.width;
    sets.visible_height = sets.height;
    if (bits.read(1)) {
        bits.ue(0); // Left.
        sets.visible_width -= 2 * bits.ue((sets.width - 1) / 2);
        bits.ue(0); // Top.
        sets.visible_height -= 2 * bits.ue((sets.height - 1) / 2);
    }
    sets.depth = 8 + bits.ue(2);
    if (bits.ue(2) != sets.depth - 8 || sets.depth != (profile.profile == 2 ? 10U : 8U))
        throw std::invalid_argument("packed HEVC profile and bit depth disagree");
    sets.poc_bits = 4 + bits.ue(12);
    if (sets.poc_bits < 8)
        throw std::invalid_argument("packed HEVC POC is shorter than the native POC");
    read_cqp_dpb(bits);
    if (bits.ue(3) != 1 || bits.ue(3) != 1 ||
        bits.ue(3) != 0 || bits.ue(3) != 3 || bits.ue(3) != 3 || bits.ue(3) != 3)
        throw std::invalid_argument("packed HEVC CU or transform sizes differ from the encoder");
    bits.expect(4, 6); // AMP and SAO enabled, scaling list and PCM disabled.
    bits.ue(0); // No SPS short-term RPS.
    bits.expect(3, 0); // No long-term refs, temporal MVP or strong intra smoothing.
    if (bits.read(1))
        read_cqp_vui(bits);
    bits.expect(1, 0); // No SPS extension.
    bits.end();
}

int read_cqp_pps(RbspReader &bits)
{
    bits.ue(0);
    bits.ue(0); // PPS and SPS IDs.
    bits.expect(7, 0); // Independent slices, inferred output flag, no sign hiding or CABAC init.
    bits.ue(0);
    bits.ue(0); // One default L0/L1 reference.
    const int initial_qp = 26 + bits.se(52);
    if (initial_qp > 51)
        throw std::invalid_argument("packed HEVC initial QP exceeds 51");
    bits.expect(3, 2); // Transform skip; no constrained intra or CU QP deltas.
    bits.ue(0);
    bits.ue(0); // Zero signed chroma QP offsets.
    bits.expect(7, 1); // Loop filter across slices, all other tools off.
    if (bits.read(1)) {
        bits.expect(2, 0); // Deblocking enabled without slice override.
        bits.ue(0);
        bits.ue(0); // Zero beta/tc offsets.
    }
    bits.expect(2, 0); // No scaling list or list modification.
    bits.ue(0); // Parallel merge level.
    bits.expect(2, 0); // No slice-header or PPS extension.
    bits.end();
    return initial_qp;
}

}  // namespace

HevcSlice parse_hevc_slice(const std::vector<std::byte> &annex_b, const HevcRpsSyntax &rps, unsigned extra_header_bits)
{
    if (annex_b.size() < 8 || annex_b.size() > hevc_max_access_unit_bytes)
        throw std::invalid_argument("invalid HEVC slice extent");
    return parse_slice(annex_b.data(), annex_b.data() + annex_b.size(), rps,
                       extra_header_bits, 1, 8, false, nullptr, nullptr, nullptr);
}

HevcCqpClientHeaders parse_hevc_cqp_client_headers(const std::vector<std::byte> &annex_b,
                                                   HevcPackedPrefix *prefix)
{
    if (annex_b.size() > 8192)
        throw std::invalid_argument("packed HEVC sequence exceeds limit");
    auto marker = std::search(annex_b.begin(), annex_b.end(), another_nal.begin(), another_nal.end());
    if (!std::all_of(annex_b.begin(), marker, [](std::byte value) { return value == std::byte{0}; }))
        throw std::invalid_argument("packed HEVC sequence lacks Annex B start code");
    auto sequence_begin = annex_b.begin();
    HevcPackedPrefix aud;
    if (annex_b.end() - marker > 5 && marker[3] == std::byte{70}) {
        if (!prefix)
            throw std::invalid_argument("packed HEVC sequence AUD has no picture");
        marker = std::search(marker + another_nal.size(), annex_b.end(), another_nal.begin(), another_nal.end());
        sequence_begin = marker;
        if (sequence_begin != annex_b.end() && sequence_begin[-1] == std::byte{0})
            --sequence_begin;
        aud = HevcPackedPrefix::parse(std::vector<std::byte>(annex_b.begin(), sequence_begin), true);
    }
    HevcProfileLevel vps{};
    HevcCqpClientHeaders sets;
    for (unsigned kind = 32; kind <= 34; ++kind) {
        if (marker == annex_b.end())
            throw std::invalid_argument("missing packed HEVC VPS/SPS/PPS");
        const auto nal = marker + another_nal.size();
        marker = std::search(nal, annex_b.end(), another_nal.begin(), another_nal.end());
        auto end = marker;
        while (end != nal && end[-1] == std::byte{0})
            --end;
        if (end - nal < 3 || nal[0] != static_cast<std::byte>(kind << 1) || nal[1] != std::byte{1})
            throw std::invalid_argument("expected one base-layer packed HEVC VPS/SPS/PPS in order");
        RbspReader bits(&nal[2], &end[-1] + 1);
        if (kind == 32)
            vps = read_cqp_vps(bits);
        else if (kind == 33)
            read_cqp_sps(bits, vps, sets);
        else
            sets.initial_qp = read_cqp_pps(bits);
    }
    if (marker != annex_b.end())
        throw std::invalid_argument("extra NAL in packed HEVC sequence");
    sets.annex_b.assign(sequence_begin, annex_b.end());
    if (prefix)
        prefix->append(std::move(aud));
    return sets;
}

void append_translated_hevc_cqp_slice(std::vector<std::byte> &output, const std::byte *begin, std::size_t size,
                                      unsigned client_poc_bits, int client_initial_qp)
{
    if (size < 7 || client_poc_bits < 8 || client_poc_bits > 16 ||
        client_initial_qp < 0 || client_initial_qp > 51)
        throw std::invalid_argument("invalid HEVC CQP slice or client parameters");
    const auto *end = begin + size;
    const auto *nal = begin + (std::equal(start.begin(), start.end(), begin) ? 4 : 3);
    if ((nal == begin + 3 && !std::equal(another_nal.begin(), another_nal.end(), begin)) ||
        nal[1] != std::byte{1} || std::search(nal + 2, end, another_nal.begin(), another_nal.end()) != end)
        throw std::invalid_argument("expected one base-layer HEVC Annex B slice");
    const unsigned header = std::to_integer<unsigned>(nal[0]);
    const bool idr = header == (19U << 1);
    if (!idr && header != (1U << 1))
        throw std::invalid_argument("expected a native CQP IDR or P slice");

    RbspReader in(nal + 2, end);
    Rbsp out;
    if (!in.read(1))
        throw std::invalid_argument("expected the first slice of the picture");
    out.bit(true);
    if (idr)
        out.bit(in.read(1)); // no_output_of_prior_pics_flag
    in.ue(0);
    out.ue(0);
    const unsigned type = in.ue(2);
    if (type != (idr ? 2U : 1U))
        throw std::invalid_argument("native CQP slice type contradicts its NAL");
    out.ue(type);
    if (!idr) {
        out.bits(in.read(8), client_poc_bits);
        if (!in.read(1))
            throw std::invalid_argument("native CQP P slice did not select its SPS reference");
        out.bit(false); // Inline RPS with one used POC -1.
        out.ue(1);
        out.ue(0);
        out.ue(0);
        out.bit(true);
    }

    out.bits(in.read(2), 2); // Luma and chroma SAO flags.
    if (!idr) {
        if (in.read(1))
            throw std::invalid_argument("native CQP P slice overrides its single default reference");
        out.bit(false);
        out.ue(in.ue(4)); // five_minus_max_num_merge_cand
    }
    const unsigned encoded_delta = in.ue(52);
    const int source_delta = encoded_delta & 1 ? int((encoded_delta + 1) / 2) : -int(encoded_delta / 2);
    const int source_qp = 26 + source_delta;
    if (source_qp > 51)
        throw std::invalid_argument("native CQP slice QP exceeds 51");
    out.se(source_qp - client_initial_qp);
    out.bit(in.read(1)); // slice_loop_filter_across_slices_enabled_flag
    const auto *payload = in.slice_payload();

    // The alignment byte is nonzero, so emulation-prevention state restarts
    // before the CABAC payload in both the source and the rewritten slice.
    output.reserve(output.size() + size + 16);
    out.finish(output, {header, 1});
    output.insert(output.end(), payload, end);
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
                                            const HevcListSyntax *list_syntax, const HevcLayerSyntax *layer)
{
    if (layer && (!list_syntax || !layer->layer_id || layer->layer_id > 63 || layer->pps_id > 63))
        throw std::invalid_argument("invalid HEVC enhancement-layer syntax");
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
                                 dependent_segments, parent, list_syntax, layer);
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
                slice.active_sps_long_term != first.active_sps_long_term ||
                slice.inter_layer_prediction != first.inter_layer_prediction ||
                !std::equal(first.short_term.begin(), first.short_term.end(), slice.short_term.begin(),
                            slice.short_term.end(), same_ref) ||
                !std::equal(first.long_term.begin(), first.long_term.end(), slice.long_term.begin(),
                            slice.long_term.end(), [](const auto &a, const auto &b) {
                                return a.poc == b.poc && a.used == b.used;
                            }))
                throw std::invalid_argument("HEVC slices disagree on picture, reference set or order");
        }
        slices.push_back(std::move(slice));
        begin = next;
    }
    return slices;
}

}  // namespace tegra

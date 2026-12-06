#include "vp9_probability.hpp"
#include "vpx_bool.hpp"
#include "vp9_header.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace tegra {
namespace {
namespace defaults {
#include "vp9_default_probabilities.inc"
}

// Byte offsets of the C5B0 VP9 entropy structure. Values in each logical
// row are ordered as in the VP9 specification. Ninth mode probabilities
// and coefficient row padding occupy the separate locations below.
constexpr unsigned key_y_extra = 800, key_uv = 928, key_uv_extra = 1008;
constexpr unsigned inter_mode = 1024, intra_inter = 1052;
constexpr unsigned inter_uv = 1056, tx8 = 1136, tx16 = 1138, tx32 = 1142;
constexpr unsigned inter_y_extra = 1148, inter_y = 1152;
constexpr unsigned key_partition = 1184, inter_partition = 1248, inter_uv_extra = 1312;
constexpr unsigned interp_filter = 1322, compound_inter = 1330, skip = 1335;
constexpr unsigned motion = 1339, single_ref = 1408, compound_ref = 1418;
constexpr unsigned coefficients = 1440, coefficient_bank_bytes = 576;

template<std::size_t N>
void copy(Vp9ProbabilityTable &table, unsigned offset, const std::array<unsigned char, N> &from)
{
    for (unsigned i = 0; i < N; ++i)
        table[offset + i] = static_cast<std::byte>(from[i]);
}

template<std::size_t N>
void split_modes(Vp9ProbabilityTable &table, unsigned main, unsigned extra,
                 const std::array<unsigned char, N> &from)
{
    static_assert(N % 9 == 0);
    for (unsigned row = 0; row < N / 9; ++row) {
        for (unsigned i = 0; i < 8; ++i)
            table[main + row * 8 + i] = static_cast<std::byte>(from[row * 9 + i]);
        table[extra + row] = static_cast<std::byte>(from[row * 9 + 8]);
    }
}

template<std::size_t N>
void padded_rows(Vp9ProbabilityTable &table, unsigned offset, const std::array<unsigned char, N> &from)
{
    static_assert(N % 3 == 0);
    for (unsigned i = 0; i < N; ++i)
        table[offset + (i / 3) * 4 + i % 3] = static_cast<std::byte>(from[i]);
}

void pack_motion(Vp9ProbabilityTable &table)
{
    auto out = motion;
    const auto take = [&](unsigned start, unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            table[out++] = static_cast<std::byte>(defaults::motion[start + i]);
    };
    take(0, 3); // Joint probabilities.
    // Reorganize the standard component-major motion table by syntax field.
    for (const auto &field : {std::pair{0U, 1U}, {11U, 1U}, {28U, 3U}, {31U, 1U},
                            {32U, 1U}, {1U, 10U}, {22U, 6U}, {12U, 10U}}) {
        take(3 + field.first, field.second);
        take(36 + field.first, field.second);
    }
}

unsigned subexp(VpxBoolDecoder &bits)
{
    if (!bits.read())
        return bits.literal(4);
    if (!bits.read())
        return 16 + bits.literal(4);
    if (!bits.read())
        return 32 + bits.literal(5);
    const auto value = bits.literal(7);
    return value < 65 ? value + 64 : 2 * value - 1 + bits.read();
}

constexpr std::array<unsigned, 255> inverse_table()
{
    std::array<unsigned, 255> out{};
    unsigned pos = 0;
    for (unsigned value = 7; value <= 254; value += 13)
        out[pos++] = value;
    for (unsigned value = 1; value <= 253; ++value)
        if (value < 7 || (value - 7) % 13)
            out[pos++] = value;
    out[pos] = 253;
    return out;
}

unsigned recenter(unsigned value, unsigned center)
{
    if (value > 2 * center)
        return value;
    if (value & 1)
        return center - (value + 1) / 2;
    return center + value / 2;
}

void update(VpxBoolDecoder &bits, std::byte &probability)
{
    if (!bits.read(252))
        return;
    constexpr auto inverse = inverse_table();
    const auto value = inverse[subexp(bits)];
    const auto center = std::to_integer<unsigned>(probability) - 1;
    probability = static_cast<std::byte>(2 * center <= 255
        ? 1 + recenter(value, center) : 255 - recenter(value, 254 - center));
}

unsigned coefficient_row(unsigned plane, unsigned ref, unsigned band, unsigned context)
{
    return (((plane * 2 + ref) * 6 + band) * 6 + context) * 4;
}

// A coefficient row has three probabilities followed by hardware padding.
template<class Visit>
void visit_coefficients(unsigned tx, Visit visit)
{
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned ref = 0; ref < 2; ++ref)
            for (unsigned band = 0; band < 6; ++band)
                for (unsigned context = 0; context < (band ? 6U : 3U); ++context) {
                    const auto offset = coefficients + tx * coefficient_bank_bytes +
                                        coefficient_row(plane, ref, band, context);
                    for (unsigned node = 0; node < 3; ++node)
                        visit(offset + node);
                }
}

constexpr std::array coefficient_defaults{defaults::coeff_4, defaults::coeff_8,
                                           defaults::coeff_16, defaults::coeff_32};

Vp9ProbabilityTable build_default_context()
{
    Vp9ProbabilityTable table{};
    split_modes(table, 0, key_y_extra, defaults::key_y_mode);
    split_modes(table, key_uv, key_uv_extra, defaults::key_uv_mode);
    split_modes(table, inter_uv, inter_uv_extra, defaults::inter_uv_mode);
    split_modes(table, inter_y, inter_y_extra, defaults::inter_y_mode);
    padded_rows(table, key_partition, defaults::key_partitions);
    padded_rows(table, inter_partition, defaults::inter_partitions);
    padded_rows(table, inter_mode, defaults::inter_mode);
    copy(table, intra_inter, defaults::intra_inter);
    copy(table, interp_filter, defaults::interpolation);
    copy(table, compound_inter, defaults::compound_inter);
    copy(table, single_ref, defaults::single_reference);
    copy(table, compound_ref, defaults::compound_reference);
    pack_motion(table);
    copy(table, skip, defaults::skip);
    // libvpx lists transform defaults in decreasing transform size.
    for (const auto field : {std::array{tx8, 10U, 2U}, {tx16, 6U, 4U}, {tx32, 0U, 6U}})
        for (unsigned i = 0; i < field[2]; ++i)
            table[field[0] + i] = static_cast<std::byte>(defaults::transform[field[1] + i]);
    for (unsigned tx = 0; tx < coefficient_defaults.size(); ++tx) {
        unsigned i = 0;
        visit_coefficients(tx, [&](unsigned offset) {
            table[offset] = static_cast<std::byte>(coefficient_defaults[tx][i++]);
        });
    }
    return table;
}

const Vp9ProbabilityTable &default_context()
{
    static const auto table = build_default_context();
    return table;
}

void update_motion(VpxBoolDecoder &bits, Vp9ProbabilityTable &table, bool high_precision)
{
    const auto visit = [&](unsigned start, unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            if (bits.read(252))
                table[start + i] = static_cast<std::byte>((bits.literal(7) << 1) | 1);
    };
    // The bitstream groups fields by component while the firmware groups
    // components by field. Motion updates carry odd literals.
    visit(motion, 3);
    for (unsigned component = 0; component < 2; ++component) {
        visit(1342 + component, 1);       // Sign.
        visit(1356 + 10 * component, 10); // Classes.
        visit(1344 + component, 1);       // Class zero.
        visit(1388 + 10 * component, 10); // Offset bits.
    }
    for (unsigned component = 0; component < 2; ++component) {
        visit(1376 + 6 * component, 6); // Class zero fractional subsets.
        visit(1346 + 3 * component, 3); // Fractional position.
    }
    if (high_precision)
        for (unsigned component = 0; component < 2; ++component) {
            visit(1352 + component, 1);
            visit(1354 + component, 1);
        }
}

void update_inter(VpxBoolDecoder &bits, const Vp9Frame &frame, Vp9ForwardProbabilities &result)
{
    auto &table = result.table;
    const auto visit = [&](unsigned start, unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            update(bits, table[start + i]);
    };
    for (unsigned row = 0; row < 7; ++row)
        visit(inter_mode + 4 * row, 3);
    if (frame.interpolation_filter == 4)
        visit(interp_filter, 8);
    visit(intra_inter, 4);

    const auto &bias = frame.sign_bias;
    const bool compound_allowed = bias[0] != bias[1] || bias[0] != bias[2];
    if (compound_allowed) {
        if (bits.read())
            result.reference_mode = bits.read() ? Vp9ReferenceMode::select : Vp9ReferenceMode::compound;
        if (bias[0] == bias[1]) {
            result.fixed_reference = 3;
            result.variable_references = {1, 2};
        } else if (bias[0] == bias[2]) {
            result.fixed_reference = 2;
            result.variable_references = {1, 3};
        } else {
            result.fixed_reference = 1;
            result.variable_references = {2, 3};
        }
    }
    if (result.reference_mode == Vp9ReferenceMode::select)
        visit(compound_inter, 5);
    if (result.reference_mode != Vp9ReferenceMode::compound)
        visit(single_ref, 10);
    if (result.reference_mode != Vp9ReferenceMode::single)
        visit(compound_ref, 5);
    for (unsigned row = 0; row < 4; ++row) {
        visit(inter_y + 8 * row, 8);
        visit(inter_y_extra + row, 1);
    }
    for (unsigned row = 0; row < 16; ++row)
        visit(inter_partition + 4 * row, 3);
    update_motion(bits, table, frame.high_precision_mv);
}

// Offsets in 32-bit words in the C5B0 post-decode counter table.
namespace count_word {
constexpr unsigned inter_modes = 0, y_modes = 42, uv_modes = 82, partitions = 182;
constexpr unsigned filters = 246, is_inter = 258, compound = 266, single_reference = 276;
constexpr unsigned compound_reference = 296, transform32 = 306, transform16 = 314, transform8 = 320;
constexpr unsigned skip = 324, mv_joints = 330, mv_sign = 334, mv_classes = 338, mv_class0 = 360;
constexpr unsigned mv_bits = 364, mv_class0_fractional = 404, mv_fractional = 420;
constexpr unsigned mv_class0_hp = 428, mv_hp = 432, coefficients = 436, end_of_block = 2740;
}
static_assert((count_word::end_of_block + 4 * 144) * 4 == Vp9EntropyCounts{}.size());

std::uint64_t count(const Vp9EntropyCounts &counts, unsigned word)
{
    std::uint32_t value = 0;
    for (unsigned byte = 0; byte < 4; ++byte)
        value |= std::to_integer<std::uint32_t>(counts[4 * word + byte]) << (byte * 8);
    return value;
}

std::byte merge(std::byte probability, std::uint64_t left, std::uint64_t right,
                unsigned saturation, unsigned max_factor)
{
    const auto total = left + right;
    if (!total)
        return probability;
    const auto observed = std::clamp((256 * left + total / 2) / total, std::uint64_t{1}, std::uint64_t{255});
    const auto factor = max_factor * std::min<std::uint64_t>(total, saturation) / saturation;
    const auto prior = std::to_integer<unsigned>(probability);
    return static_cast<std::byte>((prior * (256 - factor) + observed * factor + 128) / 256);
}

void adapt_coefficients(Vp9ProbabilityTable &table, const Vp9ProbabilityTable &base,
                        const Vp9EntropyCounts &counts, unsigned factor)
{
    for (unsigned tx = 0; tx < coefficient_defaults.size(); ++tx)
        for (unsigned plane = 0; plane < 2; ++plane)
            for (unsigned ref = 0; ref < 2; ++ref)
                for (unsigned band = 0; band < 6; ++band)
                    for (unsigned context = 0; context < (band ? 6U : 3U); ++context) {
                        const auto row = tx * coefficient_bank_bytes +
                                         coefficient_row(plane, ref, band, context);
                        const auto zeros = count(counts, count_word::coefficients + row);
                        const auto ones = count(counts, count_word::coefficients + row + 1);
                        const auto larger = count(counts, count_word::coefficients + row + 2);
                        const auto ends = count(counts, count_word::coefficients + row + 3);
                        const auto tested_end = count(counts, count_word::end_of_block + row / 4);
                        if (ends > tested_end)
                            throw std::runtime_error("inconsistent NVDEC VP9 coefficient counters");
                        const auto offset = coefficients + row;
                        table[offset] = merge(base[offset], ends, tested_end - ends, 24, factor);
                        table[offset + 1] = merge(base[offset + 1], zeros, ones + larger, 24, factor);
                        table[offset + 2] = merge(base[offset + 2], ones, larger, 24, factor);
                    }
}

// Each pair identifies the leaves under the left and right edges of a
// VP9 binary tree node. Linear trees select one symbol at each node.
using Branch = std::array<unsigned, 2>;
constexpr std::array intra_tree{
    Branch{0x001, 0x3fe}, Branch{0x200, 0x1fe}, Branch{0x002, 0x1fc},
    Branch{0x034, 0x1c8}, Branch{0x004, 0x030}, Branch{0x010, 0x020},
    Branch{0x008, 0x1c0}, Branch{0x100, 0x0c0}, Branch{0x040, 0x080}};
constexpr std::array mv_classes_tree{
    Branch{0x001, 0x7fe}, Branch{0x002, 0x7fc}, Branch{0x00c, 0x7f0}, Branch{0x004, 0x008},
    Branch{0x030, 0x7c0}, Branch{0x010, 0x020}, Branch{0x040, 0x780},
    Branch{0x180, 0x600}, Branch{0x080, 0x100}, Branch{0x200, 0x400}};

void adapt_modes(Vp9ProbabilityTable &table, const Vp9ProbabilityTable &base,
                 const Vp9ForwardProbabilities &forward, const Vp9Frame &frame,
                 const Vp9EntropyCounts &counts)
{
    const auto adapt = [&](unsigned offset, std::uint64_t left, std::uint64_t right) {
        table[offset] = merge(base[offset], left, right, 20, 128);
    };
    const auto pairs = [&](unsigned offset, unsigned word, unsigned size) {
        for (unsigned i = 0; i < size; ++i)
            adapt(offset + i, count(counts, word + 2 * i), count(counts, word + 2 * i + 1));
    };
    const auto chain = [&](unsigned offset, unsigned word, unsigned leaves) {
        std::uint64_t remaining = 0;
        for (unsigned leaf = 0; leaf < leaves; ++leaf)
            remaining += count(counts, word + leaf);
        for (unsigned leaf = 0; leaf + 1 < leaves; ++leaf) {
            const auto left = count(counts, word + leaf);
            remaining -= left;
            adapt(offset + leaf, left, remaining);
        }
    };
    const auto tree = [&](unsigned offset, unsigned extra, unsigned word, const auto &branches) {
        const auto sum = [&](unsigned mask) {
            std::uint64_t total = 0;
            for (unsigned leaf = 0; mask; ++leaf, mask >>= 1)
                if (mask & 1)
                    total += count(counts, word + leaf);
            return total;
        };
        for (unsigned node = 0; node < branches.size(); ++node)
            adapt(node == 8 && extra ? extra : offset + node,
                  sum(branches[node][0]), sum(branches[node][1]));
    };

    for (unsigned row = 0; row < 7; ++row)
        pairs(inter_mode + 4 * row, count_word::inter_modes + 6 * row, 3);
    for (unsigned row = 0; row < 4; ++row)
        tree(inter_y + 8 * row, inter_y_extra + row, count_word::y_modes + 10 * row, intra_tree);
    for (unsigned row = 0; row < 10; ++row)
        tree(inter_uv + 8 * row, inter_uv_extra + row, count_word::uv_modes + 10 * row, intra_tree);
    for (unsigned row = 0; row < 16; ++row)
        chain(inter_partition + 4 * row, count_word::partitions + 4 * row, 4);
    if (frame.interpolation_filter == 4)
        for (unsigned row = 0; row < 4; ++row)
            chain(interp_filter + 2 * row, count_word::filters + 3 * row, 3);
    pairs(intra_inter, count_word::is_inter, 4);
    pairs(compound_inter, count_word::compound, 5);
    if (forward.reference_mode != Vp9ReferenceMode::compound)
        pairs(single_ref, count_word::single_reference, 10);
    pairs(compound_ref, count_word::compound_reference, 5);
    if (frame.transform_mode == 4)
        for (unsigned row = 0; row < 2; ++row) {
            chain(tx8 + row, count_word::transform8 + 2 * row, 2);
            chain(tx16 + 2 * row, count_word::transform16 + 3 * row, 3);
            chain(tx32 + 3 * row, count_word::transform32 + 4 * row, 4);
        }
    pairs(skip, count_word::skip, 3);
    chain(motion, count_word::mv_joints, 4);
    for (unsigned c = 0; c < 2; ++c) {
        pairs(1342 + c, count_word::mv_sign + 2 * c, 1);
        tree(1356 + 10 * c, 0, count_word::mv_classes + 11 * c, mv_classes_tree);
        pairs(1344 + c, count_word::mv_class0 + 2 * c, 1);
        pairs(1388 + 10 * c, count_word::mv_bits + 20 * c, 10);
        for (unsigned dz = 0; dz < 2; ++dz)
            chain(1376 + 6 * c + 3 * dz, count_word::mv_class0_fractional + 8 * c + 4 * dz, 4);
        chain(1346 + 3 * c, count_word::mv_fractional + 4 * c, 4);
        if (frame.high_precision_mv) {
            pairs(1352 + c, count_word::mv_class0_hp + 2 * c, 1);
            pairs(1354 + c, count_word::mv_hp + 2 * c, 1);
        }
    }
}

bool reset_all(const Vp9Frame &frame)
{
    return frame.key || frame.error_resilient || (frame.intra_only && frame.reset_context == 3);
}

unsigned context_index(const Vp9Frame &frame)
{
    return frame.resets_past_state() ? 0 : frame.context;
}

bool reset_signalled_context(const Vp9Frame &frame)
{
    return frame.intra_only && frame.reset_context == 2;
}

Vp9ForwardProbabilities read_forward_header(const std::vector<std::byte> &packet, const Vp9Frame &frame,
                                             const Vp9ProbabilityTable &base)
{
    Vp9ForwardProbabilities result{base};
    auto &table = result.table;
    // Segment syntax persists across pictures independently of the selected
    // entropy context. Disabled segmentation does not use these fields.
    for (unsigned i = 0; i < frame.segment_tree.size(); ++i)
        table[903 + i] = static_cast<std::byte>(frame.segmented ? frame.segment_tree[i] : 0);
    for (unsigned i = 0; i < frame.segment_pred.size(); ++i)
        table[910 + i] = static_cast<std::byte>(frame.segmented ? frame.segment_pred[i] : 0);
    VpxBoolDecoder bits(packet, frame.header_bytes, frame.header_bytes + frame.compressed_bytes);
    bits.read(); // The parser validated the Boolean marker and transform mode.
    if (frame.quantizer || frame.y_dc || frame.uv_dc || frame.uv_ac) {
        const auto literal = bits.literal(2);
        if (literal == 3)
            bits.read();
    }
    if (frame.transform_mode == 4)
        for (unsigned i = tx8; i < tx32 + 6; ++i)
            update(bits, table[i]);
    for (unsigned tx = 0; tx <= std::min(3U, frame.transform_mode); ++tx)
        if (bits.read())
            visit_coefficients(tx, [&](unsigned offset) { update(bits, table[offset]); });
    for (unsigned i = 0; i < defaults::skip.size(); ++i)
        update(bits, table[skip + i]);
    if (!frame.is_intra())
        update_inter(bits, frame, result);
    bits.finish_vp9_header();
    return result;
}

}  // namespace

const Vp9ProbabilityTable &Vp9ForwardContexts::base_context(const Vp9Frame &frame) const
{
    const auto index = context_index(frame);
    const bool reset = reset_all(frame) || (reset_signalled_context(frame) && frame.context == index);
    if (reset || context_state_[index] == ContextState::defaults)
        return default_context();
    if (context_state_[index] == ContextState::unavailable)
        throw std::invalid_argument("VP9 picture requires an uninitialized entropy context");
    return contexts_[index];
}

Vp9ForwardProbabilities Vp9ForwardContexts::prepare(const std::vector<std::byte> &packet,
                                                    const Vp9Frame &frame) const
{
    return read_forward_header(packet, frame, base_context(frame));
}

void validate_vp9_forward_header(const std::vector<std::byte> &packet, const Vp9Frame &frame)
{
    // Probabilities affect the remapped values. The compressed header
    // uses fixed probabilities for deciding which values are present.
    read_forward_header(packet, frame, default_context());
}

void Vp9ForwardContexts::commit(const Vp9Frame &frame, const Vp9ForwardProbabilities &probabilities,
                                const Vp9EntropyCounts *counts)
{
    const auto index = context_index(frame);
    if (frame.refresh_context) {
        auto next = probabilities.table;
        if (!frame.frame_parallel) {
            if (!counts)
                throw std::invalid_argument("VP9 context refresh requires post-decode counters");
            // Merge into the pre-header context. Intra pictures adapt only
            // coefficients and retain their forward skip and transform values.
            const auto &base = base_context(frame);
            const auto factor = !frame.is_intra() && previous_key_ ? 128 : 112;
            adapt_coefficients(next, base, *counts, factor);
            if (!frame.is_intra())
                adapt_modes(next, base, probabilities, frame, *counts);
        }
        contexts_[index] = next;
    }
    if (reset_all(frame))
        context_state_.fill(ContextState::defaults);
    else if (reset_signalled_context(frame))
        context_state_[frame.context] = ContextState::defaults;
    if (frame.refresh_context)
        context_state_[index] = ContextState::saved;
    previous_key_ = frame.key;
}

Vp9ProbabilityTable vp9_keyframe_probabilities(const std::vector<std::byte> &packet)
{
    return Vp9ForwardContexts().prepare(packet, parse_vp9_keyframe(packet)).table;
}

Vp9ProbabilityTable vp9_xavier_encode_probabilities(bool key)
{
    auto table = default_context();
    // NVENC expects the active chroma and partition models in both slots.
    std::copy_n(table.begin() + (key ? key_uv : inter_uv), 80,
                table.begin() + (key ? inter_uv : key_uv));
    std::copy_n(table.begin() + (key ? key_uv_extra : inter_uv_extra), 10,
                table.begin() + (key ? inter_uv_extra : key_uv_extra));
    std::copy_n(table.begin() + (key ? key_partition : inter_partition), 64,
                table.begin() + (key ? inter_partition : key_partition));
    std::fill_n(table.begin() + 903, 10, std::byte{0xff}); // Segment tree and prediction probabilities.
    std::fill_n(table.begin() + compound_inter, 5, std::byte{});
    std::fill_n(table.begin() + compound_ref, 5, std::byte{});
    return table;
}

}  // namespace tegra

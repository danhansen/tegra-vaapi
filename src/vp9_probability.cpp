#include "vp9_probability.hpp"
#include "vp9_bool.hpp"
#include "vp9_header.hpp"

#include <algorithm>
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

unsigned subexp(Vp9BoolDecoder &bits)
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

void update(Vp9BoolDecoder &bits, std::byte &probability)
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

Vp9ProbabilityTable default_context()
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

void update_motion(Vp9BoolDecoder &bits, Vp9ProbabilityTable &table, bool high_precision)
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

void update_inter(Vp9BoolDecoder &bits, const Vp9Frame &frame, Vp9ForwardProbabilities &result)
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

bool reset_all(const Vp9Frame &frame)
{
    return frame.key || frame.error_resilient;
}

unsigned context_index(const Vp9Frame &frame)
{
    return reset_all(frame) ? 0 : frame.context;
}

}  // namespace

Vp9ForwardProbabilities Vp9ForwardContexts::prepare(const std::vector<std::byte> &packet,
                                                    const Vp9Frame &frame) const
{
    const auto index = context_index(frame);
    if (!frame.key && !frame.frame_parallel && frame.refresh_context)
        throw std::invalid_argument("VP9 backward entropy adaptation is not supported");
    // Inter pictures do not apply reset_frame_context unless they are
    // intra-only. Those have a separate header path.
    Vp9ForwardProbabilities result{reset_all(frame) || !initialized_[index]
        ? default_context() : contexts_[index]};
    auto &table = result.table;
    if (frame.segment_map) {
        for (unsigned i = 0; i < frame.segment_tree.size(); ++i)
            table[903 + i] = static_cast<std::byte>(frame.segment_tree[i]);
        for (unsigned i = 0; i < frame.segment_pred.size(); ++i)
            table[910 + i] = static_cast<std::byte>(frame.segment_pred[i]);
    }
    Vp9BoolDecoder bits(packet, frame.header_bytes, frame.header_bytes + frame.compressed_bytes);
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
    if (!frame.key)
        update_inter(bits, frame, result);
    bits.finish();
    return result;
}

void Vp9ForwardContexts::commit(const Vp9Frame &frame, const Vp9ForwardProbabilities &probabilities)
{
    if (!frame.frame_parallel && frame.refresh_context)
        throw std::invalid_argument("VP9 backward entropy adaptation is not supported");
    if (reset_all(frame))
        initialized_.fill(false);
    if (frame.refresh_context) {
        const auto index = context_index(frame);
        contexts_[index] = probabilities.table;
        initialized_[index] = true;
    }
}

Vp9ProbabilityTable vp9_keyframe_probabilities(const std::vector<std::byte> &packet)
{
    return Vp9ForwardContexts().prepare(packet, parse_vp9_keyframe(packet)).table;
}

}  // namespace tegra

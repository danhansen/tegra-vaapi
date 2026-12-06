#include "vp8_header.hpp"
#include "vpx_bool.hpp"

#include <stdexcept>

namespace tegra {
namespace {

unsigned little_endian(const std::byte *bytes, unsigned length)
{
    unsigned value = 0;
    for (unsigned i = 0; i < length; ++i)
        value |= std::to_integer<unsigned>(bytes[i]) << (8 * i);
    return value;
}

void skip_optional_deltas(VpxBoolDecoder &bits, unsigned count, unsigned magnitude_bits)
{
    for (unsigned i = 0; i < count; ++i)
        if (bits.read())
            bits.literal(magnitude_bits + 1); // Magnitude then sign.
}

void parse_segmentation(VpxBoolDecoder &bits, Vp8Frame &frame)
{
    frame.segmented = bits.read();
    if (!frame.segmented)
        return;
    frame.update_segment_map = bits.read();
    frame.update_segment_features = bits.read();
    if (frame.update_segment_features) {
        bits.read(); // Absolute or relative values.
        skip_optional_deltas(bits, 4, 7);
        skip_optional_deltas(bits, 4, 6);
    }
    if (frame.update_segment_map)
        for (unsigned i = 0; i < 3; ++i)
            if (bits.read())
                bits.literal(8);
}

Vp8Copy read_copy(VpxBoolDecoder &bits)
{
    const auto code = bits.literal(2);
    if (code == 3)
        throw std::invalid_argument("reserved VP8 reference copy selector");
    return static_cast<Vp8Copy>(code);
}

void parse_tokens(const std::vector<std::byte> &packet, Vp8Frame &frame)
{
    auto length_table = frame.control.offset + frame.control.bytes;
    const auto table_bytes = 3 * (frame.token_count - 1);
    if (table_bytes > packet.size() - length_table)
        throw std::invalid_argument("truncated VP8 token partition table");
    auto offset = length_table + table_bytes;
    for (unsigned n = 0; n < frame.token_count; ++n) {
        const auto remaining = packet.size() - offset;
        const auto bytes = n + 1 == frame.token_count ? remaining
            : little_endian(packet.data() + length_table, 3);
        if (!bytes || bytes > remaining)
            throw std::invalid_argument("empty or truncated VP8 token partition");
        frame.tokens[n] = {offset, bytes};
        offset += bytes;
        length_table += 3;
    }
}

void parse_control(const std::vector<std::byte> &packet, Vp8Frame &frame)
{
    VpxBoolDecoder bits(packet, frame.control.offset, frame.control.offset + frame.control.bytes);
    if (frame.key) {
        if (bits.read())
            throw std::invalid_argument("reserved VP8 color space");
        bits.read(); // Clamping type.
    }
    parse_segmentation(bits, frame);
    frame.simple_filter = bits.read();
    frame.filter_level = bits.literal(6);
    frame.sharpness = bits.literal(3);
    frame.adjust_loop_filter = bits.read();
    frame.update_loop_filter = frame.adjust_loop_filter && bits.read();
    if (frame.update_loop_filter)
        skip_optional_deltas(bits, 8, 6);
    frame.token_count = 1U << bits.literal(2);
    frame.quantizer = bits.literal(7);
    skip_optional_deltas(bits, 5, 4);

    frame.refresh_golden = frame.key || bits.read();
    frame.refresh_alternate = frame.key || bits.read();
    if (!frame.refresh_golden)
        frame.copy_golden = read_copy(bits);
    if (!frame.refresh_alternate)
        frame.copy_alternate = read_copy(bits);
    if (!frame.key) {
        frame.golden_sign_bias = bits.read();
        frame.alternate_sign_bias = bits.read();
    }
    frame.refresh_entropy = bits.read();
    frame.refresh_last = frame.key || bits.read();
    parse_tokens(packet, frame);
}

}  // namespace

Vp8Frame parse_vp8_frame(const std::vector<std::byte> &packet, Vp8Dimensions previous)
{
    if (packet.size() < 3)
        throw std::invalid_argument("truncated VP8 frame tag");
    const auto *data = packet.data();
    const auto tag = little_endian(data, 3);
    Vp8Frame frame;
    frame.key = !(tag & 1);
    frame.visible = tag & 16;
    frame.version = (tag >> 1) & 7;
    if (frame.version > 3)
        throw std::invalid_argument("reserved VP8 version");
    frame.control = {frame.key ? 10U : 3U, tag >> 5};
    if (frame.control.offset > packet.size() || !frame.control.bytes ||
        frame.control.bytes >= packet.size() - frame.control.offset)
        throw std::invalid_argument("truncated VP8 control partition");
    frame.dimensions = previous;
    if (frame.key) {
        if (little_endian(data + 3, 3) != 0x2a019d)
            throw std::invalid_argument("invalid VP8 key frame sync");
        const auto width = little_endian(data + 6, 2);
        const auto height = little_endian(data + 8, 2);
        frame.dimensions = {width & 0x3fff, height & 0x3fff, width >> 14, height >> 14};
    }
    if (!frame.dimensions.width || !frame.dimensions.height)
        throw std::invalid_argument("missing VP8 coded dimensions");

    parse_control(packet, frame);
    return frame;
}

Vp8Frame parse_vp8_partitions(const std::vector<std::byte> &packet, Vp8Dimensions dimensions,
                             bool key, unsigned version, std::size_t control_bytes)
{
    if (!dimensions.width || !dimensions.height || dimensions.width > 0x3fff ||
        dimensions.height > 0x3fff || version > 3 || !control_bytes || control_bytes > 0x7ffff ||
        control_bytes >= packet.size())
        throw std::invalid_argument("invalid VP8 partition payload or picture metadata");
    Vp8Frame frame;
    frame.dimensions = dimensions;
    frame.key = key;
    frame.version = version;
    frame.control = {0, control_bytes};
    parse_control(packet, frame);
    return frame;
}

std::array<Vp8Reference, 3> next_vp8_references(const Vp8Frame &frame)
{
    using Ref = Vp8Reference;
    auto alternate = Ref::alternate;
    auto golden = Ref::golden;
    // Copy ALTREF first. GOLDEN can then refer to the result of that copy.
    if (frame.copy_alternate != Vp8Copy::keep)
        alternate = frame.copy_alternate == Vp8Copy::last ? Ref::last : Ref::golden;
    if (frame.copy_golden != Vp8Copy::keep)
        golden = frame.copy_golden == Vp8Copy::last ? Ref::last : alternate;
    return {frame.refresh_golden ? Ref::current : golden,
            frame.refresh_alternate ? Ref::current : alternate,
            frame.refresh_last ? Ref::current : Ref::last};
}

}  // namespace tegra

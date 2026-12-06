#include "vp9_header.hpp"
#include "vpx_bool.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace tegra {
namespace {

class Bits {
public:
    explicit Bits(const std::vector<std::byte> &bytes) : Bits(bytes, 0, bytes.size()) {}

    Bits(const std::vector<std::byte> &bytes, std::size_t start, std::size_t end)
        : bytes_(bytes), end_(end), position_(start * 8) {}

    unsigned read(unsigned count)
    {
        unsigned value = 0;
        while (count--) {
            if (position_ / 8 >= end_)
                throw std::invalid_argument("truncated VP9 uncompressed header");
            const auto byte = std::to_integer<unsigned>(bytes_[position_ / 8]);
            value = (value << 1) | ((byte >> (7 - position_ % 8)) & 1);
            ++position_;
        }
        return value;
    }

    bool flag() { return read(1) != 0; }

    int signed_magnitude(unsigned count)
    {
        const auto value = static_cast<int>(read(count));
        return flag() ? -value : value;
    }

    int delta(unsigned count) { return flag() ? signed_magnitude(count) : 0; }

    unsigned probability() { return flag() ? read(8) : 255; }

    std::size_t end_header()
    {
        while (position_ % 8)
            if (flag())
                throw std::invalid_argument("nonzero VP9 header alignment bit");
        return position_ / 8;
    }

private:
    const std::vector<std::byte> &bytes_;
    std::size_t end_, position_;
};

unsigned read_transform_mode(const std::vector<std::byte> &bytes, const Vp9Frame &frame)
{
    VpxBoolDecoder bools(bytes, frame.header_bytes, frame.header_bytes + frame.compressed_bytes);
    if (bools.read())
        throw std::invalid_argument("invalid VP9 compressed header marker");
    if (!frame.quantizer && !frame.y_dc && !frame.uv_dc && !frame.uv_ac)
        return 0; // Only 4x4 transforms for lossless frames.
    const auto high = bools.read();
    const auto low = bools.read();
    const auto mode = (unsigned(high) << 1) | unsigned(low);
    return mode == 3 ? mode + unsigned(bools.read()) : mode;
}

unsigned superframe_marker(const std::vector<std::byte> &bytes)
{
    if (bytes.empty())
        throw std::invalid_argument("empty VP9 packet");
    const auto marker = std::to_integer<unsigned>(bytes.back());
    if ((marker & 0xe0) != 0xc0)
        return 0;
    const auto index_bytes = 2 + ((marker & 7) + 1) * (((marker >> 3) & 3) + 1);
    if (bytes.size() < index_bytes || bytes[bytes.size() - index_bytes] != bytes.back())
        throw std::invalid_argument("VP9 packet ends in an unmatched superframe marker");
    return marker;
}

void read_intra_color(Bits &bits, Vp9Frame &frame)
{
    if (bits.read(24) != 0x498342)
        throw std::invalid_argument("invalid VP9 intra frame sync");
    if (frame.intra_only && frame.profile == 0) {
        frame.color_space = 1; // VP9 profile 0 intra-only pictures imply BT.601 and limited range.
        return;
    }
    if (frame.profile == 2)
        frame.depth = bits.flag() ? 12 : 10;
    frame.color_space = bits.read(3);
    if (frame.color_space == 7)
        throw std::invalid_argument("RGB is invalid for the VP9 4:2:0 profiles");
    frame.full_range = bits.flag();
}

void parse_segment(Bits &bits, Vp9Frame &frame)
{
    if (!(frame.segmented = bits.flag()))
        return;
    if ((frame.segment_map = bits.flag())) {
        for (auto &p : frame.segment_tree)
            p = bits.probability();
        frame.segment_pred.fill(255);
        if ((frame.segment_temporal = bits.flag()))
            for (auto &p : frame.segment_pred)
                p = bits.probability();
    }
    if (!bits.flag()) // No segment feature replacement.
        return;
    frame.segment_absolute = bits.flag();
    for (auto &segment : frame.segments) {
        segment = {};
        for (unsigned i = 0; i < segment.enabled.size(); ++i) {
            if (!(segment.enabled[i] = bits.flag()))
                continue;
            switch (i) {
            case 0: segment.value[i] = bits.signed_magnitude(8); break;
            case 1: segment.value[i] = bits.signed_magnitude(6); break;
            case 2: segment.value[i] = bits.read(2); break;
            default: break; // Skip has no value.
            }
        }
    }
}

void parse_tiles(const std::vector<std::byte> &bytes, Vp9Frame &frame)
{
    const auto sb_columns = (frame.width + 63) / 64;
    const auto sb_rows = (frame.height + 63) / 64;
    const auto columns = 1U << frame.tile_columns_log2;
    const auto rows = 1U << frame.tile_rows_log2;
    auto start = frame.header_bytes + frame.compressed_bytes;
    for (unsigned row = 0; row < rows; ++row)
        for (unsigned col = 0; col < columns; ++col) {
            const auto tile_width = ((col + 1) * sb_columns / columns) - (col * sb_columns / columns);
            const auto tile_height = ((row + 1) * sb_rows / rows) - (row * sb_rows / rows);
            if (!tile_width || !tile_height)
                throw std::invalid_argument("VP9 tile has empty superblock geometry");
            std::size_t length = bytes.size() - start;
            if (row + 1 != rows || col + 1 != columns) {
                if (length < 4)
                    throw std::invalid_argument("truncated VP9 tile length");
                length = 0;
                for (unsigned i = 0; i < 4; ++i)
                    length = (length << 8) | std::to_integer<unsigned>(bytes[start++]);
            }
            if (!length || length > bytes.size() - start)
                throw std::invalid_argument("VP9 tile exceeds frame bounds");
            frame.tiles.push_back({start, length, tile_width, tile_height});
            start += length;
        }
}
}  // namespace

std::vector<Vp9PacketFrame> split_vp9_packet(const std::vector<std::byte> &bytes)
{
    const auto marker = superframe_marker(bytes);
    if (!marker)
        return {{0, bytes.size()}};
    const auto count = (marker & 7) + 1;
    const auto magnitude = ((marker >> 3) & 3) + 1;
    const auto payload = bytes.size() - (2 + count * magnitude);
    auto index = payload + 1;
    std::size_t offset = 0;
    std::vector<Vp9PacketFrame> frames;
    frames.reserve(count);
    for (unsigned frame = 0; frame < count; ++frame) {
        std::uint32_t length = 0;
        for (unsigned byte = 0; byte < magnitude; ++byte)
            length |= std::to_integer<std::uint32_t>(bytes[index++]) << (byte * 8);
        if (!length || length > payload - offset)
            throw std::invalid_argument("VP9 superframe length exceeds packet payload");
        frames.push_back({offset, length});
        offset += length;
    }
    if (offset != payload)
        throw std::invalid_argument("VP9 superframe index leaves unused packet bytes");
    return frames;
}

Vp9Frame parse_vp9_frame(const std::vector<std::byte> &bytes, const Vp9ReferenceMap &references,
                        const Vp9Frame *previous)
{
    if (superframe_marker(bytes))
        throw std::invalid_argument("expected a single VP9 frame without a superframe index");
    Bits bits(bytes);
    if (bits.read(2) != 2)
        throw std::invalid_argument("invalid VP9 frame marker");
    Vp9Frame frame;
    const auto profile_low = bits.read(1);
    frame.profile = profile_low | (bits.read(1) << 1);
    if (frame.profile != 0 && frame.profile != 2)
        throw std::invalid_argument("unsupported VP9 profile");
    if (bits.flag()) {
        const auto index = bits.read(3);
        const auto &ref = references[index];
        if (!ref.width || !ref.height || ref.profile != frame.profile)
            throw std::invalid_argument("VP9 show-existing frame refers to an unavailable or mismatched picture");
        const auto end = bytes.begin() + bits.end_header();
        if (std::any_of(end, bytes.end(), [](std::byte byte) { return byte != std::byte{0}; }))
            throw std::invalid_argument("VP9 show-existing frame contains nonzero padding");
        frame.display_reference = index;
        frame.key = false;
        frame.show_frame = true;
        frame.refresh_refs = 0;
        frame.width = frame.render_width = ref.width;
        frame.height = frame.render_height = ref.height;
        frame.depth = ref.depth;
        frame.color_space = ref.color_space;
        frame.full_range = ref.full_range;
        return frame;
    }
    frame.key = !bits.flag();
    frame.show_frame = bits.flag();
    frame.error_resilient = bits.flag();
    if (!frame.key) {
        frame.intra_only = !frame.show_frame && bits.flag();
        if (!frame.error_resilient)
            frame.reset_context = bits.read(2);
    }
    if (frame.is_intra()) {
        read_intra_color(bits, frame);
        if (frame.intra_only)
            frame.refresh_refs = bits.read(8);
        frame.width = bits.read(16) + 1;
        frame.height = bits.read(16) + 1;
    } else {
        if (!previous)
            throw std::invalid_argument("VP9 inter frame has no prior state");
        if (!frame.error_resilient) {
            frame.ref_filter = previous->ref_filter;
            frame.mode_filter = previous->mode_filter;
            frame.segments = previous->segments;
            frame.segment_absolute = previous->segment_absolute;
            frame.segment_tree = previous->segment_tree;
            frame.segment_pred = previous->segment_pred;
        }
        frame.refresh_refs = bits.read(8);
        for (unsigned i = 0; i < frame.references.size(); ++i) {
            frame.references[i] = bits.read(3);
            frame.sign_bias[i] = bits.flag();
            const auto &ref = references[frame.references[i]];
            if (!ref.width || !ref.height || ref.profile != frame.profile || ref.depth != previous->depth ||
                ref.color_space != previous->color_space)
                throw std::invalid_argument("VP9 inter frame refers to an unavailable or mismatched picture");
        }
        frame.depth = previous->depth;
        frame.color_space = previous->color_space;
        frame.full_range = previous->full_range;
        for (const auto index : frame.references) {
            if (bits.flag()) {
                frame.width = references[index].width;
                frame.height = references[index].height;
                break;
            }
        }
        if (!frame.width) {
            frame.width = bits.read(16) + 1;
            frame.height = bits.read(16) + 1;
        }
    }
    if (bits.flag()) {
        frame.render_width = bits.read(16) + 1;
        frame.render_height = bits.read(16) + 1;
    } else {
        frame.render_width = frame.width;
        frame.render_height = frame.height;
    }
    if (!frame.is_intra()) {
        frame.high_precision_mv = bits.flag();
        frame.interpolation_filter = bits.flag() ? 4 : bits.read(2);
    }
    if (!frame.error_resilient) {
        frame.refresh_context = bits.flag();
        frame.frame_parallel = bits.flag();
    }
    frame.context = bits.read(2);
    if (frame.error_resilient)
        frame.sign_bias.fill(false);
    frame.filter_level = bits.read(6);
    frame.filter_sharpness = bits.read(3);
    if ((frame.filter_deltas = bits.flag()) && bits.flag()) {
        for (auto &d : frame.ref_filter)
            if (bits.flag())
                d = bits.signed_magnitude(6);
        for (auto &d : frame.mode_filter)
            if (bits.flag())
                d = bits.signed_magnitude(6);
    }
    frame.quantizer = bits.read(8);
    frame.y_dc = bits.delta(4);
    frame.uv_dc = bits.delta(4);
    frame.uv_ac = bits.delta(4);
    parse_segment(bits, frame);

    const auto sb_columns = (frame.width + 63) / 64;
    while ((64U << frame.tile_columns_log2) < sb_columns)
        ++frame.tile_columns_log2;
    while ((sb_columns >> (frame.tile_columns_log2 + 1)) >= 4 && bits.flag())
        ++frame.tile_columns_log2;
    if (bits.flag())
        frame.tile_rows_log2 = 1 + bits.read(1);
    frame.compressed_bytes = bits.read(16);
    frame.header_bytes = bits.end_header();
    if (!frame.compressed_bytes || frame.compressed_bytes >= bytes.size() - frame.header_bytes)
        throw std::invalid_argument("VP9 compressed header leaves no tile payload");
    frame.transform_mode = read_transform_mode(bytes, frame);
    parse_tiles(bytes, frame);
    return frame;
}

Vp9Frame parse_vp9_keyframe(const std::vector<std::byte> &bytes)
{
    auto frame = parse_vp9_frame(bytes, {});
    if (!frame.key)
        throw std::invalid_argument("expected a VP9 key frame");
    return frame;
}

Vp9ReferenceGeometry vp9_reference_geometry(const Vp9Frame &frame)
{
    return {frame.width, frame.height, frame.profile, frame.depth, frame.color_space, frame.full_range};
}

static std::vector<std::byte> xavier_frame(bool key, unsigned width, unsigned height, unsigned qindex,
                                           unsigned filter, const std::vector<std::byte> &tile, unsigned sharpness)
{
    if (!width || width > 4096 || !height || height > 65536 || !qindex || qindex > 255 ||
        filter > 63 || sharpness > 7 || tile.empty())
        throw std::invalid_argument("invalid Xavier VP9 Profile 0 frame parameters");
    std::array<std::byte, 14> header{};
    unsigned offset = 0;
    const auto put = [&](unsigned value, unsigned count) {
        while (count--) {
            if ((value >> count) & 1)
                header[offset / 8] |= std::byte(0x80 >> (offset % 8));
            ++offset;
        }
    };
    put(key ? 0x83 : 0x87, 8); // Profile 0, shown, error resilient.
    if (key) {
        put(0x498342, 24); // Frame sync code.
        put(0, 4); // Unknown colour space, limited range.
    } else {
        put(0xff, 8); // Refresh every slot with this picture.
        put(0, 15); // All reference indices and sign biases zero. Signal size explicitly.
    }
    put(width - 1, 16);
    put(height - 1, 16);
    put(0, 1); // No render-size override.
    if (!key)
        put(0, 4); // No high-precision vectors. Fixed eight-tap interpolation.
    put(0, 2); // Frame context zero.
    put(filter, 6);
    put(sharpness, 3);
    put(0, 1); // No loop-filter deltas.
    put(qindex, 8);
    put(0, 4); // No quantizer deltas or segmentation.
    if ((width + 63) / 64 >= 8)
        put(0, 1); // No extra tile columns when the syntax permits them.
    put(0, 1); // One tile row.
    put(key ? 2 : 3, 16); // Compressed header length in bytes.

    std::vector<std::byte> packet;
    packet.reserve(header.size() + 3 + tile.size());
    packet.insert(packet.end(), header.begin(), header.end());
    // Transform-size selection per block and no probability updates.
    packet.insert(packet.end(), {std::byte{0x70}, std::byte{0x00}});
    if (!key)
        packet.push_back(std::byte{0});
    packet.insert(packet.end(), tile.begin(), tile.end());
    // A terminal byte in this range would otherwise look like a superframe index.
    if ((std::to_integer<unsigned>(tile.back()) & 0xe0) == 0xc0)
        packet.push_back(std::byte{0});
    return packet;
}

std::vector<std::byte> vp9_xavier_key_frame(unsigned width, unsigned height, unsigned qindex,
                                           unsigned filter, const std::vector<std::byte> &tile, unsigned sharpness)
{
    return xavier_frame(true, width, height, qindex, filter, tile, sharpness);
}

std::vector<std::byte> vp9_xavier_inter_frame(unsigned width, unsigned height, unsigned qindex,
                                             unsigned filter, const std::vector<std::byte> &tile, unsigned sharpness)
{
    return xavier_frame(false, width, height, qindex, filter, tile, sharpness);
}

}  // namespace tegra

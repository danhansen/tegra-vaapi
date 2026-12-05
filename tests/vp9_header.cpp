#include "vp9_header.hpp"

#include <stdexcept>

namespace {
class Writer {
public:
    void write(unsigned value, unsigned bits)
    {
        while (bits--) {
            if (!position_)
                bytes.push_back(std::byte{0});
            bytes.back() |= static_cast<std::byte>(((value >> bits) & 1) << (7 - position_));
            position_ = (position_ + 1) % 8;
        }
    }

    std::vector<std::byte> bytes;

private:
    unsigned position_ = 0;
};

std::vector<std::byte> keyframe(bool ten_bit)
{
    Writer out;
    out.write(2, 2);
    out.write(unsigned(ten_bit), 2); // Profile low bit then high bit.
    out.write(2, 4); // Key frame, shown, not error resilient.
    out.write(0x498342, 24);
    if (ten_bit)
        out.write(0, 1); // 10 bits.
    out.write(2, 3); // BT.709.
    out.write(0, 1); // Limited range.
    out.write(511, 16);
    out.write(255, 16);
    out.write(0, 1); // Render size matches coded.
    out.write(3, 2); // Refresh context and frame parallel.
    out.write(0, 2); // Context index zero.
    out.write(21, 6);
    out.write(2, 3);
    out.write(0, 1); // Default loop-filter deltas, disabled.
    out.write(70, 8);
    out.write(0, 3); // No quantizer deltas.
    out.write(0, 1); // No segmentation.
    out.write(1, 1); // Two tile columns.
    out.write(0, 1); // One tile row.
    out.write(2, 16); // Compressed header size.
    const std::byte payload[]{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
                              std::byte{0xff}, std::byte{1}, std::byte{2}};
    out.bytes.insert(out.bytes.end(), std::begin(payload), std::end(payload));
    return out.bytes;
}

template<class F>
void reject(F run)
{
    try {
        run();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("malformed VP9 frame was accepted");
}
}

int main()
{
    for (bool ten_bit : {false, true}) {
        auto packet = keyframe(ten_bit);
        const auto frame = tegra::parse_vp9_keyframe(packet);
        if (frame.width != 512 || frame.height != 256 || frame.depth != (ten_bit ? 10U : 8U) ||
            frame.quantizer != 70 || frame.filter_level != 21 || !frame.show_frame ||
            frame.tiles.size() != 2 || frame.tiles[0].width_sb != 4 || frame.tiles[1].width_sb != 4 ||
            frame.tiles[0].bytes != 2 || frame.tiles[1].bytes != 1 ||
            frame.tiles[0].offset != frame.header_bytes + frame.compressed_bytes + 4)
            return 1;
        auto truncated = packet;
        truncated.pop_back();
        reject([&] { tegra::parse_vp9_keyframe(truncated); });
        auto bad_length = packet;
        bad_length[frame.header_bytes + frame.compressed_bytes + 3] = std::byte{255};
        reject([&] { tegra::parse_vp9_keyframe(bad_length); });
        auto bad_marker = packet;
        bad_marker[frame.header_bytes] |= std::byte{128};
        reject([&] { tegra::parse_vp9_keyframe(bad_marker); });
        packet[0] |= std::byte{8}; // show_existing_frame.
        reject([&] { tegra::parse_vp9_keyframe(packet); });
    }
}
